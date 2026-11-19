#include "app/net_task.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "app/ble_service.hpp"
#include "app/time_zone.hpp"
#include "app/ui_status.hpp"
#include "config/net_config.hpp"
#include "cJSON.h"
#include "esp_eap_client.h"
#include "esp_event.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_sntp.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "nvs_flash.h"

namespace band {
namespace {

constexpr const char *TAG = "NET";

// esp_sntp's notification callback takes no context, so the single instance is
// registered here; the callback only posts an event.
NetTask *g_instance = nullptr;

uint32_t nowMs()
{
    return static_cast<uint32_t>(TimeBase::monoUs() / 1000);
}

const char *authModeName(wifi_auth_mode_t mode)
{
    switch (mode) {
        case WIFI_AUTH_OPEN: return "open";
        case WIFI_AUTH_WPA2_PSK: return "wpa2-psk";
        case WIFI_AUTH_WPA_WPA2_PSK: return "wpa/wpa2-psk";
        case WIFI_AUTH_WPA2_WPA3_PSK: return "wpa2/wpa3-psk";
        case WIFI_AUTH_ENTERPRISE: return "wpa2-enterprise";
        case WIFI_AUTH_WPA3_PSK: return "wpa3-sae";
        case WIFI_AUTH_OWE: return "owe";
        default: return "other";
    }
}

// The Super Mini's regulator droops under the chip's default ~20 dBm bursts:
// the AP never hears the auth frame and the station reports reason 2
// (AUTH_EXPIRE), even for an open network. See kWifiMaxTxPowerQdbm.
void applyTxPowerLimit()
{
    if (net_cfg::kWifiMaxTxPowerQdbm <= 0) {
        return;
    }
    const esp_err_t err = esp_wifi_set_max_tx_power(net_cfg::kWifiMaxTxPowerQdbm);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "tx power: %s", esp_err_to_name(err));
    }
}

const char *reasonName(uint8_t reason)
{
    switch (reason) {
        case WIFI_REASON_AUTH_EXPIRE: return "AUTH_EXPIRE";
        case WIFI_REASON_ASSOC_FAIL: return "ASSOC_FAIL";
        case WIFI_REASON_AUTH_FAIL: return "AUTH_FAIL";
        case WIFI_REASON_HANDSHAKE_TIMEOUT: return "HANDSHAKE_TIMEOUT";
        case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT: return "4WAY_HANDSHAKE_TIMEOUT";
        case WIFI_REASON_NO_AP_FOUND: return "NO_AP_FOUND";
        case WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY:
            return "NO_AP_INCOMPATIBLE_SECURITY";
        case WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD: return "NO_AP_IN_AUTHMODE_THRESHOLD";
        case WIFI_REASON_NO_AP_FOUND_IN_RSSI_THRESHOLD: return "NO_AP_IN_RSSI_THRESHOLD";
        case WIFI_REASON_BEACON_TIMEOUT: return "BEACON_TIMEOUT";
        case WIFI_REASON_CONNECTION_FAIL: return "CONNECTION_FAIL";
        default: return "other";
    }
}

}  // namespace

