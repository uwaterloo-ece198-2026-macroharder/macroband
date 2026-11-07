# Wi-Fi Enterprise Bring-up (eduroam)

**Status:** connected — PEAP/MSCHAPv2 to `eduroam` verified on-target
**Date:** 2026-11-06
**Board:** ESP32-C3 Super Mini
**Framework:** ESP-IDF v6.1
**Scope:** `main/app/net_task.cpp`, `main/config/net_config.hpp`, `main/config/secrets.hpp`

---

## 0. Resolution

Two independent faults kept the station off the network. Fixing either one alone
was not enough.

1. **Enterprise mode was never enabled.** `esp_eap_client_set_*()` only fills in
   the EAP client. `esp_wifi_sta_enterprise_enable()` must be called between
   `esp_wifi_set_config()` and `esp_wifi_start()` to switch the station from
   PSK/open to WPA2-Enterprise. Without it the driver finds the AP but rejects
   it before association with `reason=210`
   (`WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY`).
2. **The configured CA was the server's leaf certificate.** `secrets.hpp`
   contained the RADIUS server certificate itself (`CN=eduroam.uwaterloo.ca`,
   issued by `CN=GlobalSign RSA OV SSL CA 2018`). mbedTLS will not accept a
   non-CA certificate as a trust anchor, so certificate validation could never
   succeed. The intermediate + root chain is installed instead.

With both fixed:

```
wpa: EAP-MSCHAPV2: Authentication succeeded
NET: associated: ssid="eduroam" ch=1 auth=wpa2-enterprise
NET: got ip 10.39.36.78
NET: Wi-Fi connected
NET: sntp: time accepted ...
```

---

## 1. Symptom

`kEnterprise = true`, credentials and a CA PEM configured, eduroam visible in
the boot scan, but every attempt ended with:

```
I (1589) NET: station: ssid="eduroam" threshold>=wpa2-enterprise
I (5379) NET: scan: "eduroam" ch=1 rssi=-70 auth=wpa2-enterprise
I (5379) NET: scan: target "eduroam" ch=1 rssi=-70
W (7778) NET: Wi-Fi down: reason=210 (other), retry in 1000 ms
```

`reasonName()` had no entry for 210, which is why the log said `other`.

The defined threshold and the AP's advertised auth mode both matched
(`wpa2-enterprise`), so the failure was not an auth-mode threshold problem.

### Timing as a diagnostic

The point where the attempt dies tells you which layer failed:

- A 210 arrives from the connect scan, **before** any association. The driver
  never sends an auth frame, so the log jumps straight from `scan: target ...`
  to `Wi-Fi down`.
- Failures after `wifi:state: ... assoc -> run` are association/RSN/EAP
  failures: PMF or cipher mismatch, TLS trust failure, or RADIUS rejection.

---

## 2. Why reason 210

`WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY` (210) is Espressif-specific. The
IDF station guide (`docs/en/api-guides/wifi-driver/station-scenarios.rst`, Wi-Fi
reason codes) lists the causes, including:

- the AP uses Enterprise security but the station has no enterprise
  configuration, and vice versa;
- the AP requires PMF but the station is not PMF capable/required;
- unsupported group/pairwise ciphers;
- other RSN/SAE mismatches.

In this firmware the second cause was ruled out (`pmf_cfg.capable = true`) and
the APs advertise WPA2-Enterprise, so the first was the one that applied: the
EAP client was configured, but the station was never switched to enterprise
mode.

The IDF example order (`examples/wifi/wifi_enterprise/main/wifi_enterprise_main.c`)
is:

```c
esp_wifi_set_mode(WIFI_MODE_STA);
esp_wifi_set_config(WIFI_IF_STA, &wifi_config);
esp_eap_client_set_identity(...);
esp_eap_client_set_ca_cert(...);        // optional
esp_eap_client_set_username(...);
esp_eap_client_set_password(...);
esp_eap_client_set_eap_methods(...);
esp_wifi_sta_enterprise_enable();       // <-- was missing
esp_wifi_start();
```

`esp_eap_client_*` is configuration-only; `esp_wifi_sta_enterprise_enable()`
registers the supplicant's EAP enable/disable hooks and moves the station into
the WPA2-Enterprise state that the connect scan checks.

---

## 3. Why the certificate was wrong

The PEM exported from macOS Keychain was the server leaf:

```
subject = C=CA, ST=Ontario, L=Waterloo, O=University of Waterloo,
          CN=eduroam.uwaterloo.ca
issuer  = C=BE, O=GlobalSign nv-sa, CN=GlobalSign RSA OV SSL CA 2018
```

`esp_eap_client_set_ca_cert()` parses the PEM into the TLS trust store.
mbedTLS's `x509_crt_check_parent()` requires a parent whose subject equals the
child's issuer **and** whose `basicConstraints` has `CA:TRUE` (plus
`keyCertSign` when the Key Usage extension is present). A leaf certificate can
never satisfy that, so the server's chain could not terminate in trust even
though the same certificate is the one Keychain showed.

The correct chain was present in the login keychain:

```
CN=eduroam.uwaterloo.ca
  └─ CN=GlobalSign RSA OV SSL CA 2018      (intermediate)
       └─ OU=GlobalSign Root CA - R3       (root)
```

`openssl verify -CAfile root.pem -untrusted intermediate.pem leaf.pem` → `OK`.

