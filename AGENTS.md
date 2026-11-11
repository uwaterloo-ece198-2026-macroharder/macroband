# AGENTS.md — MacroBand Firmware

Agent onboarding for this repository. This file owns the **ESP-IDF / build /
flash / monitor commands**; everything else lives in the linked docs.

## 1. Read first

- `README.md` — project overview.
- `docs/CPP_GUIDELINES.md` — C++ subset, naming, errors, ISR/memory rules.
- `docs/REPO_STATUS.md` — current behavior, build size, risks, next steps.
- `docs/ACTIVITY_SCORING.md` — per-window ENMO/reps/quality definitions and gates.
- `docs/MacroBand UI & Interaction Design.md` + `docs/UI_ALIGNMENT_PLAN.md` — UI spec and staged alignment.
- `docs/BAND_PIN_DEFINITIONS.md` — pin map and Super Mini caveats.
- `docs/BAND_ISR_ARCHITECTURE.md` — IRQ/event design and task layout.
- `docs/IRQ_BUS_INVESTIGATION.md` — IRQ failure/fix history and on-target results.
- `docs/WIFI_ENTERPRISE_BRINGUP.md` — enterprise Wi-Fi/eduroam bring-up and CA-chain rules.
- `docs/MAX30102_OVF_INVESTIGATION.md` — PPG FIFO overflow and task-priority findings.

Do not restate those docs here. If a rule or fact belongs there, update that file.

## 2. Environment and commands

ESP-IDF **v6.1** is installed at `~/.espressif/v6.1/esp-idf`. `idf.py` is not on
PATH in a fresh non-interactive shell.

### Activate and check

```bash
source ~/.espressif/tools/activate_idf_v6.1.sh
idf.py --version   # expect: ESP-IDF v6.1
```

`idf-activate` is an interactive zsh alias; prefer the `source` command above in
scripts and agent shells.

### Build

```bash
idf.py build
idf.py size        # optional, after significant changes
```

- The build uses `-Werror`; fix warnings.
- Run `idf.py reconfigure` after changing `main/CMakeLists.txt`,
  `main/idf_component.yml`, or component requirements.
- `managed_components/` is generated and gitignored. Commit
  `main/idf_component.yml` and `dependencies.lock` when dependencies change.
- Avoid `idf.py fullclean` unless the build is corrupt.

### Flash

```bash
ls /dev/cu.usbmodem*                       # find the native USB port
idf.py -p /dev/cu.usbmodemXXXX flash
```

- The board uses native USB Serial/JTAG; the UART console is disabled.
- If the port is busy, kill the monitor first:

  ```bash
  lsof /dev/cu.usbmodemXXXX
  pkill -f 'esp_idf_monitor.*usbmodem'
  ```

- If download mode does not start: hold **BOOT**, tap **RESET**, release BOOT,
  then retry.
- Flashing hard-resets the board when it completes.

### Monitor

```bash
idf.py -p /dev/cu.usbmodemXXXX monitor
```

- The monitor uses 115200 baud; the USB Serial/JTAG console ignores the baud
  setting.
- Exit interactively with `Ctrl+]`.
- In a non-interactive agent shell:

  ```bash
  idf.py -p /dev/cu.usbmodemXXXX monitor > "${TMPDIR:-/tmp}/macroband-monitor.log" 2>&1 &
  ```

- A monitor killed with `SIGTERM` exits `-15`; that is not a firmware crash.
- **Kill the monitor before flashing**; otherwise esptool cannot open the port.

### Host tools and host tests

Python tools live in `tools/` and are managed by `uv`; details are in
[`tools/README.md`](tools/README.md).

```bash
cd tools && uv sync                      # creates tools/.venv
cd tools && uv run ble_scan.py MacroBand # is the band advertising at all?
cd tools && uv run ble_relay.py          # BLE frames -> host (protocol §5)
```

The relay starts automatically when Wi-Fi is unavailable (`kEnableBleRelay`);
no build switch is needed. macOS needs Bluetooth permission for the host app on
first use.

`main/core/` is ESP-IDF-free so it can be tested on the host:

```bash
clang++ -std=c++17 -Wall -Wextra -Werror -I main \
    test/clock_test.cpp main/core/clock.cpp -o build/host/clock_test \
    && build/host/clock_test
```

## 3. Agent workflow

1. Read `AGENTS.md`, `README.md`, and the docs relevant to the task.
2. Run `git status` and `git diff` before editing. Preserve user changes; do not
   reformat unrelated files.
3. Make the smallest targeted change.
4. Build with `idf.py build`; fix all errors and warnings.
5. If hardware is connected and the change affects behavior, flash and monitor.
6. Report verification precisely: build-only, flash-only, or hardware-tested.
7. Do not commit unless the user asks.

`main/irq/` and the IRQ docs are user-owned unless the task explicitly targets
them. The IRQ bus is active; read the current code and
`docs/IRQ_BUS_INVESTIGATION.md` before changing it.

## 4. Troubleshooting

| Symptom | Action |
| --- | --- |
| `idf.py: command not found` | Activate the IDF environment (§2). |
| CMake misses new files | Run `idf.py reconfigure`. |
| Flash cannot open the port | Kill the monitor / check `lsof`. |
| Board not enumerating | Check USB-C data cable, try another port, BOOT + RESET. |
| Monitor exits `-15` | It was killed; not a crash. |
| No serial output | Check USB Serial/JTAG console config, reset, check port. |
| Sensor missing | Boot continues; check the I²C addresses in the pin doc. |
| Display rotated/inverted or font broken | See the display notes in `docs/REPO_STATUS.md`. |
| Task watchdog | Real bug; capture the backtrace and current task. |
| BPM stays 0 | MAX30102 needs sustained skin contact; see status doc. |

For current pinout, IRQ behavior, build size, known risks, and measurement
limitations, follow the links in §1 rather than duplicating them here.
