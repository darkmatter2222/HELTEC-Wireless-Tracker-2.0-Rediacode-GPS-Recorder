# Qualification Report — Heltec Wireless Tracker V2
## Firmware 3.0-rc3 · Branch `feature/lock-resilient-uploader` · 2026-12-17

---

## Executive Summary

**Overall verdict: PARTIAL PASS — device functionally sound, UI latency budgets exceeded, car deployment PENDING.**

The Heltec Tracker V2 running firmware 3.0-rc3 passed all core qualification gates (recording, uploading, zero data loss, zero crashes, zero journal loss). However, the device exceeds the UI latency budgets specified in CAR_DEPLOY.md §3 (poll ≤30 ms, dispatch ≤100 ms), and the tap harness window (1.0 s) is systematically too short for the current ~1 s UI redraw time. Phase 6 (car deployment monitoring) is PENDING due to lack of physical movement opportunity today.

**Post-qualification evidence:** unattended upload cycles 12–19 ran to 100% receipt-verified success on home Wi-Fi, and recovery across two external USB-JTAG resets (`raw0=21`) completed with zero data loss and verified-receipt re-drain (boot `8f643e4d`). The device is recording normally on verified rc3 firmware.

**Recommendation: Do NOT deploy to car yet.** Investigate UI latency issues first, or accept UI lag as a known limitation and proceed with close monitoring.

---

## Phase-by-Phase Classification

### Phase 1: Repository Sync — **PASS**

| Item | Value | Status |
|------|-------|--------|
| Branch | `feature/lock-resilient-uploader` | ✓ |
| Commit | `a168890c0f339f3e00222fa508036a57f11e6b3e` | ✓ |
| Working tree | clean | ✓ |
| CAR_DEPLOY.md | authoritative, read | ✓ |

### Phase 2: Data Protection — **PASS**

| Item | Value | Status |
|------|-------|--------|
| Pre-flash serial capture | `pre_capture.txt` (DTR/RTS low) | ✓ |
| Byte-verified export | `2026-12-17.csv` (1,319 B / 14 samples) | ✓ |
| MongoDB backup | `2026-12-17_19-23-36`, 407,539,102 bytes, manual success | ✓ |
| Weekly cron backup | healthy | ✓ |
| Private backup dir | `C:\Users\ryans\tracker-backup-20261217-182438` | ✓ |

### Phase 3: Host Qualification — **PASS**

| Item | Value | Status |
|------|-------|--------|
| Native suites | 234/234 passed (16 suites) | ✓ |
| V2 build | SUCCESS (RAM 16.9%, Flash 60.5%) | ✓ |
| Viewer trace | PASS | ✓ |
| Fixture sha256 | `0f99e6c34cdea8a6607cc6b502f54a5f53ddb0f2de6b1801ee61eb93de827940` | ✓ |
| Built ELF sha256 | `f09a9ab1d6b7da6bccd6f9833af7840c57bd46ac7de12cd234351296e28c1daf` | ✓ |

**Evidence:** `qualification/20261217-182752/summary.json`

### Phase 4: API Deploy — **PASS**

| Item | Value | Status |
|------|-------|--------|
| API version | 0.10.0 (file-v1 receipt protocol) | ✓ |
| API build | `aa59d8fd053f2b54` | ✓ |
| Docker image | `latest 7ec1a1aceac8` | ✓ |
| Rollback image | `vega-tracker-ingest:before-rc3` = `00c4ea855604` | ✓ |
| Health gate | passed | ✓ |
| LAN preflight | PASS (`qualification/car-20261217-183052`) | ✓ |
| `/health` | file-v1, mongo=true | ✓ |
| `/info` | 7,093,152 samples / 319 sessions | ✓ |
| `/delivery/{64-hex}` | live | ✓ |

**Evidence:** `qualification/car-20261217-183052/`

**Note — Ingress auth drift:** `susmannet.duckdns.org` currently enforces NO Basic auth (`noauth=200` on `/api/health`). This contradicts AGENTS.md two-layer auth docs. Viewer direct LAN (8031) still enforces auth (`401`). **Recommendation: restore Basic auth on ingress.**

### Phase 5: Device Flash + Qualification — **PARTIAL FAIL**

