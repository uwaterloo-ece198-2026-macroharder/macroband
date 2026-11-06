#pragma once

#include <sys/time.h>

#include <cstdint>

#include "app/time_base.hpp"
#include "esp_err.h"
#include "esp_event_base.h"
#include "esp_wifi_types.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"

namespace band {

// Owns the Wi-Fi station. Nothing else in the firmware calls esp_wifi,
// esp_http_client, or blocks on a socket: the sensor path and the UI must keep
// running whether or not the venue network works.
//
// Boot order: init() (NVS, netif, Wi-Fi in STA mode) runs from app_main;
// start() creates net_task, which owns connect/backoff and time sync.
class NetTask {
public:
    esp_err_t init(TimeBase &time, bool enabled = true);
    esp_err_t start();

    bool connected() const { return connected_; }
    bool enabled() const { return enabled_; }

private:
    // The event task owns the Wi-Fi event payload, so it copies what net_task
    // needs into the queue and mutates nothing itself.
    enum class EventKind : uint8_t {
        Connected = 0,
        Disconnected,
        SntpSynced,
    };

    struct Event {
        EventKind kind = EventKind::Connected;
        uint8_t reason = 0;  // wifi_err_reason_t on Disconnected
    };

    static void taskEntry(void *arg);
    static void eventHandler(void *arg, esp_event_base_t base, int32_t id, void *data);
    static void sntpSyncCallback(struct timeval *tv);

    void run();
    void onConnected();
    void onDisconnected(wifi_err_reason_t reason);
    void maybeConnect(uint32_t now_ms);
    void maybeSyncTime(uint32_t now_ms);
    bool syncTimeFromServer();
    esp_err_t configureEnterprise();
    void startSntp(bool no_server_url);

    TimeBase *time_ = nullptr;
    QueueHandle_t events_ = nullptr;
    TaskHandle_t task_ = nullptr;
    volatile bool connected_ = false;
    bool enabled_ = false;
    bool started_ = false;
    bool sntp_running_ = false;
    bool server_synced_ = false;
    uint32_t backoff_ms_ = 0;
    uint32_t next_connect_ms_ = 0;
    uint32_t next_sync_ms_ = 0;
    uint32_t failed_syncs_ = 0;
    uint32_t last_status_log_ms_ = 0;
};

}  // namespace band
