#include "irq/irq.hpp"

#include <algorithm>

#include "config/band_config.hpp"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/task.h"

namespace band {
namespace {

constexpr const char *TAG = "IRQ";
IrqBus *s_active_bus = nullptr;

uint32_t nowMs()
{
    return static_cast<uint32_t>(esp_timer_get_time() / 1000);
}

void IRAM_ATTR irqTrampoline(void *arg)
{
    if (s_active_bus != nullptr) {
        s_active_bus->onIsr(arg);
    }
}

}  // namespace

IrqBus &IrqBus::instance()
{
    static IrqBus bus;
    return bus;
}

bool IrqBus::validId(IrqId id) const
{
    return static_cast<size_t>(id) < kIrqCount;
}

esp_err_t IrqBus::init(size_t queue_depth)
{
    if (initialized_) {
        return ESP_OK;
    }

    queue_ = xQueueCreate(queue_depth, sizeof(IrqEvent));
    if (queue_ == nullptr) {
        return ESP_ERR_NO_MEM;
    }

    // Keep the GPIO ISR at the default priority (level 1, the same level as
    // the C3 crosscore yield interrupt). ESP_INTR_FLAG_IRAM raises the
    // interrupt threshold and is not needed: the ISR only touches a queue and
    // plain ISR-visible words.
    esp_err_t err = gpio_install_isr_service(0);
    if (err == ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "GPIO ISR service already installed");
        err = ESP_OK;
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "gpio_install_isr_service: %s", esp_err_to_name(err));
        vQueueDelete(queue_);
        queue_ = nullptr;
        return err;
    }

    s_active_bus = this;
    initialized_ = true;
    ESP_LOGI(TAG, "IRQ bus initialized (queue=%u, idle=%lu ms/%lu ticks)",
             static_cast<unsigned>(queue_depth),
             static_cast<unsigned long>(kIrqIdleTickMs),
             static_cast<unsigned long>(pdMS_TO_TICKS(kIrqIdleTickMs)));
    return ESP_OK;
}

esp_err_t IrqBus::add(const IrqRegistration &reg)
{
    if (!initialized_ || queue_ == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!validId(reg.id)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (reg.handler == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }

    const size_t idx = static_cast<size_t>(reg.id);
    if (registered_[idx]) {
        return ESP_ERR_INVALID_STATE;
    }

    regs_[idx] = reg;

    esp_err_t err = gpio_set_intr_type(reg.pin, reg.trigger);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "gpio_set_intr_type(%d): %s", static_cast<int>(reg.pin), esp_err_to_name(err));
        return err;
    }

    err = gpio_isr_handler_add(reg.pin, irqTrampoline, &regs_[idx]);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "gpio_isr_handler_add(%d): %s", static_cast<int>(reg.pin), esp_err_to_name(err));
        return err;
    }

    registered_[idx] = true;
    gpio_intr_enable(reg.pin);
    ESP_LOGI(TAG, "registered pin %d as irq %u (level=%d coalesce=%d)",
             static_cast<int>(reg.pin), static_cast<unsigned>(reg.id),
             reg.level_latched ? 1 : 0, reg.coalesce ? 1 : 0);
    return ESP_OK;
}

esp_err_t IrqBus::startTask(UBaseType_t priority, uint32_t stack_bytes)
{
    if (!initialized_ || queue_ == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }
    if (task_ != nullptr) {
        return ESP_OK;
    }

    BaseType_t ok = xTaskCreate(taskEntry, "irq_task", stack_bytes, this, priority, &task_);
    if (ok != pdPASS) {
        task_ = nullptr;
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "dispatcher task started (priority=%u stack=%lu)",
             static_cast<unsigned>(priority), static_cast<unsigned long>(stack_bytes));
    return ESP_OK;
}

esp_err_t IrqBus::post(const IrqEvent &ev)
{
    if (!initialized_ || queue_ == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }
    return xQueueSend(queue_, &ev, 0) == pdTRUE ? ESP_OK : ESP_ERR_TIMEOUT;
}

void IRAM_ATTR IrqBus::onIsr(void *arg)
{
    auto *reg = static_cast<const IrqRegistration *>(arg);
    const uint32_t bit = 1u << static_cast<uint32_t>(reg->id);
    BaseType_t higher_priority_task_woken = pdFALSE;

    isr_count_ = isr_count_ + 1;

    if (reg->level_latched) {
        gpio_intr_disable(reg->pin);
    }

    if (reg->coalesce) {
        if (pendingSetIsr(bit)) {
            // Already pending. The dispatcher/worker will re-arm the pin.
            return;
        }
    }

    IrqEvent ev{reg->id, static_cast<uint8_t>(gpio_get_level(reg->pin))};
    if (xQueueSendFromISR(queue_, &ev, &higher_priority_task_woken) != pdTRUE) {
        if (reg->coalesce) {
            pendingClearIsr(bit);
        }
        // Keep a level-latched pin masked; tickIdle() retries when the queue drains.
        retrySetIsr(bit);
        queue_drop_count_ = queue_drop_count_ + 1;
    }

    // Deliberately no portYIELD_FROM_ISR(). On this C3/IDF v6.1 build a
    // yield requested from the GPIO ISR left the RISC-V port spinning in
    // vPortYield's crosscore wait loop. The dispatcher is woken by the next
    // 100 Hz tick instead; that is well inside the 25 ms debounce budget.
    (void)higher_priority_task_woken;
}

