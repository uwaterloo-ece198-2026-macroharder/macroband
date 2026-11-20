#!/usr/bin/env python3
"""MacroBand BLE relay (bring-up).

Plays the participant phone-app role from protocol §5:

* asks whether the band already has a clock, and writes the current time plus
  UTC offset only when it does not;
* subscribes to the `frames` notification and forwards each message to the
  server (`POST /api/ingest`), writing the resulting `ack` back;
* writes server `command` messages to the band's `command` characteristic;
* forwards the band's `command_ack` notifications to
  `POST /api/device/command_ack`.

BLE messages use the 2-byte big-endian length prefix from protocol §5.2 and are
sliced at MTU-3 in both directions.

    cd tools && uv run ble_relay.py
    cd tools && uv run ble_relay.py --seconds 60
    cd tools && uv run ble_relay.py --server http://127.0.0.1:3000 --token dev-token-1

Pass `--server ""` to only print frames (no network access).
"""

import argparse
import asyncio
import json
import struct
import sys
import time
import urllib.error
import urllib.request

from bleak import BleakClient, BleakScanner

SERVICE = "0000fff0-0000-1000-8000-00805f9b34fb"
FRAMES = "0000fff1-0000-1000-8000-00805f9b34fb"
ACK = "0000fff2-0000-1000-8000-00805f9b34fb"
TIME = "0000fff3-0000-1000-8000-00805f9b34fb"
COMMAND = "0000fff4-0000-1000-8000-00805f9b34fb"
COMMAND_ACK = "0000fff5-0000-1000-8000-00805f9b34fb"

# Cloudflare in front of the server rejects urllib's default User-Agent with
# error 1010, so identify the relay explicitly.
USER_AGENT = "macroband-relay/0.1"


class ChunkReader:
    """Reassembles one length-prefixed message from BLE notifications."""

    def __init__(self, limit: int = 4096, timeout_s: float = 2.0) -> None:
        self.limit = limit
        self.timeout_s = timeout_s
        self.expected: int | None = None
        self.buffer = bytearray()
        self.started_at: float | None = None

    def feed(self, data: bytes, now: float | None = None) -> bytes | None:
        ts = time.monotonic() if now is None else now
        if (
            self.expected is not None
            and self.started_at is not None
            and (ts - self.started_at) > self.timeout_s
        ):
            print(
                f"  partial BLE message timed out "
                f"({len(self.buffer)}/{self.expected} bytes); resetting"
            )
            self.reset()

        if self.expected is None:
            if len(data) < 2:
                return None
            announced = int.from_bytes(data[:2], "big")
            if announced == 0 or announced > self.limit:
                print(f"  invalid BLE message length {announced}")
                return None
            self.expected = announced
            self.buffer = bytearray(data[2:])
            self.started_at = ts
        else:
            self.buffer.extend(data)

        if len(self.buffer) >= self.expected:
            message = bytes(self.buffer[: self.expected])
            self.reset()
            return message
        return None

    def reset(self) -> None:
        self.expected = None
        self.buffer = bytearray()
        self.started_at = None


async def find_device(name: str, timeout: float):
    print(f"scanning for {name!r} ({timeout:.0f}s) ...")
    found = await BleakScanner.discover(timeout=timeout, return_adv=True)
    for device, adv in found.values():
        adv_name = adv.local_name or device.name or ""
        if adv_name.lower() == name.lower():
            print(f"found {device.address} rssi={adv.rssi}")
            return device
    return None


def utc_offset_seconds() -> int:
    """Local UTC offset in seconds east of UTC, including DST when available."""
    local = time.localtime()
    gmtoff = getattr(local, "tm_gmtoff", None)
    if gmtoff is not None:
        return int(gmtoff)
    # time.timezone / time.altzone are seconds west of UTC on POSIX.
    if local.tm_isdst > 0 and time.daylight:
        return -time.altzone
    return -time.timezone


def _request(url: str, token: str, method: str = "GET", payload: bytes | None = None):
    headers = {"Content-Type": "application/json", "User-Agent": USER_AGENT}
    if token:
        headers["Authorization"] = f"Bearer {token}"
    request = urllib.request.Request(url, data=payload, headers=headers, method=method)
    try:
        with urllib.request.urlopen(request, timeout=5) as response:
            body = response.read()
            return json.loads(body) if body else {}
    except urllib.error.HTTPError as exc:
        detail = exc.read().decode("utf-8", errors="replace")
        print(f"  server {exc.code}: {detail}")
        return None
    except Exception as exc:  # noqa: BLE001 - the relay must survive HTTP errors
        print(f"  request failed: {exc}")
        return None


