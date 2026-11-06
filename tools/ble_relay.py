#!/usr/bin/env python3
"""MacroBand BLE relay (bring-up).

Connects to the band over BLE, writes it the current time, then receives
`frames` notifications and (optionally) forwards them to the server, writing
the server's `ack` back. This plays the role the participant phone app will
play later (protocol §5).

    cd tools && uv run ble_relay.py
    cd tools && uv run ble_relay.py --server http://192.168.1.10:8080 --token abc

Without --server the frames are only printed, which is enough to prove the
band -> host path end to end.
"""

import argparse
import asyncio
import struct
import sys
import time
import urllib.request

from bleak import BleakClient, BleakScanner

SERVICE = "0000fff0-0000-1000-8000-00805f9b34fb"
FRAMES = "0000fff1-0000-1000-8000-00805f9b34fb"
ACK = "0000fff2-0000-1000-8000-00805f9b34fb"
TIME = "0000fff3-0000-1000-8000-00805f9b34fb"


async def find_device(name: str, timeout: float):
    print(f"scanning for {name!r} ({timeout:.0f}s) ...")
    found = await BleakScanner.discover(timeout=timeout, return_adv=True)
    for device, adv in found.values():
        adv_name = adv.local_name or device.name or ""
        if adv_name.lower() == name.lower():
            print(f"found {device.address} rssi={adv.rssi}")
            return device
    return None


def post_frames(url: str, token: str, payload: bytes) -> bytes | None:
    headers = {"Content-Type": "application/json"}
    if token:
        headers["Authorization"] = f"Bearer {token}"
    request = urllib.request.Request(url, data=payload, headers=headers, method="POST")
    try:
        with urllib.request.urlopen(request, timeout=5) as response:
            return response.read()
    except Exception as exc:  # noqa: BLE001 - relay must never crash on HTTP errors
        print(f"  upload failed: {exc}")
        return None


async def run(args) -> int:
    device = await find_device(args.name, args.scan_seconds)
    if device is None:
        print("band not found; is it powered and advertising?")
        return 1

    async with BleakClient(device, timeout=20) as client:
        print(f"connected, mtu={client.mtu_size}")

        # Clock first: the band refuses to produce frames until it is synced,
        # exactly like the Wi-Fi path.
        now_ms = int(time.time() * 1000)
        await client.write_gatt_char(TIME, struct.pack(">Q", now_ms), response=False)
        print(f"wrote time {now_ms}")

        count = 0

        def on_frame(_characteristic, data: bytearray) -> None:
            nonlocal count
            count += 1
            text = bytes(data).decode("utf-8", errors="replace")
            print(f"frame {count}: {text}")
            if args.server:
                ack = post_frames(args.server, args.token, bytes(data))
                if ack:
                    print(f"  ack: {ack.decode('utf-8', errors='replace')}")
                    asyncio.create_task(client.write_gatt_char(ACK, ack, response=False))

        await client.start_notify(FRAMES, on_frame)

        deadline = time.time() + args.seconds
        while time.time() < deadline:
            await asyncio.sleep(0.25)

        await client.stop_notify(FRAMES)
        print(f"{count} frame(s) received")

    return 0 if count else 1


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--name", default="MacroBand-BLE")
    parser.add_argument("--seconds", type=float, default=20.0)
    parser.add_argument("--scan-seconds", type=float, default=8.0)
    parser.add_argument("--server", default="", help="e.g. http://host:8080/api/ingest")
    parser.add_argument("--token", default="", help="device bearer token")
    args = parser.parse_args()

    try:
        return asyncio.run(run(args))
    except KeyboardInterrupt:
        return 130


if __name__ == "__main__":
    sys.exit(main())