esp_err_t NetTask::init(TimeBase &time, bool enabled)
{
    time_ = &time;
    enabled_ = enabled;
    g_instance = this;

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "NVS needs a format: %s", esp_err_to_name(err));
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs init: %s", esp_err_to_name(err));
        enabled_ = false;
        return err;
    }

    events_ = xQueueCreate(8, sizeof(Event));
    if (events_ == nullptr) {
        ESP_LOGE(TAG, "event queue: no memory");
        enabled_ = false;
        return ESP_ERR_NO_MEM;
    }

    if (!enabled_) {
        ESP_LOGW(TAG, "network disabled");
        return ESP_OK;
    }

    if (net_cfg::kWifiSsid[0] == '\0') {
        ESP_LOGW(TAG, "no Wi-Fi credentials (config/secrets.hpp); running offline");
        enabled_ = false;
        return ESP_OK;
    }

    err = esp_netif_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "netif init: %s", esp_err_to_name(err));
        enabled_ = false;
        return err;
    }

    // The default loop may already exist if something else created it.
    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "event loop: %s", esp_err_to_name(err));
        enabled_ = false;
        return err;
    }

    if (esp_netif_create_default_wifi_sta() == nullptr) {
        ESP_LOGE(TAG, "no default Wi-Fi STA netif");
        enabled_ = false;
        return ESP_FAIL;
    }

    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    err = esp_wifi_init(&init_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "wifi init: %s", esp_err_to_name(err));
        enabled_ = false;
        return err;
    }

    esp_err_t reg_err = esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, &NetTask::eventHandler, this, nullptr);
    if (reg_err == ESP_OK) {
        reg_err = esp_event_handler_instance_register(
            IP_EVENT, IP_EVENT_STA_GOT_IP, &NetTask::eventHandler, this, nullptr);
    }
    if (reg_err != ESP_OK) {
        ESP_LOGE(TAG, "event handler: %s", esp_err_to_name(reg_err));
        enabled_ = false;
        return reg_err;
    }

    // Credentials are compiled in; nothing is written to NVS.
    err = esp_wifi_set_storage(WIFI_STORAGE_RAM);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "wifi storage: %s", esp_err_to_name(err));
    }

    wifi_config_t wifi_cfg{};
    std::snprintf(reinterpret_cast<char *>(wifi_cfg.sta.ssid), sizeof(wifi_cfg.sta.ssid), "%s",
                  net_cfg::kWifiSsid);

    if (net_cfg::kEnterprise) {
        // 802.1X: no shared passphrase, and the AP reports WPA2-Enterprise.
        wifi_cfg.sta.threshold.authmode = WIFI_AUTH_WPA2_ENTERPRISE;
    } else if (net_cfg::kWifiPassword[0] == '\0') {
        // No passphrase means an open network (captive portals, a dev AP).
        wifi_cfg.sta.threshold.authmode = WIFI_AUTH_OPEN;
    } else {
        std::snprintf(reinterpret_cast<char *>(wifi_cfg.sta.password),
                      sizeof(wifi_cfg.sta.password), "%s", net_cfg::kWifiPassword);
        wifi_cfg.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
    }

    // PMF optional: capable for WPA3 APs, not required so WPA2-only APs still
    // associate.
    wifi_cfg.sta.pmf_cfg.capable = true;
    wifi_cfg.sta.pmf_cfg.required = false;
    // Accept both hunting-and-pecking and H2E: WPA3-SAE APs differ.
    wifi_cfg.sta.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;

    ESP_LOGI(TAG, "station: ssid=\"%s\" threshold>=%s", net_cfg::kWifiSsid,
             authModeName(static_cast<wifi_auth_mode_t>(wifi_cfg.sta.threshold.authmode)));

    err = esp_wifi_set_mode(WIFI_MODE_STA);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "wifi mode: %s", esp_err_to_name(err));
        enabled_ = false;
        return err;
    }

    err = esp_wifi_set_config(WIFI_IF_STA, &wifi_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "wifi config: %s", esp_err_to_name(err));
        enabled_ = false;
        return err;
    }

    // Must be between set_config() and start(), per the enterprise example.
    if (net_cfg::kEnterprise) {
        err = configureEnterprise();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "enterprise setup: %s", esp_err_to_name(err));
            enabled_ = false;
            return err;
        }
    }

    err = esp_wifi_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "wifi start: %s", esp_err_to_name(err));
        enabled_ = false;
        return err;
    }

    // Must be called after start(); also re-applied on every association below.
    applyTxPowerLimit();
    int8_t tx_quarter_dbm = 0;
    const esp_err_t tx_err = esp_wifi_get_max_tx_power(&tx_quarter_dbm);
    if (tx_err == ESP_OK) {
        ESP_LOGI(TAG, "tx power: %d.%02d dBm", tx_quarter_dbm / 4, (tx_quarter_dbm % 4) * 25);
    } else {
        ESP_LOGW(TAG, "tx power read: %s", esp_err_to_name(tx_err));
    }

    ESP_LOGI(TAG, "Wi-Fi station started");
    // Credentials accepted and the stack is up: working towards a link.
    uiStatusSetWifi(LinkState::Loading);
    return ESP_OK;
}

