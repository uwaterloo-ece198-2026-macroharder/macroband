#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

#include "driver/gpio.h"
#include "esp_attr.h"
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"

namespace band {

enum class IrqId : uint8_t {
    Button0 = 0,
    Button1,
    Button2,
    Imu,
    Hr,
    Count,
};

inline constexpr size_t kIrqCount = static_cast<size_t>(IrqId::Count);
inline constexpr uint32_t kIrqQueueDepth = 32;

struct IrqEvent {
    IrqId id;
    uint8_t level;
};

struct IrqStats {
    uint32_t isr_count;
    uint32_t dispatch_count;
    uint32_t queue_drop_count;
    uint32_t retry_count;
};

enum class IrqResult : uint8_t {
    Handled,
    Deferred,
};

using IrqHandler = IrqResult (*)(void *ctx, const IrqEvent &ev);

struct IrqRegistration {
    IrqId id;
    gpio_num_t pin;
    gpio_int_type_t trigger;
    bool level_latched;
    bool coalesce;
    IrqHandler handler;
    void *ctx;
};

// Deferred-interrupt bus. The ISR only captures the source/pin level and posts
// an event. The dispatcher task runs handlers; context is task-owned.
class IrqBus {
public:
    static IrqBus &instance();

    esp_err_t init(size_t queue_depth = kIrqQueueDepth);
    esp_err_t add(const IrqRegistration &reg);
    esp_err_t startTask(UBaseType_t priority = 5, uint32_t stack_bytes = 4096);

    // Task-context post (timers, network callbacks, tests).
    esp_err_t post(const IrqEvent &ev);

    // Called by a deferred handler after it clears the hardware source.
    void rearm(IrqId id);

    IrqStats stats() const;

    using IdleHook = void (*)(void *ctx);
    void setIdleHook(IdleHook hook, void *ctx);

    // Exposed for the ISR trampoline. Defined with IRAM_ATTR in irq.cpp.
    void onIsr(void *arg);

private:
    IrqBus() = default;

    static void taskEntry(void *arg);
    void dispatch(const IrqEvent &ev);
    void tickIdle();
    bool validId(IrqId id) const;

    // ISR-side helpers. On the single-core C3 an ISR cannot preempt a task
    // critical section, and all task-side updates below are inside one, so
    // these are plain read-modify-writes. No FreeRTOS critical section runs
    // from the ISR (that path shares the port's nesting counter with tasks).
    bool pendingSetIsr(uint32_t bit);
    void pendingClearIsr(uint32_t bit);
    void retrySetIsr(uint32_t bit);
    // Task-side helpers.
    bool pendingTest(uint32_t bit);
    void pendingClear(uint32_t bit);
    void retrySet(uint32_t bits);
    uint32_t retryTake();
    void retryRestore(uint32_t bits);
    void logStats();

    std::array<IrqRegistration, kIrqCount> regs_{};
    std::array<bool, kIrqCount> registered_{};
    QueueHandle_t queue_ = nullptr;
    TaskHandle_t task_ = nullptr;
    portMUX_TYPE mux_ = portMUX_INITIALIZER_UNLOCKED;
    volatile uint32_t pending_ = 0;
    volatile uint32_t retry_mask_ = 0;
    volatile uint32_t isr_count_ = 0;
    volatile uint32_t dispatch_count_ = 0;
    volatile uint32_t queue_drop_count_ = 0;
    volatile uint32_t retry_count_ = 0;
    uint32_t last_stats_log_ms_ = 0;
    IdleHook idle_hook_ = nullptr;
    void *idle_ctx_ = nullptr;
    bool initialized_ = false;
};

}  // namespace band
