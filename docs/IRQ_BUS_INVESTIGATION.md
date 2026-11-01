# IRQ Bus Investigation / Deferred Work

**Status:** restored — buttons, MAX30102, and the BNO055 any-motion interrupt run on GPIO interrupts
**Date opened:** 2026-10-31
**Date restored:** 2026-10-31
**Board:** ESP32-C3 Super Mini
**Framework:** ESP-IDF v6.1
**Decision:** IRQ-driven buttons/PPG; BNO055 any-motion IRQ plus 25 Hz IMU data polling

---

## 0. Resolution (2026-10-31)

The bus is enabled again and verified on-target. The changes that made it safe:

1. **No `portYIELD_FROM_ISR()` in the GPIO ISR.** The dispatcher is woken by
   the next 100 Hz tick instead. That is inside the 25 ms debounce budget and
   removes the GPIO-ISR → `vPortYield` → crosscore-yield path entirely.
2. **No FreeRTOS critical section in the GPIO ISR.** On the single-core C3,
   `portENTER_CRITICAL_ISR` aliases the task critical-section API and shares
   `port_uxCriticalNesting` / `port_uxOldInterruptState`. The ISR now only does
   plain reads/writes to ISR-visible words; task-side accesses stay inside a
   critical section, which masks the level-1 GPIO interrupt.
3. **Dispatcher priority 5, not 7.** It blocks on `xQueueReceive` with a
   100 ms timeout, so it cannot starve `sensor_task` or the idle task.
4. **Sensor INTs are coalesced per source.** The dispatcher sets a per-sensor
   bit and notifies `sensor_task`; the task reads only the sensor that fired,
   clears its status, and rearms.
5. **BNO055 uses a rising-edge trigger** (`GPIO_INTR_POSEDGE`), matching the
   Arduino `attachInterrupt(..., RISING)` guide. `INT_STA` is read and
   `RST_INT` is pulsed in `SYS_TRIGGER` to release the latched pin. On SW
   < 3.14 the driver enables **any-motion** (`ACC_AM`, `INT_EN`/`INT_MSK` bit
   6, `ACC_AM_THRES=0x14`, `ACC_INT_SETTINGS=0x1D`) instead of the unsupported
   data-ready source. On 3.14+ it keeps `ACC_BSX_DRDY`. The source is
   selectable with `kBnoIrqSource` (`Auto`, `DataReady`, `AnyMotion`,
   `NoMotion`, `HighG`); the per-source thresholds live next to it.
6. **MAX30102 uses a falling-edge trigger** (`GPIO_INTR_NEGEDGE`) with
   `A_FULL_EN | PPG_RDY_EN` (`INTR_ENABLE_1 = 0xC0`) and `FIFO_A_FULL = 8`.
   `A_FULL` did not assert on this part even with 13 samples queued; `PPG_RDY`
   does, at the 25 Hz output rate, so it is the wake source.
7. **Per-sensor fallback poll at 25 Hz.** If a sensor INT stays quiet for
   30 ms, the task reads that sensor anyway. This is the IMU path on this
   board; the PPG normally wakes on its INT first.

### On-target results

- **Buttons:** verified. Pressing SW1/SW2/SW3 produced `IRQ: isr=13
  dispatch=13`, with correct down/up/long app events. No task watchdog.
- **MAX30102:** verified. `INTR_EN1=0xC0`, `FIFO_CFG=0x58`, and a 20 s soak
  showed `isr=224 dispatch=224 drop=0 retry=0` at ~25 Hz. The falling-edge
  PPG_RDY interrupt drives the FIFO reads.
- **BNO055:** the data-ready source is unavailable on this unit: it reports
  **SW rev 3.8** (`SW_REV_ID_MSB=0x03`, `SW_REV_ID_LSB=0x08`), and the
  datasheet limits `ACC_BSX_DRDY` to **SW 3.14+**. The driver therefore enables
  the **any-motion** interrupt (`INT_EN`/`INT_MSK` bit 6, `ACC_AM_THRES=0x14`,
  `ACC_INT_SETTINGS=0x1D`). Verified on-target: `isr=245 dispatch=245` while
  the module was moved, no drops, no watchdog. IMU *data* is still read on the
  25 Hz fallback because any-motion is not a per-sample source. On a 3.14+
  module the driver switches back to `ACC_BSX_DRDY` automatically.