esp_err_t NetTask::configureEnterprise()
{
    const char *username = net_cfg::kEnterpriseUsername;
    const char *password = net_cfg::kEnterprisePassword;
    if (username[0] == '\0' || password[0] == '\0') {
        ESP_LOGE(TAG, "enterprise: set the username/password in config/secrets.hpp");
        return ESP_ERR_INVALID_STATE;
    }

    // The outer (anonymous) identity is what the AP sees; blank means "same as
    // the username", which is fine on networks that do not require anonymity.
    const char *identity =
        net_cfg::kEnterpriseIdentity[0] != '\0' ? net_cfg::kEnterpriseIdentity : username;

    esp_err_t err = ESP_OK;
    if (net_cfg::kEnterpriseMethod == net_cfg::EapMethod::TtlsPap) {
        err = esp_eap_client_set_eap_methods(ESP_EAP_TYPE_TTLS);
        if (err == ESP_OK) {
            err = esp_eap_client_set_ttls_phase2_method(ESP_EAP_TTLS_PHASE2_PAP);
        }
        ESP_LOGI(TAG, "enterprise auth: EAP-TTLS/PAP as \"%s\"", identity);
    } else {
        err = esp_eap_client_set_eap_methods(ESP_EAP_TYPE_PEAP);
        ESP_LOGI(TAG, "enterprise auth: PEAP/MSCHAPv2 as \"%s\"", identity);
    }
    if (err != ESP_OK) {
        return err;
    }

    err = esp_eap_client_set_identity(reinterpret_cast<const unsigned char *>(identity),
                                      static_cast<int>(strlen(identity)));
    if (err != ESP_OK) {
        return err;
    }
    err = esp_eap_client_set_username(reinterpret_cast<const unsigned char *>(username),
                                      static_cast<int>(strlen(username)));
    if (err != ESP_OK) {
        return err;
    }
    err = esp_eap_client_set_password(reinterpret_cast<const unsigned char *>(password),
                                      static_cast<int>(strlen(password)));
    if (err != ESP_OK) {
        return err;
    }

    if (net_cfg::kEnterpriseCaPem[0] != '\0') {
        // The API takes the length including the trailing NUL.
        err = esp_eap_client_set_ca_cert(
            reinterpret_cast<const unsigned char *>(net_cfg::kEnterpriseCaPem),
            static_cast<int>(strlen(net_cfg::kEnterpriseCaPem)) + 1);
        if (err != ESP_OK) {
            return err;
        }
        ESP_LOGI(TAG, "enterprise: RADIUS certificate checked against the configured CA");
    } else if (net_cfg::kEnterpriseUseDefaultBundle) {
        err = esp_eap_client_use_default_cert_bundle(true);
        if (err != ESP_OK) {
            return err;
        }
        ESP_LOGI(TAG, "enterprise: RADIUS certificate checked against the IDF CA bundle");
    } else {
        ESP_LOGW(TAG, "enterprise: no CA configured, RADIUS server identity is NOT verified");
    }

    // esp_eap_client_* only fills in the EAP client. Until this call the station
    // is still configured for PSK/open, so a WPA2-Enterprise AP is filtered out
    // as "incompatible security" (reason 210) even though the scan sees it.
    err = esp_wifi_sta_enterprise_enable();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "enterprise enable: %s", esp_err_to_name(err));
        return err;
    }

    ESP_LOGI(TAG, "enterprise: EAP enabled for the station");
    return ESP_OK;
}

esp_err_t NetTask::start()
{
    if (!enabled_) {
        return ESP_OK;
    }

    // Initialize task-read fields before creating the higher-priority net_task.
    started_ = true;
    next_connect_ms_ = nowMs() + net_cfg::kWifiBackoffMinMs;

    BaseType_t ok = xTaskCreate(taskEntry, "net_task", 6144, this, 4, &task_);
    if (ok != pdPASS) {
        task_ = nullptr;
        started_ = false;
        next_connect_ms_ = 0;
        ESP_LOGE(TAG, "net task: no memory");
        return ESP_ERR_NO_MEM;
    }

    return ESP_OK;
}

void NetTask::taskEntry(void *arg)
{
    static_cast<NetTask *>(arg)->run();
}

void NetTask::eventHandler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    auto *self = static_cast<NetTask *>(arg);
    if (self == nullptr || self->events_ == nullptr) {
        return;
    }

    Event event{};
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_CONNECTED) {
        auto *info = static_cast<wifi_event_sta_connected_t *>(data);
        if (info != nullptr) {
            ESP_LOGI(TAG, "associated: ssid=\"%.*s\" ch=%u auth=%s",
                     static_cast<int>(info->ssid_len),
                     reinterpret_cast<const char *>(info->ssid),
                     static_cast<unsigned>(info->channel), authModeName(info->authmode));
        }
        return;
    }

    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        auto *info = static_cast<wifi_event_sta_disconnected_t *>(data);
        event.kind = EventKind::Disconnected;
        if (info != nullptr) {
            event.reason = info->reason;
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        auto *got_ip = static_cast<ip_event_got_ip_t *>(data);
        if (got_ip != nullptr) {
            ESP_LOGI(TAG, "got ip " IPSTR, IP2STR(&got_ip->ip_info.ip));
        }
        event.kind = EventKind::Connected;
    } else {
        return;
    }

    if (xQueueSend(self->events_, &event, 0) != pdTRUE) {
        ESP_LOGW(TAG, "event queue full; dropping event");
    }
}

