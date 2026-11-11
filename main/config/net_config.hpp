#pragma once

#include <cstdint>

// Credentials live in a gitignored header so a fresh clone still builds.
#if __has_include("config/secrets.hpp")
#include "config/secrets.hpp"
#define BAND_HAS_SECRETS 1
#endif

namespace band::net_cfg {

#ifdef BAND_HAS_SECRETS
inline constexpr const char *kWifiSsid = secrets::kWifiSsid;
inline constexpr const char *kWifiPassword = secrets::kWifiPassword;
inline constexpr const char *kEnterpriseIdentity = secrets::kEnterpriseIdentity;
inline constexpr const char *kEnterpriseUsername = secrets::kEnterpriseUsername;
inline constexpr const char *kEnterprisePassword = secrets::kEnterprisePassword;
inline constexpr const char *kEnterpriseCaPem = secrets::kEnterpriseCaPem;
#else
inline constexpr const char *kWifiSsid = "";
inline constexpr const char *kWifiPassword = "";
inline constexpr const char *kEnterpriseIdentity = "";
inline constexpr const char *kEnterpriseUsername = "";
inline constexpr const char *kEnterprisePassword = "";
inline constexpr const char *kEnterpriseCaPem = "";
#endif

// WPA2-Enterprise (802.1X). eduroam and most campus networks use this instead
// of a shared passphrase.
enum class EapMethod : uint8_t {
    PeapMschapv2 = 0,  // what iOS and Android use for eduroam by default
    TtlsPap,           // some campus RADIUS setups require this instead
};

inline constexpr bool kEnterprise = false;
inline constexpr EapMethod kEnterpriseMethod = EapMethod::PeapMschapv2;

// Server-certificate validation. An empty CA PEM plus this off means the band
// accepts any RADIUS server, which an evil-twin AP can exploit.
inline constexpr bool kEnterpriseUseDefaultBundle = false;

// Transports. Wi-Fi is preferred; the BLE relay starts once the station's boot
// outcome is settled (connected, or gave up after kWifiMaxConnectAttempts).
// Neither radio is used during association on purpose: the NimBLE host task
// (priority configMAX_PRIORITIES - 4) outranks the WPA2 supplicant and breaks
// the enterprise handshake while BLE is active. Once the relay is up, NetTask
// pauses advertising around each Wi-Fi retry for the same reason.
inline constexpr bool kEnableWifi = true;
inline constexpr bool kEnableBleRelay = true;
// Boot association attempts, including the first. The first attempt also runs
// the diagnostic scan (kScanOnBoot). After the last one fails, the relay takes
// over and NetTask retries every kWifiRetryAfterBleMs instead of backing off.
inline constexpr uint8_t kWifiMaxConnectAttempts = 3;
// Retry cadence once the boot attempts are exhausted and the relay is up. BLE
// advertising is paused only for the seconds each attempt is in flight.
inline constexpr uint32_t kWifiRetryAfterBleMs = 5 * 60 * 1000;
// One attempt is bounded so a stalled association still counts as a failure;
// without this a DHCP/4-way-handshake stall would leave the retry loop idle.
inline constexpr uint32_t kWifiAttemptTimeoutMs = 15000;
// Settle time before the BLE controller powers up. It applies after the Wi-Fi
// outcome (connected or failed) as well as on the no-Wi-Fi path (disabled, no
// credentials, or the boot chord), so the radios are never brought up
// back-to-back on the Super Mini rail.
inline constexpr uint32_t kBleStartDelayMs = 2000;
// Safety cap for the Wi-Fi-first path. The three timed attempts and their
// backoff fit inside this; only a pathological driver stall reaches the cap.
inline constexpr uint32_t kBleStartMaxWaitMs = 60000;
inline constexpr const char *kBleDeviceName = "MacroBand-BLE";

// Empty means "not configured yet": Wi-Fi still connects, but the authoritative
// clock has to come from SNTP until a server URL is filled in.
inline constexpr const char *kServerBaseUrl = "";
inline constexpr const char *kTimePath = "/api/time";

inline constexpr uint32_t kHttpTimeoutMs = 5000;

// Each sync round takes several samples and keeps the one with the lowest
// round trip, because rtt/2 bounds that sample's error.
inline constexpr uint32_t kTimeSamples = 3;
inline constexpr uint32_t kTimeSyncRetryMs = 10000;
inline constexpr uint32_t kTimeResyncMs = 300000;

// Local-time lookup. The free ip-api endpoint is plain HTTP and returns
// "offset" (seconds from UTC) plus an IANA timezone name; the default field set
// omits offset, so the request carries the documented bitmask for the usual
// fields plus offset. Fetched once per association then refreshed periodically
// so a DST change is picked up the next time the band is online. Only the clock
// offset is used; the lookup is best-effort and leaves the clock on UTC when it
// fails.
inline constexpr const char *kIpInfoUrl = "http://ip-api.com/json/?fields=33615871";
inline constexpr uint32_t kIpInfoRetryMs = 15000;
inline constexpr uint32_t kIpInfoRefreshMs = 6 * 60 * 60 * 1000;  // 6 h
// Sanity bound for the returned offset (UTC-12 .. UTC+14).
inline constexpr int32_t kTimeZoneMaxOffsetSeconds = 14 * 60 * 60;

// Fallback only. Once the server answers, it is the authority and SNTP stops.
inline constexpr const char *kSntpServer = "pool.ntp.org";
inline constexpr uint32_t kSntpNominalRttMs = 20;
inline constexpr uint32_t kSntpStartAfterFails = 2;

// ESP32-C3 Super Mini's 3V3 rail cannot hold up under the chip's default
// ~20 dBm TX bursts, so the AP never receives the auth frame and association
// ends with reason 2 (AUTH_EXPIRE) even on an open network. Capping the STA
// power fixes it; 8.5 dBm still covers the room the band is used in. Unit is
// 0.25 dBm per esp_wifi_set_max_tx_power(); 0 keeps the chip default.
inline constexpr int8_t kWifiMaxTxPowerQdbm = 34;  // 8.5 dBm

// Diagnostic: scan once before the first association and log every visible AP
// (SSID, channel, RSSI, auth mode). Costs a few seconds of association time;
// turn it off once bring-up is done.
inline constexpr bool kScanOnBoot = true;
inline constexpr uint16_t kScanMaxApsLogged = 16;

inline constexpr uint32_t kWifiBackoffMinMs = 1000;
inline constexpr uint32_t kWifiBackoffMaxMs = 30000;
inline constexpr uint32_t kStatusLogMs = 30000;

}  // namespace band::net_cfg