The staged checklist in §4 is kept as the on-target verification procedure.
The failure notes in §2 are historical.

---

## 1. Initial state before restoration (historical, 2026-10-31)

The deferred-interrupt/event bus is fully implemented in `main/irq/irq.cpp` and `main/irq/irq.hpp`:

- per-source registration table (`IrqRegistration`)
- `IRAM_ATTR` ISR trampoline
- coalescing and per-source pending bits
- mask/re-arm for level-latched sensor INTs
- `IrqResult::Handled` / `IrqResult::Deferred` handler results
- queue-full retry mask
- dispatcher task

The drivers also retain their IRQ entry points:

- `ButtonManager::irqHandler()` / `onEdge()`
- `Bno055::irqHandler()` / `configureInterrupt()`
- `Max30102::irqHandler()`

**At that point `app_main` did not call `IrqBus::init()` or `startTask()`.** Buttons and sensors were polled instead:

- `ButtonManager::tick()` from `app_task` every 10 ms.
- BNO055 + MAX30102 from `sensor_task` every 40 ms (~25 Hz).
- This matched the working Arduino demo.

This is no longer the current state; see §0.

---

## 2. Why it was parked

Starting the IRQ task caused a repeatable task-watchdog failure:

```text
task_wdt: Task watchdog got triggered.
task_wdt: - IDLE (CPU 0)
task_wdt: CPU 0: irq_task
```

Backtrace with frame pointers:

```text
esp_crosscore_int_send_yield
vPortYield
xQueueReceive / vTaskDelay
band::IrqBus::taskEntry
```

`vPortYield()` was stuck in its crosscore-yield wait loop:

```c
while (port_xSchedulerRunning[coreID] &&
       port_uxCriticalNesting[coreID] == 0 &&
       crosscore_int_ll_get_state(coreID) != 0) { }
```

The crosscore yield interrupt was not being serviced, so the IRQ task never returned control to the idle task.

### What was tried

1. **Timeout conversion**
   - `pdMS_TO_TICKS(5)` was **0 ticks** because `CONFIG_FREERTOS_HZ=100`.
   - Changed the idle tick to 10 ms (1 tick).
   - Result: still hung once the IRQ path was active.

2. **Interrupt flags**
   - `gpio_install_isr_service(ESP_INTR_FLAG_IRAM)` → `gpio_install_isr_service(0)`.
   - Result: no change.

3. **Blocking vs. non-blocking receive**
   - `xQueueReceive(..., 1 tick)` → `xQueueReceive(..., 0)` + `vTaskDelay(1 tick)`.
   - Result: still hung in `vPortYield`.

4. **Logging**
   - Removed the 1 Hz IRQ-task diagnostic log.
   - Result: no change; the hang was not USB logging.

5. **Frame pointers**
   - Enabled `CONFIG_ESP_SYSTEM_USE_FRAME_POINTER=y` to get the full backtrace above.

### Likely triggers

The hang appeared once a GPIO interrupt fired. The most likely trigger is the level-latched BNO055 INT (active-high, asserted at registration), but buttons were also registered at the time.

Possible root causes to investigate:

- GPIO ISR priority / global interrupt threshold masking the crosscore yield interrupt.
- `portYIELD_FROM_ISR()` from the GPIO ISR leaving the scheduler/crosscore state inconsistent.
- Level-latched INT mask/re-arm sequence interacting with the RISC-V port.
- IDF v6.1 / C3 RISC-V `vPortYield` behavior when a high-priority task is woken from an ISR.
- The GPIO ISR service priority relative to the crosscore interrupt.

---

## 3. What worked while IRQs were parked (historical)

- Boot and USB Serial/JTAG console.
- LVGL UI and SSD1306 rendering.
- Three polled buttons with debounce and long press.
- BNO055 polling and NDOF output.
- MAX30102 polling; HR BPM observed (75–88).
- No task watchdog with polling.

---

## 4. Restoration checklist

Do these in order, flashing after each step. Stop at the first failure and record the backtrace.

1. **Start `IrqBus` with no registrations**
   - Call `IrqBus::init()` and `startTask()` but register nothing.
   - Expected: task blocks/yields normally, no watchdog.
   - If this fails, the problem is the task/yield path, not the ISR.