class Relay:
    def __init__(self, client: BleakClient, args) -> None:
        self.client = client
        self.args = args
        self.frame_reader = ChunkReader()
        self.ack_reader = ChunkReader()
        self.upload_lock = asyncio.Lock()
        # One write at a time across both the frame path and the command poller;
        # interleaving slices would corrupt the band's reassembler.
        self.write_lock = asyncio.Lock()
        self.tasks: set[asyncio.Task] = set()
        self.last_ingest_ts = 0.0
        self.count = 0
        self.commands = 0

        server = args.server.rstrip("/")
        suffix = "/api/ingest"
        base = server[: -len(suffix)] if server.endswith(suffix) else server
        self.ingest_url = base + "/api/ingest" if base else ""
        self.commands_url = base + "/api/device/commands" if base else ""
        self.command_ack_url = base + "/api/device/command_ack" if base else ""

    def _spawn(self, coro) -> None:
        task = asyncio.create_task(coro)
        self.tasks.add(task)

        def _done(t: asyncio.Task) -> None:
            self.tasks.discard(t)
            if not t.cancelled():
                exc = t.exception()
                if exc is not None:
                    print(f"  background task error: {exc}")

        task.add_done_callback(_done)

    # ------------------------------------------------------------- BLE writes

    async def write_message(self, characteristic: str, payload: bytes) -> None:
        chunk = max(20, (self.client.mtu_size or 23) - 3)
        framed = len(payload).to_bytes(2, "big") + payload
        async with self.write_lock:
            for offset in range(0, len(framed), chunk):
                try:
                    # Write With Response prevents dropped slices from wedging
                    # the band's MessageAssembler on multi-chunk payloads.
                    await self.client.write_gatt_char(
                        characteristic, framed[offset : offset + chunk], response=True
                    )
                except Exception as exc:  # noqa: BLE001 - link loss is handled by run()
                    print(f"  write failed: {exc}")
                    return

    async def write_command(self, command) -> None:
        if not isinstance(command, dict):
            return
        payload = json.dumps(command, separators=(",", ":")).encode()
        await self.write_message(COMMAND, payload)
        self.commands += 1
        print(f"command -> band: {payload.decode('utf-8', errors='replace')}")

    # ------------------------------------------------------------- server I/O

    async def post_ingest(self, payload: bytes):
        return await asyncio.to_thread(
            _request, self.ingest_url, self.args.token, "POST", payload
        )

    async def get_commands(self):
        return await asyncio.to_thread(_request, self.commands_url, self.args.token)

    async def post_command_ack(self, payload: bytes):
        return await asyncio.to_thread(
            _request, self.command_ack_url, self.args.token, "POST", payload
        )

    # -------------------------------------------------------------- callbacks

    def on_frame(self, _characteristic, data: bytearray) -> None:
        message = self.frame_reader.feed(bytes(data))
        if message is not None:
            self._spawn(self.handle_frame(message))

    def on_command_ack(self, _characteristic, data: bytearray) -> None:
        message = self.ack_reader.feed(bytes(data))
        if message is not None:
            self._spawn(self.handle_command_ack(message))

    async def handle_frame(self, message: bytes) -> None:
        self.count += 1
        text = message.decode("utf-8", errors="replace")
        print(f"frame {self.count}: {text}")
        if not self.ingest_url:
            return

        async with self.upload_lock:
            ack = await self.post_ingest(message)
            if not ack:
                return
            self.last_ingest_ts = time.monotonic()

            # The ingest response piggybacks queued commands. Write them to the
            # command characteristic and keep the ack itself small; the band
            # only needs acked_seq + server_time from it.
            commands = ack.pop("commands", [])
            ack_text = json.dumps(ack, separators=(",", ":")).encode()
            await self.write_message(ACK, ack_text)
            print(f"  ack: {ack_text.decode('utf-8', errors='replace')}")
            for command in commands or []:
                await self.write_command(command)

    async def handle_command_ack(self, message: bytes) -> None:
        text = message.decode("utf-8", errors="replace")
        print(f"command_ack: {text}")
        if not self.command_ack_url:
            return
        await self.post_command_ack(message)

    async def drain_commands_once(self) -> None:
        if not self.commands_url or not self.client.is_connected:
            return
        async with self.upload_lock:
            response = await self.get_commands()
            if not response:
                return
            for command in response.get("commands", []) or []:
                await self.write_command(command)

    async def poll_commands(self) -> None:
        if not self.commands_url:
            return
        while True:
            await asyncio.sleep(10)
            if not self.client.is_connected:
                return
            # Skip redundant polling when /api/ingest already drained commands
            # within the last 8 s, avoiding duplicate delivery races.
            if time.monotonic() - self.last_ingest_ts < 8.0:
                continue
            try:
                await self.drain_commands_once()
            except Exception as exc:  # noqa: BLE001 - run() handles the reconnect
                print(f"  command poll failed: {exc}")
                return

    # -------------------------------------------------------------------- run

    async def sync_time(self) -> None:
        # Read-only status byte: non-zero means another transport already set
        # the clock. Still write the payload so the band picks up the local UTC
        # offset if Wi-Fi synced via SNTP without geolocation; the band safely
        # ignores the epoch when Wi-Fi already owns the clock.
        status = await self.client.read_gatt_char(TIME)
        already_synced = bool(status and status[0] != 0)
        now_ms = int(time.time() * 1000)
        offset = utc_offset_seconds()
        payload = struct.pack(">Qi", now_ms, offset)
        await self.client.write_gatt_char(TIME, payload, response=True)
        if already_synced:
            print(f"band already synced; wrote tz offset {offset:+d}s")
        else:
            print(f"wrote time {now_ms} offset {offset:+d}s")

    async def run(self) -> int:
        # Subscribe BEFORE writing time so the band never drops the first frame
        # or loses a command_ack before notifications are armed.
        await self.client.start_notify(FRAMES, self.on_frame)
        await self.client.start_notify(COMMAND_ACK, self.on_command_ack)
        await self.sync_time()
        # Deliver any queued zone/exercise/block commands right away instead of
        # waiting 10 s for the first periodic poll or next frame upload.
        await self.drain_commands_once()

        poller = asyncio.create_task(self.poll_commands()) if self.commands_url else None
        try:
            deadline = time.time() + self.args.seconds if self.args.seconds > 0 else None
            while deadline is None or time.time() < deadline:
                if not self.client.is_connected:
                    print("band link lost")
                    return 2
                await asyncio.sleep(0.25)
        finally:
            if poller is not None:
                poller.cancel()
            for task in list(self.tasks):
                task.cancel()
            if self.client.is_connected:
                try:
                    await self.client.stop_notify(FRAMES)
                    await self.client.stop_notify(COMMAND_ACK)
                except Exception:  # noqa: BLE001 - disconnect races are expected
                    pass

        print(f"{self.count} frame(s), {self.commands} command(s)")
        return 0 if self.count else 1