void NetTask::sntpSyncCallback(struct timeval *tv)
{
    (void)tv;
    if (g_instance == nullptr || g_instance->events_ == nullptr) {
        return;
    }
    const Event event{EventKind::SntpSynced, 0};
    if (xQueueSend(g_instance->events_, &event, 0) != pdTRUE) {
        ESP_LOGW(TAG, "sntp: event queue full");
    }
}

void NetTask::run()
{
    ESP_LOGI(TAG, "net task started");

    for (;;) {
        Event event{};
        if (xQueueReceive(events_, &event, pdMS_TO_TICKS(250)) == pdTRUE) {
            switch (event.kind) {
                case EventKind::Connected:
                    onConnected();
                    break;
                case EventKind::Disconnected:
                    onDisconnected(static_cast<wifi_err_reason_t>(event.reason));
                    break;
                case EventKind::SntpSynced: {
                    struct timeval tv {};
                    if (gettimeofday(&tv, nullptr) != 0 || tv.tv_sec <= 0) {
                        ESP_LOGW(TAG, "sntp: no system time to sample");
                        break;
                    }
                    const uint64_t server_ms = static_cast<uint64_t>(tv.tv_sec) * 1000ull +
                                               static_cast<uint64_t>(tv.tv_usec) / 1000ull;
                    const Clock::Sync result =
                        time_->syncToServer(server_ms, net_cfg::kSntpNominalRttMs,
                                            TimeSource::Wifi);
                    if (!result.accepted) {
                        ESP_LOGW(TAG, "sntp: sample rejected");
                    } else {
                        ESP_LOGI(TAG, "sntp: time accepted (delta %ld ms%s)",
                                 static_cast<long>(result.delta_ms),
                                 result.stepped ? ", stepped" : "");
                    }
                    break;
                }
            }
        }

        const uint32_t now = nowMs();
        maybeCheckAttempt(now);
        maybeConnect(now);
        maybeSyncTime(now);
        maybeFetchTimeZone(now);

        if (now - last_status_log_ms_ >= net_cfg::kStatusLogMs) {
            last_status_log_ms_ = now;
            wifi_ap_record_t ap{};
            if (connected_ && esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
                ESP_LOGI(TAG, "state: up rssi=%d ch=%u synced=%s epoch=%llu rtt=%lu ms",
                         static_cast<int>(ap.rssi), static_cast<unsigned>(ap.primary),
                         time_->synced() ? "yes" : "no",
                         static_cast<unsigned long long>(time_->epochMs()),
                         static_cast<unsigned long>(time_->lastRttMs()));
            } else {
                ESP_LOGI(TAG, "state: %s synced=%s epoch=%llu rtt=%lu ms",
                         connected_ ? "up" : "down", time_->synced() ? "yes" : "no",
                         static_cast<unsigned long long>(time_->epochMs()),
                         static_cast<unsigned long>(time_->lastRttMs()));
            }
        }
    }
}

void NetTask::onConnected()
{
    connected_ = true;
    wifi_failed_ = false;
    connect_attempts_ = 0;
    attempt_started_ms_ = 0;
    backoff_ms_ = 0;
    next_connect_ms_ = 0;
    if (net_cfg::kEnableBleRelay) {
        // The association window is over; the relay may advertise again.
        bleResumeAdvertising();
    }
    uiStatusSetWifi(LinkState::Up);

    // Modem sleep for power-bank runtime; DTIM latency is irrelevant at 1 frame / 5 s.
    const esp_err_t err = esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "power save: %s", esp_err_to_name(err));
    }

    // Some driver paths restore the PHY default across an association.
    applyTxPowerLimit();

    failed_syncs_ = 0;
    // Give DHCP and DNS a moment before the first request.
    next_sync_ms_ = nowMs() + 500;
    // Local-time lookup rides the same connection; it is independent of the
    // authoritative clock and can fail without affecting time sync.
    next_tz_ms_ = nowMs() + 500;
    ESP_LOGI(TAG, "Wi-Fi connected");
}

