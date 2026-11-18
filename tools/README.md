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
offset only if the band does not have one yet, subscribes to `frames` and
`command_ack`, and optionally talks to a local server:

- forwards each `frames` message to `POST /api/ingest` and writes the returned
  `ack` back;
- drains `GET /api/device/commands` and the ingest response's piggybacked
  commands into the BLE `command` characteristic;
- forwards `command_ack` notifications to `POST /api/device/command_ack`.

The `time` write is 12 bytes: 8-byte big-endian Unix epoch milliseconds plus a
4-byte big-endian signed UTC offset in seconds. The band ignores the write when
Wi-Fi or SNTP already owns the clock for that boot.

BLE messages use the 2-byte big-endian length prefix and MTU-3 slices from
protocol §5.2.

```bash
uv run ble_relay.py                                   # local server :3000, dev-token-1
uv run ble_relay.py --seconds 60
uv run ble_relay.py --server http://127.0.0.1:3000 --token dev-token-1
uv run ble_relay.py --server ""                       # print frames only
```

Without a server the frames are only printed, which is still enough to prove
the band-to-host path end to end. With a server, start it first from the
[Azrust repo](https://github.com/uwaterloo-ece198-2026-macroharder/azrust)
(`cargo run`) and use a seeded device token such as `dev-token-1`. The relay
runs until interrupted when `--seconds 0` (the default).

## `ble_record.py`

Records the band's raw 25 Hz IMU stream (accelerometer, gyroscope and
orientation) to CSV, for tuning the rep counter against real sets
(`docs/ACTIVITY_SCORING.md` §11.1). Stop the relay first: the band accepts
one Bluetooth connection at a time.

```bash
uv run ble_record.py                      # writes recording-<time>.csv
uv run ble_record.py --out alice_day1.csv
uv run ble_record.py --seconds 120
```

While it runs, type a label and press Enter when a set starts (for example
`goblet_squat 12`), and press Enter on an empty line when it ends. Every row
of the set carries that label. It prints a progress line every 10 s,
including lost batches.

The decoder has its own test, which needs no band:

```bash
python -m unittest test_ble_record
```

## Notes

- **macOS** prompts for Bluetooth permission the first time a terminal runs
  these. If `BleakBluetoothNotAvailableError` appears, grant it under
  **System Settings → Privacy & Security → Bluetooth** for the host app.
- The UUIDs are the bring-up `0xFFF0`–`0xFFF5` set exposed by
  `main/app/ble_service.cpp`, written here in 128-bit string form
  (`0000fffX-0000-1000-8000-00805f9b34fb` — the same base UUIDs the firmware
  defines as 16-bit values); production firmware will use the 128-bit values
  the protocol specifies.
- HTTP requests identify as `macroband-relay/0.1`: Cloudflare in front of some
  servers rejects the default urllib User-Agent with error 1010.
- `pyproject.toml` deliberately declares itself a uv workspace root. Without
  that, `uv` walks up the tree and enrols this directory into any workspace
  above the repository.
- `uv.lock` is committed so a fresh clone resolves the same bleak version.
  `.venv/` is gitignored.
