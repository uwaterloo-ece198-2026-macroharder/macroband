# MAX30102 FIFO Overflow Investigation

**Status:** fixed — the PPG path recovers from an overflow and no longer stalls
**Date:** 2026-11-06
**Board:** ESP32-C3 Super Mini + GY-MAX30102
**Framework:** ESP-IDF v6.1
**Decision:** drain by the FIFO pointers (ignore `OVF_COUNTER`), and run
`sensor_task` above the WPA2 supplicant task

---

## 0. Resolution

The symptom ("cannot read the GY-MAX30102, it used to work") came from two
independent defects that only combine when the band joins a WPA2-Enterprise
network:

1. **The enterprise supplicant starves the sensor task long enough to overflow
   the FIFO.** `wpa2T` (PEAP/MSCHAPv2 EAP) runs at priority **7**; `sensor_task`
   was at **6**. The MAX30102 FIFO holds 32 samples at ~25 Hz = **1.28 s**, and
   the association/bind phase was observed to stall the sensor read for
   **2.04 s**.
2. **The overflow handler never drained the FIFO**, and `OVF_COUNTER` on this
   part reports spurious values. Once the first real overflow happened, every
   later poll took the same early-return path, so the data path stayed down
   until a power cycle.

Fixes:

- `Max30102::readFifo()` drains by `FIFO_WR_PTR`/`FIFO_RD_PTR` and ignores
  `OVF_COUNTER`; a `wr == rd` FIFO that has been idle for >1.5 s is treated as
  full (the full-FIFO ambiguity).
- `sensor_task` runs at priority **8** so it preempts the EAP task; the Wi-Fi
  driver (23) still outranks it.

Result on target: 25–26 samples/s sustained, zero overflow warnings, telemetry
continuous across the eduroam association, and BPM values with contact.

---

## 1. Symptom

Before the fix, every boot that completed the eduroam association produced:

```
W (7435) MAX30102: FIFO overflow (12), resetting
W (7455) MAX30102: FIFO overflow (13), resetting
...                                    (1031 warnings in 30 s)
I (7435) OXIMETER: RAW_IR: 25149 RAW_RED: 22699 BPM: 0 CONTACT:NONE
```

The raw IR stopped changing (the store kept the last value) and BPM stayed 0.
The sensor itself was fine: `PART_ID=0x15`, `SPO2_CONFIG=0x27`,
`FIFO_CONFIG=0x58` read back correctly at every check.

---

## 2. Why it worked before

The overflow branch is original code from the first commit (`912e4a0`); commit
`9d56aa9` only touched comments. It had simply never been reached:

| Configuration | Wi-Fi | `wpa2T` (prio 7) | Overflow |
| --- | --- | --- | --- |
| BLE relay only (historical `kUseBleRelay = true`, `08588ea`) | not started | — | 0 |
| PSK/open (`kEnterprise = false`, the default until this week) | yes | not created | 0 |
| Enterprise attempts that failed before association (`edu2`–`edu4`) | yes | created, quick failure | 0 |
| Enterprise association success (`edu-clean`, `edu5`) | yes | full PEAP handshake | 1000+/30 s |

`wpa2T` is only created when the EAP client is initialised
(`components/wpa_supplicant/esp_supplicant/src/esp_eap_client.c:773`,
`WPA2_TASK_PRIORITY 7`). PSK builds never call it, and the relay build never
starts Wi-Fi.

Log evidence:

- `mon2` (WPA2-PSK hotspot): associated at 5.9 s, IP at 7.7 s, one-second
  OXIMETER lines throughout, **0 overflows**.
- `edu2`–`edu4` (enterprise handshake rejected): **0 overflows**.
- The explicit boot scan (2.9–5.4 s) did **not** starve the sensor task; the
  readings continued every second.
- `edu-clean` (enterprise success):
  ```
  I (5405) OXIMETER: RAW_IR: 4266 ...     <- last sample before the stall
  W (7445) MAX30102: FIFO overflow (13)   <- 2.04 s later
  I (7555) NET: associated: ssid="eduroam"
  ```

So the enterprise EAP work, not the radio scan, is what consumed the 1.3 s FIFO
margin for the first time.

---

## 3. Why the first overflow was fatal

The original handler:

```cpp
if (ovf != 0) {
    ESP_LOGW(TAG, "FIFO overflow (%u), resetting", ovf);
    resetFifo();
    return ESP_ERR_INVALID_STATE;   // FIFO is not drained
}
```

1. It resets the pointers but returns **before reading**, leaving the FIFO full.
2. `OVF_COUNTER` is not trustworthy on this part. Instrumentation showed:
   - `ovf=1..2` while the FIFO held **one** sample and the config was verified at
     25 Hz (`wr=1 rd=0 avail=1 cfg=0x27/0x58`);
   - `ovf=31` still set after writing zero and after a pointer reset
     (`wr=0 rd=0`).
3. Because the counter kept reading nonzero, the branch re-ran every poll. When
   it did drain, half the samples were dropped (`samples/s=13-15` instead of 25).

---

## 4. Fixes

`main/drivers/max30102.{hpp,cpp}`:

- `OVF_COUNTER` is no longer read or used to gate the path.
- Available samples come from `(wr - rd) & 31`; `A_FULL` (status bit 7) marks a
  full FIFO, and `last_read_us_` covers the case where `wr == rd` means "full"
  but `A_FULL` did not re-latch (idle > 1.5 s).
- A real overflow now leaves a gap in the stream instead of wedging the driver.
- `resetFifo()` is kept for `configure()` and I2C read-error recovery.

`main/app/sensor_hub.cpp`:

- `sensor_task` priority 6 → **8**, above `wpa2T` (7) and below the Wi-Fi driver
  task (23). The task runs ~1 ms every 40 ms, so the preemption cost is small.

---

## 5. Verification

| Check | Result |
| --- | --- |
| Sustained sample rate (temporary counter) | ✅ 25–26 samples/s |
| Overflow warnings after the fix | ✅ 0 over a 30–40 s run |
| Telemetry across eduroam association | ✅ one OXIMETER line per second, no gap |
| HR with skin contact | ✅ `CONTACT:GOOD`, BPM 50–136 while converging |
| Raw IR moves | ✅ e.g. 5159 → 4794 over 25 s of contact |

---

## 6. Residual caveats

- The Wi-Fi driver task (priority 23) can still preempt `sensor_task`; a very
  long driver-side stall could overflow the FIFO again. The drain fix makes that
  a gap rather than a wedge, and the priority bump removes the known EAP cause.
- **Priority A/B (2026-11-06):** 5 fresh boots at `sensor_task` priority 8 and 5
  at priority 6 all associated, with 0 disconnect events, 0 FIFO overflows and
  no BLE fallback. The enterprise `AUTH_FAIL` burst seen earlier was a transient
  RADIUS/AP condition, not the priority change; priority 8 is kept for the FIFO
  margin.
- A gap costs ~1.3 s of PPG and resets the HR window; `esp_health` needs ~8–10 s
  of contact afterwards.
- `OVF_COUNTER` is deliberately unused; do not reintroduce gating on it without
  a hardware check.

---

## 7. Related files

| File | Role |
| --- | --- |
| `main/drivers/max30102.cpp` | FIFO drain, pointer-based availability, stall guard |
| `main/drivers/max30102.hpp` | `last_read_us_` |
| `main/app/sensor_hub.cpp` | `sensor_task` priority |
| `docs/BAND_ISR_ARCHITECTURE.md` | Task table (priority 8) |
| `docs/REPO_STATUS.md` | Current behavior and verification rows |
