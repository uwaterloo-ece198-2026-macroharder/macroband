# Host tools

Python helpers that run on the host, not on the band. Managed with
[`uv`](https://docs.astral.sh/uv/), so there is nothing to install by hand.

```bash
cd tools
uv sync          # creates .venv from pyproject.toml + uv.lock
```

## `ble_scan.py`

Lists nearby BLE peripherals with RSSI. First thing to run when the band is
suspected of not transmitting: if `MacroBand-BLE` never appears here, nothing
downstream matters.

```bash
uv run ble_scan.py            # everything in range, 8 s
uv run ble_scan.py MacroBand  # filter by name substring
```

## `ble_relay.py`

Plays the role the participant phone app will play (data protocol §5). It
connects to the band, reads the `time` status byte, writes the clock and UTC
offset only if the band does not have one yet, subscribes to `frames`, and
optionally forwards each frame to the server's ingest endpoint and writes the
`ack` back.

The `time` write is 12 bytes: 8-byte big-endian Unix epoch milliseconds plus a
4-byte big-endian signed UTC offset in seconds. The band ignores the write when
Wi-Fi or SNTP already owns the clock for that boot.

```bash
uv run ble_relay.py                                   # print frames only
uv run ble_relay.py --seconds 60
uv run ble_relay.py --server http://HOST:8080/api/ingest --token DEVICE_TOKEN
```

Without `--server`, no network access is needed — the band-to-host path is still
exercised end to end. `ack` is printed and written back, but the firmware only
logs it until the frame ring buffer exists.

## Notes

- **macOS** prompts for Bluetooth permission the first time a terminal runs
  these. If `BleakBluetoothNotAvailableError` appears, grant it under
  **System Settings → Privacy & Security → Bluetooth** for the host app.
- The UUIDs (`0xFFF0`–`0xFFF4`) are the bring-up 16-bit set exposed by
  `main/app/ble_service.cpp`; production firmware will use the 128-bit values
  the protocol specifies.
- `pyproject.toml` deliberately declares itself a uv workspace root. Without
  that, `uv` walks up the tree and enrols this directory into any workspace
  above the repository.
- `uv.lock` is committed so a fresh clone resolves the same bleak version.
  `.venv/` is gitignored.
