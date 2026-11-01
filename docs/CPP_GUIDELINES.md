# C++ Guidelines — MacroBand

**Status:** active
**Scope:** firmware under `main/`
**Toolchain:** ESP-IDF v6.1 (RISC-V GCC). The build currently uses the IDF default `gnu++26`; the source stays within a C++17/20-compatible subset.

These are the rules the firmware follows. They are deliberately conservative: the goal is readable, zero/low-cost abstraction on a small MCU, not general-purpose C++.

---

## 1. Build and language baseline

- **No exceptions.** `CONFIG_COMPILER_CXX_EXCEPTIONS` is disabled; the build uses `-fno-exceptions`.
- **No RTTI.** `CONFIG_COMPILER_CXX_RTTI` is disabled; the build uses `-fno-rtti`.
- **No `iostream`.** Logging goes through `ESP_LOG*`.
- **C++ entry point:** `extern "C" void app_main(void)`.
- **C headers** from ESP-IDF are used directly; do not wrap every C API in a C++ layer.
- **C++ standard:** keep source compatible with C++17/20 even though the current toolchain defaults higher.

---

## 2. Allowed and avoided features

### Allowed

- `namespace band` for project code.
- `class` / `struct`, `enum class`, `constexpr`, `const`, `nullptr`, `static_cast`.
- `std::array` for fixed-size typed arrays.
- `std::optional` for optional values in app-level code.
- `std::span` is available with the current toolchain but is not required; keep source C++17/20-compatible.
- Templates/CRTP for compile-time, zero-cost abstraction.
- Virtual functions in the app/driver layer where they buy clarity (for example `Battery`).
- `final`, `override`, `[[nodiscard]]` where useful.
- Function pointers for C callbacks and ISR handlers.

### Avoided

- Exceptions, RTTI, `dynamic_cast`, `typeid`.
- `iostream`, `std::string`, `std::vector`, `std::function` in hot paths or ISR paths.
- Heap allocation in an ISR or per-sample path.
- Virtual dispatch in an ISR or per-sample path.
- `std::atomic` in ISR paths on the ESP32-C3 unless it is verified lock-free. The C3 has no atomic extension; the current IRQ bus uses plain ISR-visible word accesses with task-side critical sections. Do not add a FreeRTOS critical section to the GPIO ISR without reading `main/irq/irq.cpp` and `docs/IRQ_BUS_INVESTIGATION.md`.
- `using namespace` in headers.
- Macros for constants; use `constexpr`.
- C-style casts; use `static_cast`.
- `NULL`; use `nullptr`.
- `sprintf`; use `std::snprintf`.
- Global dynamic initialization; construct task-owned objects as static locals in `app_main` or in an explicit `init()`.

---

## 3. Naming and formatting

| Item | Style | Example |
| --- | --- | --- |
| Types / classes / enums | `PascalCase` | `ButtonManager`, `IrqBus`, `BandMode` |
| Functions / methods | `camelCase` | `readFifo`, `setMask`, `readPercent` |
| Variables / parameters | `snake_case` | `now_ms`, `sensor_task_`, `high_bpm` |
| Constants | `kPascalCase` | `kPinSda`, `kFrameWindowMs` |
| Member variables | trailing underscore | `queue_`, `sensor_task_`, `ui_state_` |
| Macros | `UPPER_SNAKE` (build/config only) | `IRAM_ATTR` |
| Files | `lower_snake.cpp/.hpp` | `display_ui.cpp`, `bno055.cpp` |
| Header guard | `#pragma once` | |
| Namespace | `band` | `band::IrqBus` |

Formatting:

- 4 spaces, no tabs.
- UTF-8, LF line endings.
- Braces on the next line for functions/classes; same line for control blocks, matching the existing code.
- One statement per line.
- Include order: own header, C standard headers, C++ standard headers, ESP-IDF headers, project headers; blank lines between groups.
- Comments explain **why**, units, and ownership, not what the next line obviously does.

---

## 4. Interfaces and error handling

- Drivers expose an explicit lifecycle:
  - `esp_err_t init(...)`
  - `esp_err_t read(...)` / `write(...)` / `set(...)`
  - `bool ready() const` for optional devices
- Constructors do trivial initialization only. Hardware setup belongs in `init()`.
- Return `esp_err_t`; do not encode failure in a bare `bool` when the caller may need the reason.
- Log at the boundary where the error is handled, not inside every retry loop.
- `ESP_ERROR_CHECK` is for fatal boot prerequisites only. Optional peripherals (display, sensors) log and the firmware continues.
- Public APIs are `const` where they do not mutate state.
- Pass dependencies explicitly (`I2cBus&`, `TaskHandle_t*`) instead of hiding them in globals.
- Task-owned objects have static lifetime. Do not transfer ownership through raw pointers without documenting it.

---

## 5. Concurrency and ISR rules