void NetTask::onDisconnected(wifi_err_reason_t reason)
{
    connected_ = false;
    attempt_started_ms_ = 0;
    disconnect_pending_ = false;
    // Backing off or retrying reads as loading; giveUp() below overrides this
    // with Standby once the boot attempts are exhausted.
    uiStatusSetWifi(LinkState::Loading);
    if (!started_) {
        return;
    }

    if (net_cfg::kEnableBleRelay) {
        // This attempt is over; keep the relay reachable during the backoff.
        bleResumeAdvertising();
    }

    if (connect_attempts_ >= net_cfg::kWifiMaxConnectAttempts) {
        ESP_LOGW(TAG, "Wi-Fi down: reason=%u (%s), attempts exhausted",
                 static_cast<unsigned>(reason), reasonName(static_cast<uint8_t>(reason)));
        giveUp();
        return;
    }

    scheduleReconnect();
    ESP_LOGW(TAG, "Wi-Fi down: reason=%u (%s), retry in %lu ms (attempt %u/%u), heap=%u",
             static_cast<unsigned>(reason), reasonName(static_cast<uint8_t>(reason)),
             static_cast<unsigned long>(backoff_ms_),
             static_cast<unsigned>(connect_attempts_),
             static_cast<unsigned>(net_cfg::kWifiMaxConnectAttempts),
             static_cast<unsigned>(esp_get_free_heap_size()));
}

void NetTask::scheduleReconnect()
{
    backoff_ms_ = backoff_ms_ == 0 ? net_cfg::kWifiBackoffMinMs : backoff_ms_ * 2;
    if (backoff_ms_ > net_cfg::kWifiBackoffMaxMs) {
        backoff_ms_ = net_cfg::kWifiBackoffMaxMs;
    }
    next_connect_ms_ = nowMs() + backoff_ms_;
}

void NetTask::maybeConnect(uint32_t now_ms)
{
    if (connected_ || next_connect_ms_ == 0) {
        return;
    }
    if (static_cast<int32_t>(now_ms - next_connect_ms_) < 0) {
        return;
    }

    next_connect_ms_ = 0;

    if (wifi_failed_) {
        // The boot attempts were exhausted. The relay is up by now, so take a
        // fresh burst of attempts; a failure lands back here 5 min later.
        wifi_failed_ = false;
        connect_attempts_ = 0;
        uiStatusSetWifi(LinkState::Loading);
        ESP_LOGI(TAG, "periodic Wi-Fi retry (%lu s after giving up)",
                 static_cast<unsigned long>(net_cfg::kWifiRetryAfterBleMs / 1000));
    }

    if (net_cfg::kScanOnBoot && !scanned_) {
        scanned_ = true;
        scanAndLog();
    }

    if (net_cfg::kEnableBleRelay) {
        // NimBLE outranks the supplicant; quiet the shared radio while the
        // WPA2/EAP handshake runs.
        blePauseAdvertising();
    }

    ++connect_attempts_;
    attempt_started_ms_ = nowMs();
    disconnect_pending_ = false;
    const esp_err_t err = esp_wifi_connect();
    if (err != ESP_OK) {
        // A failed call produces no disconnect event, so account for it here.
        attempt_started_ms_ = 0;
        if (net_cfg::kEnableBleRelay) {
            bleResumeAdvertising();
        }
        ESP_LOGW(TAG, "connect call: %s (attempt %u/%u)", esp_err_to_name(err),
                 static_cast<unsigned>(connect_attempts_),
                 static_cast<unsigned>(net_cfg::kWifiMaxConnectAttempts));
        if (connect_attempts_ >= net_cfg::kWifiMaxConnectAttempts) {
            giveUp();
        } else {
            scheduleReconnect();
        }
    }
}