void IrqBus::taskEntry(void *arg)
{
    auto *self = static_cast<IrqBus *>(arg);
    IrqEvent ev;

    for (;;) {
        // Block with a long timeout: events wake the task immediately, and the
        // timeout only drives the idle hook, retry-mask housekeeping, and stats.
        if (xQueueReceive(self->queue_, &ev, pdMS_TO_TICKS(kIrqIdleTickMs)) == pdTRUE) {
            self->dispatch(ev);
        }
        self->tickIdle();
    }
}

void IrqBus::dispatch(const IrqEvent &ev)
{
    if (!validId(ev.id)) {
        return;
    }

    const size_t idx = static_cast<size_t>(ev.id);
    if (!registered_[idx]) {
        return;
    }

    const IrqRegistration &reg = regs_[idx];
    const uint32_t bit = 1u << static_cast<uint32_t>(ev.id);

    if (reg.coalesce) {
        pendingClear(bit);
    }

    IrqResult result = reg.handler(reg.ctx, ev);
    dispatch_count_ = dispatch_count_ + 1;

    if (reg.level_latched && result == IrqResult::Handled) {
        gpio_intr_enable(reg.pin);
    }

    if (reg.coalesce && pendingTest(bit)) {
        IrqEvent again{ev.id, static_cast<uint8_t>(gpio_get_level(reg.pin))};
        if (xQueueSend(queue_, &again, 0) != pdTRUE) {
            retrySet(bit);
            queue_drop_count_ = queue_drop_count_ + 1;
        }
    }
}

void IrqBus::tickIdle()
{
    uint32_t retry = retryTake();
    if (retry != 0) {
        if (uxQueueSpacesAvailable(queue_) > 0) {
            retry_count_ = retry_count_ + 1;
            for (size_t i = 0; i < kIrqCount; ++i) {
                if ((retry & (1u << i)) != 0) {
                    rearm(static_cast<IrqId>(i));
                }
            }
        } else {
            retryRestore(retry);
        }
    }

    if (idle_hook_ != nullptr) {
        idle_hook_(idle_ctx_);
    }

    logStats();
}

void IrqBus::logStats()
{
    if (kIrqStatsLogMs == 0) {
        return;
    }
    const uint32_t now = nowMs();
    if (now - last_stats_log_ms_ < kIrqStatsLogMs) {
        return;
    }
    last_stats_log_ms_ = now;
    ESP_LOGI(TAG, "isr=%lu dispatch=%lu drop=%lu retry=%lu pending=0x%02lx",
             static_cast<unsigned long>(isr_count_),
             static_cast<unsigned long>(dispatch_count_),
             static_cast<unsigned long>(queue_drop_count_),
             static_cast<unsigned long>(retry_count_),
             static_cast<unsigned long>(pending_));
}

IrqStats IrqBus::stats() const
{
    return IrqStats{isr_count_, dispatch_count_, queue_drop_count_, retry_count_};
}

void IrqBus::rearm(IrqId id)
{
    if (!validId(id)) {
        return;
    }
    const size_t idx = static_cast<size_t>(id);
    if (!registered_[idx]) {
        return;
    }

    const IrqRegistration &reg = regs_[idx];
    if (reg.coalesce) {
        pendingClear(1u << idx);
    }
    if (reg.level_latched) {
        gpio_intr_enable(reg.pin);
    }
}

bool IRAM_ATTR IrqBus::pendingSetIsr(uint32_t bit)
{
    const bool already_set = (pending_ & bit) != 0;
    pending_ = pending_ | bit;
    return already_set;
}

void IRAM_ATTR IrqBus::pendingClearIsr(uint32_t bit)
{
    pending_ = pending_ & ~bit;
}

void IRAM_ATTR IrqBus::retrySetIsr(uint32_t bit)
{
    retry_mask_ = retry_mask_ | bit;
}

bool IrqBus::pendingTest(uint32_t bit)
{
    portENTER_CRITICAL(&mux_);
    const bool set = (pending_ & bit) != 0;
    portEXIT_CRITICAL(&mux_);
    return set;
}

void IrqBus::pendingClear(uint32_t bit)
{
    portENTER_CRITICAL(&mux_);
    pending_ = pending_ & ~bit;
    portEXIT_CRITICAL(&mux_);
}

void IrqBus::retrySet(uint32_t bits)
{
    portENTER_CRITICAL(&mux_);
    retry_mask_ = retry_mask_ | bits;
    portEXIT_CRITICAL(&mux_);
}

uint32_t IrqBus::retryTake()
{
    portENTER_CRITICAL(&mux_);
    const uint32_t bits = retry_mask_;
    retry_mask_ = 0;
    portEXIT_CRITICAL(&mux_);
    return bits;
}

void IrqBus::retryRestore(uint32_t bits)
{
    portENTER_CRITICAL(&mux_);
    retry_mask_ = retry_mask_ | bits;
    portEXIT_CRITICAL(&mux_);
}

void IrqBus::setIdleHook(IdleHook hook, void *ctx)
{
    idle_hook_ = hook;
    idle_ctx_ = ctx;
}

}  // namespace band