| Item | Value | Status |
|------|-------|--------|
| Flash | success | ✓ |
| ELF identity | confirmed (prefix `f09a9ab1d6b7da6b`) | ✓ |
| Boot ID | `3fbb5c61` | ✓ |
| Native suites | 234/234 passed | ✓ |
| Device taps (flash run) | 235 events, 0 drops | ✓ |
| Device taps (no-flash run) | 374 events, 0 drops | ✓ |
| Tap 235 (flash run) | harness window miss — device handled it (latencyMs=1096) | ⚠ |
| Tap 374 (no-flash run) | harness window miss — device handled it (latencyMs=1252) | ⚠ |
| Upload receipts | verified (http=200 verified=1) | ✓ |
| Upload traces | `3fbb5c61-00000006-00000001`, `3fbb5c61-00000006-00000002` | ✓ |
| Queue state | pending=0, uploaded=28, failed=1 | ✓ |
| **Latency budget: poll** | **pollMax=59–64 > 30 ms** | **✗ FAIL** |
| **Latency budget: dispatch** | **dispatchMax=106–212 > 100 ms** | **✗ FAIL** |
| Data drops | sampleDrops=0, diskDrops=0 | ✓ |
| Journal loss | logLost=0, clipped=0, journal=1 (ready) | ✓ |
| Unexpected resets | none in this boot | ✓ |

**Evidence:** 
- `qualification/20261217-184714/` (flash run)
- `qualification/20261217-185705/` (no-flash run)
- `qualification/qualify-flash-console.txt` (full console log)
- `qualification/qualify-noflash-console.txt` (no-flash console log)

### Phase 6: Car Deployment Monitoring — **PENDING**

| Item | Value | Status |
|------|-------|--------|
| Physical movement | not available today | PENDING |
| Outdoor GPS fix | required | PENDING |
| Home Wi-Fi upload test | `car_check.py --network home --cycles 2 --seconds 900` | PENDING |
| Outage recovery test | `car_check.py --outage --cycles 2 --seconds 1800` | PENDING |
| Phone hotspot test | not available today | PENDING |

**Note:** Cannot fake or substitute. User answered "Not today" and "No / later" for movement and hotspot. Phase 6 remains PENDING until physical movement is available.

### Phase 7: Root Cause Analysis — **COMPLETE**

#### UI Latency Root Cause

**~1 s draw time:** Software-SPI display driver (`Tracker_ST7735` 5-pin ctor, ui.cpp:30-34) causes full redraw (~1 s) per screen change. No blocking store/filesystem calls on the draw path — audited all render functions (ui.cpp:251-510). The ~1 s `gUi.tick()` is display work alone.

**Latency decomposition:** `latencyMs == drawMs` in every INPUT trace → queue wait ≈ 0; `gUi.tick()` itself is the ~1 s consumer.

**Contention spikes:** ~2.9 s during upload cycles = CPU contention with uploader/BLE tasks.

**Tap 235/374 harness miss:** Device DID handle the taps (trace shows `[INPUT] event=235 type=1 screen=3 latencyMs=1096` and `[INPUT] event=374 type=1 screen=2 latencyMs=1252`). The harness's hardcoded 1.0 s deadline missed the increment. No `--tap-seconds` CLI override exists in qualify.py.

**Latency trajectory:** pollMax grew gradually 46→47→48→49→52→57→59→64 over uptime 10 s→1115 s (exceedance starts at boot, before any tap). dispatchMax grew 0→2→19→44→46→52→106→212, plateauing at 212 from events=30 onward.

**Journal contradiction resolved:** DIAG `journal=%d` is bound to `event_log::ready()` (main.cpp:508) — a boolean availability flag, not an entry count. `journal=1` = journal task ready. The 30 SLOW_UI entries WERE recorded in the journal/trace (rate-limited 10 s, main.cpp:966-971).

### Phase 8: Report — **THIS DOCUMENT**

---

## Detailed Findings

### Critical (must fix before car deployment)

**None identified.** The device is functionally sound: recording, uploading, zero data loss, zero crashes.

### Warnings (should investigate)

#### 1. UI Latency Budgets Exceeded — **FAIL**

| Budget | Observed | Exceedance |
|--------|----------|------------|
| poll latency ≤ 30 ms | pollMax=59–64 ms | 29–34 ms over |
| dispatch latency ≤ 100 ms | dispatchMax=106–212 ms | 6–112 ms over |