// The driver reports a failed association with a disconnect event, but a stall
// (radio wedged before association, no DHCP) produces no event at all. Bound
// each attempt so "3 attempts" is a real limit rather than an open wait.
void NetTask::maybeCheckAttempt(uint32_t now_ms)
{
    if (connected_ || attempt_started_ms_ == 0) {
        return;
    }
    const uint32_t limit_ms = disconnect_pending_ ? 3000u : net_cfg::kWifiAttemptTimeoutMs;
    if (now_ms - attempt_started_ms_ < limit_ms) {
        return;
    }

    if (disconnect_pending_) {
        // esp_wifi_disconnect() returned ESP_OK but no STA_DISCONNECTED event
        // followed (pre-association stall). Force recovery so Wi-Fi retries
        // and BLE is never left permanently quiet.
        ESP_LOGW(TAG, "disconnect event did not arrive; forcing recovery");
        onDisconnected(WIFI_REASON_ASSOC_FAIL);
        return;
    }

    ESP_LOGW(TAG, "association attempt timed out after %lu ms",
             static_cast<unsigned long>(net_cfg::kWifiAttemptTimeoutMs));
    const esp_err_t err = esp_wifi_disconnect();
    if (err != ESP_OK) {
        // No disconnect event will follow this call; count the failure here.
        onDisconnected(WIFI_REASON_ASSOC_FAIL);
    } else {
        // Arm a 3 s fallback in case STA_DISCONNECTED never fires.
        disconnect_pending_ = true;
        attempt_started_ms_ = now_ms;
    }
}

void NetTask::giveUp()
{
    if (wifi_failed_) {
        return;
    }
    wifi_failed_ = true;
    attempt_started_ms_ = 0;
    next_connect_ms_ = nowMs() + net_cfg::kWifiRetryAfterBleMs;
    // Initialised but idle until the periodic retry: solid underline.
    uiStatusSetWifi(LinkState::Standby);
    ESP_LOGW(TAG, "Wi-Fi unavailable after %u attempts; next retry in %lu s",
             static_cast<unsigned>(connect_attempts_),
             static_cast<unsigned long>(net_cfg::kWifiRetryAfterBleMs / 1000));
}

void NetTask::scanAndLog()
{
    // Hidden APs only reveal their SSID in a probe response, so ask for them.
    wifi_scan_config_t scan_cfg{};
    scan_cfg.show_hidden = true;

    ESP_LOGI(TAG, "scan: start");
    const esp_err_t err = esp_wifi_scan_start(&scan_cfg, true);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "scan: %s", esp_err_to_name(err));
        return;
    }

    uint16_t ap_count = 0;
    if (esp_wifi_scan_get_ap_num(&ap_count) != ESP_OK) {
        ESP_LOGW(TAG, "scan: no AP count");
        return;
    }
    if (ap_count == 0) {
        ESP_LOGW(TAG, "scan: no APs visible");
        return;
    }

    const uint16_t wanted = ap_count < net_cfg::kScanMaxApsLogged ? ap_count
                                                                  : net_cfg::kScanMaxApsLogged;
    auto *records = static_cast<wifi_ap_record_t *>(
        std::calloc(wanted, sizeof(wifi_ap_record_t)));
    if (records == nullptr) {
        ESP_LOGW(TAG, "scan: %u APs, no memory to list them", static_cast<unsigned>(ap_count));
        return;
    }

    uint16_t listed = wanted;
    const esp_err_t rec_err = esp_wifi_scan_get_ap_records(&listed, records);
    if (rec_err != ESP_OK) {
        ESP_LOGW(TAG, "scan: records: %s", esp_err_to_name(rec_err));
        std::free(records);
        return;
    }

    ESP_LOGI(TAG, "scan: %u APs", static_cast<unsigned>(ap_count));
    bool found = false;
    int target_rssi = 0;
    unsigned target_channel = 0;
    for (uint16_t i = 0; i < listed; ++i) {
        const wifi_ap_record_t &ap = records[i];
        const char *ssid = reinterpret_cast<const char *>(ap.ssid);
        ESP_LOGI(TAG, "scan: \"%s\" ch=%u rssi=%d auth=%s", ssid,
                 static_cast<unsigned>(ap.primary), static_cast<int>(ap.rssi),
                 authModeName(ap.authmode));
        if (!found && std::strcmp(ssid, net_cfg::kWifiSsid) == 0) {
            found = true;
            target_rssi = ap.rssi;
            target_channel = ap.primary;
        }
    }
    std::free(records);

    if (found) {
        ESP_LOGI(TAG, "scan: target \"%s\" ch=%u rssi=%d", net_cfg::kWifiSsid, target_channel,
                 target_rssi);
    } else {
        ESP_LOGW(TAG, "scan: target \"%s\" not found", net_cfg::kWifiSsid);
    }
}

