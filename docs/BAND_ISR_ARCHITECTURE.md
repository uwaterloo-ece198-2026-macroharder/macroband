# Band Interrupt & Event Architecture

**Status:** draft v1.1
**Board:** ESP32-C3 Super Mini (ESP32-C3FN4, 4 MB flash, native USB)
**Scope:** band firmware interrupt handling, event dispatch, task layout, and board-specific pin caveats.

> **v1.1 decisions:** RPE follows Product Design §4.6; BNO055 is config-driven; deferred sensor I2C is the chosen path; a basic battery abstraction is used; the GPIO8 LED is kept; console/logging is over USB Serial/JTAG; the OLED is an SSD1306 on I2C; C++ is allowed for zero/low-cost abstractions with a constrained feature set.

Companion documents:

- `docs/BAND_PIN_DEFINITIONS.md` — physical pin map.
- `docs/REPO_STATUS.md` — current implementation and verification status.
- `docs/IRQ_BUS_INVESTIGATION.md` — parked IRQ-bus failure and restoration checklist.
- `../../azrust/docs/Product Design.md` — product requirements (§4.6 RPE, §6 measurement, §8 hardware).
- `../../azrust/docs/Server Client Data Protocol.md` — frame format, transports, BLE, delivery rules.
- `../../azrust/docs/Data Protocol v3 Delta.md` — `battery` and `activity.rpe`.

Sensor algorithms (rep counting, quality, intensity) and the network protocol implementation are out of scope here. This document defines the event plumbing they consume.

---

## 1. Goals

- Keep every ISR minimal and deterministic.
- Decouple hardware events from business logic.
- Preserve every button edge; coalesce high-rate sensor interrupts.
- Handle level-latched sensor INTs without missing events or flooding the queue.
- Keep business state single-threaded, with no locks on ISR paths.
- Make the event layer testable without hardware.

## 2. Principles

1. **ISR = capture + post.** No I2C, logging, `malloc`, NVS, delays, or business logic in an ISR.
2. **Copy event payloads by value.** No shared mutable data between an ISR and a task.
3. **Context is task-owned.** The registration context (`ctx`) is never written by an ISR.
4. **Per-source policy.** Buttons queue every edge; sensors coalesce to one pending work item.
5. **Mask and re-arm level-latched sensors.** The ISR masks the pin; the worker re-arms it after clearing the sensor.
6. **Handlers are short.** Heavy work goes to a worker task.
7. **No FreeRTOS mutex in an ISR.** Use a short `portENTER_CRITICAL_ISR` section. The C3 has no atomic extension, so avoid `std::atomic` in ISR paths.
8. **The I2C bus has a single owner task.** No I2C from any ISR or from the dispatcher.

---

## 3. Board: ESP32-C3 Super Mini

### 3.1 Pin map and board notes

| Pin | Function | Board note |
| --- | --- | --- |
| GPIO0 | BNO055 INT | Push-pull, active-high, latched. Rising-edge IRQ registered. This module reports SW 3.8, so the driver uses the **any-motion** interrupt; data-ready (3.14+) is used automatically on newer modules. IMU data is polled at 25 Hz. |
| GPIO1 | MAX30102 INT | Open-drain, active-low. Falling-edge IRQ registered and verified with `PPG_RDY` at 25 Hz; add a 10 kΩ pull-up to 3V3. |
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
- **One owner task** (`sensor_task`) performs all I2C transactions. OLED updates are queued to it. No I2C in an ISR or in `irq_task`.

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
esp_timer ──────────────────┘                 ├─ button debounce/long-press
                                              └─ sensor notify ──> sensor_task
                                                                     ├─ I2C read/clear/re-arm
                                                                     ├─ HR processing
                                                                     ├─ window aggregation
                                                                     └─ frame_q ──> net_task (future)

irq_task ──> app_q ──> app_task
                         ├─ button actions
                         ├─ RPE hook
                         └─ cue engine
