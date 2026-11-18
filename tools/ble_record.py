"""Record raw 25 Hz IMU data from the band to CSV, for tuning the rep counter.

The band streams packed accelerometer, gyroscope and orientation samples on
characteristic 0xFFF6 while this script is subscribed (main/core/imu_record.hpp
documents the byte layout). Each row of the CSV is one sample.

Label sets while recording: type a label and press Enter when a set starts
(for example `goblet_squat 12`), and press Enter on an empty line when it ends.
The label is written on every row of the set, so the file can be cut into
labelled sets later without the video.

Usage (from tools/):
    uv run ble_record.py                       # writes recording-<time>.csv
    uv run ble_record.py --out alice_day1.csv
    uv run ble_record.py --seconds 120

The relay (ble_relay.py) and this recorder cannot share the band: it accepts
one connection at a time. Stop the relay first.
"""

import argparse
import asyncio
import csv
import struct
import sys
import threading
import time

SERVICE = "0000fff0-0000-1000-8000-00805f9b34fb"
RECORD = "0000fff6-0000-1000-8000-00805f9b34fb"

VERSION = 1
HEADER = struct.Struct("<BBHI")  # version, count, batch_seq, t0_ms
SAMPLE = struct.Struct("<H9h")   # dt_ms, accel[3], gyro[3], euler[3]

COLUMNS = [
    "band_ms", "host_ms",
    "ax_m_s2", "ay_m_s2", "az_m_s2",
    "gx_dps", "gy_dps", "gz_dps",
    "yaw_deg", "roll_deg", "pitch_deg",
    "set", "label",
]


def decode_batch(data: bytes):
    """Decodes one notification. Returns (batch_seq, rows) or raises ValueError.

    Each row is (band_ms, ax, ay, az, gx, gy, gz, yaw, roll, pitch) in m/s^2,
    deg/s and degrees.
    """
    if len(data) < HEADER.size:
        raise ValueError(f"batch too short ({len(data)} bytes)")
    version, count, seq, t0 = HEADER.unpack_from(data, 0)
    if version != VERSION:
        raise ValueError(f"unknown batch version {version}")
    expected = HEADER.size + count * SAMPLE.size
    if count == 0 or len(data) != expected:
        raise ValueError(f"batch length {len(data)} != {expected} for {count} samples")
    rows = []
    for i in range(count):
        dt, ax, ay, az, gx, gy, gz, yaw, roll, pitch = SAMPLE.unpack_from(
            data, HEADER.size + i * SAMPLE.size
        )
        rows.append((
            (t0 + dt) & 0xFFFFFFFF,
            ax / 100.0, ay / 100.0, az / 100.0,
            gx / 16.0, gy / 16.0, gz / 16.0,
            yaw / 16.0, roll / 16.0, pitch / 16.0,
        ))
    return seq, rows


def missing_batches(previous: int | None, current: int) -> int:
    """Batches lost between two batch_seq values (16-bit, wrapping).

    A repeated value is a duplicate notification, not 65535 lost batches.
    """
    if previous is None or current == previous:
        return 0
    return (current - previous - 1) & 0xFFFF


class Labels:
    """Current set label, updated from stdin on a background thread."""

    def __init__(self) -> None:
        self.lock = threading.Lock()
        self.set_number = 0
        self.label = ""

    def current(self) -> tuple[str, str]:
        with self.lock:
            return (str(self.set_number) if self.label else "", self.label)

    def read_stdin(self) -> None:
        for line in sys.stdin:
            text = line.strip()
            with self.lock:
                if text:
                    self.set_number += 1
                    self.label = text
                    print(f"  set {self.set_number} started: {text}", flush=True)
                elif self.label:
                    print(f"  set {self.set_number} ended", flush=True)
                    self.label = ""


