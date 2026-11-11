# Band Interrupt & Event Architecture

**Status:** draft v1.2
**Board:** ESP32-C3 Super Mini (ESP32-C3FN4, 4 MB flash, native USB)
**Scope:** band firmware interrupt handling, event dispatch, task layout, and board-specific pin caveats.

> **v1.2 reconciliation (2026-11-01):** this document now matches the implemented firmware. Sensor INTs are edge-triggered (no level masking on the current hardware), the GPIO ISR takes no FreeRTOS critical section, sensor I2C and the LVGL OLED flush are serialized by the `I2cBus` mutex, only the queues that exist are listed, and the type/API sections show the C++ interfaces in `main/irq/irq.hpp`. Unbuilt pieces are marked explicitly.

> **v1.1 decisions:** RPE follows Product Design §4.6; BNO055 is config-driven; deferred sensor I2C is the chosen path; a basic battery abstraction is used; the GPIO8 LED is kept; console/logging is over USB Serial/JTAG; the OLED is an SSD1306 on I2C; C++ is allowed for zero/low-cost abstractions with a constrained feature set.

Companion documents:

- `docs/BAND_PIN_DEFINITIONS.md` — physical pin map.
- `docs/REPO_STATUS.md` — current implementation and verification status.
- `docs/IRQ_BUS_INVESTIGATION.md` — IRQ-bus failure history, restoration record, and verification checklist.
- [Product Design](https://github.com/uwaterloo-ece198-2026-macroharder/azrust/blob/main/docs/Product%20Design.md) — product requirements (§4.6 RPE, §6 measurement, §8 hardware).
- [Server Client Data Protocol](https://github.com/uwaterloo-ece198-2026-macroharder/azrust/blob/main/docs/Server%20Client%20Data%20Protocol.md) — frame format, transports, BLE, delivery rules.
- [Data Protocol v3 Delta](https://github.com/uwaterloo-ece198-2026-macroharder/azrust/blob/main/docs/Data%20Protocol%20v3%20Delta.md) — `battery`, `activity.rpe`, `activity.resting`/`activity.request`.

Sensor algorithms (rep counting, quality, intensity) and the network protocol implementation are out of scope here. This document defines the event plumbing they consume.

---

## 1. Goals

- Keep every ISR minimal and deterministic.
- Decouple hardware events from business logic.
- Preserve every button edge; coalesce high-rate sensor interrupts.
- Handle edge-triggered sensors without dropping samples; support level-latched INTs as an optional config without flooding the queue.
- Keep business state single-threaded, with no locks on ISR paths.
- Make the event layer testable without hardware.

## 2. Principles

1. **ISR = capture + post.** No I2C, logging, `malloc`, NVS, delays, or business logic in an ISR.
2. **Copy event payloads by value.** No shared mutable data between an ISR and a task.
3. **Context is task-owned.** The registration context (`ctx`) is never written by an ISR.
4. **Per-source policy.** Buttons queue every edge; sensors coalesce to one pending work item.
5. **Edge by default; masking is optional.** The current hardware uses edge-triggered sensor INTs. Level triggering is supported by config (`level_latched = true`): the ISR masks the pin and the worker re-arms it after clearing the source.
6. **Handlers are short.** Heavy work goes to a worker task.
7. **No FreeRTOS locking in an ISR.** On the single-core C3, `portENTER_CRITICAL_ISR` aliases the task critical-section API and shares the port nesting counter; taking it from the GPIO ISR contributed to a `vPortYield`/crosscore hang. The ISR does plain read-modify-writes on ISR-visible words; task-side accesses sit inside `portENTER_CRITICAL`. Avoid `std::atomic` (the C3 has no atomic extension).
8. **No I2C from an ISR or the dispatcher.** `sensor_task` owns the BNO055/MAX30102 transactions; `lvgl_task` flushes the SSD1306. Both serialize through the `I2cBus` mutex.

---

## 3. Board: ESP32-C3 Super Mini

### 3.1 Pin map and board notes

| Pin | Function | Board note |
| --- | --- | --- |
| GPIO0 | BNO055 INT | Push-pull, active-high, latched. Rising-edge IRQ registered. This module reports SW 3.8, so the driver uses the **any-motion** interrupt; data-ready (3.14+) is used automatically on newer modules. IMU data is polled at 25 Hz. |
| GPIO1 | MAX30102 INT | Open-drain, active-low. Falling-edge IRQ registered and verified with `PPG_RDY` at 25 Hz; add a 10 kΩ pull-up to 3V3 (internal pull-up enabled as fallback). |
| GPIO2 | LED1 | Strapping pin. Working hardware drives LED1 **active-high** (GPIO → resistor → LED → GND). Some Super Mini variants have an onboard LED on GPIO2 — check the board. |
| GPIO3 | LED2 | Free, active-high like LED1. |
| GPIO4 | Buzzer | JTAG `MTMS`. Working hardware is a **passive piezo**; driven by LEDC at 2.7 kHz. Add a pull-down so it is off at boot. |
| GPIO5 | Push button 1 | JTAG `MTDI`. External pull-down; button is active-high. |
| GPIO6 | Push button 2 | JTAG `MTCK`. External pull-down; button is active-high. |
| GPIO7 | Push button 0 | JTAG `MTDO`. External pull-down; button is active-high. |
| GPIO8 | SDA | Onboard blue LED (active-low), strapping pin, default I2C SDA. The board has an I2C pull-up. I2C works, but the LED flickers with bus traffic. If the bus is marginal, remove the LED or run 100 kHz. |
| GPIO9 | SCL | BOOT button, strapping pin, default I2C SCL. The board has an I2C pull-up. **Do not press BOOT during operation** — it shorts SCL to GND. Use RESET (EN) to reboot normally. |
| GPIO10 | BNO055 RST | Free. Add a pull-up. The C3 has a ~5 ns low glitch on GPIO10 at power-up; a pull-up keeps the BNO055 out of reset. |
| GPIO20 | UART0 RX | Reserved for logs/programming. |
| GPIO21 | UART0 TX | Reserved for logs/programming. |
| GPIO18/19 | USB D-/D+ | Native USB, not broken out. Used for power and programming. |

### 3.2 Strapping pins

GPIO2, GPIO8, and GPIO9 are sampled at reset.

- GPIO8 and GPIO9 should be high at boot; the board's I2C pull-ups hold them high.
- GPIO2 should be high at boot. The working hardware uses an active-high LED1 to GND and boots reliably; if your board is marginal, add a pull-up. Do not add a strong pull-down.
- Buttons are on GPIO5/6/7 and do not affect strapping.
- Do not press BOOT (GPIO9) during normal operation.

### 3.3 I2C bus

Devices on the shared bus:

| Device | Typical address | Notes |
| --- | --- | --- |
| BNO055 | `0x28` or `0x29` | Address depends on the board's ADR jumper. |
| MAX30102 | `0x57` | |
| OLED (SSD1306) | `0x3C` or `0x3D` | 128×64 or 128×32; shares SDA/SCL; no separate reset line in the current map. |

- The Super Mini has pull-ups on GPIO8/9. Sensor boards may add their own; check the combined value. Aim for roughly 2.2–4.7 kΩ.
- GPIO8 drives the onboard LED. It is a load on SDA; see §3.1.
- **Two I2C users, one mutex.** `sensor_task` owns the BNO055 and MAX30102 transactions; `lvgl_task` flushes the SSD1306 through `esp_lcd`. `I2cBus` serializes both with a FreeRTOS mutex. There is no `i2c_q`: `sensor_task` updates the LVGL label, and the LVGL task performs the panel write. No I2C in an ISR or in `irq_task`.

### 3.4 Power

- The prototype is powered by a USB power bank (5 V).
- There is no fuel gauge. The protocol's `battery` field is optional; omit it or add an ADC divider / INA219 if a low-battery indication is required.
- Many power banks shut off at low current. Test the actual bank; avoid deep sleep, or use a bank with an always-on/low-current mode.
- Do not combine USB 5 V and external 5 V on the 5 V pin.
- The onboard 3.3 V regulator supplies the sensors, OLED, LEDs, and buzzer. Check the total current (BNO055 ~12 mA, MAX30102 ~5 mA, OLED ~10–20 mA, plus LEDs/buzzer).

### 3.5 Native USB

The Super Mini uses the C3's native USB (GPIO18/19), not a USB-UART bridge. There is no DTR/RTS auto-reset circuit on GPIO9. The only thing that pulls GPIO9 low is the physical BOOT button.

Use the **USB Serial/JTAG console** (`CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG`). Logging goes through `ESP_LOG*` or a thin logger wrapper over it; no external USB-UART adapter is needed. GPIO20/21 remain reserved and are not required for the console.

Logging is allowed in task context only. ISRs increment counters; they never call the logger.

---

## 4. Architecture

### 4.1 Event flow

```
Button edges ──> GPIO ISR ──┐
Sensor INTs ───> GPIO ISR ──┼──> irq_q ──> irq_task (dispatcher)
                             │               ├─ button edge -> onEdge (raw sample)
                             │               ├─ sensor edge -> pending bit + notify sensor_task
                             │               └─ BNO055 app hook -> app_q
                             │
                             └─ no esp_timer producers; timestamps use esp_timer_get_time()

sensor_task (sensor I2C owner)
  ├─ read/clear BNO055 and MAX30102 (IRQ-driven, 30 ms fallback)
  ├─ HR processing (10 s window, once per second)
  └─ LVGL label update -> lvgl_task (SSD1306 flush over the shared I2C bus)

app_task
  ├─ button debounce/long-press tick
  ├─ button actions, RPE hook
  └─ cue engine tick
```

### 4.2 Layers

1. **Platform / IRQ** — GPIO configuration, GPIO ISR service, `esp_timer` time source. Knows nothing about the band.
2. **Drivers** — buttons, MAX30102, BNO055, SSD1306, LEDs, buzzer, battery. Own their hardware details.
3. **IRQ bus** — registration table, ISR trampoline, event queue, dispatcher, re-arm.
4. **App / domain** — button FSM, RPE/call/resting state machines, cue engine, alert producers, HR zone from server commands.
5. **Transport** — BLE GATT relay (frames/ack/time/command/command_ack); WebSocket and the frame ring are planned.

### 4.3 Tasks and queues

| Task | Priority | Responsibility | Notes |
| --- | --- | --- | --- |
| `irq_task` | 5 | IRQ dispatcher; records button edges; sets per-sensor pending bits and notifies `sensor_task` | **Active**; blocks on `irq_q` with a 100 ms timeout and runs `tickIdle()` after every event |
| `sensor_task` | 8 | Sensor I2C owner; reads BNO055/MAX30102; HR; LVGL label update | 40 ms notification timeout (~25 Hz); 30 ms per-sensor fallback. Above the WPA2 supplicant task (7) so enterprise association does not starve the PPG FIFO; see `docs/MAX30102_OVF_INVESTIGATION.md`. |
| `app_task` | 5 | Button debounce/long-press tick, actions, RPE/call state, alert producers, cue engine | Blocks on `app_q` with a 10 ms timeout; polls alert conditions at 2 Hz |
| `ble_frames` | 3 | Build and notify one `frames` message every 5 s | Started by `bleStart`; reads clock/sensor/session snapshots |
| `lvgl_task` | 4 | LVGL timer handler + SSD1306 flush | 10–20 ms loop; panel I2C under the bus mutex |
| `net_task` | — | Wi-Fi lifecycle, time sync, retries; BLE advertising pause/resume around associations | Active when Wi-Fi is enabled |
| `esp_timer` | — | Timestamps only (`esp_timer_get_time()`) | No timer callbacks are registered |

Queues:

| Queue | Producer → consumer | Item | Depth |
| --- | --- | --- | --- |
| `irq_q` | GPIO ISRs → `irq_task` | `IrqEvent` | 32 |
| `app_q` | `irq_task` (`SensorIrq`), `app_task` (button events) → `app_task` | `AppEvent` | 16 |

**Planned, not implemented:** `sample_ring` (SPSC sensor samples), `frame_q` (`sensor_task` → `net_task`), and `i2c_q` (there is no display request queue; the LVGL task flushes directly under the bus mutex).

**Bring-up status (2026-10-31, restored):** `irq_task` is active at priority 5. Buttons are edge-triggered and verified on-target (`isr=13 dispatch=13` across a press sequence). The MAX30102 falling-edge `PPG_RDY` interrupt is verified at ~25 Hz (`isr=224 dispatch=224` over a 20 s soak, no drops). The GPIO ISR no longer calls `portYIELD_FROM_ISR()` and does not take a FreeRTOS critical section; that removed the RISC-V `vPortYield` / crosscore-yield hang. The BNO055 on this board reports SW 3.8, which does not support the data-ready interrupt (needs 3.14+). The driver enables the **any-motion** interrupt instead and it was verified on-target (`isr=245 dispatch=245` while moving, no drops). `sensor_task` still polls IMU data at 25 Hz because any-motion is not a per-sample source; a 3.14+ module would switch back to `ACC_BSX_DRDY` automatically. Both sensor registrations use `GPIO_INTR_NEGEDGE`/`GPIO_INTR_POSEDGE` with `level_latched = false`; the bus retains the level-mask/re-arm path for configs that need it, but it is unused on this hardware. Full notes are in `docs/IRQ_BUS_INVESTIGATION.md`.

`irq_task` is the control plane. `sensor_task` is the data plane. `net_task` is the transport plane (future). Sensor I2C is single-owner; the LVGL flush is the only other bus user and is serialized by the bus mutex. Business state stays single-threaded in `app_task`.

### 4.4 Language policy (C++ subset)

C++ is allowed for zero/low-cost abstraction, but the firmware stays in a deliberately small subset:

- The IDF v6.1 toolchain (GCC 15.2) compiles with `-std=gnu++26`. The project restricts itself to C++17-and-earlier facilities plus `std::optional`/`std::array`; do not rely on newer library features.
- Exceptions and RTTI are disabled in `sdkconfig` (`CONFIG_COMPILER_CXX_EXCEPTIONS` and `CONFIG_COMPILER_CXX_RTTI` unset).
- No `iostream`, no `std::string`/`std::vector`/`std::function` in hot paths or ISR paths, no exceptions across task boundaries.
- Use `enum class`, `struct`, `constexpr`, `std::array`, and `std::optional` where they remove boilerplate without heap use.
- Virtual dispatch is fine in the app/driver layer, not in an ISR or a per-sample path. Prefer templates/CRTP for compile-time polymorphism.
- Keep IDF entry points and ISR trampolines `extern "C"` / `IRAM_ATTR`.
- Errors use `esp_err_t` or a small `Result` type, not exceptions.
- The entry point is `main/app_main.cpp`; components are C++ classes under `main/`.

This is the "limited feature" trade: enough abstraction to make the event bus and drivers readable, without pulling in the parts of C++ that cost flash, RAM, or determinism.

---

## 5. Types and interfaces

```cpp
// main/irq/irq.hpp
enum class IrqId : uint8_t {
    Button0 = 0,
    Button1,
    Button2,
    Imu,        // BNO055 INT
    Hr,         // MAX30102 INT
    Count,
};

struct IrqEvent {
    IrqId id;
    uint8_t level;      // pin level sampled at the edge
};

struct IrqStats {
    uint32_t isr_count;
    uint32_t dispatch_count;
    uint32_t queue_drop_count;
    uint32_t retry_count;
};

enum class IrqResult : uint8_t {
    Handled,    // dispatcher may re-enable a level-latched pin
    Deferred,   // a worker calls rearm() after clearing the source
};

using IrqHandler = IrqResult (*)(void *ctx, const IrqEvent &ev);

struct IrqRegistration {
    IrqId id;
    gpio_num_t pin;
    gpio_int_type_t trigger;
    bool level_latched;     // sensor: mask in ISR, re-arm after source is cleared
    bool coalesce;          // sensor: one pending work item per source
    IrqHandler handler;
    void *ctx;              // task-owned
};

class IrqBus {
public:
    static IrqBus &instance();
    esp_err_t init(size_t queue_depth = 32);
    esp_err_t add(const IrqRegistration &reg);
    esp_err_t startTask(UBaseType_t priority = 5, uint32_t stack_bytes = 4096);
    esp_err_t post(const IrqEvent &ev);   // task context; unused by the app today
    void rearm(IrqId id);                 // after the worker clears the source
    IrqStats stats() const;

    using IdleHook = void (*)(void *ctx);
    void setIdleHook(IdleHook hook, void *ctx);  // no hook registered today

private:
    // ISR-shared state. The ISR side uses plain read-modify-writes; the task
    // side wraps its accesses in portENTER_CRITICAL(&mux_). No
    // portENTER_CRITICAL_ISR runs in the ISR (see §6).
    volatile uint32_t pending_;     // coalescing: one pending event per source
    volatile uint32_t retry_mask_;  // queue-full recovery
    portMUX_TYPE mux_ = portMUX_INITIALIZER_UNLOCKED;
};

// main/irq/app_event.hpp
enum class AppEventType : uint8_t { ButtonDown, ButtonUp, ButtonLong, SensorIrq, Combo };
struct AppEvent { AppEventType type; uint8_t source; uint32_t timestamp_ms; };

// main/drivers/battery.hpp. Returns 0..100, or -1 when unknown.
class Battery {
public:
    virtual ~Battery() = default;
    virtual int readPercent() = 0;
    virtual bool isLow() const { return false; }  // no threshold implemented yet
};

class UnknownBattery final : public Battery {
public:
    int readPercent() override { return -1; }
};
```

**Ownership:** `ctx` belongs to the task that runs the handler (normally `irq_task` or a driver task). The ISR never reads or writes it. The registration table is append-only during boot: `add()` writes one slot and the dispatcher reads it; there is no runtime re-registration once tasks are running.

`pending_` is set by the ISR, cleared by `irq_task` in `dispatch()`, and cleared again by whichever worker calls `rearm()` (normally `sensor_task`). The ISR-side helpers are plain read-modify-writes because on the single-core C3 an ISR cannot preempt a task critical section; every task-side access runs inside `portENTER_CRITICAL(&mux_)`.

---

## 6. ISR rules

```cpp
static void IRAM_ATTR irqTrampoline(void *arg)
{
    if (s_active_bus != nullptr) {
        s_active_bus->onIsr(arg);
    }
}

void IRAM_ATTR IrqBus::onIsr(void *arg)   // called from irqTrampoline()
{
    auto *r = static_cast<const IrqRegistration *>(arg);
    const uint32_t bit = 1u << static_cast<uint32_t>(r->id);
    BaseType_t hp = pdFALSE;

    isr_count_ = isr_count_ + 1;      // plain RMW; tasks only read it

    if (r->level_latched) {
        gpio_intr_disable(r->pin);    // stop a level IRQ from re-firing
    }

    if (r->coalesce) {
        if (pendingSetIsr(bit)) {
            return;                   // already pending; worker will re-arm
        }
    }

    IrqEvent ev{r->id, static_cast<uint8_t>(gpio_get_level(r->pin))};
    if (xQueueSendFromISR(queue_, &ev, &hp) != pdTRUE) {
        if (r->coalesce) {
            pendingClearIsr(bit);
        }
        // Keep a level-latched pin masked; tickIdle() retries when the queue
        // drains. Never log from the ISR.
        retrySetIsr(bit);
        queue_drop_count_ = queue_drop_count_ + 1;
    }

    // Deliberately no portYIELD_FROM_ISR() and no portENTER_CRITICAL_ISR().
    // On this C3/IDF v6.1 build a yield requested from the GPIO ISR left the
    // RISC-V port spinning in vPortYield's crosscore wait loop. The next
    // 100 Hz tick schedules the dispatcher instead.
    (void)hp;
}
```

`pendingSetIsr()`, `pendingClearIsr()`, and `retrySetIsr()` are plain read-modify-writes on `pending_`/`retry_mask_`. They do **not** take a FreeRTOS critical section: on the single-core C3, `portENTER_CRITICAL_ISR` aliases the task critical-section API and shares the port nesting counter, which is what triggered the crosscore hang. The task-side helpers (`pendingTest()`, `pendingClear()`, `retrySet()`, `retryTake()`, `retryRestore()`) do use `portENTER_CRITICAL(&mux_)`, so an ISR cannot observe a half-updated word.

Rules:

- `IRAM_ATTR` on both `irqTrampoline()` and `IrqBus::onIsr()`.
- Install the GPIO ISR service once with default flags: `gpio_install_isr_service(0)`. `ESP_INTR_FLAG_IRAM` is not needed because the ISR only touches the queue and ISR-visible words; raising the interrupt threshold was also part of the crosscore investigation.
- Register each pin with the stable table slot, not a temporary: `gpio_isr_handler_add(pin, irqTrampoline, &regs_[idx])`.
- `gpio_get_level()` is a register read and is safe in an ISR.
- Do **not** call `esp_timer_get_time()` in an ISR unless it is documented as IRAM-safe in the IDF version used. Stamp events in the dispatcher, or use `xTaskGetTickCountFromISR()`. The current ISR only samples the GPIO level.
- Do **not** call `ESP_LOGI`, `malloc`, `free`, I2C, NVS, or any blocking API.
- `CONFIG_GPIO_CTRL_FUNC_IN_IRAM=y` is enabled in this project, so `gpio_intr_disable()` and `gpio_get_level()` are callable from the IRAM ISR even while the flash cache is disabled.
- If the queue is full, drop and count, clear the coalescing bit, and set `retry_mask_`. `tickIdle()` re-arms a source only when a queue slot is free. Level-latched sources recover because the still-asserted line re-fires; edge-triggered sensors recover through the 30 ms fallback. **Buttons have no overflow flag or resync yet**: a dropped button edge is lost and is only visible in `queue_drop_count_` (tracked as a known gap in §13/§15.2).
- Never re-enable a still-asserted level line in a tight loop.
- Do not request a context switch from the GPIO ISR. The dispatcher is woken by the next 100 Hz tick, so worst-case wake latency is ~10 ms, inside the 25 ms debounce budget.

---

## 7. Dispatcher

```cpp
void IrqBus::taskEntry(void *arg)
{
    auto *self = static_cast<IrqBus *>(arg);
    IrqEvent ev;

    for (;;) {
        // Events wake the task immediately; the timeout only drives retry-mask
        // housekeeping, the optional idle hook, and periodic stats.
        if (xQueueReceive(self->queue_, &ev, pdMS_TO_TICKS(kIrqIdleTickMs)) == pdTRUE) {
            self->dispatch(ev);
        }
        self->tickIdle();   // runs after every event, not only on timeout
    }
}

void IrqBus::dispatch(const IrqEvent &ev)
{
    const IrqRegistration &r = regs_[(size_t)ev.id];
    const uint32_t bit = 1u << (uint32_t)ev.id;

    if (r.coalesce) {
        pendingClear(bit);
    }

    IrqResult res = r.handler(r.ctx, ev);
    dispatch_count_ = dispatch_count_ + 1;

    if (r.level_latched && res == IrqResult::Handled) {
        gpio_intr_enable(r.pin);
    }
    // Deferred: the worker calls rearm() after clearing the source.

    if (r.coalesce && pendingTest(bit)) {
        IrqEvent again{ev.id, (uint8_t)gpio_get_level(r.pin)};
        if (xQueueSend(queue_, &again, 0) != pdTRUE) {
            retrySet(bit);
            queue_drop_count_ = queue_drop_count_ + 1;
        }
    }
}
```

Re-arm:

```cpp
void IrqBus::rearm(IrqId id)
{
    const IrqRegistration &r = regs_[(size_t)id];

    if (r.coalesce) {
        pendingClear(1u << (uint32_t)id);
    }
    if (r.level_latched) {
        gpio_intr_enable(r.pin);
    }
}
```

For the current edge-triggered sensors, `rearm()` only clears the coalescing bit; it does not synthesize an event. `SensorHub` calls it after a read, and the 30 ms fallback covers a dropped edge.

The task-side helpers (`pendingClear()`, `pendingTest()`, `retrySet()`, `retryTake()`, `retryRestore()`) use `portENTER_CRITICAL(&mux_)`; keep the critical sections to a few instructions. The ISR-side helpers do not (see §6).

Handler contract:

- Runs in `irq_task` or a worker task, never in the ISR.
- Must not block, sleep, or wait on a mutex.
- Must not perform network or flash I/O.
- Sensors are deferred to `sensor_task`: the handler sets a per-sensor bit in `SensorHub` and calls `xTaskNotifyGive()`; it returns `IrqResult::Deferred`, and the task reads/clears the sensor and calls `rearm()`. `irq_task` never touches I2C.
- The BNO055 handler also invokes the optional app hook (`Bno055::setIrqCallback()`), which posts `AppEventType::SensorIrq` to `app_q`; that hook must also be non-blocking.
- If a handler returns `IrqResult::Deferred`, the worker is responsible for clearing the hardware source and calling `rearm()`.

---

## 8. Per-source behavior

| Source | Electrical | Trigger | Coalesce | Mask / re-arm | Handler |
| --- | --- | --- | --- | --- | --- |
| Buttons 0–2 | External pull-down, active-high | `GPIO_INTR_ANYEDGE` | No | No | Raw edge sample in `irq_task`; debounce FSM in `app_task` |
| MAX30102 INT | Open-drain, active-low | `GPIO_INTR_NEGEDGE` | Yes | No (edge) | Set pending bit, notify `sensor_task`; it drains the FIFO, clears status, re-arms |
| BNO055 INT | Push-pull, active-high | `GPIO_INTR_POSEDGE` | Yes | No (edge) | Set pending bit, notify `sensor_task`; it reads INT status/data, clears, pulses `RST_INT`, re-arms |

Both sensor registrations use `level_latched = false`. Setting `level_latched = true` with `GPIO_INTR_LOW_LEVEL`/`GPIO_INTR_HIGH_LEVEL` enables the mask/re-arm path described in §6, but the current hardware does not use it.

### 8.1 Buttons

- External pull-down; pressed = high.
- **Edge IRQ is active:** `GPIO_INTR_ANYEDGE` on GPIO5/6/7, registered with `IrqBus`.
- `ButtonManager::onEdge()` runs in `irq_task` and records the raw level and its timestamp. `app_task` calls `tick()` every ~10 ms; that advances the 25 ms debounce and the button FSM and emits down/up/long/combo. Because the debounce interval can elapse at the instant of an edge, `onEdge()` can also complete a transition and emit; either way the FSM is task context, never the ISR.
- `tick()` only reads the pins when `ButtonManager` was initialized without an `IrqBus` (the legacy polling mode).
- Timing: 1.5 s long press (`kButtonLongPressMs`) and a 250 ms chord window (`kButtonChordWindowMs`). A press opens a chord candidate; a second button that goes down inside the window joins it, later ones start their own candidate. At 1.5 s from the first press of a group with two or more buttons still held, one `AppEventType::Combo` is emitted and the members' individual `Long` events are suppressed. A member released before the threshold drops out, so the surviving buttons keep their own long press.
- Emit app-level events: `AppEventType::ButtonDown`, `ButtonUp`, `ButtonLong` (source = button index) and `Combo` (source = button bitmask, bit0 = V, bit1 = `<`, bit2 = O). There is no `Wake` event: the driver cannot know whether the screen is asleep, so the wake-only first press is UI state (`main/core/ui_model.cpp`).
- `holdPermille(i)` exposes 0–1000 progress towards the threshold so the composer can draw the hold bar without owning a timer; it is read from `app_task`, not the ISR.
- A 20 ms buzzer tick (`CueKind::Tick`) plays once per long-press or chord threshold, from `app_task`.
- RPE follows Product Design §4.6 and Data Protocol v3: the RPE screen selects an `activity.rpe` value on the 1–10 scale. The event layer emits the button events; the RPE value-selection state machine belongs to the app layer.

### 8.2 MAX30102

> **Bring-up:** the INT is registered (`GPIO_INTR_NEGEDGE`, `A_FULL_EN | PPG_RDY_EN`, `FIFO_A_FULL=8`) and verified at ~25 Hz. `A_FULL` did not assert on this part even with 13 samples queued; `PPG_RDY` does, so it is the wake source. Add a 10 kΩ pull-up to 3V3 if the module does not have one.

- INT is open-drain, active-low. Add a 10 kΩ pull-up to 3V3; the driver enables the internal pull-up as a fallback.
- Registered as `GPIO_INTR_NEGEDGE` with `coalesce = true`, `level_latched = false`.
- `INTR_ENABLE_1 = A_FULL_EN | PPG_RDY_EN (0xC0)` and `FIFO_A_FULL = 8`. `PPG_RDY` is the reliable wake source on this part; `A_FULL` did not assert even with 13 samples queued.
- `irq_task` handler: set the sensor pending bit, notify `sensor_task`, and return `IrqResult::Deferred`.
- `sensor_task`: read the interrupt status register, drain the FIFO, clear the interrupt, then call `rearm(IrqId::Hr)`.
- Both interrupt sources are enabled. A level-triggered config (`GPIO_INTR_LOW_LEVEL`, `level_latched = true`) is supported by the bus but is not used here; if you switch to it, drain the FIFO before re-arming.
- With the edge trigger, drain the FIFO completely before returning; a latched low line can otherwise hide later edges.

### 8.3 BNO055 (config-driven)

> **Bring-up:** the INT is registered (`GPIO_INTR_POSEDGE`, `RST_INT` pulse after `INT_STA`). This module reports SW 3.8, so the driver enables **any-motion** (`INT_EN=INT_MSK=0x40`, `ACC_AM_THRES=0x14`, `ACC_INT_SETTINGS=0x1D`) instead of `ACC_BSX_DRDY`. Verified on-target while moving. IMU data is still read on a 25 Hz fallback; a 3.14+ module switches to data-ready automatically.

The IRQ core is sensor-agnostic. The BNO055 driver supplies an `IrqRegistration` and a config struct; nothing in the dispatcher knows it is a BNO055.

Default configuration:

- INT is push-pull, active-high and latched.
- Edge trigger: `trigger = GPIO_INTR_POSEDGE`, `level_latched = false`, `coalesce = true`. The latched pin is released with `RST_INT` after `INT_STA` is read, so the next event produces a fresh rising edge.
- `irq_task` handler: set the sensor pending bit, notify `sensor_task`, and return `IrqResult::Deferred`.
- `sensor_task`: read the interrupt status register, read the sample, clear the interrupt (including `RST_INT`), then call `rearm(IrqId::Imu)`.
- Source selection is automatic: `ACC_BSX_DRDY` on SW 3.14+, `ACC_AM` (any-motion) on older firmware.

Configurable alternatives:

- Level trigger: `trigger = GPIO_INTR_HIGH_LEVEL`, `level_latched = true`. Use only if the pin is reliably deasserted after the clear; otherwise it re-fires.
- Different output rate or interrupt mask: change the driver config only, not the IRQ core.
- If the read cannot keep up, lower the output rate or use the sensor's FIFO/interrupt threshold where available.

### 8.3.1 Selecting the interrupt source

`main/config/band_config.hpp`:

```cpp
enum class BnoIrqSource : uint8_t {
    Auto,       // data-ready on SW >= 3.14, otherwise any-motion
    DataReady,  // ACC_BSX_DRDY
    AnyMotion,  // ACC_AM
    NoMotion,   // ACC_NM
    HighG,      // ACC_HIGH_G
};
inline constexpr BnoIrqSource kBnoIrqSource = BnoIrqSource::Auto;
```

The driver writes the matching `INT_EN`/`INT_MSK` bit and remembers the status
bit to clear:

| Source | INT bit | Extra page-1 registers |
| --- | --- | --- |
| DataReady | `0x01` | none |
| AnyMotion | `0x40` | `ACC_AM_THRES`, `ACC_INT_SETTINGS` |
| NoMotion | `0x80` | `ACC_NM_THRES`, `ACC_NM_SET`, `ACC_INT_SETTINGS` |
| HighG | `0x20` | `ACC_HG_THRES`, `ACC_HG_DURATION`, `ACC_INT_SETTINGS` |

The raw values live next to the selector as `kBnoAnyMotion*`, `kBnoNoMotion*`,
and `kBnoHighG*`. For High-G, `kBnoHighGThres=0x80` is ~2 g at the 4 g range
and `kBnoHighGDuration=0x03` is ~8 ms.

### 8.3.2 App-level interrupt hook

`Bno055::setIrqCallback()` takes a task-context callback:

```cpp
using IrqCallback = void (*)(void *ctx, BnoIrqSource source);
```

It runs in `irq_task`, so it must not block. `app_main` registers `onImuIrq()`,
which posts `AppEventType::SensorIrq` with the source in `AppEvent::source`.
`BandApp::handle()` logs it and is the extension point for wake, activity-start,
or impact logic. Data-ready is filtered out of the app queue because it is
per-sample; `sensor_task` consumes it directly.

The driver config owns the output rate, interrupt mask, and latched/pulsed choice. The IRQ registration owns the pin, trigger, coalescing, and handler.

---

## 9. Sensor processing path

- `sensor_task` is the sensor I2C owner. It reads BNO055 and MAX30102, clears their interrupts, re-arms the pins, and updates the LVGL label. `lvgl_task` flushes the panel over the shared bus.
- Each read produces samples; PPG samples feed `HeartRate` (10 s ring buffer with an 8 s minimum, processed once per second). IMU samples feed the activity aggregator (`main/core/activity.*` via `main/app/activity_service.*`): per-window ENMO intensity, active fraction, worn gate, reps with the exercise-name period gate, and three quality subscores against the per-exercise NVS baseline — see `docs/ACTIVITY_SCORING.md`.
- The frame builder (`main/app/band_protocol.cpp`) cuts exactly one window per frame at assembly time (`activityServiceSnapshot`); the Diagnostics Activity page peeks the last closed window without cutting (`activityServicePeek`). Still open: aligning `ts` to multiples of `dur` of the synced clock, the retransmit ring buffer, and frame persistence.
- Frame fields follow `Server Client Data Protocol` §2 and the v3 delta (`battery`, `activity.rpe`, `activity.resting`/`activity.request`, `reps`/`intensity`/`quality`/`alg`).
- Planned buffering: compact struct, not JSON. A 20–24 byte struct × 720 frames is ~15–17 KB; JSON would be ~180 KB. Serialize to JSON only when uploading.
- Reboot persistence is an open decision. A RAM-only ring buffer loses unacked frames on reboot; use LittleFS/NVS if the product requirement is in scope.

---

## 10. Battery abstraction

The prototype runs from a power bank with no fuel gauge, so battery reporting is behind a small interface rather than hardcoded.

```cpp
// Returns 0..100, or -1 when the state of charge is unknown.
class Battery {
public:
    virtual ~Battery() = default;
    virtual int readPercent() = 0;
    virtual bool isLow() const { return false; }
};
```

- **Default implementation:** `UnknownBattery::readPercent()` returns `-1`, and `isLow()` is always false. The frame omits `battery`, which the protocol explicitly allows. The dashboard shows no battery value rather than a fake 0%.
- **Optional implementations:** an ADC divider on the 5 V rail (coarse presence/voltage only) or an INA219 on I2C (voltage + current). Neither is required for v1.
- The read currently happens once in `BandApp::init()`; move it to `sensor_task` (or a small power task) when a real gauge is added. Cache the last value and attach it to the next frame. Never read it in an ISR.
- The `<= 20` low-battery policy is planned, not implemented; `isLow()` is a stub. When implemented it is a badge/flag only, not part of the attention score (per `Server Backend Design` §2).
- The cue engine may show a low-battery cue only when the value is known.
- A power bank's voltage is flat until cutoff, so an ADC divider is a poor state-of-charge estimate. Treat it as "present/unknown" unless an INA219 is added.

---

## 11. Cue engine

- Non-blocking pattern player, advanced by `CueEngine::tick()` from `app_task`.
- Patterns are arrays of `Step { duration_ms, led_mask, buzzer }`; `apply()` sets the LEDs/buzzer and schedules the next step.
- Cue kinds: `over_zone`, `assignment`, `ease_off`, plus local low-battery.
- Priority: over-zone / ease-off > assignment > low battery.
- A higher-priority cue preempts; a lower-priority cue is queued or dropped according to policy. `CueEngine::play()` currently replaces the active pattern, so this priority policy is not enforced yet.
- No `vTaskDelay` inside a handler. The pattern engine advances on app-task ticks.
- `setBuzzerEnabled()` is the participant-facing mute (Menu → Settings). It gates operation sounds only: `OverZone` and `LowBattery` are safety cues and stay audible. The setting is not persisted yet.
- LEDs are **active-high** (LED1 GPIO2, LED2 GPIO3). The working buzzer is a passive piezo on GPIO4, driven by LEDC at 2.7 kHz.
- The LED test under Menu → Diagnostics is a bring-up aid: while that page is open and no cue is active, `app_task` drives the two LEDs directly (Alt 120 ms, Strobe 60 ms, Solid, Off) and releases them when the page closes. The list cursor is the running pattern, so `V` applies immediately; there is no confirm press.
- The OLED is an **SSD1306** at `0x3C` or `0x3D` on the shared I2C bus. `lvgl_task` composes a `UiFrame` (status/main/task/hints) from a sensor snapshot and performs the panel I2C flush under the bus mutex. Never write I2C from `irq_task`.

---

## 12. Concurrency and memory rules

- No shared mutable payload data between an ISR and a task. The event queue is the only ISR output channel; the bitmasks and counters in §5 are bookkeeping, not payload.
- No FreeRTOS locking in an ISR. The ISR uses plain read-modify-writes on ISR-visible words; task-side access is wrapped in `portENTER_CRITICAL`. `portENTER_CRITICAL_ISR` is avoided because it aliases the task API on the single-core C3. `std::atomic` is not guaranteed lock-free and is avoided in ISR paths.
- The registration table is append-only during boot. `add()` is not protected for concurrent registration after tasks start; add new sources before `startTask()`.
- `ctx` is task-owned. Document which task owns each context.
- Queue items are plain old data. Never queue a pointer to stack memory.
- No `malloc`/`free` in an ISR. Allocate contexts at init and never free them.
- Keep all ISR-visible data in internal RAM. The C3 has no PSRAM, but avoid external-memory assumptions in shared code.
- Keep handlers short. If a handler needs more than a few hundred microseconds, move the work to a worker.
- C++ objects follow the same ownership rules. No virtual calls, exceptions, or RTTI in an ISR or per-sample path.
- Watchdog: `irq_task` and `sensor_task` are **not** subscribed today. If added, feed only from the owning loop, never from a handler that may block.

---

## 13. Failure handling

| Situation | Behaviour |
| --- | --- |
| `irq_q` full | Drop the event, increment `queue_drop_count_`, clear the coalescing bit, and set `retry_mask_`. `tickIdle()` re-arms a source only when a queue slot is free. Level-latched sources recover because the still-asserted line re-fires; edge sensors recover through the 30 ms fallback. **Buttons have no overflow flag/resync yet**, so a dropped edge is lost (known gap). |
| Sensor ISR storm | Coalescing limits the queue to one pending item per source. Edge triggers avoid re-firing on a held line; the optional level mode masks the pin until the source is cleared. |
| Sensor INT unusable / not wired | The firmware still reads that sensor on the 30 ms fallback; telemetry continues. This is how the IMU data path works with any-motion on SW 3.8. |
| I2C read failure | Log in `sensor_task`, do not block, re-arm the sensor, and retry on the next interrupt or fallback. |
| I2C bus stuck | Reset the bus / re-init the driver after a timeout. Do not spin in an ISR. |
| SSD1306 not responding | Continue without the display; `SensorHub` logs a warning and keeps the sensor path running. |
| Button bounce | Sampled on edges in `irq_task`; debounced by the FSM in `app_task`; never in the ISR. |
| Battery read failure | Treat as unknown (`-1`), omit `battery`, never report a fake 0%. |
| Power bank auto-off | Keep a minimum load or use an always-on mode; test the actual bank. |
| Brownout | Treat as a reboot; rely on `boot_id` and the server's dedupe key. |

---

## 14. Testing

**Host tests (planned; none exist yet)**

- Compile the IRQ bus and handlers with a fake platform.
- Inject `IrqEvent` sequences: bounce, press/release, long press, sensor ready while a handler is running.
- Assert app events and state transitions.
- Test queue-full and pending-bit behaviour.
- Test `UnknownBattery` and a fake battery returning 0–100.

**On-target tests**

- Toggle each button and verify debounce, short press, long press (verified: `isr=13 dispatch=13`).
- Drive each sensor INT and verify read/clear/re-arm with a logic analyzer. Current targets are edge triggers, not mask/re-arm.
- Stress: 100 Hz IMU INT plus button presses; confirm the drop counter stays at zero. If it does not, fix the button resync gap first.
- Verify the I2C bus with the SSD1306 active; the LVGL flush shares it with sensor reads.
- Verify the C3 boots with the final wiring (strapping pins high).
- Run a 2-hour session on the power bank; confirm no auto-off and acceptable temperature.

**Integration**

- Fake device/server: frames, acks, resume, commands (`set_zone`, `set_exercise`, `set_block`, `cue`), `command_ack`.
- Over-zone cue path: frame with `zone=above` → server `cue` → LED/buzzer.
- RPE screen → `activity.rpe` in the next frame; resting toggle → `activity.resting` on every frame; call/urgent → `activity.request` on the carrying frame.
- Frame with known `battery` → low-battery badge; frame without `battery` → no badge.

---

## 15. Decisions

### 15.1 Resolved

| Topic | Decision |
| --- | --- |
| RPE | Defined by `Product Design` §4.6 and `Data Protocol v3`: the RPE screen selects `activity.rpe` on the 1–10 scale. The event layer emits `AppEventType::ButtonDown`/`ButtonUp`/`ButtonLong`; the app layer owns the value-selection UI. |
| BNO055 | Config-driven. `adithya-187326/bno055` v1.0.1 (MIT) for init/read; INT configured directly on page 1 (`INT_EN`/`INT_MSK`, data-ready or any-motion bit) while in `CONFIG_MODE`, then NDOF. |
| MAX30102 | In-tree register driver (based on Espressif's `esp-health` example): SpO2 mode, 100 sps, 4-sample average (~25 Hz), `FIFO_A_FULL=8`, `A_FULL_EN|PPG_RDY_EN`; `PPG_RDY` is the wake source. |
| Sensor I2C | Deferred: `IrqResult::Deferred` → `sensor_task` reads/clears/re-arms. `irq_task` never touches I2C. `lvgl_task` flushes the SSD1306; the `I2cBus` mutex serializes it with sensor traffic. |
| HR algorithm | `espressif/esp_health` v0.1.0, fed with the red PPG stream; a 10 s sliding window (8 s minimum) is processed once per second. |
| Battery | Basic `Battery` interface; `UnknownBattery` returns `-1` and the frame omits `battery`. ADC/INA219 is optional later. |
| GPIO8 LED | Kept. The onboard LED may flicker with I2C traffic; accepted. |
| LED polarity | **Active-high** on the working hardware (GPIO → resistor → LED → GND). |
| Buzzer | **Passive piezo** on GPIO4, driven by LEDC at 2.7 kHz. |
| Console / logging | USB Serial/JTAG primary (`CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG=y`, UART console disabled). Logging via `ESP_LOG*`; no logging in ISRs. |
| OLED / UI | SSD1306 128×64 on I2C (`0x3C`) via the ESP-IDF `esp_lcd` panel driver; **LVGL 9.2** renders the mode screens. Panel is mirrored 180°, and the label uses the native 1-bit **UNSCII 8** font (Montserrat disabled) for crisp text. |
| Bring-up I/O | Buttons, MAX30102 `PPG_RDY`, and BNO055 any-motion use edge IRQs (all verified). IMU data is polled at 25 Hz because this module reports SW 3.8 (no data-ready INT). |
| Font | Public-domain `font8x8_basic` (Daniel Hepper) in `drivers/font8x8_basic.hpp`, used by the raw `Ssd1306::drawText()` helper. The active LVGL path uses the native 1-bit UNSCII 8 font. |
| IRQ safety | C3 has no atomic extension. The ISR uses plain read-modify-writes on ISR-visible words (no `portENTER_CRITICAL_ISR`); task-side accesses use `portENTER_CRITICAL`. `CONFIG_GPIO_CTRL_FUNC_IN_IRAM=y` so `gpio_intr_disable()`/`gpio_get_level()` are ISR-safe. |
| Language | IDF v6.1/GCC 15.2 compiles `-std=gnu++26`; the code uses C++17-and-earlier facilities only. Exceptions and RTTI are disabled in `sdkconfig`. |
| Board | ESP32-C3 Super Mini. |

### 15.2 Still open

1. **BNO055 tuning.** Actual output rate, data-ready source (ACC/BSX vs GYR), and calibration persistence.
2. **MAX30102 tuning.** LED currents, FIFO threshold, and whether red or IR is the better HR channel for the bicep.
3. **HR motion handling.** `esp_health` is static/low-motion; add IMU gating / motion-artifact suppression during exercise.
4. **Reboot persistence.** RAM-only vs LittleFS/NVS for unacked frames.
5. **Battery sensing implementation.** Unknown-only for v1, ADC divider, or INA219.
6. **Cue patterns.** Exact LED/buzzer sequences and priorities.
7. **Display variant.** 128×64 vs 128×32 and the actual module address.
8. **Power bank model.** Confirm auto-off behavior and whether an always-on mode is available.
9. **Button drop resync.** Add an overflow flag and app-side resync when `irq_q` is full, or document that a dropped edge is acceptable.
10. **Task-watchdog subscription.** Subscribe `irq_task` and `sensor_task` and feed from their loops.
11. **Host tests.** Fake platform for the IRQ bus, button FSM, and queue-full paths.

---

## 16. Firmware implementation map

| Path | Responsibility |
| --- | --- |
| `main/app_main.cpp` | Boot order, task creation, wiring of the drivers. |
| `main/config/band_config.hpp` | Pin map and constants. |
| `main/irq/irq.hpp/.cpp` | Registration table, ISR trampoline, coalescing, mask/re-arm, dispatcher. |
| `main/irq/app_event.hpp/.cpp` | Button/application event queue. |
| `main/drivers/button.cpp` | Active-high buttons; edge IRQ handler; debounce/long-press tick. |
| `main/drivers/led.cpp` | Active-high LED1/LED2. |
| `main/drivers/buzzer.cpp` | Active or LEDC passive buzzer. |
| `main/drivers/cue.cpp` | Non-blocking LED/buzzer cue patterns. |
| `main/drivers/i2c_bus.cpp` | IDF v6 I2C master wrapper + mutex; shared by the sensor task and the display flush. |
| `main/drivers/bno055.cpp` | BNO055 reset, NDOF config, INT config, sample read. |
| `main/drivers/max30102.cpp` | MAX30102 reset/FIFO/SpO2 config, FIFO drain. |
| `main/drivers/ssd1306.cpp` | `esp_lcd` SSD1306 panel + raw 8×8 text helpers. |
| `main/drivers/display_ui.cpp` | LVGL 9.2 display, I1 flush, three region labels (status/main/task) plus three hint slots (V left, O centre, `<` right), one label per list row (the selected row is an inverted band) and a 4 px scrollbar with a 2 px thumb; owns `lvgl_task` and the SSD1306 panel write. |
| `main/drivers/font8x8_basic.hpp` | Public-domain 8×8 font used by the raw text helper. |
| `main/drivers/heart_rate.cpp` | `esp_health` HR algorithm wrapper. |
| `main/drivers/battery.hpp` | Battery abstraction; unknown default. |
| `main/app/band_ui.hpp` | One-way `BandUiState` mirror (screen, list cursor, Home page, Diagnostics page, LED pattern, hold progress, request/alert/RPE state, dim/sleep/lock, buzzer, resting) read by the composer; the authoritative state is `UiState`. |
| `main/core/ui_model.cpp` | Pure UI state machine: screen stack, per-screen list cursors, pager, RPE, call/urgent, alerts, lock/dim/sleep, gesture mapping. Host-testable. |
| `main/app/sensor_hub.cpp` | Sensor task: IRQ-driven reads with a 30 ms fallback, HR processing, publishes into `SensorStore`. |
| `main/app/sensor_state.hpp/.cpp` | `SensorStore`: per-group `portMUX` locks, `SensorData` value snapshots, staleness helpers. |
| `main/app/screen.cpp` | `DisplayUi` composer: formats the four regions per screen (Home pages, Menu and sub-screens, Diagnostics lists) from a sensor/status snapshot, no driver access. |
| `main/app/ui_status.cpp` | Link state for the status bar, the band-number/participant identity slots, assignment/target, zone bounds and last ack seq; written by BLE/Wi-Fi/protocol and read by the composer. |
| `main/app/band_protocol.cpp` | Command/ack parsing (cJSON), assignment/zone updates, frame assembly, RPE/resting/request upload queue and request delivery correlation. |
| `main/app/fitness_zone.hpp` | Local below/in/above classification shared by the composer and the frame builder. |
| `main/app/time_base.cpp` | Clock glue: boot id from the RNG, build-timestamp bootstrap, system-clock steps. |
| `main/app/ble_service.cpp` | BLE peripheral: GATT service (frames/ack/time/command/command_ack), framed/chunked message transport and host relay. |
| `main/app/net_task.cpp` | Wi-Fi station lifecycle, reconnect backoff, boot AP scan dump, `GET /api/time` sync, SNTP fallback. |
| `main/core/clock.cpp` | Monotonic→epoch mapping, slew/step discipline, 63-bit boot id. Host-testable. |
| `main/app/band_app.cpp` | App task: button debounce tick, `AppEvent -> UiInput -> UiModel`, `UiAction` dispatch, `BandUiState` mirror, cue tick, LED test service, clock slew tick. |

Dependencies (`main/idf_component.yml`):

- `adithya-187326/bno055` v1.0.1 — BNO055 init/read (MIT).
- `espressif/esp_health` v0.1.0 — HR/SpO2 algorithms (prebuilt C3 library).
- `lvgl/lvgl` v9.2.0 — UI rendering (32 KB LVGL heap).
- ESP-IDF `esp_lcd` — SSD1306 panel driver.
- In-tree MAX30102 register driver, based on Espressif's `esp-health` example configuration.
- Public-domain `font8x8_basic` for the OLED text.

Build-relevant `sdkconfig` settings:

- `CONFIG_GPIO_CTRL_FUNC_IN_IRAM=y` — ISR-safe `gpio_intr_disable()` / `gpio_get_level()`.
- `CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG=y` with the UART console disabled — Super Mini native USB logging.
- `CONFIG_ESP_SYSTEM_USE_FRAME_POINTER=y` — diagnostics.
- `CONFIG_COMPILER_CXX_EXCEPTIONS` / `CONFIG_COMPILER_CXX_RTTI` unset — no exceptions/RTTI.
- `CONFIG_LV_MEM_SIZE_KILOBYTES=32` — LVGL heap.

Build and flash:

```bash
source ~/.espressif/tools/activate_idf_v6.1.sh
idf.py build
idf.py -p /dev/cu.usbmodem* flash monitor
```

The first build resolves the component-manager dependencies into
`managed_components/` (gitignored); `main/idf_component.yml` and
`dependencies.lock` are the versioned inputs (commit both when dependencies change).

---

## 17. References

- [Product Design](https://github.com/uwaterloo-ece198-2026-macroharder/azrust/blob/main/docs/Product%20Design.md) §4.6 (RPE), §6 (measurement), §8 (hardware), §4.10 (exceptions).
- [Server Client Data Protocol](https://github.com/uwaterloo-ece198-2026-macroharder/azrust/blob/main/docs/Server%20Client%20Data%20Protocol.md) §2 (frames), §3 (messages), §5 (BLE), §6 (delivery), §7 (validation).
- [Data Protocol v3 Delta](https://github.com/uwaterloo-ece198-2026-macroharder/azrust/blob/main/docs/Data%20Protocol%20v3%20Delta.md) — `battery`, `activity.rpe`, `activity.resting`/`activity.request`.
- [Server API Specification](https://github.com/uwaterloo-ece198-2026-macroharder/azrust/blob/main/docs/Server%20API%20Specification.md) §1–2 — device upload and commands.
- ESP32-C3 datasheet — strapping pins, power-up glitches, GPIO restrictions.
- ESP32-C3 Super Mini pinout — GPIO8 LED, GPIO9 BOOT, native USB.
- SSD1306 datasheet — I2C address, 128×64/128×32 variants.
- ESP-IDF build system — C++ support and component registration.