- **ISR: minimum work only.** Capture the source/level, post an event or notify a task, return.
- **No logging, heap, I2C, NVS, delays, or blocking in an ISR.**
- **Avoid `std::atomic` in ISR paths on the C3 unless it is verified lock-free.** The current IRQ pattern is plain ISR-visible word accesses, with task-side `portENTER_CRITICAL` / `portEXIT_CRITICAL` around the shared bitmasks.
- **The GPIO ISR does not call `portYIELD_FROM_ISR()`** and does not take a FreeRTOS critical section. The dispatcher wakes on the next 100 Hz tick; that is inside the 25 ms debounce budget.
- `volatile` is for ISR-visible flags, not a synchronization primitive.
- **Context is task-owned.** The ISR never writes handler context.
- **Event payloads are copied by value.** The only ISR/task shared state is the small IRQ bookkeeping (`pending_`, `retry_mask_`, and counters) implemented in `main/irq/irq.hpp` / `irq.cpp`; do not add other shared mutable state.
- **Locks:** the I2C bus has a mutex (`I2cBus::lock/unlock`). Do not hold it across LVGL/queue waits. Avoid nested locks.
- **Timing:** `CONFIG_FREERTOS_HZ=100` means one tick is 10 ms. Use `pdMS_TO_TICKS()` values of at least one tick; `pdMS_TO_TICKS(5)` is 0 and produces a spin.
- **Queues/rings:** fixed size, explicit full/empty handling, no dynamic growth in hot paths.

The same rules apply to any future asynchronous source: ISR work stays minimal, context stays task-owned, and event payloads are copied rather than shared.

---

## 6. Memory

- No heap allocation in ISR or per-sample paths.
- Allocate at init; prefer static storage and `std::array`.
- `heap_caps_calloc()` is acceptable for framebuffers/LVGL buffers at init; check the result and return `ESP_ERR_NO_MEM`.
- LVGL uses a 32 KB internal heap. Keep an eye on DRAM when Wi-Fi/BLE is added.
- Avoid `new`/`delete`. If they are unavoidable, ownership must be explicit and the lifetime must not cross a reboot/deinit boundary.
- C arrays are acceptable for byte buffers passed directly to C APIs; use `std::array` for typed fixed-size arrays.
- Do not assume zero-initialized heap memory unless `calloc`/value-init is used.

---

## 7. C/C++ interop

- `extern "C"` for `app_main`, C callbacks, and ISR trampolines.
- ISR trampolines use C-compatible signatures and `IRAM_ATTR` where required.
- Do not rely on C++ static initialization order across translation units.
- Keep C-facing structs plain-old-data.

---

## 8. Logging

- Use `ESP_LOG*` with a short `TAG`; do not use `printf` in firmware paths.
- ISRs never log. Increment a counter or set a flag, and log from a task.
- Rate-limit high-frequency logs. The current telemetry pattern is once per second.
- Use `ESP_LOGE` for failures, `ESP_LOGW` for recoverable conditions, `ESP_LOGI` for state changes, and `ESP_LOGD/V` for detail (off by default).

---

## 9. LVGL and UI

- All LVGL calls happen from the LVGL task or under the `DisplayUi` lock.
- Never call LVGL from an ISR.
- Use a native 1-bit font (UNSCII 8) on the SSD1306; anti-aliased fonts threshold poorly at 1 bpp.
- Keep UI state in `BandUiState`; the sensor task publishes data, the LVGL task renders it.
- Panel orientation and pixel polarity live in `Ssd1306`/`DisplayUi`, not scattered through the app.
- Keep the flush path bounded; the display and sensors share the I2C bus.

---

## 10. Examples in the repo

| Area | Example | What it demonstrates |
| --- | --- | --- |
| IRQ bus | `main/irq/irq.cpp` | `enum class`, `constexpr`, fixed `std::array`, no exceptions, ISR-visible word accesses + task-side critical sections |
| Buttons | `main/drivers/button.cpp` | Class-owned state, `init()`/`tick()`, no heap |
| Battery abstraction | `main/drivers/battery.hpp` | Virtual interface in the app layer only |
| HR | `main/drivers/heart_rate.cpp` | Fixed `std::array` windows, `esp_err_t`, no hot-path heap |
| Display | `main/drivers/display_ui.cpp` | LVGL under a task/lock, fixed buffers, no ISR calls |
| Boot | `main/app_main.cpp` | `extern "C"`, static locals for task-owned objects |

---

## 11. Review checklist

- [ ] No exceptions, RTTI, or `iostream`.
- [ ] No logging, heap, I2C, NVS, or blocking in an ISR.
- [ ] No `std::atomic` in ISR paths on the C3; the current IRQ pattern is used (no ISR critical section or `portYIELD_FROM_ISR()`).
- [ ] `pdMS_TO_TICKS()` values are at least one tick.
- [ ] Every `esp_err_t` is checked or deliberately logged/ignored.
- [ ] `const`, `nullptr`, and `static_cast` used consistently.
- [ ] Types, methods, variables, constants, and members follow the naming table.
- [ ] Fixed-size buffers; allocation results checked.
- [ ] LVGL calls only from the LVGL task or under `DisplayUi` lock.
- [ ] Behavior changes reflected in `docs/REPO_STATUS.md`, `docs/BAND_ISR_ARCHITECTURE.md`, or the relevant design doc.