async def run(args) -> int:
    device = await find_device(args.name, args.scan_seconds)
    if device is None:
        print("band not found; is it powered and advertising?")
        return 1

    while True:
        try:
            async with BleakClient(
                device,
                timeout=20,
                disconnected_callback=lambda _client: print("disconnected"),
            ) as client:
                print(f"connected, mtu={client.mtu_size}")
                relay = Relay(client, args)
                if relay.ingest_url:
                    print(
                        f"server: {relay.ingest_url} "
                        f"(token={'set' if args.token else 'none'})"
                    )
                else:
                    print("no server configured; printing frames only")
                code = await relay.run()
                if args.seconds > 0 or client.is_connected:
                    return code
        except Exception as exc:  # noqa: BLE001 - reconnect is the normal path
            message = str(exc)
            if "was not found" in message:
                print(
                    "band firmware is missing a required characteristic "
                    f"({message}); flash the M5 build"
                )
                return 1
            print(f"link lost: {message}")

        if args.seconds > 0:
            return 1
        print("reconnecting in 2 s (re-scanning) ...")
        await asyncio.sleep(2)
        fresh = await find_device(args.name, args.scan_seconds)
        if fresh is not None:
            device = fresh


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--name", default="MacroBand-BLE")
    parser.add_argument(
        "--seconds",
        type=float,
        default=0.0,
        help="run time in seconds; 0 runs until interrupted",
    )
    parser.add_argument("--scan-seconds", type=float, default=8.0)
    parser.add_argument(
        "--server",
        default="http://127.0.0.1:3000",
        help="server base URL or full /api/ingest URL; empty disables uploads",
    )
    parser.add_argument("--token", default="dev-token-1", help="device bearer token")
    args = parser.parse_args()

    try:
        return asyncio.run(run(args))
    except KeyboardInterrupt:
        return 130


if __name__ == "__main__":
    sys.exit(main())