void NetTask::maybeSyncTime(uint32_t now_ms)
{
    if (!connected_) {
        return;
    }

    if (time_->source() == TimeSource::Ble) {
        // The relay gave the clock and its UTC offset for this boot. Do not ask
        // the server or SNTP to set it again.
        if (sntp_running_) {
            esp_sntp_stop();
            sntp_running_ = false;
        }
        return;
    }

    if (net_cfg::kServerBaseUrl[0] == '\0') {
        // No server to ask: the clock comes from SNTP for now.
        startSntp(true);
        return;
    }

    if (static_cast<int32_t>(now_ms - next_sync_ms_) < 0) {
        return;
    }

    if (syncTimeFromServer()) {
        failed_syncs_ = 0;
        bool stopped_sntp = false;
        if (sntp_running_) {
            esp_sntp_stop();
            sntp_running_ = false;
            stopped_sntp = true;
        }
        ESP_LOGI(TAG, "server time accepted (rtt %lu ms%s)",
                 static_cast<unsigned long>(time_->lastRttMs()),
                 stopped_sntp ? "; SNTP stopped" : "");
        next_sync_ms_ = now_ms + net_cfg::kTimeResyncMs;
        return;
    }

    ++failed_syncs_;
    ESP_LOGW(TAG, "time sync failed (%lu in a row), retry in %lu ms",
             static_cast<unsigned long>(failed_syncs_),
             static_cast<unsigned long>(net_cfg::kTimeSyncRetryMs));
    next_sync_ms_ = now_ms + net_cfg::kTimeSyncRetryMs;
    if (failed_syncs_ >= net_cfg::kSntpStartAfterFails) {
        startSntp(false);
    }
}

bool NetTask::syncTimeFromServer()
{
    char url[128]{};
    std::snprintf(url, sizeof(url), "%s%s", net_cfg::kServerBaseUrl, net_cfg::kTimePath);

    esp_http_client_config_t config{};
    config.url = url;
    config.timeout_ms = net_cfg::kHttpTimeoutMs;
    config.method = HTTP_METHOD_GET;

    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (client == nullptr) {
        ESP_LOGE(TAG, "http client alloc failed");
        return false;
    }

    // Keep the lowest-RTT sample: rtt/2 bounds its error, and a TLS handshake
    // can inflate the first one.
    uint64_t best_server_ms = 0;
    uint64_t best_mono_us = 0;
    uint32_t best_rtt_ms = UINT32_MAX;

    for (uint32_t i = 0; i < net_cfg::kTimeSamples; ++i) {
        const uint64_t start_us = TimeBase::monoUs();
        const esp_err_t err = esp_http_client_open(client, 0);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "http open: %s", esp_err_to_name(err));
            break;
        }

        const int content_length = esp_http_client_fetch_headers(client);
        char body[128]{};
        int total = 0;
        if (content_length >= 0) {
            while (total < static_cast<int>(sizeof(body) - 1)) {
                const int read = esp_http_client_read(client, body + total,
                                                      static_cast<int>(sizeof(body) - 1) - total);
                if (read <= 0) {
                    break;
                }
                total += read;
                if (content_length > 0 && total >= content_length) {
                    break;
                }
            }
        }
        const uint64_t end_us = TimeBase::monoUs();
        const int status = esp_http_client_get_status_code(client);
        esp_http_client_close(client);

        if (content_length < 0) {
            ESP_LOGW(TAG, "http headers failed");
            break;
        }
        if (total <= 0 || status != 200) {
            ESP_LOGW(TAG, "time request: status=%d bytes=%d", status, total);
            break;
        }

        cJSON *root = cJSON_Parse(body);
        if (root == nullptr) {
            ESP_LOGW(TAG, "time response is not JSON: %s", body);
            break;
        }
        const cJSON *stamp = cJSON_GetObjectItemCaseSensitive(root, "server_time");
        const bool valid = cJSON_IsNumber(stamp) && stamp->valuedouble > 0;
        const double value = valid ? stamp->valuedouble : 0;
        cJSON_Delete(root);

        if (!valid) {
            ESP_LOGW(TAG, "time response has no server_time");
            break;
        }

        const uint32_t rtt_ms = static_cast<uint32_t>((end_us - start_us) / 1000);
        if (rtt_ms < best_rtt_ms) {
            best_rtt_ms = rtt_ms;
            best_server_ms = static_cast<uint64_t>(value);
            best_mono_us = end_us;
        }
    }

    esp_http_client_cleanup(client);

    if (best_rtt_ms == UINT32_MAX) {
        return false;
    }

    const Clock::Sync result = time_->syncToServer(best_server_ms, best_rtt_ms, TimeSource::Wifi,
                                                  best_mono_us);
    return result.accepted;
}