2. **Register one button edge only**
   - Use GPIO7, `GPIO_INTR_ANYEDGE`, no coalescing, no mask.
   - Press it several times.
   - Expected: `APP` button logs, no watchdog.

3. **Register the BNO055 INT alone**
   - Originally tried `GPIO_INTR_HIGH_LEVEL` with coalesce/mask. The restored path uses `GPIO_INTR_POSEDGE`, `coalesce = true`, `level_latched = false`.
   - Expected: handler sets the pending bit and notifies `sensor_task`; the task reads `INT_STA`, pulses `RST_INT`, re-arms.
   - This was the most likely trigger; test it in isolation.

4. **Register the MAX30102 INT alone**
   - Originally tried `GPIO_INTR_LOW_LEVEL`. The restored path uses `GPIO_INTR_NEGEDGE`, `coalesce = true`, `level_latched = false`.
   - Clear status/FIFO, re-arm.

5. **Try removing `portYIELD_FROM_ISR()`**
   - Let the next FreeRTOS tick schedule the IRQ task.
   - Expected: up to 10 ms button latency, but no crosscore yield from the ISR.

6. **Try a task notification instead of a queue**
   - `vTaskNotifyGiveFromISR()` + `ulTaskNotifyTake()`.
   - Keep the event payload in a small ring buffer if needed.

7. **Try GPIO ISR priority variants**
   - `gpio_install_isr_service(ESP_INTR_FLAG_LEVEL1/2/3)`.
   - Check whether the crosscore yield is masked by the interrupt threshold.

8. **Compare with a clean IDF GPIO ISR example**
   - Same board, same IDF v6.1, one button and one task.
   - If the minimal example hangs, it is an IDF/port issue, not the band code.

9. **Check the crosscore interrupt state**
   - Inspect `crosscore_int_ll_get_state(0)` and the interrupt threshold in the hang.
   - Confirm whether the crosscore interrupt is pending but masked.

### Acceptance criteria

- No task watchdog over a 10-minute run.
- Button press → `APP` log in <20 ms.
- BNO055 INT → fresh sample, `INT_STA` cleared, re-armed.
- MAX30102 INT → FIFO drained, status cleared, re-armed.
- Queue does not overflow under 100 Hz IMU + button traffic.
- Polling can be disabled without changing the app behavior.

**Results on the current board:** buttons ✅, MAX30102 `PPG_RDY` ✅ (~25 Hz,
no drops), BNO055 any-motion ✅, queue ✅. The BNO055 *data-ready* criterion is
**not achievable on this module**: SW 3.8 does not implement it. The driver
uses any-motion for the pin and the 25 Hz fallback for data. A 3.14+ module
would satisfy the data-ready criterion without code changes.

---

## 5. Decision (updated 2026-10-31)

The IRQ path was restored and verified; see §0. Polling remains only as the 25 Hz fallback for IMU data and for any sensor whose INT is unavailable. The frame builder, transport, commands, and zone logic are still the next product milestones.

---

## 6. Related files

- `main/irq/irq.hpp` / `main/irq/irq.cpp` — IRQ bus implementation.
- `main/drivers/button.cpp` — `irqHandler`/`onEdge`; `init` configures the pins and `registerIrq()` adds them (`ANYEDGE`).
- `main/drivers/bno055.cpp` — `irqHandler`/`configureInterrupt`; `registerIrq()` adds the INT (`POSEDGE`).
- `main/drivers/max30102.cpp` — `irqHandler`; `registerIrq()` adds the INT (`NEGEDGE`).
- `main/app_main.cpp` — calls `IrqBus::init()`, registers the drivers, and calls `startTask()` last.
- `docs/BAND_ISR_ARCHITECTURE.md` — IRQ design, task layout, and bring-up note.
- `docs/REPO_STATUS.md` — current build/demo status.

---

## 7. Logging note

The missing BNO055 lines during the first mode-switch test were likely a logging/timing artifact: the mode was switched away before the next 1 s telemetry tick, or the monitor view changed. The BNO055 polling path itself is not known to block. If the issue recurs, add a mode-change log in `BandApp` and a “no data yet” heartbeat in `SensorHub`.