### What was installed

`kEnterpriseCaPem` now holds the **intermediate + root** PEM chain. The server
sends its own leaf during the TLS handshake, so it does not belong in the trust
store. Credentials and identity in `secrets.hpp` were left untouched.

### Alternative

Set `kEnterpriseUseDefaultBundle = true` and leave `kEnterpriseCaPem` empty.
The IDF CA bundle (`components/mbedtls/esp_crt_bundle/cacrt_all.pem`) contains
`GlobalSign Root CA - R3`. This is less precise and larger in flash; the pinned
chain is preferred on this board.

---

## 4. Fixes

`main/app/net_task.cpp`:

- `configureEnterprise()` now:
  - returns early on any `esp_eap_client_*` error;
  - applies exactly one of CA PEM / default bundle / "not verified" and does
    not return from those branches;
  - calls `esp_wifi_sta_enterprise_enable()` last and checks the result.
- `reasonName()` names 210 (`NO_AP_INCOMPATIBLE_SECURITY`) and 212
  (`NO_AP_IN_RSSI_THRESHOLD`) so future logs stop printing `other`.

`main/config/net_config.hpp`:

- `kEnterprise = true` for this deployment.

`main/config/secrets.hpp` (gitignored):

- `kEnterpriseCaPem` = GlobalSign intermediate + root chain.

---

## 5. Verification

- `openssl verify` passes for leaf → intermediate → root.
- On-target log shows `EAP-MSCHAPV2: Authentication succeeded`, association on
  `wpa2-enterprise`, DHCP lease, and SNTP acceptance.
- Re-flashed from a clean build with all diagnostics removed; it connected
  again.

Residual observation: after the enable fix one attempt failed with
`reason=23` (`802_1X_AUTH_FAILED`) before two consecutive boots connected. The
APs here measured -67 to -84 dBm and TX is capped at 8.5 dBm for the Super
Mini rail, so an occasional RF-driven retry failure is plausible. The existing
backoff handles it.

---

## 6. Debugging recipe: supplicant logs

`CONFIG_ESP_WIFI_DEBUG_PRINT=y` does **not** survive `idf.py reconfigure` in
this tree. kconfgen reports:

```
Default value for ESP_WIFI_DEBUG_PRINT in sdkconfig is y but it is n
according to Kconfig. Using default value from sdkconfig (y).
```

then writes the symbol back to `n`. The `esp_wifi/remote` Kconfig also defines
`ESP_WIFI_DEBUG_PRINT` (`components/esp_wifi/remote/Kconfig.wifi_is_remote.in`),
and the final config ends up disabled.

Working recipe (temporary):

1. Raise the compile-time log ceiling in `sdkconfig`:

   ```
   CONFIG_LOG_MAXIMUM_LEVEL_DEBUG=y
   CONFIG_LOG_MAXIMUM_LEVEL=4
   ```

2. Define `DEBUG_PRINT` for the supplicant build, before `project()`:

   ```cmake
   set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -DDEBUG_PRINT")
   ```

3. Raise the runtime level in `NetTask::init()`:

   ```cpp
   esp_log_level_set("wpa", ESP_LOG_DEBUG);
   ```

4. Revert all three after the investigation. If `wpa:` lines linger, delete
   `build/esp-idf/wpa_supplicant` and rebuild so the stale objects are dropped.

Note: a few supplicant lines (`EAP-MSCHAPV2: Authentication succeeded`,
`EAP FINISH`) use `wpa_msg` and appear at INFO even without `DEBUG_PRINT`.

---

## 7. Caveats and next steps

- **Weak signal.** Campus APs run -67 to -84 dBm at the bench. The 8.5 dBm TX
  cap (`kWifiMaxTxPowerQdbm = 34`) was added for the Super Mini regulator and
  remains in place; raising it is a hardware tradeoff, not a software one.
- **PMF** stays `capable = true, required = false`, which matches the WPA2
  APs here and keeps WPA3 transitions possible.
- **No hostname check.** `esp_eap_client_set_domain_name()` is not called, so
  validation is chain-only. Adding the domain would pin
  `eduroam.uwaterloo.ca` as well.
- **CA rotation.** When the GlobalSign intermediate or root changes, re-export
  the chain. Never install the server leaf as the CA.
- **Boot cost.** `kScanOnBoot` spends ~2.5 s on the diagnostic scan; turn it
  off once bring-up is finished.
- **Secrets.** `secrets.hpp` is gitignored. The tracked config only selects
  enterprise mode and the EAP method.

---

## 8. Related files

| File | Role |
| --- | --- |
| `main/app/net_task.cpp` | Station init, `configureEnterprise()`, reason names, backoff |
| `main/config/net_config.hpp` | SSID / enterprise / CA selection, TX cap, scan-on-boot |
| `main/config/secrets.hpp` | Credentials and CA chain (gitignored) |
| `docs/REPO_STATUS.md` | Current behavior and verification status |
| IDF `examples/wifi/wifi_enterprise/main/wifi_enterprise_main.c` | Reference ordering for the EAP APIs |
| IDF `docs/en/api-guides/wifi-driver/station-scenarios.rst` | Reason-code table (210/211/212) |
| mbedTLS `library/x509_crt.c` | `x509_crt_check_parent()`, trust-anchor rules |
