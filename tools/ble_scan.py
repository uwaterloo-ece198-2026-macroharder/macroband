#!/usr/bin/env python3
"""Scan for nearby BLE peripherals and print name, address, and RSSI.

Bring-up helper for the MacroBand BLE relay path: proves that the band's
advertising frames actually leave the antenna.

    cd tools && uv run ble_scan.py            # 8 second scan
    cd tools && uv run ble_scan.py MacroBand  # filter by name substring

macOS asks for Bluetooth permission the first time; grant it to the terminal.
"""

import asyncio
import sys

from bleak import BleakScanner


async def main(filter_text: str | None) -> int:
    print("scanning 8 s ...")
    found = await BleakScanner.discover(timeout=8.0, return_adv=True)

    matches = 0
    for device, adv in sorted(found.values(), key=lambda item: -(item[1].rssi or -999)):
        name = adv.local_name or device.name or ""
        if filter_text and filter_text.lower() not in name.lower():
            continue
        matches += 1
        print(f"  rssi={adv.rssi:4d}  {device.address}  name={name!r}")

    print(f"{len(found)} device(s) seen, {matches} matching")
    return 0 if matches else 1


if __name__ == "__main__":
    sys.exit(asyncio.run(main(sys.argv[1] if len(sys.argv) > 1 else None)))