void NetTask::maybeFetchTimeZone(uint32_t now_ms)
{
    if (!connected_) {
        return;
    }
    if (time_->source() == TimeSource::Ble) {
        // The relay carried the offset together with the timestamp.
        return;
    }
    if (static_cast<int32_t>(now_ms - next_tz_ms_) < 0) {
        return;
    }

    int32_t offset_seconds = 0;
    char name[48]{};
    if (fetchTimeZone(offset_seconds, name, sizeof(name))) {
        if (time_->source() == TimeSource::Ble) {
            // The relay supplied the offset while the lookup was in flight; the
            // BLE sample owns both the clock and its zone.
            return;
        }
        timeZoneSetOffsetSeconds(offset_seconds);
        char label[16]{};
        timeZoneFormatOffset(label, sizeof(label));
        ESP_LOGI(TAG, "timezone: %s (%s)", name, label);
        // Refresh periodically so a DST transition is picked up the next time
        // the band is online.
        next_tz_ms_ = now_ms + net_cfg::kIpInfoRefreshMs;
    } else {
        ESP_LOGW(TAG, "timezone lookup failed, retry in %lu ms",
                 static_cast<unsigned long>(net_cfg::kIpInfoRetryMs));
        next_tz_ms_ = now_ms + net_cfg::kIpInfoRetryMs;
    }
}

bool NetTask::fetchTimeZone(int32_t &offset_seconds, char *name, size_t name_len)
{
    esp_http_client_config_t config{};
    config.url = net_cfg::kIpInfoUrl;
    config.timeout_ms = net_cfg::kHttpTimeoutMs;
    config.method = HTTP_METHOD_GET;

    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (client == nullptr) {
        ESP_LOGE(TAG, "tz: http client alloc failed");
        return false;
    }

    char body[768]{};
    int total = 0;
    if (esp_http_client_open(client, 0) != ESP_OK) {
        ESP_LOGW(TAG, "tz: http open failed");
    } else {
        // The response is small; read until the client reports no more data.
        (void)esp_http_client_fetch_headers(client);
        while (total < static_cast<int>(sizeof(body) - 1)) {
            const int read = esp_http_client_read(client, body + total,
                                                  static_cast<int>(sizeof(body) - 1) - total);
            if (read <= 0) {
                break;
            }
            total += read;
        }
    }
    const int status = esp_http_client_get_status_code(client);
    esp_http_client_close(client);
    esp_http_client_cleanup(client);

    if (total <= 0 || status != 200) {
        ESP_LOGW(TAG, "tz request: status=%d bytes=%d", status, total);
        return false;
    }

    cJSON *root = cJSON_Parse(body);
    if (root == nullptr) {
        ESP_LOGW(TAG, "tz response is not JSON");
        return false;
    }

    const cJSON *state = cJSON_GetObjectItemCaseSensitive(root, "status");
    const cJSON *offset = cJSON_GetObjectItemCaseSensitive(root, "offset");
    const cJSON *zone = cJSON_GetObjectItemCaseSensitive(root, "timezone");
    const bool ok = cJSON_IsString(state) && state->valuestring != nullptr &&
                    std::strcmp(state->valuestring, "success") == 0 && cJSON_IsNumber(offset);
    int32_t value = 0;
    if (ok) {
        value = static_cast<int32_t>(offset->valuedouble);
        if (cJSON_IsString(zone) && zone->valuestring != nullptr) {
            std::snprintf(name, name_len, "%s", zone->valuestring);
        }
    }
    cJSON_Delete(root);

    if (!ok) {
        ESP_LOGW(TAG, "tz response: status/offset missing");
        return false;
    }
    if (value < -net_cfg::kTimeZoneMaxOffsetSeconds || value > net_cfg::kTimeZoneMaxOffsetSeconds) {
        ESP_LOGW(TAG, "tz offset out of range: %ld s", static_cast<long>(value));
        return false;
    }

    offset_seconds = value;
    return true;
}

void NetTask::startSntp(bool no_server_url)
{
    if (sntp_running_) {
        return;
    }

    ESP_LOGW(TAG, "starting SNTP fallback (%s)",
             no_server_url ? "no server URL configured" : "server unreachable");

    esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, net_cfg::kSntpServer);
    esp_sntp_set_time_sync_notification_cb(&NetTask::sntpSyncCallback);
    esp_sntp_init();
    sntp_running_ = true;
}

}  // namespace band