**Root cause:** Software-SPI display driver causes ~1 s full redraw per screen change. Contentions with uploader/BLE tasks spike to ~2.9 s.

**Impact:** UI lag during rapid button presses, but no data loss. The device handles all taps correctly (609 taps processed, 0 drops).

**Recommendation:** 
- Investigate hardware SPI for display, or
- Reduce redraw frequency (partial updates instead of full redraw), or
- Accept UI lag as a known limitation for car deployment (data integrity is unaffected).

#### 2. Tap Harness Window Too Short — **INFORMATIONAL**

| Metric | Value |
|--------|-------|
| Taps above 1.0 s window (no-flash run) | 334 / 374 (89%) |
| Latency min | 916 ms |
| Latency max | 2521 ms |
| Latency avg | 1122 ms |

**Root cause:** Harness hardcoded 1.0 s deadline is marginal for the current ~1 s redraw time. No CLI override exists.

**Impact:** Harness reports FAIL on taps that the device DID handle. This is a harness limitation, not a device defect.

**Recommendation:** Increase harness window to 3.0 s, or add `--tap-seconds` CLI override to qualify.py.

#### 3. Ingress Auth Drift — **WARNING**

**Symptom:** `susmannet.duckdns.org` currently enforces NO Basic auth (`noauth=200` on `/api/health`).

**Contradicts:** AGENTS.md two-layer auth docs (susman-ingress + viewer both enforce auth).

**Impact:** Public API endpoint is unprotected. Firmware uploads directly to `http://192.168.86.48:8030` (bypasses ingress), so firmware is unaffected.

**Recommendation:** Restore Basic auth on `susman-ingress` container.

### Informational

#### 1. USB-JTAG Resets (Post-Qualification)

**Symptom:** Two consecutive `BOOT,UNKNOWN,raw0=21` journal entries after the qualification boot ended. Boot `3fbb5c61` terminated at uptime 1,107,905 ms; the journal then recorded the chain `3fbb5c61` → `9750fd3e` → `8f643e4d`.

**Explanation:** `raw0=21` is `USB_JTAG_CHIP_RESET` — the USB-CDC re-enumeration reset class documented in AGENTS.md (dev-machine serial access causes it; opening the port can itself trigger it). Not a firmware defect: vbat healthy (3899 mV) at both transitions, `wifiInFlight=0`, no panic markers, no crash markers anywhere in the journal. Zero data loss and verified-receipt recovery after the resets (see Addendum below).

#### 2. Transient Store Lock Contention (Post-Qualification)

**Symptom:** `SessionStore::Lock: busy, retry 1/4 in 150 ms` observed during rotate + upload.

**Explanation:** Recovered on retry. Expected contention between the BLE sample writer and the uploader task; not a failure and bounded by the retry ladder.

---

## Device State After Qualification (qualification boot `3fbb5c61`)

| Item | Value |
|------|-------|
| Firmware | 3.0-rc3 (verified) |
| Boot ID | `3fbb5c61` |
| ELF prefix | `f09a9ab1d6b7da6b` |
| Recording | YES (fix=1, ble=4, recorded=1097) |
| Battery | 3874 mV (3.874 V) |
| Heap | 134,060 bytes free (minHeap 88,432) |
| Queue | pending=0, uploaded=28, failed=1 |
| Drops | sampleDrops=0, diskDrops=0 |
| Journal | ready=1, logLost=0, clipped=0 |
| Resets | none in this boot |
| Storage | LittleFS 49,152 / 6,160,384 bytes (0% used), 1 session |
| Current session | 2026-12-17, 1,227 bytes, 12 samples (active) |

---

## Post-Qualification Addendum (unattended operation, ~19:06 local)

After the qualification runs concluded, the device was left on the bench and observed via serial. This window exercised two behaviors that Phase 6 would otherwise prove: sustained unattended upload cycles and recovery across resets.

### Unattended cycles 12–19 (boot `3fbb5c61`)

Boot `3fbb5c61` ran ~18.5 minutes unattended after qualification. Upload cycles 12–19 all completed with **receipt verification on the home network** (ACK/REMOVED/PROOF, traces `3fbb5c61-0000000c` … `3fbb5c61-00000013`) — 100% success, no retries, no link failures.

### Resets and recovery