```

### 4.2 Layers

1. **Platform / IRQ** — GPIO configuration, GPIO ISR service, `esp_timer` registration. Knows nothing about the band.
2. **Drivers** — buttons, MAX30102, BNO055, SSD1306, LEDs, buzzer, battery. Own their hardware details.
3. **IRQ bus** — registration table, ISR trampoline, event queue, dispatcher, re-arm.
4. **App / domain** — button FSM, RPE, zone/exercise state, cue engine, window aggregation.
5. **Transport** — WebSocket, BLE, upload queue, command receive.

### 4.3 Tasks and queues

| Task | Priority | Responsibility | Notes |
| --- | --- | --- | --- |
| `irq_task` | 5 | IRQ dispatcher; button edge capture; sensor notify | **Active**; blocks on the IRQ queue with a 100 ms timeout |
| `sensor_task` | 6 | I2C owner; reads BNO055/MAX30102; HR; display update | 25 Hz loop; sensor INTs preempt the fallback |
| `app_task` | 5 | Debounce/long-press tick, actions, RPE hook, cue engine | 10 ms loop |
| `lvgl_task` | 4 | LVGL timer handler + SSD1306 flush | 10–20 ms loop |
| `net_task` | — | Future WebSocket/BLE upload and command receive | Not part of this driver layer yet |
| `esp_timer` | — | Window tick, debounce one-shots, cue pattern tick, queue-full retry | Callbacks are short; post events |

Queues:

| Queue | Producer → consumer | Item | Depth |
| --- | --- | --- | --- |
| `irq_q` | ISRs, `esp_timer` → `irq_task` | `irq_evt_t` | 32 |
| `app_q` | `irq_task`, `net_task` → app state | `app_evt_t` | 16 |
| `sample_ring` | sensor read → sensor processing | sample batch | SPSC ring |
| `frame_q` | `sensor_task` → `net_task` | `frame_t` | 8–16 |
| `i2c_q` | UI/OLED requests → `sensor_task` | small request | 8 |

**Bring-up status (2026-10-31, restored):** `irq_task` is active at priority 5. Buttons are edge-triggered and verified on-target (`isr=13 dispatch=13` across a press sequence). The MAX30102 falling-edge `PPG_RDY` interrupt is verified at ~25 Hz (`isr=224 dispatch=224` over a 20 s soak, no drops). The dispatcher no longer calls `portYIELD_FROM_ISR()` from the GPIO ISR and does not take a FreeRTOS critical section there; that removed the RISC-V `vPortYield` / crosscore-yield hang. The BNO055 on this board reports SW 3.8, which does not support the data-ready interrupt (needs 3.14+). The driver enables the **any-motion** interrupt instead and it was verified on-target (`isr=245 dispatch=245` while moving, no drops). `sensor_task` still polls IMU data at 25 Hz because any-motion is not a per-sample source; a 3.14+ module would switch back to `ACC_BSX_DRDY` automatically. Full notes are in `docs/IRQ_BUS_INVESTIGATION.md`.

`irq_task` is the control plane. `sensor_task` is the data plane. `net_task` is the transport plane. This keeps I2C single-owner and the business state single-threaded.

### 4.4 Language policy (C++ subset)

C++ is allowed for zero/low-cost abstraction, but the firmware stays in a deliberately small subset:

- Build with **C++17 or C++20**, `-fno-exceptions -fno-rtti`.
- No `iostream`, no `std::string`/`std::vector`/`std::function` in hot paths or ISR paths, no exceptions across task boundaries.
- Use `enum class`, `struct`, `constexpr`, `std::array`, and `std::optional` where they remove boilerplate without heap use; `std::span` only if the build is C++20.
- Virtual dispatch is fine in the app/driver layer, not in an ISR or a per-sample path. Prefer templates/CRTP for compile-time polymorphism.
- Keep IDF entry points and ISR trampolines `extern "C"` / `IRAM_ATTR`.
- Errors use `esp_err_t` or a small `Result` type, not exceptions.
- The current `main/MacroBand.c` becomes `main/MacroBand.cpp` (or a `.cpp` entry that calls C++ components); update `main/CMakeLists.txt` accordingly.

This is the "limited feature" trade: enough abstraction to make the event bus and drivers readable, without pulling in the parts of C++ that cost flash, RAM, or determinism.

---

## 5. Types and interfaces

```c
typedef enum {
    IRQ_BTN0,
    IRQ_BTN1,
    IRQ_BTN2,
    IRQ_IMU,      // BNO055 INT
    IRQ_HR,       // MAX30102 INT
    IRQ_COUNT
} irq_id_t;

typedef struct {
    irq_id_t id;
    uint8_t level;      // pin level at the edge / interrupt
} irq_evt_t;