class Recorder:
    def __init__(self, writer, labels: Labels) -> None:
        self.writer = writer
        self.labels = labels
        self.samples = 0
        self.batches = 0
        self.lost = 0
        self.bad = 0
        self.last_seq: int | None = None

    def on_batch(self, _sender, data: bytearray) -> None:
        host_ms = int(time.time() * 1000)
        try:
            seq, rows = decode_batch(bytes(data))
        except ValueError as exc:
            self.bad += 1
            print(f"  skipped bad batch: {exc}", flush=True)
            return
        gap = missing_batches(self.last_seq, seq)
        if gap:
            self.lost += gap
            print(f"  {gap} batch(es) lost before #{seq}", flush=True)
        self.last_seq = seq
        set_number, label = self.labels.current()
        for row in rows:
            self.writer.writerow([row[0], host_ms, *(f"{v:.4g}" for v in row[1:]),
                                  set_number, label])
        self.samples += len(rows)
        self.batches += 1


async def find_device(name: str, timeout: float):
    from bleak import BleakScanner

    print(f"scanning for {name!r} ({timeout:.0f}s) ...")
    found = await BleakScanner.discover(timeout=timeout, return_adv=True)
    for device, adv in found.values():
        if (adv.local_name or device.name or "").lower() == name.lower():
            print(f"found {device.address} rssi={adv.rssi}")
            return device
    return None


async def record(args) -> int:
    from bleak import BleakClient

    device = await find_device(args.name, args.scan_seconds)
    if device is None:
        print("band not found; is it powered, advertising, and free of the relay?")
        return 1

    out = args.out or time.strftime("recording-%Y%m%d-%H%M%S.csv")
    labels = Labels()
    threading.Thread(target=labels.read_stdin, daemon=True).start()

    with open(out, "w", newline="", encoding="utf-8") as fh:
        writer = csv.writer(fh)
        writer.writerow(COLUMNS)
        recorder = Recorder(writer, labels)
        # Windows caches a device's services; a fresh read finds 0xFFF6 on a
        # band flashed since the last connection.
        async with BleakClient(device, timeout=20,
                               winrt={"use_cached_services": False}) as client:
            print(f"connected, mtu={client.mtu_size}")
            if client.mtu_size < 31:
                print("MTU too small for recording (need 31+); try another adapter")
                return 1
            try:
                await client.start_notify(RECORD, recorder.on_batch)
            except Exception as exc:  # noqa: BLE001 - old firmware is the usual cause
                print(f"recording characteristic missing ({exc}); flash the new build")
                return 1
            print(f"recording to {out}. Type a label + Enter to start a set, "
                  "Enter to end it, Ctrl+C to stop.")
            deadline = time.time() + args.seconds if args.seconds > 0 else None
            last_report = time.time()
            try:
                while deadline is None or time.time() < deadline:
                    if not client.is_connected:
                        print("band link lost")
                        break
                    await asyncio.sleep(0.25)
                    if time.time() - last_report >= 10:
                        last_report = time.time()
                        fh.flush()
                        print(f"  {recorder.samples} samples, {recorder.lost} batch(es) lost",
                              flush=True)
            finally:
                if client.is_connected:
                    try:
                        await client.stop_notify(RECORD)
                    except Exception:  # noqa: BLE001 - disconnect races are expected
                        pass

    print(f"saved {recorder.samples} samples ({recorder.batches} batches, "
          f"{recorder.lost} lost, {recorder.bad} bad) to {out}")
    return 0 if recorder.samples else 1


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--name", default="MacroBand-BLE")
    parser.add_argument("--out", default="", help="CSV path (default recording-<time>.csv)")
    parser.add_argument("--seconds", type=float, default=0.0,
                        help="stop after this many seconds; 0 runs until Ctrl+C")
    parser.add_argument("--scan-seconds", type=float, default=8.0)
    args = parser.parse_args()
    try:
        return asyncio.run(record(args))
    except KeyboardInterrupt:
        print("stopped")
        return 0


if __name__ == "__main__":
    sys.exit(main())