Two consecutive `BOOT,UNKNOWN,raw0=21` (USB_JTAG_CHIP_RESET) entries ended boot `3fbb5c61` at uptime 1,107,905 ms and chained through `9750fd3e` to the current boot `8f643e4d`. Dispositioned as **external USB cause class** (see Informational §1): vbat 3899 mV, `wifiInFlight=0`, no panic markers, zero data loss.

### Current boot `8f643e4d` — verified recovery

| Item | Value |
|------|-------|
| Firmware | 3.0-rc3, ELF prefix `f09a9ab1d6b7da6b` (unchanged) |
| Boot ID | `8f643e4d` |
| Recording | YES — rcState=4 (Ready), rec=1, samples climbing ~3/3 s |
| GPS | fix=1, sats 8–11, hdop 1.3–6.2 |
| Dose NVS | restored (54.2689 → 54.2699 µSv) |
| Battery | ≈3884 mV; heap ≈134 KB |
| BLE peer | RadiaCode-102 `52:43:06:60:20:24` (RC-110 `52:43:06:e0:04:2d` also advertising); one early `status=574` connect failure resolved to Ready |
| Pending drain | 1,227 B file uploaded with verified receipt (`ack=1227/1227`, `stage=verified`) |
| Upload cycle 2 | ok=2/2 verified — traces `8f643e4d-00000002-00000001` / `-00000002`, hashes `eb6e87c0…` (2,444 B) + `0fa19b79…` (201 B) |
| Journal | dropped=0, clipped=0 |

**Conclusion:** unattended operation and reboot recovery both worked end-to-end with verified receipts. The device is recording normally on verified rc3 firmware.

---

## Evidence Files

| Phase | Directory | Contents |
|-------|-----------|----------|
| Phase 2 | `C:\Users\ryans\tracker-backup-20261217-182438\` | private backup dir |
| Phase 3 | `qualification/20261217-182752/` | host-run baseline |
| Phase 4 | `qualification/car-20261217-183052/` | API-only preflight PASS |
| Phase 5 (flash) | `qualification/20261217-184714/` | flash-run evidence |
| Phase 5 (no-flash) | `qualification/20261217-185705/` | no-flash-run evidence |
| Phase 5 console | `qualification/qualify-flash-console.txt` | full console log (flash) |
| Phase 5 console | `qualification/qualify-noflash-console.txt` | full console log (no-flash) |
| Phase 8 | `qualification/final-20261217/` | this report + API snapshots |

---

## Recommendations

1. **Do NOT deploy to car yet.** Investigate UI latency issues first.
2. **Alternatively,** if UI lag is acceptable for car deployment (data integrity is unaffected), proceed with close monitoring.
3. **Restore ingress Basic auth** on `susman-ingress` container.
4. **Consider hardware SPI** for display, or reduce redraw frequency (partial updates).
5. **Increase tap harness window** to 3.0 s, or add `--tap-seconds` CLI override to qualify.py.
6. **Phase 6 remains PENDING** until physical movement is available. Run `car_check.py --network home --cycles 2 --seconds 900` and `--outage --cycles 2 --seconds 1800` when outdoor GPS fix is available.

---

## First Failing Stage with Trace ID

**Stage:** Phase 5 device qualification — tap harness window miss.

**Trace ID:** `3fbb5c61` (boot ID for this session).

**Details:** 
- Flash run: tap 235 not handled within 1.0 s window (device handled it at latencyMs=1096).
- No-flash run: tap 374 not handled within 1.0 s window (device handled it at latencyMs=1252).
- Upload traces: `3fbb5c61-00000006-00000001`, `3fbb5c61-00000006-00000002` (both verified http=200).

**Note:** The device DID handle the taps. The harness window is too short for the current ~1 s redraw time. This is a harness limitation, not a device defect.

---

## Report Metadata

- **Report directory:** `qualification/final-20261217/`
- **Report generated:** 2026-12-17 (UTC); post-qualification addendum appended 2026-12-17 (local evening)
- **Qualification run:** `feature/lock-resilient-uploader` @ `a168890c`
- **Firmware:** 3.0-rc3
- **Device:** Heltec HTIT-Tracker V2 (ESP32-S3FN8)
- **API:** file-v1, version 0.10.0, build `aa59d8fd053f2b54`
- **Branch unchanged:** ✓ (no commits, no pushes, no merges)
- **Device left on verified firmware recording normally:** ✓ (current boot `8f643e4d`, rcState=4, rec=1)

---

**END OF REPORT**