typedef enum {
    IRQ_HANDLED,        // dispatcher may re-arm the pin
    IRQ_DEFERRED        // a worker will call irq_rearm() after clearing the source
} irq_result_t;

typedef irq_result_t (*irq_handler_t)(void *ctx, const irq_evt_t *ev);

typedef struct {
    irq_id_t id;
    gpio_num_t pin;
    gpio_int_type_t trigger;
    bool level_latched;     // sensor: mask in ISR, re-arm after source is cleared
    bool coalesce;          // sensor: one pending work item per source
    irq_handler_t handler;
    void *ctx;              // owned by the dispatcher/worker task
} irq_reg_t;

esp_err_t irq_init(void);
esp_err_t irq_register(const irq_reg_t *reg);
void irq_rearm(irq_id_t id);

// ISR-shared state, accessed through short critical sections.
static volatile uint32_t s_pending;     // coalescing: one pending event per source
static volatile uint32_t s_retry_mask;  // queue-full recovery for level sources
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

// Battery abstraction: returns 0..100, or -1 when unknown.
typedef struct {
    int (*read_percent)(void);
} battery_iface_t;
```

**Ownership:** `ctx` belongs to the task that runs the handler (normally `irq_task` or `sensor_task`). The ISR never reads or writes it. The registration table is immutable after `irq_init()`.

---

## 6. ISR rules

```c
static void IRAM_ATTR irq_trampoline(void *arg)
{
    const irq_reg_t *r = arg;
    BaseType_t hp = pdFALSE;

    if (r->level_latched) {
        gpio_intr_disable(r->pin);   // stop a level IRQ from re-firing
    }

    if (r->coalesce) {
        unsigned bit = 1u << r->id;
        if (pending_set_isr(bit)) {
            return;                  // already pending; worker will re-arm
        }
    }

    irq_evt_t ev = {
        .id = r->id,
        .level = (uint8_t)gpio_get_level(r->pin),
    };

    if (xQueueSendFromISR(s_irq_q, &ev, &hp) != pdTRUE) {
        if (r->coalesce) {
            pending_clear_isr(1u << r->id);
        }
        // Keep a level-latched pin masked; a retry timer re-arms it.
        // Do not re-enable a still-asserted level line in a tight loop.
        retry_set_isr(1u << r->id);
        // increment a drop counter; never log from the ISR
    }

    // Do not call portYIELD_FROM_ISR() from the GPIO ISR on this C3/IDF v6.1
    // build: it left the port spinning in vPortYield's crosscore wait loop.
    // The next 100 Hz tick schedules the dispatcher instead.
    (void)hp;
}
```

`pending_set_isr()`, `pending_clear_isr()`, and `retry_set_isr()` are short wrappers around `portENTER_CRITICAL_ISR(&s_mux)` / `portEXIT_CRITICAL_ISR(&s_mux)`. They are the implementation of the bitmask ops on the C3, which has no atomic extension.

Rules:

- `IRAM_ATTR` on the trampoline.
- Install the GPIO ISR service once with default flags: `gpio_install_isr_service(0)`. `ESP_INTR_FLAG_IRAM` is not needed because the ISR only touches a queue and ISR-visible words.
- Register each pin with `gpio_isr_handler_add(pin, irq_trampoline, &reg)`.
- `gpio_get_level()` is a register read and is safe in an ISR.
- Do **not** call `esp_timer_get_time()` in an ISR unless it is documented as IRAM-safe in the IDF version used. Stamp events in the dispatcher, or use `xTaskGetTickCountFromISR()`.
- Do **not** call `ESP_LOGI`, `malloc`, `free`, I2C, NVS, or any blocking API.
- `CONFIG_GPIO_CTRL_FUNC_IN_IRAM=y` is enabled in this project, so `gpio_intr_disable()` and `gpio_get_level()` are callable from the IRAM ISR even while the flash cache is disabled.
- If the queue is full, drop and count. For buttons, also set an overflow flag so the app can resync the button state. For level-latched sensors, leave the pin masked and set `s_retry_mask`; the dispatcher's 100 ms idle tick re-arms those sources after the queue drains. Never re-enable a still-asserted level line in a tight loop.

---

## 7. Dispatcher

```c
static void irq_task(void *arg)
{
    irq_evt_t ev;
    for (;;) {
        // 100 ms idle timeout drives retry-mask housekeeping and stats.
        if (xQueueReceive(s_irq_q, &ev, pdMS_TO_TICKS(kIrqIdleTickMs)) != pdTRUE) {
            irq_tick_idle();
            continue;
        }

        const irq_reg_t *r = &s_regs[ev.id];

        if (r->coalesce) {
            pending_clear(1u << ev.id);
        }

        irq_result_t res = r->handler(r->ctx, &ev);

        if (r->level_latched && res == IRQ_HANDLED) {
            gpio_intr_enable(r->pin);
        }
        // IRQ_DEFERRED: the worker calls irq_rearm() after clearing the source.

        if (r->coalesce && pending_test(1u << ev.id)) {
            irq_evt_t again = {
                .id = ev.id,
                .level = (uint8_t)gpio_get_level(r->pin),
            };
            xQueueSend(s_irq_q, &again, 0);
        }
    }
}
```

Re-arm:

```c
void irq_rearm(irq_id_t id)
{
    const irq_reg_t *r = &s_regs[id];

    if (r->coalesce) {
        pending_clear(1u << id);
    }
    if (r->level_latched) {
        gpio_intr_enable(r->pin);
    }
}
```

`pending_clear()`, `pending_test()`, and `pending_set_isr()` are the task/ISR wrappers around the shared bitmask and `s_mux`; keep the critical sections to a few instructions.

Handler contract:

- Runs in `irq_task` or a worker task, never in the ISR.
- Must not block, sleep, or wait on a mutex.
- Must not perform network or flash I/O.
- A short I2C transaction is acceptable only if the handler is allowed to own the bus. In this design, sensors are deferred to `sensor_task`; `irq_task` never touches I2C.
- If it returns `IRQ_DEFERRED`, the worker is responsible for clearing the hardware source and calling `irq_rearm()`.

---

## 8. Per-source behavior

| Source | Electrical | Trigger | Coalesce | Mask / re-arm | Handler |
| --- | --- | --- | --- | --- | --- |
| Buttons 0–2 | External pull-down, active-high | `GPIO_INTR_ANYEDGE` | No | No | Debounce FSM in `irq_task` |
| MAX30102 INT | Open-drain, active-low | Low level | Yes | Yes | Notify `sensor_task`; it reads status/FIFO, clears, re-arms |
| BNO055 INT | Push-pull, active-high | High level | Yes | Yes | Notify `sensor_task`; it reads INT status/data, clears, re-arms |

### 8.1 Buttons

- External pull-down; pressed = high.
- **Edge IRQ is active:** `GPIO_INTR_ANYEDGE` on GPIO5/6/7, registered with `IrqBus`.
- `ButtonManager::onEdge()` captures the level in `irq_task`; `app_task` calls `tick()` every ~10 ms only to advance the 25 ms debounce and 900 ms long-press timers. It does not read the pins in IRQ mode.
- Emit app-level events: `APP_BTN_DOWN`, `APP_BTN_UP`, `APP_BTN_LONG`.
- RPE follows Product Design §4.6 and Data Protocol v3: a button press logs an `activity.rpe` value on the 1–10 scale. The event layer emits `APP_BTN_*`; the RPE value-selection state machine belongs to the app layer.

### 8.2 MAX30102

> **Bring-up:** the INT is registered (`GPIO_INTR_NEGEDGE`, `A_FULL_EN | PPG_RDY_EN`, `FIFO_A_FULL=8`) and verified at ~25 Hz. `A_FULL` did not assert on this part even with 13 samples queued; `PPG_RDY` does, so it is the wake source. Add a 10 kΩ pull-up to 3V3 if the module does not have one.

- INT is open-drain, active-low. Add a 10 kΩ pull-up to 3V3.
- Use low-level trigger with coalescing and mask/re-arm.
- `irq_task` handler: notify `sensor_task` and return `IRQ_DEFERRED`.
- `sensor_task`: read the interrupt status register, drain the FIFO, clear the interrupt, then call `irq_rearm(IRQ_HR)`.
- Configure the FIFO almost-full interrupt rather than a per-sample interrupt where possible.
- If you use an edge trigger instead: drain the FIFO completely before returning; a latched low line can otherwise hide later edges.

### 8.3 BNO055 (config-driven)

> **Bring-up:** the INT is registered (`GPIO_INTR_POSEDGE`, `RST_INT` pulse after `INT_STA`). This module reports SW 3.8, so the driver enables **any-motion** (`INT_EN=INT_MSK=0x40`, `ACC_AM_THRES=0x14`, `ACC_INT_SETTINGS=0x1D`) instead of `ACC_BSX_DRDY`. Verified on-target while moving. IMU data is still read on a 25 Hz fallback; a 3.14+ module switches to data-ready automatically.

The IRQ core is sensor-agnostic. The BNO055 driver supplies an `irq_reg_t` and a config struct; nothing in the dispatcher knows it is a BNO055.

Default configuration:

- INT is push-pull, active-high and latched.
- Edge trigger: `trigger = GPIO_INTR_POSEDGE`, `level_latched = false`, `coalesce = true`. The latched pin is released with `RST_INT` after `INT_STA` is read, so the next event produces a fresh rising edge.
- `irq_task` handler: notify `sensor_task` and return `IRQ_DEFERRED`.
- `sensor_task`: read the interrupt status register, read the sample, clear the interrupt (including `RST_INT`), then call `irq_rearm(IRQ_IMU)`.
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

- `sensor_task` is the sole I2C owner. It reads BNO055 and MAX30102, clears their interrupts, re-arms the pins, and writes the OLED.
- Samples are pushed into a single-producer/single-consumer ring buffer. The producer is the sensor read; the consumer is the window aggregator.
- Window length: 5 s default. Align `ts` to multiples of `dur` using the synced clock.
- Frame fields follow `Server Client Data Protocol` §2 and the v3 delta (`battery`, `activity.rpe`).
- Buffer frames in a compact struct, not JSON. A 20–24 byte struct × 720 frames is ~15–17 KB; JSON would be ~180 KB.
- Serialize to JSON only when uploading.
- Reboot persistence is an open decision. A RAM-only ring buffer loses unacked frames on reboot; use LittleFS/NVS if the product requirement is in scope.

---

## 10. Battery abstraction

The prototype runs from a power bank with no fuel gauge, so battery reporting is behind a small interface rather than hardcoded.

```c
// Returns 0..100, or -1 when the state of charge is unknown.
typedef struct {
    int (*read_percent)(void);
} battery_iface_t;
```

- **Default implementation:** `battery_unknown()` returns `-1`. The frame omits `battery`, which the protocol explicitly allows. The dashboard shows no battery value rather than a fake 0%.
- **Optional implementations:** an ADC divider on the 5 V rail (coarse presence/voltage only) or an INA219 on I2C (voltage + current). Neither is required for v1.
- The read runs in `sensor_task` (or a small power task), not in an ISR. Cache the last value and attach it to the next frame.
- When a value is known, `battery_low` means `<= 20` and is a badge/flag only; it is not part of the attention score (per `Server Backend Design` §2).
- The cue engine may show a low-battery cue only when the value is known.
- A power bank's voltage is flat until cutoff, so an ADC divider is a poor state-of-charge estimate. Treat it as "present/unknown" unless an INA219 is added.

---

## 11. Cue engine

- Non-blocking pattern player, driven by `esp_timer` or a tick in `irq_task`.
- Patterns are arrays of steps: LED mask, buzzer on/off, duration.
- Cue kinds: `over_zone`, `assignment`, `ease_off`, plus local low-battery.
- Priority: over-zone / ease-off > assignment > low battery.
- A higher-priority cue preempts; a lower-priority cue is queued or dropped according to policy.
- No `vTaskDelay` inside a handler. The pattern engine advances on timer ticks.
- LEDs are active-low (LED1 on GPIO2, LED2 on GPIO3). The buzzer may be active or passive; use LEDC for a passive buzzer.
- The OLED is an **SSD1306** at `0x3C` or `0x3D` on the shared I2C bus. Text updates are sent to `sensor_task` through `i2c_q`; never write I2C from `irq_task`.

---

## 12. Concurrency and memory rules

- No shared mutable data between an ISR and a task. The event queue is the only ISR output.
- No FreeRTOS mutex in an ISR. Use a short `portENTER_CRITICAL_ISR` section. The C3 has no atomic extension; `std::atomic` is not guaranteed lock-free and is avoided in ISR paths.
- The registration table is immutable after init. If runtime registration is ever added, disable interrupts around the table update.
- `ctx` is task-owned. Document which task owns each context.
- Queue items are plain old data. Never queue a pointer to stack memory.
- No `malloc`/`free` in an ISR. Allocate contexts at init and never free them.
- Keep all ISR-visible data in internal RAM. The C3 has no PSRAM, but avoid external-memory assumptions in shared code.
- Keep handlers short. If a handler needs more than a few hundred microseconds, move the work to a worker.
- C++ objects follow the same ownership rules. No virtual calls, exceptions, or RTTI in an ISR or per-sample path.
- Watchdog: subscribe `irq_task` and `sensor_task` to the task watchdog; feed only from the main loop, not from a stuck handler.

---

## 13. Failure handling

| Situation | Behaviour |
| --- | --- |
| `irq_q` full | Drop the event, increment a counter, and set `s_retry_mask`. Level-latched sensors stay masked and are re-armed by the retry timer. For buttons, set an overflow flag and resync button state in the app. |
| Sensor ISR storm | Coalescing plus mask/re-arm limits the queue to one pending item. If the line is still asserted after re-arm, the handler retries. |
| I2C read failure | Log in `sensor_task`, do not block, re-arm the sensor, and retry on the next interrupt. |
| I2C bus stuck | Reset the bus / re-init the driver after a timeout. Do not spin in an ISR. |
| SSD1306 not responding | Continue without the display; log once, do not block the sensor path. |
| Button bounce | Debounce in `irq_task`; never in the ISR. |
| Battery read failure | Treat as unknown (`-1`), omit `battery`, never report a fake 0%. |
| Power bank auto-off | Keep a minimum load or use an always-on mode; test the actual bank. |
| Brownout | Treat as a reboot; rely on `boot_id` and the server's dedupe key. |

---

## 14. Testing

**Host tests**

- Compile the IRQ bus and handlers with a fake platform.
- Inject `irq_evt_t` sequences: bounce, press/release, long press, sensor ready while a handler is running.
- Assert app events and state transitions.
- Test queue-full and pending-bit behaviour.
- Test `battery_unknown()` and a fake battery returning 0–100.

**On-target tests**

- Toggle each button and verify debounce, short press, long press.
- Drive each sensor INT and verify mask → read/clear → re-arm with a logic analyzer.
- Stress: 100 Hz IMU INT plus button presses; confirm no queue overflow and no lost button edges.
- Verify the I2C bus with the SSD1306 active.
- Verify the C3 boots with the final wiring (strapping pins high).
- Run a 2-hour session on the power bank; confirm no auto-off and acceptable temperature.

**Integration**

- Fake device/server: frames, acks, resume, commands (`set_zone`, `set_exercise`, `cue`), `command_ack`.
- Over-zone cue path: frame with `zone=above` → server `cue` → LED/buzzer.
- RPE press → `activity.rpe` in the next frame.
- Frame with known `battery` → low-battery badge; frame without `battery` → no badge.

---

## 15. Decisions

### 15.1 Resolved

| Topic | Decision |
| --- | --- |
| RPE | Defined by `Product Design` §4.6 and `Data Protocol v3`: a button press logs `activity.rpe` on the 1–10 scale. The event layer emits `APP_BTN_*`; the app layer owns the value-selection UI. |
| BNO055 | Config-driven. `adithya-187326/bno055` v1.0.1 (MIT) for init/read; INT configured directly on page 1 (`INT_EN`/`INT_MSK`, data-ready bit) while in `CONFIG_MODE`, then NDOF. |
| MAX30102 | In-tree register driver (based on Espressif's `esp-health` example): SpO2 mode, 400 sps, 4-sample average (~100 Hz), A_FULL interrupt at 15. |
| Sensor I2C | Deferred: `IRQ_DEFERRED` → `sensor_task` reads/clears/re-arms. `irq_task` never touches I2C. |
| HR algorithm | `espressif/esp_health` v0.1.0, fed with the red PPG stream; a 10 s sliding window is processed once per second. |
| Battery | Basic `battery_iface_t`; default returns unknown and the frame omits `battery`. ADC/INA219 is optional later. |
| GPIO8 LED | Kept. The onboard LED may flicker with I2C traffic; accepted. |
| LED polarity | **Active-high** on the working hardware (GPIO → resistor → LED → GND). |
| Buzzer | **Passive piezo** on GPIO4, driven by LEDC at 2.7 kHz. |
| Console / logging | USB Serial/JTAG primary (`CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG=y`, UART console disabled). Logging via `ESP_LOG*`; no logging in ISRs. |
| OLED / UI | SSD1306 128×64 on I2C (`0x3C`) via the ESP-IDF `esp_lcd` panel driver; **LVGL 9.2** renders the mode screens. Panel is mirrored 180°, and the label uses the native 1-bit **UNSCII 8** font (Montserrat disabled) for crisp text. |
| Bring-up I/O | Buttons, MAX30102 `PPG_RDY`, and BNO055 any-motion use edge IRQs (all verified). IMU data is polled at 25 Hz because this module reports SW 3.8 (no data-ready INT). |
| Font | Public-domain `font8x8_basic` (Daniel Hepper) in `drivers/font8x8_basic.hpp`. |
| IRQ safety | C3 has no atomic extension; ISR bitmasks use short `portENTER_CRITICAL_ISR` sections, not `std::atomic`. `CONFIG_GPIO_CTRL_FUNC_IN_IRAM=y` so `gpio_intr_disable()`/`gpio_get_level()` are ISR-safe. |
| Language | C++17/20 subset with `-fno-exceptions -fno-rtti`; zero/low-cost abstraction only. |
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

---

## 16. Firmware implementation map

| Path | Responsibility |
| --- | --- |
| `main/app_main.cpp` | Boot order, task creation, wiring of the drivers. |
| `main/config/band_config.hpp` | Pin map and constants. |
| `main/irq/irq.hpp/.cpp` | Registration table, ISR trampoline, coalescing, mask/re-arm, dispatcher. |
| `main/irq/app_event.hpp/.cpp` | Button/application event queue. |
| `main/drivers/button.cpp` | Active-high buttons, debounce, short/long press. |
| `main/drivers/led.cpp` | Active-low LED1/LED2. |
| `main/drivers/buzzer.cpp` | Active or LEDC passive buzzer. |
| `main/drivers/cue.cpp` | Non-blocking LED/buzzer cue patterns. |
| `main/drivers/i2c_bus.cpp` | IDF v6 I2C master wrapper; single-owner bus. |
| `main/drivers/bno055.cpp` | BNO055 reset, NDOF config, INT config, sample read. |
| `main/drivers/max30102.cpp` | MAX30102 reset/FIFO/SpO2 config, FIFO drain. |
| `main/drivers/ssd1306.cpp` | `esp_lcd` SSD1306 panel + raw text helpers. |
| `main/drivers/display_ui.cpp` | LVGL 9.2 display, I1 flush, label screens. |
| `main/drivers/heart_rate.cpp` | `esp_health` HR algorithm wrapper. |
| `main/drivers/battery.hpp` | Battery abstraction; unknown default. |
| `main/app/band_ui.hpp` | Shared mode/pattern state between app and sensor tasks. |
| `main/app/sensor_hub.cpp` | Sensor task: polled reads, HR processing, LVGL updates. |
| `main/app/band_app.cpp` | App task: polled buttons, mode switching, RPE hook, cue tick. |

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

Build and flash:

```bash
idf-activate
idf.py build
idf.py -p /dev/cu.usbmodem* flash monitor
```

The first build resolves the component-manager dependencies into
`managed_components/` (gitignored); `main/idf_component.yml` and
`dependencies.lock` are the committed inputs.

---

## 17. References

- `../../azrust/docs/Product Design.md` §4.6 (RPE), §6 (measurement), §8 (hardware), §4.10 (exceptions).
- `../../azrust/docs/Server Client Data Protocol.md` §2 (frames), §3 (messages), §5 (BLE), §6 (delivery), §7 (validation).
- `../../azrust/docs/Data Protocol v3 Delta.md` — `battery`, `activity.rpe`.
- `../../azrust/docs/Server API Specification.md` §1–2 — device upload and commands.
- ESP32-C3 datasheet — strapping pins, power-up glitches, GPIO restrictions.
- ESP32-C3 Super Mini pinout — GPIO8 LED, GPIO9 BOOT, native USB.
- SSD1306 datasheet — I2C address, 128×64/128×32 variants.
- ESP-IDF build system — C++ support and component registration.
