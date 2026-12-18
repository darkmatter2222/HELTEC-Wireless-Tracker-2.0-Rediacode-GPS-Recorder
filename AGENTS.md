# Heltec Tracker — Agent Operating Instructions

> **Active branch** · `feature/lock-resilient-uploader` · [Car deployment and acceptance](docs/CAR_DEPLOY.md). Stay on this branch for rc4. This overrides the historical branch creation and hardware test workflow below. Keep the prior session branches and main untouched. Verify the existing file-v1 API first. RC4 needs no service change. Use the non-destructive car monitor for the field unit.


> **3.0-rc4 · hardware pending** · Use the car runbook above. Retain the RC3 baseline and keep all raw evidence private. Confirm display transfers, physical navigation, unattended home and phone delivery, interrupted transfer recovery and extended operation before any car release.

> **3.0-rc3 · bench qualification 2026-12-17: PARTIAL PASS** · Report: `qualification/final-20261217/REPORT.md` (force-added — `/qualification/` is gitignored; evidence dirs and console logs stay local). Phase 6 (movement + hotspot) and the remote DuckDNS preflight are PENDING; **do not deploy to the car** until the latency finding (pollMax 59-64 ms > 30 ms gate, dispatchMax 106-212 ms > 100 ms gate; root cause = software bit-bang SPI full redraw in `src/ui.cpp`) is dispositioned. [Trace a failure](docs/TRACING.md) — Read the [V3 qualification and handoff](docs/QUALIFICATION.md) before flashing. Back up sessions and deploy the receipt-capable API first. These instructions supersede older guidance about deleting after any 2xx, automatic storage cleanup and home-first retries. The input, BLE and recording workers use separate queues or tasks. Run `python scripts/qualify.py --trials 100000` and record physical checks separately.


Full technical reference for AI agents working in this repo.
Read this **before** making any changes.

This repo is self-contained: firmware, ingest API, and web viewer all live here.

---

## Session Branch Management (MANDATORY — follow before anything else)

A **session** maps 1-to-1 with a Copilot Chat conversation. Every session must
have its own dedicated git branch. These rules act as lifecycle hooks since
Copilot has no native pre/post-turn hooks.

### Session start (do this first, every session)

1. Run `git branch --show-current`.
2. If on **`main`** (or `master`), create and switch to a session branch:
   ```powershell
   git checkout -b copilot/session-YYYYMMDD-HHMMSS
   ```
   Use the actual current local date-time. Example: `copilot/session-20260502-143000`
3. If already on a `copilot/session-*` branch, stay — do not create a second one.
4. Tell the user the active branch name.
5. **Review AGENTS.md and `.github/copilot-instructions.md`** at the start of
   every session. Both documents must be kept in sync with the codebase.
   After making any changes during the session, update both files to reflect
   what changed.

### After every turn that modifies files

**First run the test gate** ([Testing → Workflow](#testing)) — native suites, and
build + flash + device suite when `src/` changed — then commit:

```powershell
git add -A
git commit -m "<type>: <short description>"
git push --set-upstream origin HEAD
```

Commit types: `feat`, `fix`, `refactor`, `docs`, `chore`.

**Never skip this commit and push.** If nothing changed, skip silently.

**Never commit with a failing or ERRORED suite.** The gate is:

1. `pio test -e native` → `238 test cases: 238 succeeded`
2. `pio run -e heltec_tracker_v2` → SUCCESS (if any `src/` file changed)
3. `pio run -e heltec_tracker_v2 -t upload --upload-port COM3`
4. `python scripts\test_device.py --port COM3` → 0 failed (51 records)
5. `python scripts\test_api_ingest.py` + `python scripts\test_api_recompute.py`
   → exit 0 (if any `api/` file changed)
6. `python scripts\render_screens.py` → 6 PNGs (if a `Ui::render*()` layout changed)

New decision logic is not "done" until it is asserted: extract it into the
matching `src/*.h` header-only namespace and add cases to that suite (or create
the suite) in the same turn — see [Testing → Adding a test](#adding-a-test).
When a total changes, `AGENTS.md` and `README.md` are updated in that commit.

### Session wrap-up (when user says "done", "wrap up", "merge")

1. Show a commit summary for the session branch vs main.
2. Ask whether to merge/squash into main or leave the branch open.
3. Never merge without explicit user confirmation.

---

## Repository Structure

```
heltec-tracker/                   <- repo root (was heltec_tracker/ in monorepo)
├── .gitignore
├── AGENTS.md                     # this file
├── RADIACODE_PROTOCOL.md         # full BLE/GATT protocol reference for RadiaCode devices
├── README.md                     # quick-start for humans
├── platformio.ini                # PlatformIO build config
├── hardware/                     # partition tables + 3D-print STL files + assembly assets
│   ├── partitions_tracker.csv    # V1.2 flash partition table (referenced by platformio.ini)
│   ├── partitions_tracker_v2.csv # V2 flash partition table (referenced by platformio.ini)
│   ├── stl/                      # 3D-printable case files
│   │   ├── tracker_v2_case.stl
│   │   ├── tracker_v2_lid.stl
│   │   └── tracker_v2_magsafe_adapter.stl
│   └── img/
│       └── tracker_v2_case_cad.png
├── src/                          # ESP32-S3 firmware (C++)
│   ├── main.cpp                  # setup() / loop(), serial REPL
│   ├── config.h                  # ALL pin assignments + feature flags
│   ├── secrets.h                 # gitignored — WiFi/URL credentials
│   ├── secrets.h.example         # template for secrets.h
│   ├── button.{h,cpp}            # debounced GPIO 0 + long-press engine
│   ├── button_logic.h            # header-only press/screen/dose logic (v2.3)
│   ├── disk_gate.h               # header-only disk-reserve gate + self-heal (v2.4)
│   ├── gps_module.{h,cpp}        # UC6580 GNSS: auto-baud, bestEpochMs()
│   ├── gps_epoch.h               # header-only UTC anchor + projection logic (v2.3)
│   ├── event_log.{h,cpp}         # persistent /system.log ring + reset reasons
│   ├── radiacode.{h,cpp}         # NimBLE central + RadiaCode protocol
│   ├── session_store.{h,cpp}     # SD/SdFat CSV writer + LittleFS backend
│   ├── session_paths.h           # header-only filename grammar + rotation logic (v2.3)
│   ├── ui.{h,cpp}                # ST7735 TFT screens + button state machine
│   ├── wifi_gate.h               # header-only uploader decision logic (v2.3)
│   └── wifi_uploader.{h,cpp}     # FreeRTOS uploader task (core 0)
├── scripts/                      # Python dev-tools (serial, data, mapping, tests)
│   ├── drive.py                  # serial console wrapper: cmd/listen/auto-connect
│   ├── download_sessions.py      # DUMPALL -> CSV files + optional wipe
│   ├── plot_session_map.py       # interactive Folium map from CSV
│   ├── overnight_watch.py        # log-tailing watchdog with reconnect
│   ├── capture_boot.py           # trigger ESP32 reset via DTR/RTS, capture boot log
│   ├── render_screens.py         # regenerate TFT screen PNG mockups (Pillow)
│   ├── import_tracks.py          # bulk-import RadiaCode app track exports (--merge)
│   ├── test_device.py            # on-device integration suite (51 records, COM3)
│   ├── elf_decode.py             # firmware ELF: header/sections/sym/addr2line (v2.3)
│   ├── lfs_rescue_read.py        # chunked raw flash reader (full-volume LFS rescue, v2.4)
│   ├── sink_server.py            # fixed-rate TCP sink for WDT/chunk repros
│   ├── test_api_ingest.py        # API smoke test: POST /ingest/csv round trip
│   └── test_api_recompute.py     # API smoke test: /admin/recompute-sessions
├── test/                         # Native (host-PC) Unity suites, one dir per suite
│   ├── test_button_native/            # blogic:: press + screen/dose logic
│   ├── test_battery_native/           # LiPo voltage-to-percent table
│   ├── test_csv_schema_native/        # 12-column schema + timestamp gate
│   ├── test_disk_gate_native/         # dgate:: disk-reserve gate + self-heal
│   ├── test_dose_persistence_native/  # NVS write-gate decision
│   ├── test_gps_epoch_native/         # gepoch:: anchor + projection
│   ├── test_gps_transition_native/    # GPS fix transition detector
│   ├── test_lfs_geometry_native/      # LittleFS volume-geometry gate
│   ├── test_line_count_native/        # O(1) buffered newline counter
│   ├── test_link_health_native/       # BLE link-stall watchdog
│   ├── test_session_paths_native/     # spath:: filename grammar + rotation
│   ├── test_wifi_gate_native/         # wgate:: uploader decisions
│   ├── test_wifi_cycle_sim_native/    # full-cycle simulator, injected scenarios
│   └── test_wifi_network_select_native/  # dual-profile + Basic Auth checks
├── infra/
│   └── duckdns/                  # DuckDNS dynamic DNS — Docker Compose (server-side)
│       ├── .env                  # real token — gitignored, lives only on server
│       ├── .env.example          # template (safe to commit)
│       ├── .gitignore            # ensures .env is never committed
│       └── docker-compose.yml
├── api/
│   └── vega-tracker-ingest/      # Radiological Map Ingest API — FastAPI service (Docker)
│       ├── .env                  # real credentials — gitignored
│       ├── .env.example          # template
│       ├── tracker_ingest_api.py # main FastAPI app
│       ├── deploy.ps1            # deploy to remote server over SSH
│       ├── docker-compose.yml
│       ├── Dockerfile
│       ├── requirements.txt
│       └── client_sample.py
└── web/
    └── vega-tracker-viewer/      # Radiological Map Viewer — React + Vite (Docker/nginx)
        ├── .env                  # real credentials — gitignored
        ├── .env.example          # template
        ├── src/                  # React source
        ├── deploy.ps1            # deploy to remote server over SSH
        ├── docker-compose.yml
        ├── Dockerfile
        ├── nginx.conf
        └── package.json
```

---

## Server & Credentials

### Target server

**CRITICAL — SSH authentication**: ALWAYS use `ssh -i ~/.ssh/id_rsa darkmatter2222@192.168.86.48`.
NEVER ask the user for a password. The key `~/.ssh/id_rsa` is already on this machine and works without any password prompt. Do not use `sudo` directly via SSH because the user account does not have NOPASSWD sudo; use sudo only when the user explicitly asks for firewall/system changes.

| Item                  | Value                               |
|-----------------------|-------------------------------------|
| Server IP             | 192.168.86.48                       |
| SSH user              | darkmatter2222                      |
| SSH key               | ~/.ssh/id_rsa  (**use always, never ask for password**) |
| API port              | 8030 (Radiological Map Ingest)      |
| Viewer port           | 8031 (Radiological Map Viewer)      |
| MongoDB port          | 27017 (host-native, not in Docker)  |
| MongoDB auth source   | admin                               |

### MongoDB connection

```
mongodb://ryan:Welcome123%21@host.docker.internal:27017/?authSource=admin
```

- User: `ryan`
- Password: `Welcome123!` (URL-encoded as `Welcome123%21`)
- Database: `radiacode`
- Collections: `tracker_samples`, `tracker_sessions`, `tracker_uploads`,
  `tracker_backups`, `tracker_missions`, `tracker_analyses`

Credentials are stored in:
- `api/vega-tracker-ingest/.env` (for the ingest API Docker container)
- Credentials are gitignored — copy from `.env.example` on a new machine.

### The .env files (gitignored, but committed credentials are below for setup)

`api/vega-tracker-ingest/.env`:
```
SSH_USER=darkmatter2222
SSH_HOST=192.168.86.48
SSH_KEY_PATH=~/.ssh/id_rsa
REMOTE_PATH=/home/darkmatter2222/vega-tracker-ingest
API_PORT=8030
MONGO_URI=mongodb://ryan:Welcome123%21@host.docker.internal:27017/?authSource=admin
MONGO_DB=radiacode
MONGO_SAMPLES_COLLECTION=tracker_samples
MONGO_SESSIONS_COLLECTION=tracker_sessions
```

`web/vega-tracker-viewer/.env`:
```
SSH_USER=darkmatter2222
SSH_HOST=192.168.86.48
SSH_KEY_PATH=~/.ssh/id_rsa
REMOTE_PATH=/home/darkmatter2222/vega-tracker-viewer
WEB_PORT=8031
API_BASE=http://192.168.86.48:8030
```

`infra/duckdns/.env` (lives only on server at `~/docker/duckdns/.env` — never in repo):
```
DUCKDNS_SUBDOMAINS=susmannet
DUCKDNS_TOKEN=<token — see DuckDNS account page>
```

---

## Hardware

### Board: Heltec HTIT-Tracker V2

- **MCU**: ESP32-S3FN8 + SX1262 LoRa + UC6580 GNSS + ST7735 0.96" TFT (160x80)
- **PlatformIO env**: always `heltec_tracker_v2` — NEVER `heltec_tracker_v1_2`
  (V1.2 env inverts the display; produces a solid white screen on V2 hardware)
- **Panel offsets**: `XSTART=0 / YSTART=24`, `invertDisplay(false)`
- **Upload port**: COM4 (this dev machine); auto-detected by PlatformIO
- **Flash partition**: `hardware/partitions_tracker_v2.csv`

### GPIO assignments (do NOT reuse these)

| Pin(s)         | Function                                  |
|----------------|-------------------------------------------|
| 38,39,40,41,42 | TFT CS/DC/RST/SCLK/MOSI                  |
| 21             | TFT backlight (HIGH = on)                 |
| 33, 34         | UC6580 GNSS UART RX/TX (UART1)            |
| 3              | VTFT/VGNSS rail enable (HIGH = on)        |
| 2              | VBAT divider enable (HIGH only on sample) |
| 1              | VBAT ADC1_CH0                             |
| 0              | USER button (active LOW)                  |
| 19, 20         | USB D+/D-                                 |
| 4,5,6,7        | SD MISO/SCK/MOSI/CS (FSPI/SPI2)          |
| Internal       | SX1262 LoRa SPI                           |

### SD card: HiLetgo HW-125

**Critical**: wire VCC to Heltec 5V, NOT 3V3. The onboard AMS1117-3.3V LDO
needs at least 4.4 V input. At 3V3 the card gets ~2 V and will not respond.
This burned a full debug session — see Lessons Learned.

| HW-125 | Heltec | Notes              |
|--------|--------|--------------------|
| GND    | GND    |                    |
| VCC    | 5V     | feeds onboard LDO  |
| MISO   | GPIO 4 |                    |
| MOSI   | GPIO 6 |                    |
| SCK    | GPIO 5 |                    |
| CS     | GPIO 7 |                    |

---

## Firmware Build & Flash

```powershell
# Always run from the repo root
cd <repo-root>

# Build
pio run -e heltec_tracker_v2

# Flash (device on COM4)
pio run -e heltec_tracker_v2 -t upload

# Flash with explicit port
pio run -e heltec_tracker_v2 -t upload --upload-port COM4

# Capture boot sequence (native USB-CDC needs this helper)
python scripts\capture_boot.py

# Live serial tail
python scripts\drive.py listen 30
```

**Firmware version**: tracked in `src/config.h` as `FW_VERSION`.
Current: `2.4`.

---

## Secrets (Firmware)

`src/secrets.h` is gitignored. Create it from `src/secrets.h.example`:

```cpp
namespace secrets {
  // ---- Primary (home) Wi-Fi ----
  constexpr const char* WIFI_SSID     = "YourHomeNetwork";
  constexpr const char* WIFI_PASSWORD = "YourHomePassword";
  constexpr const char* INGEST_URL    = "http://192.168.86.48:8030/ingest/csv";

  // ---- Secondary (mobile hotspot) Wi-Fi — optional ----
  // Leave WIFI_SSID2 empty ("") to disable hotspot fallback.
  constexpr const char* WIFI_SSID2     = "";   // e.g. "Ryan's iPhone"
  constexpr const char* WIFI_PASSWORD2 = "";
  constexpr const char* INGEST_URL2    = "https://susmannet.duckdns.org/api/ingest/csv";

  // ---- HTTP Basic Auth for the internet-facing endpoint ----
  // Applied ONLY when uploading via INGEST_URL2.
  constexpr const char* INGEST_USER = "";   // nginx proxy username
  constexpr const char* INGEST_PASS = "";   // nginx proxy password

  constexpr uint32_t UPLOAD_INTERVAL_MS    = 60000;   // 60s
  constexpr uint32_t WIFI_CONNECT_TIMEOUT_MS = 25000; // 25s per SSID attempt
}
```

**Dual-network upload (v0.9.0)**:
- Each upload cycle tries the **home** SSID first; if the AP is not found after
  `WIFI_CONNECT_TIMEOUT_MS` (25 s), tries the **hotspot** SSID.
- Whichever connects, uploads to its paired `INGEST_URL` / `INGEST_URL2`.
- `INGEST_URL2` supports `https://` — TLS certificate verification is intentionally
  skipped (`WiFiClientSecure::setInsecure()`), avoiding the need to embed a CA chain.
- When uploading via the remote network, `Authorization: Basic <base64>` is added
  automatically if `INGEST_USER` / `INGEST_PASS` are non-empty.
- `WIFISTAT` serial command now includes `net=home|remote|none` to show which
  network was used on the last cycle.
- Feature is disabled only when NEITHER profile has a complete SSID+URL pair.

---

## Firmware Subsystems

### BLE / RadiaCode — `radiacode.{h,cpp}`

> **Full BLE protocol reference** (GATT profile, frame format, all commands,
> DATA_BUF decoder, VS/VSFR tables, model quirks): see **[RADIACODE_PROTOCOL.md](RADIACODE_PROTOCOL.md)**

- NimBLE-Arduino 1.4.x; service UUID `e63215e5-7003-49d8-96b0-b024798fb901`
- States: `Idle → Scanning → Connecting → Initializing → Ready → Disconnected`
- **Critical build flags** (in `platformio.ini`) for RC-110 BT5 extended advertising:
  - `CONFIG_BT_NIMBLE_EXT_ADV=1`
  - `CONFIG_BT_NIMBLE_MAX_EXT_ADV_INSTANCES=0`
  - `CONFIG_BT_NIMBLE_EXT_ADV_MAX_SIZE=255`
  - `CONFIG_BT_CTRL_SCAN_DUPL_TYPE_DATA_DEVICE=1`
  - `CONFIG_BT_CTRL_SCAN_DUPL_TYPE=2`
- Pinned-target address (NVS key `pinned_peer`) prevents reconnect to wrong peer
- Name auto-grab pattern (NVS key `grab_pat`) connects immediately to any peer whose name matches
- Call `secureConnection()` immediately after connect for RC-110

### GPS — `gps_module.{h,cpp}`

- UC6580 on UART1 (RX=33, TX=34); auto-baud sweep 115200→9600→38400→57600
- **`bestEpochMs()`**: anchors UTC+millis pair on each GPS fix, advances
  monotonically through GPS outages so timestamps never stall or duplicate
- Samples skipped until `bestEpochMs() >= MIN_VALID_TS_MS` (2020-01-01)
  to prevent `millis()`-since-boot from poisoning session timestamps
- Serial log: `[GPS] UTC anchor set: ...` / `[GPS] UTC anchor refreshed: ... (drift Xms)`
- All of that arithmetic is `gepoch::` in `src/gps_epoch.h` (header-only, also
  compiled by `test_gps_epoch_native`): `composeUtcMs`, `shouldReanchor`
  (fresh age < 5 s, paced 30 s), `millisAnchorFor`, `project`, `driftMs`, and the
  single `MIN_VALID_TS_MS` constant (v2.3)

### Session Storage — `session_store.{h,cpp}`

- Primary: SdFat on FSPI (GPIO 4-7)
- Fallback: LittleFS (5.9 MB partition) — currently disabled
  (`cfg::SD_REQUIRED = true`), failure is a hard error on screen
- CSV schema: `timestampMs,uSvPerHour,cps,latitude,longitude,deviceId,speedKph,bearingDeg,altitudeM,hdop,event,accuracyM`
- The filename grammar (`<day>.csv` active vs `<day>.<bootMs>.up.csv` pending) and
  the open/rotate decisions are `spath::` in `src/session_paths.h`, shared with
  `test_session_paths_native`; the `.cpp` files only wrap the results in Strings (v2.3)
- Sessions are append-only; `removeSession()` refuses to delete active session
- Serial log on start/stop: `[REC] START: id=...` / `[REC] STOP: id=... samples=N`

### TFT UI — `ui.{h,cpp}`

- ST7735 landscape rotation=1; 160×80; colors: GREEN `#00E676`, RED, DIM_GREY
- Screens cycled by short-press: STATS → GPS → STORAGE → DOSE → STATS; PICKER entered via long-press on STATS
- The button engine and the screen/picker cursor modulus live in
  `src/button_logic.h` (namespace `blogic`, header-only, shared with
  `test_button_native`): `poll()` stamps `pressStartMs` on the first *debounced*
  low read, fires LONG once while still held, and reports SHORT only when no long
  fired; the dose field's µSv→mSv switch and decimals ladder are
  `useMillisievert()` / `mantissaDecimals()` so the 5-char box never overflows (v2.3)
- **Header status bar** (v0.3.5): RC state badge (GREEN=OK, AMBER=scanning/init, RED=disconnected);
  GPS badge (GREEN=3D fix, RED=no fix); battery with color threshold; recording dot always visible
  (dim outline = idle, filled red = recording)
- **STATS screen** (v0.9.4): top row has "DOSE nSv/h" label (x=4..63) AND "Smp NNNNN" sample
  counter (x=100..157). Counter shows `sampleCount()` — samples in the current active recording
  file. Counts UP as samples are recorded; RESETS to 0 after each upload cycle (file rotated).
  Gives user a live "buffered / awaiting upload" indicator. Color: COL_GREEN when recording + RC
  Ready (actively filling); COL_DIM otherwise.
- **STATS screen footer** (v0.3.5): Shows GPS positional accuracy `+/- X.Xm  hdop Y.Y` (green)
  when RC connected and GPS fix; `GPS: searching...` (amber) when no fix; `Hold: pick RC` when disconnected.
  Replaces the old RC-address + `*noGPS` footer.
- **GPS screen footer** (v0.3.5): Shows smoothed bearing `Hdg NNN deg` when fix is locked (same
  bearing logged to CSV via `bearingFromHistory()`); `Fix OK` if bearing not yet computed; reverts
  to `Acquiring fix outdoors` only when there is no GPS fix.
- **DOSE screen** (v0.5.0): Dedicated cumulative dose accumulator screen.
  - Integrates `µSv/hr × dt` every ~1 Hz sample; displays total in µSv (auto-switches to mSv ≥ 1 000 µSv).
  - Layout: `TOTAL DOSE` + `since reset` labels (y=14); large 5-char value at size-3 (y=24, 24 px tall);
    unit label `uSv`/`mSv` at size-1 (x=96, y=32); separator line (y=50); instantaneous `Rate: X.XXX uSv/h`
    (y=56); `Hold: reset dose` hint (y=68).
  - Value persisted to NVS (Preferences namespace `"dose"`, key `"usv"`) every
    `cfg::DOSE_NVS_SAVE_INTERVAL_MS` (30 s) so accumulated total survives crashes and reboots.
  - Long-press on DOSE screen emits `ACTION_RESET_DOSE` → `main.cpp::resetDose()` zeroes accumulator
    and writes `0.0` to NVS immediately. Serial logs: `[DOSE] reset by user (was X.XXXX uSv)`.
  - Heartbeat `[HB]` extended with `dose=X.XXXXuSv` field.
  - `gUi.setTripDose(float)` called each main-loop iteration to push latest value to the UI.
- **STORAGE screen long-press** (v0.9.1): Long-press emits `ACTION_FORCE_SYNC` → `gWifi.requestNow()`.
  Immediately kicks the upload task, bypassing any exponential backoff countdown. Footer hint
  `Hold: sync now` shown at y=72 when Wi-Fi is configured. GPS long-press still advances the screen.
  STORAGE screen layout (v0.9.1): y=14 REC/AUTO/Samp; y=26 Day; y=38 Disk%; y=50 bar; y=56 Pending;
  y=64 Wi-Fi status; y=72 `Hold: sync now` hint.
- **STORAGE screen while battery-gated** (v2.3): the Wi-Fi line reads
  `Wi-Fi: batt low X.XXV` (COL_AMBER) and the y=72 hint changes to
  `Charge pack to sync`, because a `SYNC` poke cannot do anything until the
  pack recovers. Previously both lines kept their normal text, so a gated
  uploader looked identical to a stuck one. `requestNow()` also stamps
  `nextAttempt_ = millis()` so the countdown reads "soon" during a poked cycle.

### Wi-Fi Uploader — `wifi_uploader.{h,cpp}`

- FreeRTOS task pinned to core 0 (keeps BLE/GPS on core 1 uninterrupted)
- Uploads completed sessions via `POST /ingest/csv` every 60 seconds
- Deletes session file from SD after successful 2xx response
- Headers: `X-Session-Id`, `X-Device-Id`, `X-Tracker-Id`, `X-Firmware`
- Body is sent as **line-aligned 8 KB chunks** (`cfg::UPLOAD_CHUNK_BYTES`) over one
  keep-alive connection, with `esp_task_wdt_reset()` between chunks (v2.2)
- Pure decision logic (gate hysteresis, charge trend, connect budget model,
  line-aligned chunk arithmetic, WDT window arithmetic, retry ladder, cadence
  choice, self-heal gate, `WL_*` / phase / skip decoding) lives in
  `src/wifi_gate.h` (namespace `wgate`) and is included **directly** by the
  native suites, so a test can never drift from the code that runs on the
  device (v2.3). `main.cpp` decodes `phase=` through `wgate::phaseName` for the
  same reason, and `taskLoop()` uses `wgate::nextGapMs` /
  `wgate::selfHealNeeded` instead of inline arithmetic.

**Battery gate (v2.3, Schmitt latch)** — `WifiUploader::vbatGateAllows()`:

| State | Condition |
|-------|-----------|
| opens (radio allowed) | `vbat >= cfg::VBAT_MIN_FOR_WIFI` (3.60 V) |
| holds open | `vbat > cfg::VBAT_GATE_FLOOR` (3.45 V) |
| re-blocks | `vbat <= cfg::VBAT_GATE_FLOOR` |
| unmeasured (`vbat <= 0`) | always allowed (ADC sample pending at boot) |

A gated cycle logs `skip vbat=...V gate=closed floor=3.45V chg=N pend=N bytes=N`
to serial **and** `/system.log`, increments `skippedByBattery()`, and leaves both
`uploadedCount()`/`failedCount()` untouched — a battery skip is not a link
failure, so it deliberately does **not** ramp the exponential backoff.

**Per-cycle diagnostics** (v2.3, all readable through `WIFISTAT`):
`vbatGateOpen()`, `lastSkipReason()` (`wgate::SkipReason`), `lastSkipVbatMv()`,
`skippedByBattery()`, `charging()`, `connectAttempts()`, `lastConnectMs()`,
`lastChunks()`, `lastCycleMs()`, `lastCycleBytes()`, `lastConnectStatus()`.

---

## Serial Console Reference

Connection: 115200 baud, USB-CDC. Type `?` for the live list on device.

| Command           | Effect |
|-------------------|--------|
| `?`               | command list |
| `s [secs]`        | BLE scan (default 15s; `RADIACODE_SCAN_MS` only governs auto-reconnect) |
| `l`               | list scan results (index, address, addrType, RSSI, name) |
| `c <idx>`         | connect to scan result by index |
| `c <addr> <type>` | connect to raw BLE address with type (0=public, 1=random) |
| `x`               | cancel scan / disconnect |
| `f`               | forget saved peer + trigger immediate rescan |
| `D`               | disconnect, keep pinned peer |
| `t <pattern>`     | set auto-grab name pattern (e.g. `t RadiaCode`); bare `t` clears |
| `g`               | GPS quick status (baud, fix, sats, hdop, age) |
| `LS`              | list sessions (id, bytes, samples) |
| `DUMP <id>`       | stream one session CSV to serial |
| `DUMPALL`         | stream all session CSVs |
| `WIPE <count>`    | delete all sessions; count must match `LS` output (safety guard) |
| `STATFS`          | filesystem usage (bytes used/total, session count) |
| `SDSTAT`          | SD / LittleFS backend status |
| `LOG`             | dump the persistent `/system.log` ring (both files + byte-total footer) |
| `LOGCLEAR`        | erase the persistent event log (session CSVs are untouched) |
| `GPASSTHRU [s]`   | pipe raw GPS NMEA to serial (default 10s) |
| `GREBAUD`         | re-probe GPS baud rates |
| `SYNC`            | force immediate Wi-Fi upload cycle |
| `WIFISTAT`        | Wi-Fi uploader diagnostics — 3 decoded lines, see format below (v2.3) |
| `REBOOT`          | soft-reset device; LittleFS/SD data is safe (use to force self-heal manually) |

Commands that **do not exist** (do not add them):
- `HB` — heartbeat is automatic every 3s, no serial trigger
- `START` / `STOP` — recording is button-only, no serial toggle
- `RM <id>` — `removeSession()` is internal, not serial-exposed
- `WIPE` (no count) — prints usage; count arg is mandatory
- `REBOOT` (with args) — takes no arguments; bare `REBOOT` is the only valid form

Heartbeat format (every 3 s):
```
[HB] uptime=Xs fix=N sats=N hdop=H acc=A.Am gpsB=N gpsAge=Xms baud=N rcState=N rec=0/1 samples=N life=N dose=X.XXXXuSv
```
Fields are `key=value` and are only ever appended at the end, so parse them by
key: `acc` is the metre-level fix accuracy (`-1.0` before the first fix),
`samples` is the open day-file count (resets on rotate) and `life` is the
monotonic per-boot counter.

`WIFISTAT` format (v2.3 — three lines, every enum decoded):
```
[WIFI] enabled=1 busy=0 phase=idle net=home uploaded=29 failed=0 consec=0 lastAttempt=123456ms lastSuccess=180912ms lastHttp=200 heap_free=211304
[WIFI] gate=open vbat=3.82V open>=3.60V close<=3.45V chg=1 skip=none(0) skipMv=-1 batterySkips=8
[WIFI] connect attempts=1 last=3807ms status=3(CONNECTED) | cycle ms=247900 bytes=5542309 chunks=687 nextIn=5012ms
```

| Field | Meaning |
|-------|---------|
| `phase=` | `disabled` / `idle` / `backoff` / `connecting` / `posting` / `disconnecting` |
| `consec=` | consecutive link failures driving the backoff multiplier (battery skips excluded) |
| `gate=` | `open` = PA allowed, `close` = latched below the floor |
| `chg=` | 1 = pack measurably charging (>= `cfg::VBAT_CHARGE_RUN` rising samples) |
| `skip=` | last no-HTTP reason: `none` / `battery` / `no_pending` / `disabled` / `lock_busy` (store mutex stayed contended past the bounded retry; not a link failure, so it never ramps the backoff) |
| `skipMv=` | mV of the VBAT sample that produced that decision (-1 = not a battery skip) |
| `batterySkips=` | total cycles ended early on the gate since boot |
| `status=` | `WL_*` driver code of the last association, decoded (6 = `DISCONNECTED` = AP absent, 4 = `CONNECT_FAILED` = refused/wrong password) |
| `chunks=` / `bytes=` | drain accounting for the last cycle; reconcile byte-for-byte with `LS` |
| `nextIn=` | ms until the next scheduled cycle (-1 = never scheduled) |

`/system.log` `WIFI` entries (v2.3 field set):
```
<n>,WIFI,cycle_start files=15 bytes=5542309
<n>,WIFI,cycle_done ok=15/15 bytes=5542309 chunks=687 ms=247900
<n>,WIFI,connect_fail attempts=2 last_status=6(DISCONNECTED)
<n>,WIFI,skip vbat=3.36V<3.60V gate=closed floor=3.45V chg=1 pend=15 bytes=5542309
```

Serial lines emitted by the uploader (v2.3):
```
[WIFI] gate: vbat open>=3.60V close<=3.45V | connect budget=25000ms/profile | tx_applied=1 tx_raw=34
[WIFI] gate OPEN vbat=3.82V (opens>=3.60V closes<=3.45V) chg=0        # only on state change
[WIFI] skip=no_pending radio=off heap_free=184796                     # idle cycle, radio untouched
[WIFI] profiles=2 timeout=25000ms worst_case=50700ms
[WIFI] trying 'Dr.Nerd' (budget 25000ms)...
[WIFI] connected ip=192.168.86.29 rssi=-44 dBm in 612ms ch=11
[WIFI] home ok in 612ms net=home
[WIFI] '<ssid>' timeout status=6(DISCONNECTED) after 25000ms
[UPLOAD] cycle start; 1 file(s) pending bytes=662 heap_free=182460 vbat=3.85V gate=open chg=0
[UPLOAD] <sid> OK http=200 164ms file_bytes=662 chunks=1 rate=4036B/s resp={...}
[UPLOAD] <sid>: chunk 3/196 failed at 16384/1604185 bytes http=-3
[UPLOAD] cycle_done ok=1/1 bytes=662 chunks=1 ms=278 heap_free=182252
```
`tx_raw` is the PA readback in 0.25 dBm units: 34 = 8.5 dBm (applied),
78 = 19.5 dBm (default, setter was a no-op).

---

## DuckDNS Dynamic DNS (infra/duckdns)

Keeps `susmannet.duckdns.org` pointed at the home server's current public IPv4 address.
Fully automated — no manual intervention ever needed.

| Item              | Value                                          |
|-------------------|------------------------------------------------|
| Container name    | `duckdns`                                      |
| Image             | `lscr.io/linuxserver/duckdns:latest`           |
| Subdomain         | `susmannet` → `susmannet.duckdns.org`          |
| Update interval   | every 5 minutes (built into linuxserver image) |
| Restart policy    | `unless-stopped` (survives reboots)            |
| Server path       | `~/docker/duckdns/`                            |
| Timezone          | America/New_York                               |
| Ports exposed     | none                                           |

The `.env` file with the real token lives **only on the server** at
`~/docker/duckdns/.env`. It is never in the repo. The repo contains only
`infra/duckdns/.env.example` as a safe template.

### Public URLs

| URL                                      | Description                       |
|------------------------------------------|-----------------------------------|
| `https://susmannet.duckdns.org/tracker/` | Radiological Map Viewer           |
| `https://susmannet.duckdns.org/api/`     | Radiological Map Ingest API       |
| `https://susmannet.duckdns.org/`         | 302 redirect → `/tracker/`        |

Traffic flows: browser → router (443 forwarded) → `susman-ingress` nginx → upstream service.
Local direct access (192.168.86.48:8031 / 8030) is preserved for firmware and LAN tools.

### Hairpin NAT — accessing DuckDNS URL from the same LAN

The router does **not** support hairpin NAT (loopback to its own public IP from inside the LAN).
This means `susmannet.duckdns.org` cannot be reached by devices on the same local network
(`192.168.86.x`) unless the DNS for that name is overridden to point at the LAN IP.

**Workaround: add a Windows hosts file entry on your dev machine** (run once in Admin PowerShell):
```powershell
Add-Content 'C:\Windows\System32\drivers\etc\hosts' "`n192.168.86.48`tsusmannet.duckdns.org"
ipconfig /flushdns
```
After adding this entry, `https://susmannet.duckdns.org/tracker/` works from your dev machine.
External devices (phone on cellular, any other network) work without this entry.

The server itself is confirmed reachable externally — check nginx logs for external IPs:
```powershell
ssh -i ~/.ssh/id_rsa darkmatter2222@192.168.86.48 "docker logs susman-ingress 2>&1 | grep susmannet | grep -v '172\.' | tail -10"
```

### susman-ingress nginx integration

`susmannet.duckdns.org` is served by the **existing `susman-ingress`** container
(`~/docucraft/docker-compose.prod.yml`). The nginx template at
`~/docucraft/nginx/nginx.conf.template` was extended with:
- HTTP server block (port 80): ACME challenge passthrough + redirect to HTTPS
- HTTPS server block (port 443):
  - `/tracker/` → `http://192.168.86.48:8031/` (vega-tracker-viewer, prefix stripped)
  - `/api/` → `http://192.168.86.48:8030/` (vega-tracker-ingest, prefix stripped)
  - `location = /` → 302 redirect to `/tracker/`
  - **HTTP Basic Auth** on the entire domain (`auth_basic "Radiological Map"`)

SSL: Let's Encrypt cert issued via HTTP-01 webroot challenge using the shared
`docucraft_susman-certbot-www` volume. Cert path in the shared `docucraft_susman-certs`
volume: `/etc/nginx/certs/live/susmannet.duckdns.org/`. Auto-renewed by the
`docucraft-certbot-renew-1` container (every 12 h, `certbot renew`).

The viewer's `API_BASE` on the server (`~/vega-tracker-viewer/.env`) is set to
`/api` (relative path). This means the browser resolves API calls against its own
origin — works for both the public DuckDNS URL and direct LAN IP access.

### HTTP Basic Auth (susmannet.duckdns.org)

All routes on `susmannet.duckdns.org` (tracker, API, root redirect) require
HTTP Basic Auth. The firmware uploads directly to `http://192.168.86.48:8030`
(bypasses the ingress proxy entirely) and are NOT affected.

**Auth is enforced at two layers:**
1. **`susman-ingress`** (port 443) — protects all public HTTPS traffic
2. **`vega-tracker-viewer`** (port 8031) — also enforces auth on direct LAN access

Both use the same credentials, generated identically via `openssl passwd -apr1`.

**How it works:**
- `entrypoint.sh` (susman-ingress) and `10-config.sh` (viewer) each read
  `TRACKER_USER` and `TRACKER_PASS` env vars at container startup.
  `openssl passwd -apr1` generates an Apache-compatible MD5-crypt hash and
  writes it to `/etc/nginx/tracker_htpasswd` (mode 644).
- If either var is unset, a dummy `disabled:!` entry is written — nginx starts
  but no password will ever match (effectively locks the site).
- `htpasswd` file permissions must be **644** (not 600): nginx worker process
  runs as the `nginx` user inside the container, not as root.
- The viewer's `Dockerfile` includes `RUN apk add --no-cache openssl` to ensure
  openssl is available in the `nginx:alpine` runtime stage.

**Credentials are stored in `~/docucraft/.env` on the server** (gitignored):
```
TRACKER_USER=<username>
TRACKER_PASS=<password>
```
The `docker-compose.prod.yml` passes them through:
```yaml
environment:
  - DOMAIN=${DOMAIN:-docucraft.hobbytimewith.me}
  - TRACKER_USER=${TRACKER_USER:-}
  - TRACKER_PASS=${TRACKER_PASS:-}
```

The viewer's `~/vega-tracker-viewer/.env` also holds the credentials:
```
TRACKER_USER=<username>
TRACKER_PASS=<password>
```
And `~/vega-tracker-viewer/docker-compose.yml` passes them through:
```yaml
environment:
  TRACKER_USER: ${TRACKER_USER:-}
  TRACKER_PASS: ${TRACKER_PASS:-}
```

**To change credentials:**
```powershell
# Edit on server
ssh -i ~/.ssh/id_rsa darkmatter2222@192.168.86.48
# Update TRACKER_USER / TRACKER_PASS in both:
#   ~/docucraft/.env  (susman-ingress)
#   ~/vega-tracker-viewer/.env  (viewer direct)
# Then restart both:
cd ~/docucraft && docker compose -f docker-compose.prod.yml up -d susman-ingress
cd ~/vega-tracker-viewer && docker compose up -d
```

**To verify auth:**
```powershell
# Public HTTPS proxy (should return 401 then 200)
ssh -i ~/.ssh/id_rsa darkmatter2222@192.168.86.48 "curl -sk -o /dev/null -w '%{http_code}' -H 'Host: susmannet.duckdns.org' https://localhost/tracker/"
ssh -i ~/.ssh/id_rsa darkmatter2222@192.168.86.48 "curl -sk -o /dev/null -w '%{http_code}' -u 'USER:PASS' -H 'Host: susmannet.duckdns.org' https://localhost/tracker/"
# Direct LAN viewer port (should also return 401 then 200)
ssh -i ~/.ssh/id_rsa darkmatter2222@192.168.86.48 "curl -s -o /dev/null -w '%{http_code}' http://localhost:8031/tracker/"
ssh -i ~/.ssh/id_rsa darkmatter2222@192.168.86.48 "curl -s -o /dev/null -w '%{http_code}' -u 'USER:PASS' http://localhost:8031/tracker/"
```

### Initial deploy / re-deploy

```powershell
# Copy compose file to server
scp infra/duckdns/docker-compose.yml darkmatter2222@192.168.86.48:~/docker/duckdns/

# Write .env on server (replace token as needed)
ssh darkmatter2222@192.168.86.48 "printf 'DUCKDNS_SUBDOMAINS=susmannet\nDUCKDNS_TOKEN=<your-token>\n' > ~/docker/duckdns/.env"

# Start container
ssh darkmatter2222@192.168.86.48 "cd ~/docker/duckdns && docker compose up -d"
```

### Verify

```powershell
# Check container is running
ssh darkmatter2222@192.168.86.48 "docker ps --filter name=duckdns"

# Check logs (should show "successful" within first update cycle)
ssh darkmatter2222@192.168.86.48 "docker logs duckdns 2>&1 | tail -5"

# Manual API hit to confirm token is valid
ssh darkmatter2222@192.168.86.48 "curl -s 'https://www.duckdns.org/update?domains=susmannet&token=<your-token>&ip='"
# Expected: OK

# DNS resolution
ssh darkmatter2222@192.168.86.48 "nslookup susmannet.duckdns.org"
```

### Notes

- Do not include `UPDATE_IP=ipv4` unless auto-detection fails; omitting it lets
  DuckDNS detect the public IPv4 itself.
- A `502 Bad Gateway` in the logs on first startup is a transient DuckDNS server
  blip — not a config error. The 5-minute retry cycle resolves it automatically.
  Verify with `curl` if you see it.

---

## Deploy Ingest API (vega-tracker-ingest)

Branded: **Radiological Map Ingest API**. Docker container name is `vega-tracker-ingest` (server-side infrastructure name; not renamed to avoid orphaning running containers).

```powershell
cd api\vega-tracker-ingest
.\deploy.ps1              # copy + build + start container
.\deploy.ps1 -TestOnly    # health check only
.\deploy.ps1 -SkipCopy    # rebuild container without re-copying files
```

What `deploy.ps1` does:
1. Reads `.env` for SSH creds, remote path, port, Mongo URI
2. `rsync`/`scp` source to `darkmatter2222@192.168.86.48:/home/darkmatter2222/vega-tracker-ingest`
3. `docker compose up --build -d` on the remote
4. Polls `GET /health` until healthy

Verify manually:
```powershell
ssh darkmatter2222@192.168.86.48 "curl -s http://localhost:8030/health"
ssh darkmatter2222@192.168.86.48 "curl -s http://localhost:8030/info"
```

### API Endpoints

Current API version: **0.9.2** (`API_VERSION` in `tracker_ingest_api.py`, also
reported by `GET /info`). 33 routes:

| Method | Path                       | Description |
|--------|----------------------------|-------------|
| GET    | /health                    | liveness + mongo ping |
| GET    | /info                      | version, collection counts, sample rate, limits (uri redacted) |
| GET    | /sessions                  | `{sessions:[...], total:N}`; `?limit=500&include_deleted=true` |
| GET    | /sessions/{id}             | session detail; `?limit=5000&skip=N` |
| GET    | /sessions/area             | samples in a bbox grouped by session; `?min_lat&max_lat&min_lng&max_lng` (2dsphere) |
| POST   | /ingest/csv                | upload one session CSV (insert-or-skip on `{sessionId,timestampMs}`) |
| POST   | /ingest/csv-merge          | UPSERT-MERGE path: new columns `$set` onto existing docs, identity fields kept |
| GET    | /sessions/{id}/uploads     | upload log records for a session (newest-first); `?limit=N` (default 100) |
| PATCH  | /sessions/{id}             | rename (sets `displayName`) |
| DELETE | /sessions/{id}             | **soft-delete** — sets `deletedAt`/`deletedBy`, not hard-deleted |
| PATCH  | /sessions/{id}/restore     | restore a soft-deleted session |
| POST   | /admin/purge/{id}          | permanent hard-delete; requires prior soft-delete + `?confirm=PURGE_CONFIRMED` |
| POST   | /admin/merge-sessions      | merge source sessions into a target session |
| GET    | /sessions/{id}/export      | single-session export; `?format=radiacode_trk|radiacode_txt|radiacode|internal` |
| POST   | /sessions/export-bulk      | bulk export of listed sessions; ZIP when multi-file |
| GET    | /export/time-range/preview | row-count + byte-size estimate; `?startMs&endMs&gpsOnly` |
| POST   | /export/time-range         | `{startMs,endMs,format,maxBytesPerFile,label,gpsOnly}` → file or ZIP (9 MB/file cap) |
| GET    | /missions                  | list Explorer missions, newest first |
| POST   | /missions                  | create mission from a committed zone polygon (201) |
| PATCH  | /missions/{mission_id}     | update name/status/notes/polygon |
| DELETE | /missions/{mission_id}     | permanently delete a mission |
| GET    | /missions/{mission_id}/coverage-grid | coarse covered-cell grid inside the mission bbox |
| POST   | /explorer/analyze-coverage | coverage-gap analysis; `grid_deg`, `max_speed_kph`, `max_hdop`, `max_accuracy_m` |
| GET    | /explorer/analyses/latest  | most recently stored analysis (recall on page load) |
| GET    | /explorer/zone-coverage    | covered/uncovered grid cells in a zone bbox |
| GET    | /explorer/live-samples     | newest-first samples; poll every ~10 s with `?since_ms=` |
| POST   | /admin/recompute-sessions  | purge pre-2020 rows, recompute all session metadata |
| POST   | /admin/backfill-accuracy   | derive accuracyM from hdop (or reverse) for legacy rows |
| POST   | /admin/migrate-to-daily-sessions | one-shot v0.5.0 migration: rekey samples to local-eastern `YYYY-MM-DD` (requires `?confirm=MIGRATE_CONFIRMED`) |
| GET    | /admin/db-stats            | collStats for samples/sessions + index sizes |
| GET    | /admin/daily-stats         | daily sample + upload counts; `?days=90` |
| POST   | /admin/backup              | trigger full-db mongodump; `?source=cron\|manual` |
| GET    | /admin/backups             | list backups with source/status/elapsed |
| DELETE | /admin/backup/{name}       | delete one snapshot |
| POST   | /admin/restore/{name}      | restore from a named backup (full mongorestore) |

### Ingest CSV Headers

```
X-Session-Id    required   "boot_362620" or "20260426_104210"
X-Device-Id     optional   RadiaCode BLE MAC without colons
X-Tracker-Id    optional   ESP32 chip ID / MAC
X-Firmware      optional   firmware version string
```

### MIN_VALID_TS_MS

All rows with `timestampMs < 1_577_836_800_000` (2020-01-01 UTC) are rejected
by the API. Old firmware used `millis()`-since-boot (e.g. 1777) as timestamps
before GPS UTC was acquired — these would corrupt session metadata.

### MongoDB Admin

```powershell
# Get a Mongo shell on the server
ssh darkmatter2222@192.168.86.48

# Mongo shell (server-side)
mongosh "mongodb://ryan:Welcome123!@localhost:27017/?authSource=admin"

# Useful queries
use radiacode
db.tracker_sessions.find().sort({firstTsMs:-1}).limit(10).pretty()
db.tracker_samples.countDocuments({sessionId:"boot_362620"})
db.tracker_samples.find({sessionId:"boot_362620"}).sort({timestampMs:1}).limit(5)

# Recompute sessions after data fix
curl -X POST http://192.168.86.48:8030/admin/recompute-sessions
```

---

## Deploy Web Viewer (vega-tracker-viewer)

Branded: **Radiological Map Viewer**. Docker container name is `vega-tracker-viewer` (server-side infrastructure; not renamed to avoid orphaning running containers).

Runtime config is injected at container start via `/docker-entrypoint.d/10-config.sh`, which patches `window.__APP_CONFIG__` in `config.js` with the live `API_BASE` value. The React app reads `window.__APP_CONFIG__.apiBase` (previously `window.__VEGA_CONFIG__` — renamed during rebrand).

```powershell
cd web\vega-tracker-viewer
.\deploy.ps1              # copy + build Docker image + start container
.\deploy.ps1 -TestOnly    # check container health only
.\deploy.ps1 -SkipCopy    # rebuild image without re-copying source
```

The React app is built inside the Docker image at build time (Vite build).
`vite.config.js` has `base: '/tracker/'` so all compiled asset paths are prefixed with
`/tracker/`. This matches the `susman-ingress` nginx proxy which strips that prefix before
forwarding to the container on port 8031 — so the container still serves at its own root.
`API_BASE` env var is injected at container runtime via `nginx.conf` + `/docker-entrypoint.d/10-config.sh`,
patching `public/config.js` so the compiled JS references the right API URL.

Viewer URL (LAN direct): `http://192.168.86.48:8031/`
Viewer URL (public): `https://susmannet.duckdns.org/tracker/`

### Viewer Layout — Five Top-Level Modes (+ Live Tracking overlay)

The viewer has a persistent top navigation bar with **Evaluate**, **Explorer**,
**Data Management**, **Render**, and **Export** mode buttons.

**Evaluate mode** (default; the button was labelled "Explore" before the Explorer
mode landed) — left sidebar + full map:
- Sidebar tabs: Sessions | Display | Stats
- Map modes: Track (colored polyline), Dots (circle markers), Hex (hex-bin canvas), Arrows (bearing arrows + dot underlay)
- Map zoom: `maxZoom=22`; per-tile `maxNativeZoom` (OSM=19, CartoDB=20, OpenTopoMap=17, Esri Satellite=18) for graceful over-zoom; initial zoom=6
- Color channels: Dose rate, CPS, Speed, Altitude, HDOP, Accuracy (m), Session index
- Per-mode display controls (Display tab) — rendered as **ctrl-cards** (label + accent value + range slider) and **toggle-pills** (iOS-style switch):
  - Track: track width ctrl-card; dot overlay toggle-pill + dot opacity ctrl-card
  - Dots: point radius ctrl-card
  - Hex: **Hex bin level** ctrl-card with auto-follow toggle — slider (1–22) controls the geographic resolution of bins independently of map zoom; the slider auto-tracks map zoom but can be dragged to any level for coarser/finer density overlay; "auto" badge glows green when tracking
  - Arrows: arrow-every-N ctrl-card; dot opacity ctrl-card; track underlay toggle-pill + track opacity ctrl-card
- Session timeline scrubber + playback
- Tile layers: OSM Streets, CartoDB Dark (default), OpenTopoMap, Satellite (Esri)
- **3D terrain toggle** (Display tab, in Evaluate mode): overlays a Three.js WebGL canvas above the Leaflet map. GPS tracks rendered as 3D polylines (X=East metres, Y=altitude×exaggeration, Z=South metres). Ground plane tiled with slippy-map tiles from the active tile layer using `crossOrigin='anonymous'`. AWS Terrarium elevation tiles decode per-pixel `R×256+G+B/256−32768` to float32 elevation, meshed at 32×32 quad faces per tile. Controls: left-drag=orbit, right-drag=pan, scroll=zoom via `OrbitControls`. Tile zoom chosen as the coarsest level where the bbox spans ≤8 tiles per axis. Tracks are colored by the active color channel (same color mapping functions as 2D map). Can be combined with any map mode (the Leaflet map stays mounted underneath, hidden while 3D is active so tile cache is preserved). `ThreeDView.jsx` uses `three@^0.165`, `three/addons/controls/OrbitControls.js` from the same package.

**Explorer mode** — coverage-gap analysis (`ExplorerPanel.jsx`, left sidebar + own map):
- **Analysis tab**: runs `POST /explorer/analyze-coverage` with editable quality gates
  (`grid_deg`, `max_speed_kph`, `max_hdop`, `max_accuracy_m`); a sample only counts as
  coverage if it passes all three (missing values pass). The most recent stored result is
  reloaded on mount from `GET /explorer/analyses/latest`, so a page refresh is instant.
- Map draws **covered** vs **uncovered** grid cells for the selected zone
  (`GET /explorer/zone-coverage`) — the gaps are the places still to ride.
- Clicking a cell selects the zone; a selected zone can be **committed to a mission**
  (name + notes) → `POST /missions`.
- **Missions tab**: lists `GET /missions` with a status filter, inline rename/notes edit
  (`PATCH /missions/{id}`), delete, and a **Go live** button per mission.
- **Live Tracking overlay** (`LiveTrackingPanel.jsx`, rendered above every mode while a
  mission is live): polls `GET /explorer/live-samples` every `POLL_INTERVAL_MS` = 10 s with
  `sinceMs` = last seen `timestampMs` (starts at a 5-minute history window), plus the
  mission's `coverage-grid` for the historical underlay. Ending the overlay only clears
  local state — the mission row stays in `tracker_missions`.

**Data Management mode** — full-width two-column layout, no map:
- **Left panel — Session Management** (`ManagePanel`): Rename, Delete/Restore, Merge, Export sub-tabs; active + soft-deleted sessions; triple-confirm Purge
- **Right panel — Database** (`DatabasePanel`): backup history with source/status badges; manual backup trigger; restore; DB stats; **activity charts** — daily sample counts and daily upload counts for the last 90 days, rendered as `<SparkChart>` bar charts with a date-range selector (last 7/30/90 days or custom range). Data from `GET /admin/daily-stats?days=N`.

**Render mode** — full-screen offline PNG renderer (`RenderPanel.jsx`). Designed
for producing wall-poster-grade images from hundreds of tracks / millions of
points that would crash the live Leaflet map.
- **Left setup column**: track picker (filter by name + date range, select all
  visible / clear), output size presets (HD 1080p / 2K square / 4K UHD / 4K square /
  6K wide / 8K UHD / 8K square / **12K wide** / **16K UHD** / **16K square** /
  24×36 @300dpi poster / 36×24 @300dpi poster — **no hard pixel cap**: the render
  is never blocked by size; the browser's own canvas dimension limit is the floor),
  aspect ratio lock (free/16:9/9:16/21:9/4:3/1:1/2:1 etc.),
  bbox padding %, render mode (Track lines / Dots / Hex bins /
  Heatmap / Gaussian splat), color channel (dose / cps / speed / alt / hdop /
  accM / **time** / session), palette presets (default / inferno / viridis /
  plasma / magma / turbo / grayscale / cyberpunk / aurora / fire / ice /
  rainbow), scale mode (linear / log / sqrt) + auto-fit, compositing mode
  (normal / additive / screen), per-mode style sliders (line width, dot
  radius, hex size + border + labels, heatmap kernel + intensity, splat
  radius + glow + glow size), background (transparent / dark / black /
  white / off-white) + optional tile basemap (OSM / CartoDB Dark / Light /
  OpenTopo / Esri Sat) with opacity, post-effects (vignette + film grain),
  and a title overlay + color bar legend.
- **Right preview column**: pan/zoom canvas explorer (mouse drag + wheel),
  Fit / 1:1 / +/- / Save PNG buttons, progress bar during render, status
  line, error display. The render runs on the main thread in chunked
  rAF-yielded loops so the UI stays responsive even for million-point
  datasets; Mercator projection is identical to Leaflet so a rendered PNG
  geographically matches the Explore map exactly. Output is held as an
  ObjectURL blob; pressing **Save PNG** downloads it as
  `radmap_<W>x<H>_<mode>_<palette>_<timestamp>.png`. If output exceeds
  `PREVIEW_MAX_PIXELS` (~64 MP) a preview `<img>` is skipped and the file
  is auto-downloaded directly to avoid crashing the tab.
- **Concurrency / safety**: tile basemap downloader caps at 6 parallel
  requests with `crossOrigin='anonymous'`; haversine distance check skips
  drawing lines between GPS fixes far apart in space (older firmware before
  v0.7.0 GPS_LOST/GPS_REGAINED events).
- **Auto subtitle**: when the subtitle field is left blank, the renderer
  embeds `<N tracks> · <pts> pts · <start-date> → <end-date>` in the
  overlay box automatically.

**Export mode** — time-range data export panel (`ExportPanel.jsx`):
- **Format selector**: four export formats:
  - `radiacode_trk` (.rctrk) — native RadiaCode track format, importable directly by the RadiaCode app
  - `radiacode_txt` (.txt) — same native format with .txt extension, tab-separated with Windows FILETIME timestamps
  - `radiacode` (.csv) — comma-separated RadiaCode variant with running total-dose column
  - `internal` (.csv) — full firmware 12-column schema including event markers and accuracyM
- **Time-range selector**: quick-select presets (Today / Yesterday / This Week / Last Week / This Month / Last Month), a month-picker dropdown (36 months back), and custom start/end date pickers. All dates are UTC midnight-to-midnight boundaries.
- **Preview**: shows estimated row count and file size before download (calls `GET /sessions/export-bulk` preview mode). Preview is cached to avoid re-fetching on re-renders.
- **Auto-ZIP**: when the export spans multiple calendar-day files, the API returns a ZIP; the panel handles `Content-Disposition` filename detection and triggers a browser download.
- **Max file size guard**: 10 MB per file; multi-file exports always ZIP.
- **GPS-only toggle**: strips non-GPS rows from export (useful for RadiaCode app import which requires lat/lng on every row).

---

## Testing

### Workflow — MANDATORY after every change (any session, any subsystem)

Run all of this in the session that touched code; do not defer it to a later
session. A turn is finished only when every applicable step in the table below is
green and the docs carry the current totals.

| # | Command | Expected |
|---|---------|----------|
| 1 | `pio test -e native` (with the `gcc`/`g++`/`ar` wrapper dir on `PATH`) | `238 test cases: 238 succeeded` across 17 suites |
| 2 | `pio run -e heltec_tracker_v2` (only if any `src/` file changed) | `SUCCESS`, RAM ≈ 16.9 %, Flash ≈ 60.5 % |
| 3 | `pio run -e heltec_tracker_v2 -t upload --upload-port COM3` | `Hard resetting via RTS pin...` |
| 4 | `python scripts\test_device.py --port COM3` | **0 failed** out of 51 records (skips are legitimate idle states, failures are not) |
| 5 | `python scripts\test_api_ingest.py` then `python scripts\test_api_recompute.py` (only if `api/` changed) | both exit 0 — "All assertions PASSED" |
| 6 | `python scripts\render_screens.py` (only if a `Ui::render*()` layout changed) | "Done — 6 PNG files in docs/screens/" |

Then:

7. If any *decision* you added or changed has no assertion, add one in the same
   turn — see "Adding a test" below — and re-run step 1.
8. Update the suite table + expected totals in this file **and** the testing
   section of `README.md` in the same commit that changed them, then
   `git add -A; git commit; git push --set-upstream origin HEAD`.

Rules:
- A suite that ERRORED (build failure) is a failure, not a skip.
- Never lower an expected total to make a run pass; find out why a case vanished.
- Never mark a real defect `skipped` to get to zero failures; skips are only for
  states the hardware cannot be in right now (no GPS fix indoors, drained queue).
- Steps 1–4 must be in the *same* shell session for step 1 (see the `PATH` gotcha
  below).

### Adding a test

PlatformIO discovers `test/test_<name>/*.cpp`; each suite needs its own
`main()` with `UNITY_BEGIN()` / `UNITY_END()` and one `RUN_TEST()` per case
(there is no auto-registration in this Unity build).

The pattern this repo uses for decision logic is **header-only, compiled twice**:

1. Put the pure logic in `src/<topic>.h` inside a short namespace
   (existing: `wgate` = `wifi_gate.h`, `blogic` = `button_logic.h`,
   `gepoch` = `gps_epoch.h`, `spath` = `session_paths.h`).
   `inline` functions, no Arduino types, no heap, no `Serial`.
2. Have the firmware call those helpers instead of repeating the arithmetic, so
   the binary and the test share one implementation.
3. `#include "../../src/<topic>.h"` **directly** in the test file — do not
   re-declare the function, or the test can drift from the device.
4. Cover, at minimum: every boundary of every comparison (`<` vs `<=`), the
   degenerate/guard inputs (`0`, empty string, `nullptr`), unsigned `millis()`
   wraparound for anything time-based, and one *chained* scenario that walks the
   state machine through several cycles in order.
5. Prefer hand-computed literals for expected values; note the derivation in a
   comment so a future reader can check the arithmetic.
6. Assert against observed field evidence where it exists (e.g. the
   `chunk 3/196` trace, `connected ... in 3807ms`) so the suite also pins the
   real-world numbers.

For on-device behaviour, extend `scripts/test_device.py` instead: add a
`test_<area>(ser, suite)` function that calls `suite.record(name, ok, elapsed,
msg[, skipped=True])`, register it in `main()`'s ordered list, and use the shared
helpers (`collect_window()` for multi-line replies, `send_for()` for acks inside a
stream tail, `read_hb_key()`/`parse_kv()`/`parse_all_int()` for `[HB]` fields).
Every new record name belongs in the device-suite table below.

### Native unit tests (runs on host PC — no hardware required)

Sixteen test suites live under `test/`:

| Suite                    | Tests | What it validates |
|--------------------------|-------|-------------------|
| `test_display_native` | 4 | Clipping, dirty regions, erasure and 1,000 reconstructed frames |
| `test_delivery_native` | 14 | Chunk boundaries, resume, receipts, retries, input timing, dose checkpoints and API fixture |
| `test_line_count_native`         | 10    | Buffered newline-count algorithm (the O(1) fix from v0.3.4) |
| `test_battery_native`            | 11    | LiPo voltage-to-percent interpolation table |
| `test_csv_schema_native`         | 23    | MIN_VALID_TS_MS gate, 12-column schema, field extraction |
| `test_dose_persistence_native`   |  9    | `shouldSaveDose` NVS write-gate decision logic |
| `test_gps_transition_native`     |  9    | GPS fix transition detector (first-obs, steady-state, flap) |
| `test_link_health_native`        |  7    | BLE link-stall watchdog, including millis() wraparound |
| `test_wifi_network_select_native`| 14    | Dual-network profile enable/disable, HTTPS URL detection, Basic Auth cred check |
| `test_lfs_geometry_native`       |  6    | LittleFS volume-geometry gate: `total != 0 && used <= total` (v2.1) |
| `test_disk_gate_native`          | 11    | `dgate::` helpers: reserve arithmetic, append-row gate, `used >= total` guard, self-heal decision with boundary + zero-pending cases (v2.4) |
| `test_wifi_gate_native`          | 40    | `wgate::` helpers: VBAT hysteresis latch, charge trend, connect budget model + guards, line-aligned chunk arithmetic, WDT window arithmetic, retry ladder + cap, cadence/self-heal choices, `WL_*` / phase / skip decoding (v2.3) |
| `test_wifi_cycle_sim_native`     | 23    | Full-cycle device simulation with injected scenarios and chained events: gated ramp then drain, both-APs-absent budget, 5 s vs 25 s timeout A/B, home-preferred fallback, poke fast path, per-window WDT coverage, partial drain mid-chunk, dead-link then recovery, zero-byte debris, charge/unplug/recharge lifecycle, `no_pending` chains, deadline-edge association, phase-trace tables, long-outage ladder (v2.3) |
| `test_button_native`             | 11    | `blogic::` helpers: debounce + press-length engine (short/long, bounce, `millis()` wraparound, chained holds), screen/picker cursor modulus, dose value/unit scaling ladder (v2.3) |
| `test_gps_epoch_native`          | 16    | `gepoch::` helpers: `composeUtcMs` against hand-computed epoch values, re-anchor gate + 30 s pacing chain, `millisAnchorFor` age correction, `project` monotonicity through an outage + wraparound, `driftMs` sign, the 2020 gate, and the full anchor → project → re-anchor chain (v2.3) |
| `test_session_paths_native`      | 13    | `spath::` helpers: `pendingName` format/guards/truncation, `isPendingName` vs `isDayName` disjointness, day-id recovery from both filename forms, `pendingCandidate` with/without UTC, the `shouldOpenDay`/`shouldRotateDay` truth table + invariant, and a rotation chain over a fake directory (v2.3) |
| `test_store_gate_native`         | 17    | `sgate::` helpers: bounded lock-retry ladder + WDT budget, `EMPTY_RELIST_MAX` relist loop, `listingAuthoritative` empty-vs-non-empty trust table with busy-counter wraparound, and the terminal `lock_busy` skip chain (v3.0-rc2) |

Every one of those suites that covers a decision includes the firmware header
directly instead of re-declaring the logic, so it cannot drift from the device
code: `src/wifi_gate.h` (`wgate`), `src/button_logic.h` (`blogic`),
`src/gps_epoch.h` (`gepoch`), `src/session_paths.h` (`spath`),
`src/disk_gate.h` (`dgate`) and `src/store_gate.h` (`sgate`). The firmware
compiles the same headers — `button.cpp`/`ui.cpp`, `gps_module.cpp`,
`session_store.cpp`/`main.cpp` delegate to them instead of carrying inline
arithmetic.

**Prerequisites on Windows**: PlatformIO's native env calls `gcc`/`g++`/`ar` which
are not in PATH by default. If VS Build Tools 2022 is installed, create one-time
batch wrappers in any temp dir and prepend that dir to PATH:

```powershell
# Run once per shell session (or add to profile)
$wrapDir = "C:\Users\ryans\AppData\Local\Temp\opencode\pio_gcc_wrap"
New-Item -ItemType Directory -Force -Path $wrapDir | Out-Null
$llvm = "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Tools\Llvm\x64\bin"
Set-Content "$wrapDir\gcc.bat"  "@echo off`r`n`"$llvm\clang.exe`" %*"   -Encoding Ascii
Set-Content "$wrapDir\g++.bat"  "@echo off`r`n`"$llvm\clang++.exe`" %*" -Encoding Ascii
Set-Content "$wrapDir\ar.bat"   "@echo off`r`n`"$llvm\llvm-ar.exe`" %*" -Encoding Ascii
$env:PATH = "$wrapDir;$env:PATH"
```

Then run all sixteen host-side suites:

```powershell
pio test -e native
# Expected: 238 test cases: 238 succeeded
```

**Gotcha**: the `$env:PATH` edit and `pio test` must be in the **same** shell
invocation — each tool call starts a fresh process, so a PATH set in a previous
call is gone and the run fails with `'gcc' is not recognized`. With the
`$wrapDir` above the whole thing is one line:

```powershell
$env:PATH = "C:\Users\ryans\AppData\Local\Temp\opencode\pio_gcc_wrap;" + $env:PATH; pio test -e native
```

### Integration tests (requires device on serial port)

```powershell
# Device must be connected to USB-CDC before running.
python scripts\test_device.py                 # defaults to COM4
python scripts\test_device.py --port COM3     # this dev machine: COM3
$env:TRACKER_PORT = "COM3"; python scripts\test_device.py
```

Tests heartbeat format/cadence, every REPL command timing, sample-count
consistency, and 30-second serial latency loop (the non-blocking BLE regression).

v2.3 adds six upload-path checks that inject activity (`SYNC` pokes) and assert
on the emitted trace: `wifistat_diagnostics`, `gate_vbat_consistent`,
`sync_forces_cycle`, `chunked_drain_integrity` (per-file `file_bytes`/`chunks`
must sum to the `cycle_done` totals), `uptime_monotonic_cycle` (no reset across
a full connect+drain window), and `event_log_new_fields`. They SKIP rather than
fail when the battery gate is closed or the queue is empty, since no cycle can
complete by design.

The v2.3 coverage pass adds 32 more records, taking the suite to **51**:
**50 passed + 1 skipped** on a loaded device (files queued, GPS fixing), and
**45 passed + 6 skipped** on an idle one — the six that SKIP by design when no
cycle can complete are `sample_count_consistency`, `sync_forces_cycle`,
`chunked_drain_integrity`, `event_log_new_fields`, `log_writes_after_clear` and
`multi_chunk_drain`. None of them FAIL on an idle device: a bare queue is a
legitimate state, not a defect.

| Group    | New records |
|----------|-------------|
| `[HB]` field set | `hb_lines_captured`, `hb_acc_field`, `hb_life_monotonic`, `hb_dose_field`, `hb_uptime_monotonic` |
| GPS pipe | `gps_passthru_nmea`, `gps_passthru_checksum`, `gps_passthru_matches_parsed` (raw GGA fix flag vs `g` output) |
| BLE REPL | `ble_scan_issued`, `ble_list_responds`, `ble_list_table_consistent`, `ble_scan_nonblocking`, `ble_grab_pattern_set`, `ble_grab_pattern_clear`, `ble_disconnect_acked`, `ble_cancel_acked`, `ble_auto_reconnect_ready`, `ble_reconnect_no_reset` |
| Guards   | `wipe_no_arg_prints_usage`, `wipe_mismatch_aborts`, `wipe_abort_reports_have`, `wipe_guard_preserves_store` |
| Log      | `log_dump_responds`, `logclear_acks`, `logclear_empties_ring`, `log_writes_after_clear` |
| Drain    | `chunk_count_matches_bytes`, `multi_chunk_drain` |
| Reset    | `reboot_acks`, `reboot_banner`, `reboot_firmware_version`, `reboot_uptime_restarts` |

`ble_auto_reconnect_ready` is the chain check for the BLE state machine: after
`D` (disconnect, pin kept) and `x` (cancel scan) it samples `rcState` and wants
`5 -> 3 -> 4` (Disconnected -> Connecting -> Ready). A **frozen** `rcState=1` is
the v0.3.6 regression and fails; cycling without a Ready landing means the peer
stopped advertising and SKIPs.

Nine test-harness details learned from the v2.3 runs and the
2026-11-21 determinism pass:

- `[HB]` lines must be parsed **by key**, not by one rigid positional regex — the
  firmware appends fields over time (`life=`, `dose=`, and `acc=` sits between
  `hdop=` and `gpsB=`), and a positional pattern then matches nothing and reports
  "0 heartbeats" on a healthy device.
- Integer *and* float fields carry unit suffixes (`uptime=10s`,
  `lastAttempt=123456ms`, `acc=21.4m`); the shared `parse_all_int()` /
  `_num_prefix()` take the leading number so both are usable.
- `send_cmd_collect()` exits 0.4 s after the last byte, which is *shorter than the
  per-command work*: `LS` needs ~0.4 s to count the rows of a 1.6 MB day file, so
  the helper returned only `[LS] 1 sessions on /sessions:` and lost the
  `[LS-END] count=1` marker. Multi-line responses must be read with
  `collect_window()` (fixed window, no early exit), and one-shot command acks that
  can land inside an NMEA tail use `send_for()` (re-sends up to twice).
- `REBOOT` must be read from the **same** handle: the boot banner lands ~1.5 s
  after the ack, and closing/reopening the native CDC port loses it. The reopen
  is only a fallback for the uptime check.
- An *asynchronous* line that follows a poke is consumed by the poking reader's
  own idle window, so a later `collect_window()` never sees it: the
  `[WIFI] skip=no_pending` line printed by the poked cycle had to be searched in
  the `SYNC` response **plus** the trailing window (`log_writes_after_clear`
  FAILed on the trailing window alone).
- A background run that is interrupted can leave its `python` process holding the
  COM port, and the next invocation then dies with
  `PermissionError(13, 'Access is denied.')` — check `Get-Process python` and stop
  the stale PID before assuming the device or driver is at fault.
- **Prefix-keyed retry reader** (`send_cmd_prefix()`): a status block such as
  `[WIFI]` / `[GPS]` is only asserted over the lines that start with that tag, and
  the command is re-sent (≤3×) until one appears. During a BLE reconnect the
  asynchronous `E NimBLEClient: ...` / `connectToFound(): attempt N failed` trace
  fills the idle window, so a single-shot read captured *only* that noise and the
  keyword check "failed" on a healthy device. `wifistat_*` and `gps_status_*` use it.
- One-shot `[CMD]` acks (`D`, `x`, `t`, `t <pattern>`) need
  `send_for(..., attempts=3)` for the same reason: the first pass can return only
  the interleaved BLE trace. Three attempts converged on every run.
- `serial_loop_latency` classifies each sample by the `rcState` of the `[HB]` line
  that interleaved into its own window: over budget while `rcState=3` is the
  documented 1–5 s `connectToFound()` block (expected), over budget while `1` or `4`
  is a real regression. Pass = ≥7/10 samples inside `CMD_TIMEOUT_S` **and** zero late
  samples outside the connect window. Before this, one mid-reconnect sample made the
  record flap between PASS and FAIL on identical firmware.

`ble_auto_reconnect_ready` SKIPs when the peer is asleep, which moves the idle
totals between **45 passed + 6 skipped** (peer advertising) and **44 passed +
7 skipped** (peer asleep) — the same 51 records either way.

---

## Python Dev Tools (scripts/)

```powershell
# Tail serial for 30 seconds
python scripts\drive.py listen 30

# Send a command and tail output
python scripts\drive.py cmd "LS" --listen 4

# Scan for RadiaCode devices, then auto-connect to the best candidate
python scripts\drive.py auto-connect 18

# Download all sessions from device to local CSVs (default port COM3)
python scripts\download_sessions.py
python scripts\download_sessions.py --no-wipe   # keep files on SD card

# Port note: drive.py defaults to COM4; download_sessions.py defaults to COM3.
# Both are hardcoded. Change the PORT / DEFAULT_PORT constant at the top of
# each script to match your machine, or pass --port on the command line.

# Plot a session on an interactive map
python scripts\plot_session_map.py path\to\session.csv

# Watch overnight logging
python scripts\overnight_watch.py

# Trigger device reset and capture the first 12 seconds of boot output
python scripts\capture_boot.py
```

---

## Data Schema

CSV on device (and what gets POSTed to the API) — firmware v0.8.0 12-column schema:
```
timestampMs,uSvPerHour,cps,latitude,longitude,deviceId,speedKph,bearingDeg,altitudeM,hdop,event,accuracyM
1746114660123,0.142,12.0,47.6062,-122.3321,5243066020F4,48.23,267.3,12.4,1.20,,6.00
1746114673500,,,,,5243066020F4,,,,,GPS_LOST,
1746114692100,,,,,5243066020F4,,,,,GPS_REGAINED,
```

- `timestampMs`: Unix epoch ms (GPS-derived via `bestEpochMs()`)
- `uSvPerHour`: dose rate in micro-Sieverts per hour (raw from RadiaCode)
- `cps`: counts per second (raw from RadiaCode)
- `latitude` / `longitude`: decimal degrees (empty = no GPS fix)
- `deviceId`: RadiaCode BLE MAC without colons (e.g. `5243066020F4`)
- `speedKph`: GPS speed over ground in km/h (empty if `FIELD_SPEED_KPH = false`)
- `bearingDeg`: calculated bearing in degrees [0, 360), derived from last
  `BEARING_HISTORY_POINTS` GPS positions via forward-azimuth formula
  (empty if `FIELD_BEARING_DEG = false` or fewer than 2 history points)
- `altitudeM`: GPS altitude above MSL in metres (empty if `FIELD_ALTITUDE_M = false`)
- `hdop`: Horizontal Dilution of Precision — positional accuracy indicator;
  lower is better (empty if `FIELD_HDOP = false`)
- `event`: GPS transition tag (`GPS_LOST` / `GPS_REGAINED`), empty on normal rows (v0.7.0+)
- `accuracyM`: estimated horizontal GPS accuracy in metres (v0.8.0+). On firmware
  rows this is `hdop * cfg::GPS_UERE_M` (UERE=5.0). On RadiaCode track imports
  this is the measured value from the app export; hdop on those rows is derived
  by `/admin/backfill-accuracy` (`hdopEstimated:true`).

Pre-0.3.0 uploads have 6 columns; pre-0.7.0 have 10; pre-0.8.0 have 11. The
ingest API handles all four formats. New columns are always appended at the
end so older row counts are positionally compatible.

MongoDB stores the same fields plus:
- `sessionId`: from `X-Session-Id` header
- `trackerId`: from `X-Tracker-Id` header
- `firmware`: from `X-Firmware` header
- `loc`: GeoJSON Point `{type:"Point", coordinates:[lng,lat]}` (non-zero GPS only)

---

## Configuration Knobs

All in `src/config.h` under `namespace cfg`. Edit here and recompile.

| Knob                    | V2 default | V1.2 default | Notes |
|-------------------------|------------|--------------|-------|
| `LOCAL_TZ`              | `EST5EDT,M3.2.0,M11.1.0` | same | POSIX TZ string used by `tzset()` at boot; controls the local-eastern YYYY-MM-DD day boundary used for file rotation |
| `SD_ENABLED`            | `false`    | `true`       | V2 uses internal LittleFS; SD disabled |
| `SD_REQUIRED`           | `false`    | `true`       | V1.2: hard error on SD failure rather than silent LittleFS fallback |
| `SD_INIT_RETRIES`       | 6          | 6            | cold-boot retries (LDO ramp time) |
| `SD_INIT_RETRY_GAP_MS`  | 250 ms     | 250 ms       | ms between SD init retries |
| `RADIACODE_POLL_MS`     | 1000 ms    | 1000 ms      | ~1 Hz BLE poll; keeps RC-110 link alive |
| `RADIACODE_SCAN_MS`     | 8000 ms    | 8000 ms      | auto-reconnect scan duration (manual `s` default is 15s) |
| `UI_TICK_MS`            | 100 ms     | 100 ms       | TFT redraw cadence |
| `HEARTBEAT_MS`          | 3000 ms    | 3000 ms      | `[HB]` serial heartbeat cadence |
| `FIELD_SPEED_KPH`       | `true`     | `true`       | Write GPS speed (km/h) column to CSV |
| `FIELD_BEARING_DEG`     | `true`     | `true`       | Write smoothed bearing (deg 0–360) column to CSV |
| `FIELD_ALTITUDE_M`      | `true`     | `true`       | Write GPS altitude (m above MSL) column to CSV |
| `FIELD_HDOP`            | `true`     | `true`       | Write HDOP accuracy indicator column to CSV |
| `BEARING_HISTORY_POINTS`| 4          | 4            | GPS history points for bearing calc (2–8); higher = smoother, more lag |
| `TASK_WDT_TIMEOUT_S`    | 60         | 60           | panic-on-timeout watchdog; every unfed blocking window must fit inside it |
| `UPLOAD_CHUNK_BYTES`    | 8192       | 8192         | line-aligned POST chunk size; worst un-petted window = chunk/rate + 30 s |
| `VBAT_MIN_FOR_WIFI`     | 3.60 V     | 3.60 V       | battery gate **release** level (opens here) |
| `VBAT_GATE_FLOOR`       | 3.45 V     | 3.45 V       | battery gate **re-block** level; hysteresis width is 150 mV (v2.3) |
| `VBAT_CHARGE_DELTA_V`   | 0.010 V    | 0.010 V      | min per-cycle rise counted as "charging"; dead band above ADC noise |
| `VBAT_CHARGE_RUN`       | 2          | 2            | consecutive rising samples required before `chg=1` (diagnostic only) |
| `DISK_RESERVE_PCT`      | 15         | 15           | % of the LittleFS volume kept free at all times; when `free < reserve`, new CSV rows are dropped (`dgate::appendAllowed`) and boot self-heal deletes the oldest pending `.up.csv` (v2.4) |

`secrets::WIFI_CONNECT_TIMEOUT_MS` is **25000** per SSID (both `secrets.h` and
`secrets.h.example`). The two must match — the pre-2.3 local file had drifted to
5000, which is short enough to miss every cold association with BLE coex active
(see Lessons Learned). The worst-case connect window per cycle is
`100 + profiles × (timeout + 300)` ms = **50 700 ms** for two profiles, and is
printed at boot as `connect budget=…/profile` plus on every cycle as
`worst_case=…ms`.

> **Note:** `default_envs = heltec_tracker_v2` — for V2 builds SD is skipped entirely at boot.

---

## Code Style Rules

- **No emojis** — anywhere (comments, serial logs, UI strings, docs)
- No C++14 digit separators (`20'000'000`) — this toolchain rejects them
- Comments explain *why*, not *what*; lean toward "for posterity" on weird knobs
- Serial output is the only debug surface — be loud and unambiguous at boot
- One subsystem per `.h`/`.cpp` pair; keep `main.cpp` thin

---

## Stop Conditions (when to ask the user)

Pause and ask only if:
1. Credentials / secrets are needed that are not in `.env` or `secrets.h`
2. Production impact — live services that receive real device data
3. Destructive operations — session data is append-only, never delete rows from MongoDB
4. Ambiguous requirements

Otherwise, iterate to completion.

---

## Lessons Learned — Do Not Re-Litigate

### WiFi.mode(WIFI_OFF) While BLE Active Causes PANIC + INT_WDT on Any Cycle (v0.9.5) — CRITICAL

- **Symptom**: v0.9.4 device crashed with `BOOT,PANIC,raw0=12` and `BOOT,INT_WDT,raw0=8`
  at seemingly random uptimes (114s, 263s, 381s, 507s, 3314s) — always with
  `wifiInFlight=1`. Both crash types occurred, intermittently, during normal
  operation. There was no single repeating uptime, unlike the v0.9.2 crash which
  always triggered at ~10s.
- **Root cause**: Every upload cycle called `WiFi.mode(WIFI_OFF)` at the top of
  `connectWifi()` (to "reset" the radio stack) and again in `disconnectWifi()`.
  On ESP32-S3 with NimBLE maintaining an active BLE connection (polling RadiaCode
  every 1s via `RADIACODE_POLL_MS`), there is always a BLE radio operation
  potentially in flight when `WiFi.mode(WIFI_OFF)` fires. Internally:
  - `WiFi.mode(WIFI_OFF)` calls `esp_wifi_stop()` which asserts radio exclusivity
    via the coex arbiter. If BLE has the radio (connection event in progress),
    `esp_wifi_stop()` can block the radio IRQ for >800ms → **INT_WDT** (raw0=8).
  - In other timing windows the coex arbiter's own state machine throws an
    assertion/abort before IRQ lock occurs → **PANIC** (raw0=12, RTC_SW_SYS_RESET).
  The v0.9.2 fix moved the call from "per-SSID" to "once per cycle" but each
  cycle still made the illegal mode change. The crashes just became less frequent
  (seconds-to-minutes rather than every 10s).
- **Fix (v0.9.5)** in `src/wifi_uploader.cpp`:
  - **`begin()`**: Initialize with `WiFi.mode(WIFI_STA)` + `WiFi.setTxPower()` +
    `WiFi.persistent(true)` + `WiFi.setAutoReconnect(false)` + `WiFi.disconnect()`.
    WiFi stays in STA mode for the entire firmware lifetime. Also moved
    `WiFi.setTxPower(WIFI_POWER_8_5dBm)` from `connectWifi()` to here so it's
    set once at startup.
  - **`connectWifi()`**: Replaced `WiFi.mode(WIFI_OFF)` + `delay(300)` +
    `WiFi.mode(WIFI_STA)` + `setTxPower()` with only `WiFi.disconnect(false,
    false)` + `vTaskDelay(100ms)`. No mode changes at all.
  - **`connectWifi()` failure path**: Removed `WiFi.mode(WIFI_OFF)`.
  - **`disconnectWifi()`**: Removed `WiFi.mode(WIFI_OFF)` — just
    `WiFi.disconnect(false, false)`.
  - WiFi stays in `STA+disconnected` state between cycles. The coex arbiter
    always knows both radios' states and schedules them cleanly without mode-change
    interrupts.
- **Why permanent STA mode is safe**: `WiFi.disconnect(false, false)` in STA mode
  leaves the radio fully idle — it does not beacon-scan or associate. With modem
  sleep (`WIFI_PS_MIN_MODEM`, the default on ESP32-S3 with BLE active), the WiFi
  radio sleeps between DTIM intervals. Power consumption in this state is negligible
  compared to active scanning/connecting.
- **Verification**: v0.9.5 booted cleanly (`rcState=4` in 6.9s, dose NVS restored,
  no panics). GPS UTC anchor set at 7.4s. All prior crashes confirmed eliminated.
- **"35 rejected" upload rows**: visible in the uploads table and unrelated to this
  crash. The firmware has `MIN_VALID_TS_MS` gates in both `append()` and
  `appendEvent()` so no new bad-timestamp rows can be written. The rejected rows
  are from historical uploads during the v0.9.2 crash-loop era.
- **Rule**: **Never call `WiFi.mode(WIFI_OFF)` (or any `WiFi.mode()` change) after
  `begin()` while NimBLE is initialized.** The only safe WiFi mode on ESP32-S3 +
  NimBLE is permanent `WIFI_STA`. Use `WiFi.disconnect(false, false)` to pause
  between cycles. Mode changes while BLE is active will always produce INT_WDT or
  PANIC — the exact crash type depends on BLE radio timing at the moment of the
  call.

### INT_WDT Crash During Wi-Fi Mode Cycle (v0.9.2)

- **Symptom**: device INT_WDT-panicked during a dual-network upload cycle when the
  home AP was out of range. The old `connectWifi()` code called `WiFi.mode(WIFI_OFF)`
  then `WiFi.mode(WIFI_STA)` inside the inner per-SSID lambda — once per SSID attempt.
  The second radio-mode cycle (for the fallback hotspot SSID) happened while the MAC
  scanner was still running, locking the radio IRQ for >800 ms, which triggers INT_WDT
  immediately regardless of the WDT timeout setting.
- **Fix (v0.9.2)** in `src/wifi_uploader.cpp`:
  - `WiFi.mode(WIFI_OFF)` + `WiFi.mode(WIFI_STA)` moved to the **top** of
    `connectWifi()`, called **once** before the per-SSID loop. The driver is fully
    reinitialised once before any scan or association.
  - `WiFi.setSleep(false)` restored (had been accidentally dropped in the v0.9.0
    dual-network refactor).
- **GPS gap on crash boot** (v0.9.2) in `src/main.cpp` and `src/event_log.{h,cpp}`:
  - `wasLastResetCrash()` added to `event_log.h/cpp` — returns `true` for
    INT_WDT / TASK_WDT / PANIC / WDT / BROWNOUT reset reasons.
  - On the first GPS fix after a crash boot, `main.cpp` writes a synthetic
    `GPS_LOST` + `GPS_REGAINED` event row at the same timestamp so the viewer
    breaks the polyline at the crash gap, preventing a straight phantom line.
- **Rule**: never call `WiFi.mode(WIFI_OFF)` while a scan is in progress. Always
  call it once at the top of the connect sequence and do not repeat it per-SSID.
  Mid-scan radio-mode changes lock the IRQ and cause INT_WDT regardless of the
  task watchdog timeout.
- **Follow-on crash — `WiFi.setSleep(false)` causes `abort()` on ESP32-S3 + BLE (v0.9.3)**:
  The v0.9.2 fix also "restored" `WiFi.setSleep(false)` thinking it was accidentally
  dropped. On ESP32-S3 with NimBLE active, this immediately triggers
  `"Error! Should enable WiFi modem sleep when both WiFi and Bluetooth are enabled"` +
  `abort()` from inside the WiFi driver (raw0=12 PANIC, uptime ~10s, every boot).
  The v0.4.1 `setSleep(false)` lesson applied to a different chip variant; on ESP32-S3
  the BLE coexistence arbiter **requires** modem sleep to remain enabled (`WIFI_PS_MIN_MODEM`).
  Fix: permanently removed `WiFi.setSleep(false)` from `connectWifi()` in v0.9.3.
  **Rule**: never call `WiFi.setSleep(false)` on ESP32-S3 while NimBLE is initialized.

### Upload History Logging — `tracker_uploads` Collection (API v0.9.0)

- **Purpose**: every `POST /ingest/csv` call is logged to a `tracker_uploads`
  MongoDB collection so upload frequency, size, source IP, firmware version,
  and row-level success/failure rates can be audited without scanning application logs.
- **Document schema** (one doc per call):
  ```
  sessionId    - X-Session-Id header value
  receivedAt   - Unix epoch ms (server-side)
  clientIp     - request.client.host
  username     - decoded from Authorization: Basic <b64>; "" if absent/malformed
  payloadBytes - len(raw body bytes)
  trackerId    - X-Tracker-Id header value
  firmware     - X-Firmware header value
  rowsSeen     - rowsAccepted + rowsRejected
  rowsAccepted - rows that passed MIN_VALID_TS_MS gate
  rowsRejected - rows below MIN_VALID_TS_MS
  rowsInserted - documents newly written to tracker_samples
  rowsDuplicate- docs skipped by unique index (sessionId, timestampMs)
  durationMs   - total processing time from request entry to upload log write
  httpStatus   - integer HTTP status returned
  ```
- **Index**: `[("sessionId", 1), ("receivedAt", -1)]` named `upload_session_ts`.
- **`_extract_basic_auth_user(auth_header)`** helper: decodes `Authorization: Basic <b64>`
  to username string; returns `""` if absent or malformed, never raises.
- **New endpoint**: `GET /sessions/{session_id}/uploads?limit=N` — returns upload
  docs newest-first. Route placed **before** `POST /ingest/csv` and before
  `GET /sessions/{session_id}` to avoid FastAPI path matching conflicts.
- **Viewer**: "Uploads" sub-tab in Data Management. Session picker auto-selects
  the first session on mount. Table: Time / Rows (inserted/dup/rejected) / Size /
  IP / User / Firmware / ms. Zero-insert rows are dimmed.
- **Historical data**: records only exist from API v0.9.0 deployment onward.
  Pre-existing sessions show an empty list, which is correct — not a bug.
- **Rule**: any new ingest endpoint writing to `tracker_samples` must also log an
  upload document. The `tracker_uploads` collection is the authoritative audit trail.

### Dual-Network Upload (Home + Mobile Hotspot) — v0.9.0

**Design**: each upload cycle tries the **home** SSID first. If not in range after
`WIFI_CONNECT_TIMEOUT_MS` (25 s, WDT-petted throughout), it falls back to the
**mobile hotspot** SSID. Whichever AP connects, the matching ingest URL is used.

| Field | Home | Remote (hotspot) |
|-------|------|-----------------|
| `WIFI_SSID` / `WIFI_SSID2` | Home AP SSID | Phone hotspot SSID |
| `INGEST_URL` / `INGEST_URL2` | `http://192.168.86.48:8030/ingest/csv` | `https://susmannet.duckdns.org/api/ingest/csv` |
| Auth | None (LAN, unreachable from internet) | HTTP Basic Auth via nginx proxy |

**HTTPS**: `WiFiClientSecure::setInsecure()` skips cert verification — root CA embedding
was rejected because certs expire. Data is low-sensitivity (GPS + counts); MITM risk on a
residential hotspot is acceptable. Nginx proxy Basic Auth handles actual access control.

**HTTP Basic Auth**: `HTTPClient::setAuthorization(user, pass)` auto-generates the
`Authorization: Basic <base64>` header. Applied only on the remote network when
`INGEST_USER` is non-empty.

**WDT timing check**: worst case is `2 × 25s + 30s HTTP = 80s`. But the WDT (60s) is
continuously petted every 200ms throughout. The pet loop means the WDT timer restarts
every 200ms — it will never fire even if total wall-clock time exceeds 60s. This was
confirmed by the v0.7.1 analysis; same pattern here.

**`WIFISTAT`**: now includes `net=home|remote|none`. Upload log lines include `net=remote`.

**Rules**:
- `connectWifi()` must reset `activeIngestUrl_` to `nullptr` before each attempt.
- `disconnectWifi()` also clears those pointers.
- Any new SSID added must be reviewed for WDT pet coverage in the connect wait loop.

### lwIP Heap Exhaustion + API Startup Crash Caused Multi-Hour Upload Blackout (v0.8.1) — CRITICAL

- **User-reported symptom**: ~7,000 samples accumulated on device over the course of a day and never uploaded. Device showed "2 pending" and continuous Wi-Fi retries. Server had been rebooted by a power outage hours earlier.
- **Two independent root causes** were found and fixed simultaneously:

**Bug 1 — API startup crash loop on server reboot:**
- `tracker_ingest_api.py` `lifespan()` called `client.admin.command("ping")` once with `serverSelectionTimeoutMS=5000`. When the server rebooted, MongoDB takes several seconds to become ready. FastAPI startup threw `pymongo.errors.ServerSelectionTimeoutError`, Docker `restart: unless-stopped` restarted immediately, which looped. API was down for hours until MongoDB caught up.
- Confirmed via `docker logs vega-tracker-ingest`: three crash clusters with "Application startup failed. Exiting." at 2026-05-21 19:34, 22:41, 22:48, 22:49.
- **Fix (v0.8.1)**: replaced the single ping with a 60-second retry loop (2-second sleep between attempts). If MongoDB isn't ready within 60 s, raises `RuntimeError` — container restarts and tries again, eventually succeeding.

**Bug 2 — Device lwIP heap exhaustion after long uptime:**
- After ~70 hours / 2,755 upload cycles, the heap dropped from ~235 KB at boot to only ~37 KB. lwIP's pbuf memory pools were exhausted from heap fragmentation.
- Every TCP write returned `errno=11 EAGAIN` ("No more processes") — `WiFiClient.cpp:429 write(): fail on fd 48, errno: 11`. `HTTPClient` returned `HTTPC_ERROR_SEND_PAYLOAD_FAILED (-3)` on every attempt. WiFi connected fine but zero bytes reached the server.
- No self-healing mechanism existed. Device would have stayed stuck indefinitely with growing backlog.
- **Diagnostic**: `WIFISTAT` showed `lastHttp=-3`; `SYNC` reproduced the error repeatedly. No entries appeared in API logs during SYNC — confirms TCP layer failure, not API rejection.
- **Fix (v0.8.1)**: after `WIFI_FAIL_REBOOT_THRESHOLD` (10) consecutive failures AND `ESP.getFreeHeap() < WIFI_HEAL_MIN_HEAP` (50,000 bytes), the uploader logs a warning, writes `REBOOT,wifi_heal_low_heap` to `/system.log`, waits 2 s, then calls `ESP.restart()`. LittleFS is non-volatile — all pending session files survive the reboot.
- New config knobs in `src/config.h`:
  - `WIFI_FAIL_REBOOT_THRESHOLD = 10` — consecutive failures before self-heal check
  - `WIFI_HEAL_MIN_HEAP = 50000` — heap floor (bytes) below which reboot is triggered
- New serial command `REBOOT` allows manual soft-reset without USB.
- `WIFISTAT` output extended with `heap_free=N` field for ongoing monitoring.

**Data outcome**: all 10,717 pending samples (507 + 2,765 + 7,445) uploaded successfully with zero data loss after firmware flash. LittleFS files survived firmware OTA intact.

**Verification (v0.8.1)**: boot log showed `heap_free=235KB`; first upload cycle `[UPLOAD] cycle done; ok=3/3 heap_free=218392`. Native tests: 69/69 pass.

**Rules for future code**:
1. Any FastAPI `lifespan()` that pings an external dependency (MongoDB, Redis, etc.) MUST use a retry loop with a deadline — never a single-shot call. MongoDB on the same server can be 10-30 s behind the container restart.
2. The `WIFI_HEAL_MIN_HEAP` threshold must always exceed `WIFI_HEAL_MIN_HEAP * 2` of typical single-cycle overhead. At 50 KB threshold with ~12 KB/cycle overhead, there are ~4 cycles of headroom before OOM — enough time for the self-heal to trigger without a crash.
3. When diagnosing upload failures: check `WIFISTAT` for `lastHttp=-3` and `heap_free`. If heap < 100 KB and lastHttp=-3, lwIP exhaustion is the prime suspect. `SYNC` will reproduce the errno=11 pattern confirming it.

### Wi-Fi Connect TASK_WDT Panic Boot Loop When Out of Range (v0.7.1) — CRITICAL

- **User-reported symptom**: device boot-looped continuously the entire day
  the moment the user left their home Wi-Fi range. Once they got back into
  range hours later, it kept rebooting. Was unusable.
- **Smoking-gun log** pulled from `/system.log` after the user got back:
  ```
  10441,WIFI,vbatMv=3736,cycle_start
  35886,WIFI,vbatMv=3740,connect_fail
  4624,BOOT,TASK_WDT,raw0=12,raw1=12,vbatMv=-1,lastUptimeMs=35886,wifiInFlight=0,lastPhase=MAIN_IDLE
  ```
  Pattern repeated every ~35 s for ~hundreds of cycles. `raw0=12` is
  ESP32-S3 reset reason `TG0WDT_SYS_RESET` (Task Watchdog Group 0 system
  reset). vbat ~3700 mV throughout, so this was NOT a brown-out.
- **Root cause**: this was a **regression in v0.6.0**. That release added the
  30-second `esp_task_wdt` and subscribed the Wi-Fi uploader task to it,
  but `WifiUploader::connectWifi()` contains a 25-second busy-wait
  (`while WiFi.status() != WL_CONNECTED && deadline ...`) that **never
  called `esp_task_wdt_reset()`**. As soon as the user left Wi-Fi range
  with queued samples, every cycle hit the 25 s connect timeout. The
  rotate + list logic before connect plus the 25 s wait pushed total
  runtime past 30 s -> WDT panic -> reboot. Backoff did not help because
  every fresh boot tried to upload again immediately.
  Same hole existed in `uploadOne()` around `HTTPClient::sendRequest`,
  which can block up to 30 s on the server response. A slow upload would
  also WDT-panic.
- **Fix (v0.7.1)** in [src/wifi_uploader.cpp](src/wifi_uploader.cpp):
  - `connectWifi()` busy-wait now calls `esp_task_wdt_reset()` every
    iteration (~125 pets per 25 s).
  - `uploadOne()` calls `esp_task_wdt_reset()` immediately before AND
    after `http.sendRequest`/`http.POST`. Cannot pet during the request
    itself (HTTPClient has no callback hook), so the WDT timeout must
    cover the full 30 s POST timeout cleanly.
  - `runOnce()` also pets between successive file uploads in a multi-
    file backlog and immediately after `disconnectWifi()`.
- **Belt-and-suspenders** in [src/config.h](src/config.h): bumped
  `TASK_WDT_TIMEOUT_S` from 30 -> **60** so a slow 30 s HTTP POST has
  pure headroom on top of the new pet calls. A real wedge (BLE callback
  hung, mutex deadlock, etc.) is still caught quickly enough.
- **Verification**: flashed v0.7.1, cleared `/system.log`, watched device
  uptime climb past 280 s indoors with no boot events. 65/65 native +
  12/12 device tests pass.
- **Rule for future code**: **any blocking call longer than `TASK_WDT_TIMEOUT_S / 2`
  must call `esp_task_wdt_reset()` either inside its loop or immediately
  before/after the call.** Wi-Fi connect, HTTP requests, large file I/O,
  long `vTaskDelay` (>20 s in chunks), and BLE scans all qualify. When
  adding a new long-blocking subsystem, audit it for WDT pet calls
  *before* enabling the WDT subscription on its task.

### GPS Accuracy In Metres — accuracyM Column (v0.8.0)

- **Schema bump 11 -> 12 cols**: appended `accuracyM` after `event`. Header
  in both SdFat and LittleFS code paths in [src/session_store.cpp](src/session_store.cpp)
  updated; event rows trail an empty `accuracyM` (the `appendEvent` format
  string ends in `",\n"`).
- **Why both hdop AND accuracyM on every row?** The firmware can only
  measure HDOP (TinyGPS++ does not expose GST sentences from UC6580 by
  default). `cfg::GPS_UERE_M = 5.0f` -- the canonical UERE rule of thumb --
  is used by `GpsModule::accuracyMeters()` to derive a metres-based value
  the viewer can colour directly without per-row recomputation. RadiaCode
  app track exports (`scripts/import_tracks.py`) carry the measured accuracy
  in metres directly; HDOP is left empty on those rows and the
  `/admin/backfill-accuracy` endpoint computes `hdop = accuracyM / 5.0`
  after import.
- **Estimation flags**: backfill writes `accEstimated: true` when accuracyM
  was derived from hdop, and `hdopEstimated: true` when hdop was derived
  from accuracyM. Downstream consumers that care about provenance can
  filter these out. Direct firmware uploads after v0.8.0 store both fields
  natively with no estimation flag (hdop is source-of-truth on those rows).
- **Re-import path**: `/ingest/csv` is INSERT-OR-SKIP and will silently drop
  new accuracyM data when the (sessionId, timestampMs) key already exists.
  Use `/ingest/csv-merge` for re-imports of expanded historical data -- it
  does bulk `UpdateOne(filt, {"$set": ...non-immutables, "$setOnInsert":
  ...identity fields}, upsert=True)` so new columns land on existing docs
  but identity fields (sessionId, timestampMs, deviceId, trackerId,
  firmware, loc) are never overwritten. `scripts/import_tracks.py --merge`
  selects this path.
- **Viewer**: new `accM` color channel maps to `accColor(accM, lo, hi)` in
  `colors.js`. Default scale 0-25m; auto-fits per visible data. Lives next
  to `hdop` in `COLOR_CHANNELS`.
- **One-shot backfill executed on 2026-05-15**: re-import of 121 track files
  via `--merge` modified 2,434,163 rows to add `accuracyM`; then
  `/admin/backfill-accuracy` filled 197,884 accuracyM-from-hdop and
  2,434,163 hdop-from-accuracyM. UERE constant is 5.0 across the stack
  (firmware accessor, viewer, API backfill, API legacy radiacode CSV export).

### GPS Gap Event Rows — Don't Draw Phantom Lines Across Missing Track (v0.7.0)

- **User-reported symptom**: in low-signal areas the viewer drew straight
  diagonal lines connecting two GPS fixes that were minutes apart, implying
  paths the rider never took. Samples without GPS were silently dropped on
  the firmware so the viewer just connected whatever fixes did arrive.
- **End-to-end fix (firmware + API + viewer)**:
  - **CSV schema extended from 10 -> 11 columns**: added trailing `event`
    column. Normal samples leave it empty; transition rows have just
    timestamp, deviceId, and tag (`GPS_LOST` or `GPS_REGAINED`), all other
    fields empty. Header line updated in both SdFat and LittleFS code paths.
  - **`SessionStore::appendEvent(ts, tag, deviceId)`** in
    [src/session_store.cpp](src/session_store.cpp): writes one event row to
    the active day file. Gated on `recording_ && activeId_ == day` -- we
    never create an orphan day file just for an event because without any
    real samples there is no trip to annotate.
  - **Transition detector** in [src/main.cpp](src/main.cpp) (after
    `gWifi.tick()`): static `prevHasGps` + `gpsInitDone` flags. On every
    main-loop iteration, when `gGps.hasFix()` flips, we call
    `gStore.appendEvent(gGps.bestEpochMs(), "GPS_LOST"/"GPS_REGAINED", devId)`.
    First-boot observation is silent (no prior state). Uses `bestEpochMs()`
    which keeps incrementing via `millis()` after a fix is lost, so the
    GPS_LOST timestamp is meaningful even though `hasFix()` is false.
    Firmware does **no** debouncing on purpose -- every transition emits a
    row; the viewer is responsible for any visualisation policy.
  - **Ingest API (v0.6.0)** in
    [api/vega-tracker-ingest/tracker_ingest_api.py](api/vega-tracker-ingest/tracker_ingest_api.py):
    parses column 10 (`event`) when present and stores it sparsely as
    `doc["event"]`. Documents without an event field continue to behave
    exactly as before. `loc` GeoJSON Point is omitted on event rows because
    lat/lng are empty -- so they don't show up in geo queries. The unique
    `{sessionId, timestampMs}` index handles the (theoretical) collision
    where a normal sample shares the exact millisecond of a transition row.
  - **Viewer** in [web/vega-tracker-viewer/src/App.jsx](web/vega-tracker-viewer/src/App.jsx):
    `compactRows` carries the `event` field through. `traces` builder walks
    raw rows in time order with a `pendingGap` flag -- whenever a `GPS_LOST`
    is observed, the next geo point gets `gapBefore = true`. `GPS_REGAINED`
    is informational only (no flag needed -- the gap is already marked).
    Track-mode and Arrows-track-underlay polyline loops now `continue` when
    `b.gapBefore` is true, leaving a visible break in the line. Dots / Hex /
    Arrows-dot modes are unaffected because they render individual points.
- **Tests**:
  - New `test_gps_transition_native` (9 cases): pure-function transition
    detector covering first-observation, steady-state, both transitions,
    full lose-regain-lose sequence, cold-boot-without-fix-then-acquire,
    and rapid flap.
  - `test_csv_schema_native` extended (+4 cases): 11-column header, full
    data row, event row field count, event row field extraction.
  - Native total: 65 tests pass (was 52).
  - On-device: `python scripts\test_device.py --port COM4` -> 12 passed,
    1 skipped (sample_count_consistency skip is the expected "no GPS fix
    indoors" branch -- by design `lifetimeSamples` stays at 0 until an
    outdoor fix is acquired).
- **Rule for future schema extensions**: always append new columns at the
  end and write an empty value for older rows that don't have the field.
  The API parser must guard each new column with `len(row) > N` so old
  uploads keep working. The CSV header line must be updated in *both*
  backend write sites (SdFat and LittleFS).

### Reliability Hardening Pass — Never-Give-Up Reconnect, WDT, Wear Reduction (v0.6.0)

- **Design principle**: "As long as it has power, it's reliable." The firmware
  must never permanently halt auto-reconnect, never silently hang, and never
  burn flash by writing the same NVS value 120 times per hour.
- **Removed `autoRetryHalted` permanent halt** in [src/radiacode.cpp](src/radiacode.cpp).
  The flag previously set `true` on (a) short-lived links <90 s, (b) service
  not found, (c) char discovery timeout. All three sites now just log a warning
  and let the auto-scan loop keep trying forever. The auto-mode early-return
  on `g.autoRetryHalted` was also deleted. The flag itself is kept for ABI
  compatibility but is never written.
- **Uncapped the 200-attempt limit** in `connectToAddress`. Logs a milestone
  every 100 attempts so long-stuck cycles remain visible.
- **BLE link-health watchdog** added at the end of `RadiaCode::loop()`. If
  `state == Ready` but `(now - lastReadingMs) > cfg::RADIACODE_LINK_STALL_MS`
  (15 s), force `client->disconnect()` so the auto-scan loop can recover.
  Catches half-closed channels where NimBLE's supervision timeout extends.
- **Task watchdog** (30 s, panic-on-timeout) added in [src/main.cpp](src/main.cpp)
  `setup()` and subscribed in the Wi-Fi uploader's `taskLoop` in
  [src/wifi_uploader.cpp](src/wifi_uploader.cpp). The uploader's backoff sleep
  is now chunked into ≤20 s slices so the WDT stays petted during long
  out-of-range stretches.
- **GPS UART RX buffer 256 B → 2 KB** in [src/gps_module.cpp](src/gps_module.cpp).
  `setRxBufferSize(cfg::GPS_RX_BUFFER_BYTES)` is called BEFORE `begin()` (and
  again on every fallback-baud retry). Long BLE callbacks or flash flushes
  no longer corrupt NMEA sentences via 22 ms FIFO overflow.
- **NVS dose write gate** in [src/main.cpp](src/main.cpp). New helper
  `shouldSaveDose(current, lastSaved, msSinceLastSave, deltaThreshold,
  maxInterval)` returns true only if the dose changed by ≥ 0.5 µSv OR
  5 min ceiling elapsed. Reduces flash writes from ~120/hour to ~6/hour
  in typical idle use (~20x reduction; ~50k writes/year vs. 1M+).
- **`SessionStore::Lock`** in [src/session_store.cpp](src/session_store.cpp)
  now uses `xSemaphoreTake(s_, pdMS_TO_TICKS(5000))` instead of
  `portMAX_DELAY`. Logs a warning on timeout and proceeds without the lock
  rather than blocking forever. Any true deadlock is now caught by the WDT.
- **New native unit tests** (52 total now pass on `pio test -e native`):
  - `test_dose_persistence_native` — 9 tests on `shouldSaveDose` decision.
  - `test_link_health_native` — 7 tests on `bleLinkStalled` decision
    (including the `millis()` wraparound edge case).
- **On-device verification** after flashing v0.6.0:
  - Boot log: `[BOOT] task_wdt armed: 30s, panic-on-timeout`, FW v0.6.0.
  - Pinned BLE peer (`52:43:06:e0:04:2d`, RadiaCode-110) auto-connected and
    reached `state=4` (Ready) in 7.3 s after boot with no manual interaction.
  - `python scripts\test_device.py --port COM4`: **12 passed, 1 skipped**
    (skip is the expected "no GPS fix indoors" branch). 30 s loop-latency
    test had zero stalls — the new WDT does NOT false-trip and the
    link-stall watchdog does NOT disconnect healthy links.
- **Rule**: any future change that would set a "permanent halt" flag on the
  BLE state machine is wrong by design. Use exponential backoff inside the
  retry loop instead.

### Viewer Deploy Wiped Basic-Auth Credentials Because Local .env and docker-compose.yml Were Missing TRACKER_USER / TRACKER_PASS (viewer May 2026)

- **Symptom**: after running `web\vega-tracker-viewer\deploy.ps1`, every request
  to `http://192.168.86.48:8031/` returned `401 Unauthorized`. nginx access log
  showed `user "darkmatter2222" was not found in "/etc/nginx/tracker_htpasswd"`.
  The viewer was working before the deploy. Public `https://susmannet.duckdns.org/tracker/`
  was unaffected because `susman-ingress` enforces its own basic auth in front.
- **Root cause**: `deploy.ps1` scp's the local `.env` to
  `~/vega-tracker-viewer/.env` on every deploy. The local copy in this repo was
  missing `TRACKER_USER` and `TRACKER_PASS`. The local `docker-compose.yml`
  was also missing the pass-through `environment:` lines for those vars.
  Result: server `.env` got overwritten with no creds, compose started the
  container without the env vars, and `docker-entrypoint.d/10-config.sh` hit
  its `WARNING: TRACKER_USER or TRACKER_PASS not set — auth disabled` branch
  which writes `disabled:!` to the htpasswd file. nginx then rejected every
  request including the correct username.
- **Why it was latent**: someone had previously edited the server-side `.env`
  by hand to add the creds. That hand-edit silently survived several deploys
  back when `.env` was either not in the deploy items list or had a stale
  manual override. The next clean deploy clobbered it.
- **Fix (viewer May 2026)**:
  - Added `TRACKER_USER=darkmatter2222` and `TRACKER_PASS=liquimatter` to the
    local `web/vega-tracker-viewer/.env` (gitignored, so credentials still
    don't enter the repo).
  - Added `TRACKER_USER: ${TRACKER_USER:-}` and `TRACKER_PASS: ${TRACKER_PASS:-}`
    to the `environment:` block of `web/vega-tracker-viewer/docker-compose.yml`.
  - **Also fixed a CRLF bug** discovered while debugging this: the build was
    successfully copying `docker-entrypoint.d/10-config.sh` into the image
    but Git/scp from Windows preserved `\r\n` line endings on the shebang
    line, so `/bin/sh\r` was not found and the container crash-looped.
    Added `RUN sed -i 's/\r$//' /docker-entrypoint.d/10-config.sh` to the
    Dockerfile right before `chmod +x` — Windows checkouts now self-heal.
- **Verification after re-deploy**:
  ```
  noauth=401   (correct: nginx demands credentials)
  auth=200     (correct: credentials accepted)
  ```
- **Rule for future viewer edits**:
  1. **Never remove `TRACKER_USER` / `TRACKER_PASS` from the local `.env`** —
     `deploy.ps1` will silently break public access on the next push.
  2. Treat the `environment:` block in `docker-compose.yml` as a contract
     with `10-config.sh`. Any new env var the entrypoint reads must be added
     to compose's `environment:` *and* documented in `.env.example`.
  3. Shell scripts copied from Windows need a CRLF strip step in the Dockerfile.

### Mongo Credentials Leaked Through `/info` Response and Container Logs (API v0.5.2)

- **Symptom**: `GET /info` (reachable through the viewer proxy at
  `https://susmannet.duckdns.org/api/info` once HTTP basic auth succeeds, and
  directly on the LAN at `http://192.168.86.48:8030/info`) returned the full
  MongoDB connection string verbatim, including the URL-encoded password:
  ```
  "uri": "mongodb://ryan:Welcome123%21@host.docker.internal:27017/?authSource=admin"
  ```
  The same string was also written to the container's stdout at startup by
  `log.info("connecting to mongo at %s ...", MONGO_URI, ...)`, so anyone with
  access to `docker logs vega-tracker-ingest` could see it.
- **Why it's a problem**: defense-in-depth failure. HTTP basic auth only
  guards the public DuckDNS path. Anyone on the LAN can hit `:8030/info`
  unauthenticated; anyone with shell access to the server can `docker logs`;
  any future endpoint that bypasses the proxy would also leak. Putting
  passwords in API responses is a textbook OWASP A02 (Cryptographic Failures)
  / A09 (Logging Failures) finding.
- **Fix (API v0.5.2)** in `api/vega-tracker-ingest/tracker_ingest_api.py`:
  - Added `_redact_mongo_uri(uri)` helper that splits on `://` and `@`, finds
    the `user:password` segment, and replaces the password with `***`.
    Implementation does not use a regex so it's safe against malformed input
    and never raises (falls back to `"<redacted>"` on any exception).
  - Replaced `"uri": MONGO_URI` in the `/info` response with
    `"uri": _redact_mongo_uri(MONGO_URI)`.
  - Replaced `MONGO_URI` in the startup `log.info(...)` call with
    `_redact_mongo_uri(MONGO_URI)`.
  - The `MongoClient(MONGO_URI, ...)` call and the two `--uri=...` arguments
    passed to `mongodump` / `mongorestore` subprocesses (lines 113, 1117,
    1187) are left as-is — those need the real credentials, and they don't
    cross any trust boundary.
- **Verification after deploy**:
  ```
  $ curl -s http://192.168.86.48:8030/info
  {"version":"0.5.2","mongo":{"uri":"mongodb://ryan:***@host.docker.internal:27017/?authSource=admin", ...}}
  ```
- **Rule for future API edits**: never return `MONGO_URI` (or any other
  credentialed connection string) in an API response, regardless of which
  auth layer sits in front of it. Always pipe sensitive strings through a
  redact helper before logging or serializing. Treat any new env var with
  `password`, `secret`, `key`, or `token` in its name the same way.

### Session `deviceId` Always Null Because Firmware Never Sends X-Device-Id (API v0.5.1)

- **Symptom**: `GET /sessions` showed `deviceId: null` on every newly-ingested
  session. Older sessions (firmware 0.2.0-0.3.4 era) had populated `deviceId`
  fields, but anything ingested by the v0.4 firmware came back null. The
  per-row data in `tracker_samples` was correct — every row had the right MAC.
- **Root cause #1 (ingest path)**: `tracker_ingest_api.py` upserted session
  metadata with `deviceId: x_device_id` where `x_device_id` is the
  `X-Device-Id` HTTP header. **The firmware has never sent that header** —
  `wifi_uploader.cpp` only sends `X-Session-Id`, `X-Tracker-Id`, `X-Firmware`.
  So the metadata `deviceId` was being overwritten with `None` on every
  upload. Older sessions were lucky: at some point a manual recompute
  populated them and no further uploads happened to overwrite. The recently-
  active session got null every cycle.
- **Root cause #2 (recompute path)**: `/admin/recompute-sessions` already
  computed `deviceId: {$last: "$deviceId"}` in its aggregation pipeline but
  the `$set` clause that wrote the result back to `tracker_sessions` **only
  included `samples / firstTsMs / lastTsMs`** — the deviceId/trackerId/firmware
  fields fell on the floor. So even running recompute didn't fix it.
- **Root cause #3 ($last is undefined without sort)**: both `recompute-sessions`
  and `migrate-to-daily-sessions` used `{$last: "$deviceId"}` without a
  preceding `$sort`. MongoDB's `$last` accumulator returns "the last document
  in the group" but without an explicit sort the order is determined by the
  storage engine and is undefined. Even when this happened to work, it was
  silently brittle.
- **Fix (v0.5.1)** in `api/vega-tracker-ingest/tracker_ingest_api.py`:
  - **Ingest endpoint** (`POST /ingest/csv`): derive `derived_device_id` from
    the parsed CSV rows themselves — walk the rows in reverse and pick the
    first non-empty `deviceId` value (rows in a single upload are in
    timestamp order). Fall back to the X-Device-Id header only if no row
    has one. Write `derived_device_id` to session metadata instead of the
    raw header value.
  - **Recompute endpoint** (`POST /admin/recompute-sessions`): prepend
    `{$sort: {sessionId: 1, timestampMs: 1}}` to the pipeline so `$last`
    is deterministic, and **actually $set deviceId/trackerId/firmware** when
    the aggregation produced a non-empty value. Skip the $set when the
    aggregation returned None so we don't clobber a good ingest-path value
    with a stale aggregate result.
  - **Migrate endpoint** (`POST /admin/migrate-to-daily-sessions`): same
    `$sort` added.
- **Verification after deploy**:
  ```
  python scripts\_diag_sessions.py   # (temp script, removed after use)
  2026-05-11   dev='524306e0042d'  fw=0.4.7  samples=38521
  2026-05-10   dev='524306602024'  fw=0.3.6  samples=19453
  ... all 11 sessions populated correctly.
  ```
  Confirms two RadiaCode devices have been in use: legacy `524306602024`
  and current `524306e0042d`.
- **Rule for future API edits**: any aggregation that uses `$first` or
  `$last` MUST be preceded by an explicit `$sort` stage. Never rely on
  scan order. Also: every place that writes session metadata must include
  the deviceId/trackerId/firmware fields, not just timing fields.

### STORAGE Screen UX Polish (v0.4.9)

- **Row-1 layout collision fixed**: the three `field()` calls at y=14 used overlapping X+W ranges
  (`field(31)` started at x=36 inside `field(30)`'s x+w=54 zone, and `field(31)` stretched to x=116
  inside `field(32)`'s x=80 territory).  `fillRect` in each `field()` erased neighboring content.
  New layout: `field(30)` x=4 w=24 / `field(31)` x=30 w=50 / `field(32)` x=82 w=74 (2px gaps).
- **"AUTO -gps" label (9 chars) replaced by "NO GPS" (6 chars)**: old label was 54px wide and
  overflowed the 50px budget in the old layout; new label fits exactly in the new 50px field.
- **`Samp` counter now resets to 0 after upload**: switched from `lifetimeSamples()` (monotonic,
  never resets) to `sampleCount()` which is zeroed inside `rotateActiveToPending_()`.  Users now
  see "how many samples are on-device awaiting upload" which matches their mental model.
- **"Files on disk" replaced by "Pending: N"**: derives `pending = sessionCount() - (isRecording() ? 1 : 0)`;
  shown in COL_GREEN when 0 (all uploaded) or COL_AMBER when > 0 (data queued).
- **Battery indicator now green when >= 40%**: was white (`COL_FG`); changed to `COL_GREEN` so the
  color signal is consistent (green = healthy, amber = moderate, red = low).
- **Long-press on GPS screen now advances the screen**: previously a no-op, which made
  navigation confusing (hold > 800ms = long-press fires, does nothing; release = no short-press).
  GPS long-press now behaves identically to short-press — cycles to the next screen.
  **Note (v0.9.1)**: STORAGE long-press was later changed to trigger an immediate Wi-Fi sync
  instead of advancing the screen (see `ACTION_FORCE_SYNC`).
- **Screen render PNG mockups**: `scripts/render_screens.py` generates 6 PNG files at 3× scale
  (480×240) into `docs/screens/` (`stats`, `gps`, `storage`, `storage_uploading`, `dose`,
  `picker`).  Run with `python scripts/render_screens.py`.  Requires Pillow.  Re-run it in the
  same turn that changes any `Ui::render*()` layout.

### Verification Pass (v0.4.8) — Self-Test Results

After flashing v0.4.8 and before relying on field validation, the following
self-tests must pass. All passed on the current build:

- **Native unit tests** (`pio test -e native`): **36/36 succeeded** across
  `test_battery_native`, `test_csv_schema_native`, `test_line_count_native`.
- **Device integration suite** (`python scripts\test_device.py --port COM4`):
  **12 passed, 1 skipped** (`sample_count_consistency` skipped only because
  the device had no GPS fix indoors so `samples=0`). All command latencies
  under 700 ms; heartbeat cadence and format healthy; 30-second serial
  loop-latency test passed with zero stalls.
- **`/system.log` evidence of v0.4.8 fix** (from prior boot, 6 consecutive
  cycles after AP cache warmed):
  ```
  718333 -> 720736   cycle_done ok=1/1   (2.4s)
  726172 -> 734213   cycle_done ok=1/1   (8.0s — drain backlog)
  739485 -> 740886   cycle_done ok=1/1   (1.4s)
  746036 -> 747852   cycle_done ok=1/1   (1.8s)
  753045 -> 754844   cycle_done ok=1/1   (1.8s)
  760059 -> 761538   cycle_done ok=1/1   (1.5s)
  766853 -> 768839   cycle_done ok=1/1   (2.0s)
  ```
  These warm reconnects in 1.4-2.4 s prove the `WiFi.persistent(true)` +
  `disconnect(false,false)` fix preserves the cached BSSID across cycles.
- **STORAGE-screen pixel-layout audit** (verified against `src/ui.cpp`
  draw calls): header `HEADER_H=12`; body rows at y=14 (REC/AUTO/Samp),
  y=26 (Day), y=38 (Disk %), y=50 (6 px bar), y=58 (Files on disk),
  y=70 (Wi-Fi state). Last text baseline at y=70 fits within the 80 px
  panel as required by AGENTS.md. STORAGE-INIT-FAILED fallback uses
  y=14,26,40,54,66 — also in bounds.
- **Limitation**: a live v0.4.8-firmware cold-connect cycle could not be
  captured indoors because there is no GPS fix → `lifetimeSamples=0` →
  the upload task short-circuits and `WIFISTAT` stays at `lastAttempt=0`.
  Connect-timing validation will happen automatically the first time the
  device is taken outdoors. The new log line
  `[WIFI] connected ip=... rssi=... in Xms ch=N` makes this trivial to
  spot-check in the next field session.
- **Build hygiene**: USB-JTAG-induced resets continue to appear in
  `/system.log` as `BOOT,UNKNOWN,raw0=21,raw1=21` every time `drive.py`
  opens COM4. This is expected (see USB-JTAG lesson) and is not a firmware
  fault.

### Wi-Fi Connect Timeout Too Short With BLE Coex (v0.4.8)

- **Symptom**: device says it's connecting to Wi-Fi but data only reaches the
  server after USB plug-in. STORAGE screen cycles between `Wi-Fi:
  connecting...` and `Retry: Xm YYs` for 5+ minutes while the AP is right
  next to the device. Then mysteriously succeeds.
- **Diagnostic from `/system.log`** (the only trustworthy source — see USB-JTAG
  rule above):
  ```
  t=188s cycle_start -> t=200s connect_fail  (12s timeout)
  t=260s cycle_start -> t=273s connect_fail  (12s)
  t=333s cycle_start -> t=345s connect_fail  (12s)
  t=465s cycle_start -> t=478s connect_fail  (12s)
  [4-minute backoff gap from v0.4.7 exponential backoff]
  t=718s cycle_start -> t=720s cycle_done ok=1/1   <- 2.4s, instant
  t=726s cycle_start -> t=734s cycle_done ok=1/1   <- backlog drain
  ```
  vbat was 3979-4008 mV throughout (no brown-out). Every connect either took
  >12 s (timeout) or 2-7 s (success). The 12 s window was missing valid
  associations by 1-3 s.
- **Root cause**: NimBLE running concurrently on Core 0 starves the Wi-Fi
  driver of CPU during scan + association + DHCP. A cold `WiFi.begin()` after
  `WiFi.mode(WIFI_OFF)` can take 10-15 s reliably, sometimes 18-20 s, with
  BLE active. The 12 s timeout we inherited from copy-pasted examples was
  simply too short.
- **Anti-fix (don't repeat)**: previous code called
  `WiFi.disconnect(true, true)` between every cycle. The second `true`
  (`eraseAP`) wipes the cached BSSID/channel from NVS, defeating
  `WiFi.persistent(true)`. With `eraseAP=true`, every cycle does a full
  active scan from scratch (~2-3 s wasted before assoc even begins).
- **Fix (v0.4.8)**:
  - `secrets::WIFI_CONNECT_TIMEOUT_MS` 12000 -> 25000.
  - `WifiUploader::begin()`: `WiFi.persistent(true)` (was false).
  - `WifiUploader::connectWifi()` + `disconnectWifi()`: change
    `WiFi.disconnect(true, true)` -> `WiFi.disconnect(false, false)` so the
    cached AP info survives between cycles.
  - Serial log enhanced to include connect duration:
    `[WIFI] connected ip=... rssi=... in 2400ms ch=11`. Use this to spot
    regressions in connect speed during future work.
- **Verification**: after the fix, watch `[WIFI] connected ... in Xms` in
  serial. X should be <5000 ms for a warm reconnect (cached BSSID) and
  <15000 ms for a cold start. If you see 25000 ms or timeouts, BLE
  coexistence may be regressing.

### USB-JTAG Reset Mistaken for Random Reboots (v0.4.7)

- **Symptom**: device "reboots every 6-10 minutes" with `esp_reset_reason()`
  returning `ESP_RST_UNKNOWN`. `lifetimeSamples_` counter resets to 0
  intermittently. User reports "sample count went to zero the moment I
  plugged in USB". Reset reasons in `/system.log` show only `UNKNOWN` so
  the cause is opaque.
- **Root cause**: on ESP32-S3 the USB-JTAG controller can issue a chip reset
  whenever the USB CDC interface re-enumerates. Plugging in USB, opening a
  serial port (DTR pulse), Windows USB power management, antivirus polling
  — any of these triggers `USB_JTAG_CHIP_RESET` (raw reset reason `21` on
  ESP32-S3). The IDF `esp_reset_reason()` cannot classify this and returns
  `ESP_RST_UNKNOWN` (value 0), which we labeled "UNKNOWN" in serial logs.
  On battery alone (USB unplugged) the device does **not** suffer these
  resets — the apparent reboot loop was entirely USB / development-tooling
  induced.
- **Diagnostic (v0.4.7)** in `event_log.cpp::beginBoot()`:
  - Include `<rom/rtc.h>` and call `rtc_get_reset_reason(0)` /
    `rtc_get_reset_reason(1)` for the per-CPU hardware reset register.
    Append `raw0=N,raw1=N` to every `BOOT` line in `/system.log` and the
    serial banner. ESP32-S3 raw reset reason cheat sheet:
    1=POWERON, 9=RTCWDT_SYS, 11=RTC_SW_CPU, 13=RTCWDT_CPU,
    14=RTCWDT_BROWN_OUT, 15=RTCWDT_RTC, 17=SUPER_WDT, 18=GLITCH_RTC,
    20=USB_UART_CHIP_RESET, **21=USB_JTAG_CHIP_RESET**, 24=JTAG_RESET.
  - Anything in the 20-24 range means USB / JTAG re-enumeration, not a
    firmware fault. Don't waste time hunting an imaginary stack overflow.
- **UX fixes (v0.4.7)** since every USB-induced reboot wastes 75+ seconds
  before the first real upload attempt and the first 2 attempts after a
  fresh boot always fail with a 12 s connect timeout:
  - Post-boot grace reduced 15 s -> 5 s in `WifiUploader::taskLoop()`.
  - Exponential backoff no longer triggers on failures 1 and 2 — only
    from the 3rd consecutive fail onward. Lets a freshly-booted device
    drain its queue at 60 s cadence instead of jumping to 2 min.
  - After a successful upload, the cadence shrinks to 5 s so a backlog
    drains fast (was 60 s).
  - `WifiUploader::Phase` enum + accessor replaces the boolean `busy_`.
    The STORAGE screen now shows `Wi-Fi: connecting...`, `Wi-Fi:
    uploading...`, `Wi-Fi: cleanup...`, `Next sync: Xs`, or `Retry: Xs`
    instead of a single ambiguous "uploading..." that lied during the
    12 s connect timeout.
- **Operational rule**: when diagnosing reboot mysteries via serial, expect
  **drive.py / capture_boot.py to cause an extra reset on every invocation**.
  Pull the device's persistent log via `LOG` and look at `lastUptimeMs` /
  `raw0` rather than judging stability by what you see on serial.

### Sample Counter Resetting on Upload Looks Like Data Loss (v0.4.6)

- **Symptom**: user watches the STORAGE screen show `Samp 326` while driving,
  comes home, sees `Samp 40` then `Samp 0` after a Wi-Fi sync. Panics that
  data was lost. Server confirms all 326 rows arrived. Nothing was lost.
- **Root cause**: `SessionStore::sampleCount_` is the row count of the
  **currently-open day file**. Every Wi-Fi upload cycle calls
  `rotateForUpload()` which renames the active `<today>.csv` to
  `<today>.<bootMs>.up.csv` and opens a fresh empty `<today>.csv`. That
  reset `sampleCount_` to 0 (correctly — the new active file is empty).
  But the user reads "Samp" as "samples I've captured today" and sees a
  drop to 0 immediately after a successful sync.
- **Fix (v0.4.6)** in `session_store.{h,cpp}`:
  - Added `lifetimeSamples_` — incremented on every successful append,
    never reset by rotate / day rollover / wipe-active. Public accessor
    `lifetimeSamples()`.
  - STORAGE screen `Samp NNN` field switched from `sampleCount()` to
    `lifetimeSamples()` so the user sees a monotonic counter that only
    grows. The number now reflects "samples written this boot" rather
    than "samples in the open file" — far closer to user intuition.
  - `[HB]` heartbeat extended with `life=N` field so serial logs also
    show the monotonic count alongside the per-file count.
- **Rule**: any UI that says "samples" without qualification should use the
  monotonic counter. Reserve `sampleCount()` for diagnostic / API logic
  that legitimately wants the rotation-window count.

### Upload Cadence & Stale Zero-Byte Pending Files (v0.4.5)

- **Base upload cadence**: every `secrets::UPLOAD_INTERVAL_MS` (default 60 s)
  the WifiUploader task wakes, takes the recording mutex briefly to call
  `rotateForUpload()`, then iterates `listPendingUploads()` posting each
  `.up.csv` to `POST /ingest/csv`. On success the file is deleted.
- **Exponential backoff**: on consecutive failures the wait stretches
  1x, 2x, 4x, 8x, 16x of the base — capped at ~16 minutes. A single
  successful upload resets the counter back to 60 s.
- **`nextAttemptMs()` accessor**: `WifiUploader` exposes the absolute `millis()`
  deadline of the next wake. The STORAGE screen renders it as a live
  countdown (`Next sync: Xm YYs` / `Next sync: Xs` / `Next sync: soon`).
  Use this — not `lastAttemptMs() + interval` — because it already reflects
  any active backoff multiplier.
- **Stale 0-byte `.up.csv` files**: if the firmware panics or browns out
  between `rotateForUpload()` and the first `append()` to the fresh day
  file, the rotated `.up.csv` can be 0 bytes. Old uploader logic logged
  `zero bytes, skipping` and left the file on disk; every subsequent cycle
  re-encountered it, counted it as a failure, and the backoff ramped to
  16 min. Real data in the new active file then waited 16 min between
  attempts.
- **Fix (v0.4.5)** in `wifi_uploader.cpp::runOnce()`: when `p.sizeBytes == 0`,
  call `store_->removePendingUpload(p.filename)` immediately and count it as
  a successful upload. No POST, no backoff increment. This silently cleans
  up debris from prior crashes on the next cycle the device is online.
- **Symptom that meant this was happening**: `[UPLOAD] cycle done; ok=0/N`
  with `[UPLOAD] ...: file_bytes=0` and `[WIFI] backoff: N consecutive
  failures, next attempt in 960s`. If you see that with no actual HTTP
  failures, you are looking at stale zero-byte debris.

### TFT Layout — 80 px Tall Panel, Don't Render Below y=72 (v0.4.5)

- **The display is 160 x 80**. The header (status bar) eats y=0..11. The
  body is y=12..79. Text at the default 5x8 font occupies 8 rows, so the
  last usable text baseline is y=72 (drawing 72..79). Anything at y=78 is
  clipped to the top two rows of the glyph and looks broken.
- **STORAGE screen layout** (current, post v0.4.9 + v2.3):
  - y=14: REC / AUTO state / sample count
  - y=26: Day xxx
  - y=38: Disk N% used
  - y=50: 6 px progress bar (y=50..55)
  - y=56: Pending: N
  - y=64: Wi-Fi phase / countdown (battery-gated reads `Wi-Fi: batt low X.XXV`)
  - y=72: `Hold: sync now` hint
- **Rule of thumb**: never place a `field()` call with default font at
  y > 72. When in doubt, draw it and look at the device — the
  `data/sessions_dump/*/boot_*.html` screenshots are great verification.

### Wi-Fi Brown-Out Boot Loop When Out of Range (v0.4.1)

- **Symptom**: device boot-loops repeatedly the moment it leaves the home Wi-Fi
  network's range; reboots stop the moment it returns to range.
- **Root cause**: when the AP is unreachable, `WiFi.begin()` puts the supplicant
  into a continuous full-power active scan across every channel. The PA pulls
  large current spikes at the default 19.5 dBm; on a marginal USB-only or
  partially-charged-LiPo supply those spikes collapse the rail and trigger
  `ESP_RST_BROWNOUT`. The resulting boot brings Wi-Fi back up, immediately
  starts scanning again, and the cycle repeats.
- **Fix (v0.4.1)** in `wifi_uploader.cpp::connectWifi()`:
  - `WiFi.setTxPower(WIFI_POWER_11dBm)` before `begin()` — roughly halves the
    PA peak current with no perceptible range loss for an indoor home AP.
  - `WiFi.setSleep(false)` for the duration of the connect attempt — modem
    sleep + active scan is buggy in the ESP-IDF Wi-Fi driver.
- **Fix (v0.4.1)** in `wifi_uploader.cpp::taskLoop()`:
  - Exponential backoff on consecutive failures (1x, 2x, 4x, 8x, 16x of the
    60 s cadence, capped at ~16 min). Stops the radio from churning every
    minute during long out-of-range stretches.
- **Fix (v0.4.1)** in `wifi_uploader.cpp::runOnce()`:
  - Only call `rotateForUpload()` when there are zero pending files already.
    Previously every cycle would rotate the active day file, fragmenting it
    into dozens of tiny `.up.csv` slices when out of range. Now the active
    file just keeps growing until we successfully upload whatever was
    queued, then a single larger pending file is created next cycle.
- **Diagnostic**: `main.cpp::setup()` now logs `esp_reset_reason()` at boot
  (`[BOOT] reset reason: BROWNOUT (...)` etc.) so any future field reset is
  immediately visible in the serial log instead of looking like a power-on.

### Always-On Day-Bucketed Recording (v0.4.0)

- **Contract**: recording is no longer user-toggled. Whenever the RadiaCode is
  connected AND `gps.hasFix()` is true AND `bestEpochMs()` returns a post-2020
  UTC timestamp, samples are written to `/sessions/<YYYY-MM-DD>.csv` where the
  date is computed in local-eastern time. Samples failing any of those gates
  are silently dropped (logged every ~60th skip).
- **Day rollover**: `SessionStore::append()` checks the day-id of every sample.
  When it changes, the active file is rotated to `<prev-day>.<bootMs>.up.csv`
  and a new `<today>.csv` is opened transparently. No samples are lost across
  the boundary.
- **Upload model**: `WifiUploader::runOnce()` calls `store_->rotateForUpload()`
  first (under the recording mutex), then iterates `listPendingUploads()`. On
  HTTP 2xx the `.up.csv` file is deleted from disk. The currently-open
  `<today>.csv` is never touched mid-cycle by upload code. Result: zero risk
  of duplicate samples on the device, and recording is never paused.
- **Mutex**: `SessionStore::mutex_` (FreeRTOS semaphore) guards every append /
  rotate / list operation. BLE callback (Core 1) and Wi-Fi uploader (Core 0)
  contend cleanly.
- **Removed surface**: `SessionStore::start()` / `stop()` / `toggle()`,
  `Ui::ACTION_TOGGLE_REC`, the double-long-press confirmation, the
  `cfg::KEEP_UPLOADS_ON_DEVICE` knob, and the `WifiUploader::uploadedThisBoot_`
  vector are all deleted. `ACTIVE_FILE` marker is no longer used.
- **API migration**: `POST /admin/migrate-to-daily-sessions?confirm=MIGRATE_CONFIRMED`
  (API 0.5.0+) re-keys every existing sample's `sessionId` to its local-eastern
  YYYY-MM-DD via aggregation-pipeline `$dateToString`, dedupes collisions, and
  rebuilds the `tracker_sessions` metadata.
- **`localtime_r()` requires `tzset()`**: `setenv("TZ", cfg::LOCAL_TZ, 1); tzset();`
  must run in `setup()` before `gStore.begin()` or any append. Otherwise the
  day-id falls back to UTC (silently wrong by 4-5 hours).

### BLE — RadiaCode-110

- **Silent connect failures**: RC-110 needs `CONFIG_BT_NIMBLE_EXT_ADV=1`
  (BT5 extended advertising on secondary channels). Without this flag the
  device scans but never connects. See `platformio.ini` build_flags.
- **Disconnect within 750ms**: RC-110 requires `secureConnection()` immediately
  after connect or the peer drops the link.
- **Reconnects to wrong peer**: use NVS-pinned target MAC (`pinned_peer` NVS key).

### GPS Timestamps

- **millis()-since-boot as timestamp**: if GPS UTC has not been acquired yet,
  old code used raw `millis()` (e.g. 177 ms) as the timestamp. One such row
  makes `firstTsMs` look like 1970 and the session span 56 years.
  Fix: `MIN_VALID_TS_MS` gate (2020-01-01) in both firmware and API;
  `bestEpochMs()` projects forward via `millis()` delta until GPS locks.
- **TinyGPS++ latches last fix**: `utcEpochMs()` returns the same frozen
  timestamp when GPS signal is lost indoors. All rows become identical
  timestamps and get deduplicated by the unique index on `{sessionId, timestampMs}`.
  Fix: `bestEpochMs()` advances via `millis()` delta through GPS outages so
  each row gets a unique, monotonically increasing timestamp.

### Extended Telemetry (v0.3.0)

- **Bearing is calculated from a GPS position ring buffer**, not from NMEA COG.
  `BEARING_HISTORY_POINTS` (default 4) controls how many positions are averaged.
  Fewer points = more responsive but noisier; more = smoother but lags turns.
  Returns -1.0 (empty CSV column) until at least 2 positions have been recorded.
- **Column positions 6–9 are always present in firmware 0.3.0+ CSV headers**
  (`speedKph,bearingDeg,altitudeM,hdop`). Disabled fields emit empty strings
  rather than omitting the column, so the schema is positionally stable.
  Pre-0.3.0 files have 6 columns; the ingest API handles both.
- **MongoDB documents are sparse**: extended fields are stored only when non-None
  (i.e. not on old uploads). No schema migration needed; MongoDB is schema-less.

### Double Long-Press Stop (v0.2.0)

- Road vibration while cycling: a bump would short-press to STORAGE screen,
  then a sustained bounce = long-press = recording silently stopped.
  The Wi-Fi uploader uploads and deletes the session file within ~60 seconds.
  Fix: first long-press shows "HOLD AGAIN: STOP REC" confirmation (5-second
  window). Second long-press stops. Any other input or timeout cancels.

### Blocking BLE Auto-Scan / Button Failure During Reconnect Storm (v0.3.4)

- **Root cause**: `RadiaCode::loop()` called `doScan(RADIACODE_SCAN_MS)` which
  is a **synchronous blocking scan** lasting 8 seconds on every reconnect
  attempt. With `RADIACODE_RECONNECT_MS = 5 s`, the main Arduino loop (core 1)
  was blocked 8 out of every 13 seconds during a BLE disconnect/reconnect storm.
- **Symptoms observed**:
  1. After 2-3 hours of field use (one large session building up), BLE kept
     disconnecting and reconnecting for ~1 hour before stabilizing.
  2. During (and after) the storm, the double long-press stop-recording
     confirmation **never worked** (failed ~40 consecutive times). The user
     held the button, saw "HOLD AGAIN: STOP REC", held it again — nothing.
  3. Menu navigation was increasingly sluggish as session count grew.
- **Why the button failed**: `pressStartMs_` in `Button::poll()` is set to the
  current `millis()` when the first stable press is detected by the main loop.
  During the 8-second scan block, `poll()` isn't called. When the block ends,
  `pressStartMs_` is stamped at block-end, not at the physical press start.
  More critically: `Ui::tick()` (which checks the 10-second confirmation timer)
  wasn't called during the block. If a reconnect cycle happened while
  `confirmStopPending_ = true`, the timer expired unnoticed during the block,
  and `tick()`'s first call after unblocking immediately cleared the flag.
- **Fix (v0.3.4)**:
  - `doScan()` is no longer called from `loop()`. The auto-mode scan now runs
    asynchronously via `scan->start(duration, nullptr, false)` (BLE stack task).
    `loop()` polls `g.foundDev` and `g.autoScanActive` each iteration.
    The main loop is never blocked by the scan thread. `connectToFound()` still
    blocks (~1-5 s) but only fires once per reconnect, not every scan window.
  - `kConfirmStopTimeoutMs` increased from 5 s to 10 s to give headroom for
    the brief `connectToFound()` blocking period that remains.

### O(N) Line Counting in listSessions() / resumeIfActive() (v0.3.4)

- **Root cause**: LittleFS path in `listSessions()` and `resumeIfActive()` used
  `data.readStringUntil('\n')` to count lines, allocating and freeing a heap
  `String` for every single row — 20,000 alloc/free cycles for a 20,000-row
  session. `esp_littlefs` uses a **global volume mutex**: the WiFi uploader task
  (core 0) calling `listSessions()` every 60 s held that mutex while churning
  through 20,000 String allocations, blocking `append()` calls on the NimBLE
  host task for hundreds of milliseconds and starving BLE connection events.
- **Fix (v0.3.4)**:
  - Replaced `readStringUntil('\n')` with a 256-byte raw buffer scan (same
    approach the SdFat backend already used). O(N) cost is now pure byte reads,
    no heap allocation.
  - For the **active recording session**, `listSessions()` returns `sampleCount_`
    from memory instead of touching the file at all (the active session is
    filtered out by the WiFi uploader immediately anyway).


### V1.2 vs V2 Panel

- Flashing the `heltec_tracker_v1_2` environment on V2 hardware inverts the
  display and produces a solid white screen. Always use `heltec_tracker_v2`.
  `default_envs = heltec_tracker_v2` is set in `platformio.ini`.

### SD Card Power (the big one)

- HW-125 SD module VCC must be **5V**, not 3V3. The AMS1117 LDO on the module
  has ~1.1V dropout; at 3V3 input the card gets ~2V and will not respond to
  any SPI command. Three different driver implementations all failed for the
  same root cause.
  Fix: one wire moved from the 3V3 pin to the 5V pin.
- Cold-boot intermittence: retry loop (6 attempts, 250ms gap) handles LDO
  power-rail ramp time.
- `SD_REQUIRED=true` makes storage failure a hard, visible error on the TFT
  instead of a silent downgrade to LittleFS.

### Wi-Fi Upload Truncation (v0.3.2)

- **Root cause**: `readSessionToString` loaded the entire CSV into an Arduino
  `String`. On a 320 KB DRAM device a ~2300-row session (~348 KB) exhausted
  the heap mid-String. The String silently truncated to ~750 rows; HTTPClient
  posted the truncated body, received HTTP 200, and the file was deleted.
  1568 rows permanently lost with no log error.
- **Fix**: `HTTPClient::sendRequest("POST", Stream*, size_t)` streams the
  `fs::File` directly through the TCP stack in small chunks — zero heap
  allocation for the body. `SessionStore::openSessionStream()` returns the
  file as a `Stream*`; `closeSessionStream()` closes it after the request.
- **Belt-and-suspenders**: `cfg::KEEP_UPLOADS_ON_DEVICE = true` keeps the file
  on device after a successful upload. `uploadedThisBoot_` vector in
  `WifiUploader` prevents re-uploading within the same boot cycle.
- **Heap logging**: every upload cycle logs `heap_free` before and after so
  future OOM events are immediately visible in the serial log.
- **SdFat fallback preserved**: if `openSessionStream` returns nullptr (SdFat
  backend on V1.2 hardware), the uploader falls back to the String path with a
  1 MB cap.

### Soft-Delete System (API v0.4.0+)

- `DELETE /sessions/{id}` is a **soft-delete**: sets `deletedAt` timestamp and `deletedBy` field; data is preserved.
- `GET /sessions` filters out soft-deleted sessions by default. Pass `?include_deleted=true` to see them.
- `PATCH /sessions/{id}/restore` clears `deletedAt` — session reappears in all views.
- `POST /admin/purge/{id}?confirm=PURGE_CONFIRMED` performs a permanent hard-delete. Requires the session to already be soft-deleted (two-step gate prevents accidental permanent deletion).
- The viewer's Manage tab → Delete/Restore sub-tab has a "Show deleted" toggle, Restore buttons, and a triple-confirm Purge flow.

### Automated Backups

- Weekly cron schedule (`POST /admin/backup?source=cron`) via server cron job.
- 5 rolling snapshots kept; oldest are pruned on each new backup.
- Full-db scope: mongodump of the entire `radiacode` database.
- Backup telemetry written to `tracker_backups` MongoDB collection with `source`, `status`, `elapsedSec`, `sizeBytes`.
- DatabasePanel in the viewer shows backup history with source/status badges and allows manual trigger + restore.


### Auto-Scan State Machine — Stuck in Scanning Forever (v0.3.6)

- **Root cause**: In `RadiaCode::loop()`, the auto-reconnect management block
  was guarded by `if (g.state == Idle || Disconnected)`. When starting an async
  scan, the code called `setState(State::Scanning)`, which changed `g.state` to
  `State::Scanning`. On every subsequent `loop()` call, the guard (`Idle ||
  Disconnected`) evaluated false, so the entire auto-scan management block was
  skipped. `g.foundDev` and `scan->isScanning()` were never checked. The device
  stayed stuck in `rcState=1` (Scanning) indefinitely — observed at 90+ minutes
  in the field.
- **Symptoms**: After a BLE disconnect (range loss, power-cycle, etc.), `rcState`
  showed `1` (Scanning) in heartbeat logs but never advanced to `2` (Connecting)
  or `4` (Ready). Required a physical device reboot to recover.
- **Why initial boot worked**: The first session was connected via the manual
  picker UI (`connectTo()` → `pendingConnectAddr`), which bypasses the auto-scan
  loop entirely. The auto-scan path was always broken post-disconnect.
- **Fix (v0.3.6)**: Extended the outer condition to include `State::Scanning`:
  ```cpp
  if (g.state == State::Idle || g.state == State::Disconnected ||
      g.state == State::Scanning) {
  ```
  Now, while the async scan is running (`state == Scanning`, `autoScanActive ==
  true`), subsequent `loop()` calls still enter the block and check `g.foundDev`
  and the scan deadline. Also hardened the `autoRetryHalted` handler to stop any
  in-progress scan cleanly before returning.

### BLE Picker Long-Press Crash — Dual-Core Use-After-Free on g.foundDev (v0.3.8)

- **Root cause**: The ESP32-S3 is dual-core. ScanCb runs in the NimBLE host task
  (Core 0); the Arduino loop and BLE `connect()` calls run on Core 1. When the
  user long-pressed a device in the picker, `connectToAddress()` called
  `waitForConnectableAdv()`. That function found a connectable adv, called
  `scan->stop()`, cleared `g.targetAddr`, then returned `true`. Immediately after
  `scan->stop()`, buffered adv packets still in the BLE host's event queue fired
  more `ScanCb::onResult()` callbacks. With `g.targetAddr` now empty, these fell
  into the auto-mode ScanCb path, which did:
  ```cpp
  delete g.foundDev;            // Core 0: frees the object
  g.foundDev = new NimBLEAdvertisedDevice(*dev);
  ```
  Meanwhile the main task (Core 1) was calling
  `g.client->connect(g.foundDev, ...)`, internally reading fields (address,
  address type, PHY) from the object that Core 0 had just freed → heap
  corruption → crash.
- **Symptoms**: Device rebooted immediately after long-pressing a device in the
  picker (RC-110 in particular, which uses BT5 extended advertising and fires
  many buffered post-stop callbacks).
- **Why RC-102 was less affected**: RC-102 uses legacy advertising (single adv
  packet per interval). RC-110 uses BT5 extended advertising on secondary
  channels, which queues more packets and makes the race much more likely.
- **Fix (v0.3.8)**:
  - Added `portMUX_TYPE foundDevMux` to `Internal` struct.
  - All three `g.foundDev` write sites in `ScanCb` (targetAddr path, grab-pattern
    path, auto-mode path) wrapped with `portENTER_CRITICAL/portEXIT_CRITICAL`.
  - `waitForConnectableAdv` changed to return `NimBLEAdvertisedDevice*` instead
    of `bool`. The poll loop atomically takes ownership via spinlock:
    `cap = g.foundDev; g.foundDev = nullptr;` under the lock, then calls
    `cap->isConnectable()` safely (ScanCb can no longer delete cap). Returns the
    pointer to caller on success; caller must `delete` it after the connect attempt.
  - `connectToAddress` uses the returned `capDev` pointer for `connect()`, then
    deletes it on both success and failure paths.
  - `connectToFound` (auto-mode reconnect path) applies the same ownership-transfer
    pattern at function entry: takes `capDev = g.foundDev; g.foundDev = nullptr;`
    under spinlock before reading any fields or calling `connect()`.
  - **Key rule**: never pass `g.foundDev` directly to `connect()` — always
    transfer ownership to a local pointer under the spinlock first.
- **Secondary fix**: `manualScanArmed` in `main.cpp` was never cleared in the
  `ACTION_PICK_DEVICE` and `ACTION_CANCEL_PICKER` handlers, so the scan-
  completion handler could re-open the picker after a device was already chosen.
  Added `manualScanArmed = false` in both cases.

### Hex Bin Layer (replaced Heatmap)

- All heatmap attempts (circle markers, `L.Layer.extend`, raw canvas blobs) failed to render correctly in Vite/ESM builds. Replaced with a fully custom hex-bin canvas layer (`HexLayer` in `App.jsx`).
- **Implementation**: plain `<canvas>` appended to `map.getContainer()` with `z-index:400`. No Leaflet layer class used — `L.Layer.extend` is silently broken in Vite/ESM builds; don't use it.
- **Bin geometry**: flat-top hexagons, cube-coordinate rounding, `HEX_R=36px` circumradius at `binZoom` resolution.
- **`binZoom` prop**: geographic resolution for binning is independent of map view zoom. Scale factor `2^(mapZoom - binZoom)` converts bin pixel coords to screen space on every draw. Higher binZoom = finer/denser bins; lower = coarser.
- **`MapZoomSync` component**: rendered inside `MapContainer`, calls `onZoomChange` via `useMapEvents` on every zoom event. Parent uses this to auto-sync `hexBinZoom` state when `hexBinAuto=true`.
- **Draw radius**: `visR * 0.94` (94% of visual circumradius) leaves a visible gap between touching neighbors so map tiles show through.
- **Opacity**: 0.55 fill alpha — enough color to read, enough transparency to see map labels underneath.
- **`clearRect` on every frame**: mandatory — prevents GPU compositing from leaving stale pixels when canvas is resized.
- **Key lesson**: high point density means hex bins fill every viewport pixel. At any opacity > ~0.6, the map becomes invisible on CartoDB Dark. 0.55 + 94% draw radius is the tuned balance.
- **`heatGradientColor(t)`** still used for bin coloring (green→amber→red); rename is cosmetic only, skip it.

### Runtime Config Global Rename

- `window.__VEGA_CONFIG__` renamed to `window.__APP_CONFIG__` during the rebrand
  (May 2026). Updated in `public/config.js`, `src/api.js`, and `dist/config.js`.
  The nginx entrypoint script patches `config.js` at container start — no rebuild needed
  to change `API_BASE`.

### LittleFS Mount With block_count == 0 Panics on First File Open (v2.1) — CRITICAL

- **Symptom**: device crash-loops immediately after the boot banner. Serial shows
  exactly three lines, forever, with uptime never leaving ~1 s:
  ```
  HTIT-Tracker firmware vX.Y starting...
  [STORE] backend=LittleFS used=6160384 total=6160384
  Guru Meditation Error: Core  1 panic'ed (IntegerDivideByZero). Exception was unhandled.
  ```
  `EXCCAUSE=0x6`, `EXCVADDR=0x00000000`, reset reason `PANIC (4)`. Observed 7 panics
  in 45 s. Crash lands before Wi-Fi/BLE init, so `WIFISTAT` never gets a chance to run.
- **Decoded** (addr2line on the matching ELF; verify with the ROM-reported
  `ELF file SHA256` against `sha256(firmware.elf)`):
  ```
  lfs_alloc                 lfs.c:689     <-- remu by lfs->cfg->block_count == 0
  lfs_dir_compact / splittingcompact / orphaningcommit / dir_commit
  lfs_commitattr / lfs_setattr_
  vfs_littlefs_update_mtime_value         (esp_littlefs sets mtime on open)
  esp_vfs_open  <- fopen <- VFSFileImpl <- fs::FS::open
  appendLineRaw                            src/event_log.cpp:61
  ```
  `event_log::beginBoot()` is the first writer after mount, so the very first
  `LittleFS.open()` faults inside the allocator's modulo.
- **Root cause**: the volume's superblock yields `block_count == 0`, so
  `lfs_alloc()` divides by zero on its first block request. `total=6160384` is
  the raw partition size from `hardware/partitions_tracker_v2.csv`
  (`0x5E0000`), not a computed block total — the tell that geometry never
  populated. Reached by flashing a *lower*-schema build over a volume written by
  a newer one (here: 0.9.5 over 1.0.8's 13-column volume). A mount that
  succeeds with `block_count == 0` never trips `format_if_mount_failed`, so the
  wrapper's format-on-fail path does not rescue it.
- **Fix (v2.1)** in `src/session_store.cpp`: after `LittleFS.begin()`, gate on
  `lfsGeometryOk(totalBytes(), usedBytes())` = `total != 0 && used <= total`;
  on failure `LittleFS.end()` → `LittleFS.format()` → re-`begin()`, and fail
  hard if still invalid. Covered by `test_lfs_geometry_native` (6 cases).
- **Verification**: with the *same* 0.9.5 binary, erasing only the littlefs
  region (`esptool --chip esp32s3 erase_region 0x210000 0x5E0000`) took the
  device from 7 panics/45 s to a clean boot — proving the volume, not the
  code, was at fault. `erase_region` leaves NVS (`0x9000`) intact: dose kept
  its value across the erase. Post-format healthy geometry:
  `STATFS` shows `used=16384 total=6160384 pct=0 sessions=0`.
- **Diagnostic recipe** for any future boot-loop panic:
  ```bash
  # One command per step, no hard-coded paths (stdlib only):
  python scripts/elf_decode.py sha256            # match the ROM's "ELF file SHA256:" line
  python scripts/elf_decode.py header            # 32-bit LE, machine 94 = EM_XTENSA
  python scripts/elf_decode.py sections .flash   # where the text segments live
  python scripts/elf_decode.py sym lfs_alloc     # 0x42062c0c size=195 (name or address)
  python scripts/elf_decode.py lines 0x42062c0c  # addr2line -f -C, same output as the tool
  # raw disassembly of the faulting PC, if needed:
  OD=~/.platformio/packages/toolchain-xtensa-esp-elf/bin/xtensa-esp32s3-elf-objdump.exe
  $OD -d --start-address=<PC-0x20> --stop-address=<PC+0x10> .pio/build/heltec_tracker_v2/firmware.elf
  ```
  `elf_decode.py` supersedes the 17 one-off scratch readers the v2.1/v2.2 debug
  left at the repo root (they hard-coded the V1.2 build path and are gone). Its
  `lines` output was checked byte-for-byte against
  `xtensa-esp32s3-elf-addr2line -e .pio/build/heltec_tracker_v2/firmware.elf -f -C`.
  Confirm the ELF is the one on the device by comparing that `sha256` line with
  the `ELF file SHA256:` line in the panic output.
- **Rule**: never trust a successful `LittleFS.begin()` on its own — check
  `totalBytes() != 0` before the first write. When downgrading firmware across a
  CSV-schema bump, erase the littlefs region so the older build recreates its own
  volume; the on-device CSVs are redundant once ingested to MongoDB.

### TASK_WDT Panic On Single Un-Petted Stream POST Over Slow Hotspot (v2.2) — CRITICAL

- **Symptom** (field, phone hotspot = `INGEST_URL2`): two successful `cycle_done
  ok=1/1`, then a crash and a brief boot loop; then normal operation. Every
  crash line is identical:
  `BOOT,TASK_WDT,raw0=12,raw1=12,...,lastUptimeMs=<previous cycle_start>,wifiInFlight=1`
- **Decoded**: `raw0=12` = `TG0WDT_SYS_RESET`. `wifiInFlight=1` means the panic
  landed inside `runOnce()`. Each crashed life = 5 s boot + 5 s grace
  (`esp_task_wdt_add` at ~10 s) + 60 s unfed = ~70 s uptime, i.e. **exactly one
  `TASK_WDT_TIMEOUT_S` period after the uploader subscribed**. The task never
  reached the pets at `wifi_uploader.cpp` :403/:410 — it was still *inside*
  `http.sendRequest("POST", fileStream, fileSize)`.
- **Why one call can exceed 60 s**: `HTTPClient::sendRequest(Stream*)` is
  `readBytes` + `_client->write` per chunk, and `WiFiClient::write` refills its
  10-retry budget on every partial progress — so the *total* time is
  `bodyBytes / linkRate`, bounded only by the link, not by `setTimeout(30000)`
  (that bounds the response wait). The v0.7.1 pets sit *around* the call, so
  the whole transfer is one unfed window. Measured (server-side): 266 KB in
  19.5 s ⇒ ~13.6 kbps; 81 258 B drained in 165.26 s at 500 B/s in the repro.
- **Reproduction** (no hardware flakiness needed): `scripts/sink_server.py
  <port> <bytes_per_sec>` — a TCP sink that drains at a fixed pace.
  - v2.1 binary @ 1400 B/s: `FAIL http=-11 32547ms` — the write loop alone ate
    32.5 s of a 60 s budget before the 30 s response timeout.
  - v2.1 binary @ 400 B/s: `rst:0xc` + `BOOT,TASK_WDT,raw0=12,...,wifiInFlight=1`
    at ~61 s after `cycle_start` — same signature as the field crash.
- **Fix (v2.2)** in `src/wifi_uploader.cpp::uploadOne()`: send the body as
  whole-CSV-line chunks of `cfg::UPLOAD_CHUNK_BYTES` (8192) over one
  keep-alive `HTTPClient` (`_reuse` default true), `esp_task_wdt_reset()`
  between chunks. Worst-case unfed window = 8192/400 + 30 s ≈ 50.5 s < 60 s.
  Chunks end on `\n` (a row split across requests would be rejected by the
  API's per-request CSV parse). Chunked == single-request for the API:
  header rows are skipped by value (`timestampms`), inserts are idempotent
  against the unique `{sessionId, timestampMs}` index, and session metadata
  uses `$min`/`$max`/`$inc`. Verified: same 81 258 B file, same 400 B/s sink,
  0 panics — `cycle_done ok=1/1` after 247.9 s total (chunk drains 21–26 s).
- **Rule**: any single blocking call whose duration is *link-rate-limited*
  must be split so each unfed window fits inside `TASK_WDT_TIMEOUT_S`;
  pets before/after a call only work when the call itself is bounded.
- **Diagnostic note**: `WIFISTAT` after such a loop shows the file count
  shrinking by ~8 KB per request; `lastHttp=-11` (read timeout) vs `-3`
  (send payload failed) tells you whether the stall was in the write loop or
  the response wait.

### Upload Blackout: Battery Gate Ran Before lastAttempt_ Was Stamped, And secrets.h Timeout Had Drifted To 5 s (v2.3) — CRITICAL

- **Symptom**: 15 `.up.csv` files (5 542 309 bytes) queued on-device, `WIFISTAT`
  reported `lastAttempt=0ms lastHttp=0` — i.e. "the cycle never ran" — while the
  persistent log was full of `skip vbat=3.xxV<3.60V` lines. Server side was
  healthy (`/health`, `/info`, and `tracker_uploads` showed 200s with
  `rowsInserted == rowsSeen` for firmware `2.2`), which ruled out the API.
- **Root cause 1 — the gate is the outcome, and it was invisible.**
  `runOnce()` returns from the VBAT check *before* stamping `lastAttempt_`, so a
  gated device looks exactly like a wedged one (`lastAttempt=0`, `lastHttp=0`).
  Three independent evidence sets:
  1. ~73 `skip vbat=` lines against 19 `cycle_start` and zero `cycle_done`.
  2. Per-row VBAT in the same lines rises monotonically: 3.145 → 3.293 → 3.376 →
     3.435 → 3.482 → 3.506 → 3.545 → 3.567 → 3.621 V (~20 mV/min = LiPo CC slope).
  3. Live A/B: the instant the charge crossed 3.60 V the very next cycle
     connected in **3807 ms** and drained **29/29** files
     (`lastHttp=200`, disk 91 % → 0 %). Same radio, same code path, only the
     gate input changed.
- **Root cause 2 — `secrets.h` had drifted to `WIFI_CONNECT_TIMEOUT_MS = 5000`**
  while `.env.example`/AGENTS.md documented 25 000. Identified *from the log
  alone*: every `cycle_start` → `connect_fail` delta was 10.82–11.57 s, and the
  only model that lands there is `100 + 2 × (5000 + 300) = 10 700 ms` — a 25 s
  window predicts 50 700 ms, unmistakably different. A 5 s budget has ~1.2 s of
  margin over the worst association measured with BLE coex (10–15 s, v0.4.8
  lesson), so cold attempts burned the full window every time.
- **Root cause 3 — `WiFi.setTxPower()` was a silent no-op.** The boot log
  carried `E WiFiGeneric: setTxPower(): Neither AP or STA has been started`
  because the setter requires `STA_STARTED_BIT`, which the core sets
  *asynchronously* in the WiFi event task on `ARDUINO_EVENT_WIFI_STA_START`
  (`WiFiGeneric.cpp:1043-1045`). It was called on the line after
  `WiFi.mode(WIFI_STA)`, so the PA stayed at 19.5 dBm and the brown-out
  mitigation from v0.4.1 was never actually applied.
- **Fixes (v2.3)**:
  - `src/wifi_gate.h` (new, header-only): `vbatGateOk`, `voltageRising`,
    `chargeRun`, `worstCaseConnectMs`, `chunkCount`, `worstCasePostMs`,
    `backoffMultiplier`, `statusName`, `skipName`, plus
    `CONNECT_SETTLE_MS` / `INTER_SSID_SETTLE_MS` as the single source of truth
    for the pacing the task actually uses.
  - Hysteresis latch instead of one threshold: opens at 3.60 V, re-blocks only at
    ≤ 3.45 V. A single threshold chattered (3.58 / 3.59 / 3.60 / 3.59 across four
    cycles) so the effective duty cycle was unpredictable.
  - **Charging is NOT used to widen the gate.** A charging cell reads *higher*
    than its resting OCV because of the IR drop, so the number is already
    optimistic while current flows; `chg=` is diagnostic-only.
  - `secrets.h` timeout restored to 25000.
  - `setTxPower()` moved after a bounded (500 ms) wait for `WiFi.status() !=
    WL_NO_SHIELD`; boot line now proves it: `tx_applied=1 tx_raw=34`
    (34 × 0.25 dBm = 8.5 dBm). `ESP_ERR_NOT_SUPPORTED` from
    `esp_ble_tx_power_set` in the NimBLE banner is unrelated and pre-existing.
  - `requestNow()` stamps `nextAttempt_ = millis()` (countdown read "soon"
    instead of a stale deadline during the poked cycle).
  - Diagnostics: 11 new accessors, decoded `phase=`, `skip=`, `status=N(NAME)`,
    `chunks=` / `rate=` per file, `bytes=`/`chunks=`/`ms=` on `cycle_done`, and
    the same fields in `/system.log`.
- **Verification**: `pio test -e native` → **129/129** (two new suites, 40 cases,
  both including `src/wifi_gate.h` directly). Device suite **19/19, 0 skipped** on
  COM3 with the device recording (`wifistat_diagnostics`, `gate_vbat_consistent`,
  `sync_forces_cycle`, `chunked_drain_integrity`, `uptime_monotonic_cycle`,
  `event_log_new_fields` all executing, not skipping). Build: RAM 16.8 %,
  Flash 59.7 %. Boot log: `v2.3`, `connect budget=25000ms/profile`,
  `tx_applied=1 tx_raw=34`, `gate OPEN vbat=3.82V`. Cycle trace:
  `worst_case=50700ms`, `connected ... in 612ms`, `OK http=200 ... chunks=1
  rate=4036B/s`, `cycle_done ok=1/1 bytes=662 chunks=1 ms=278`. Server-side
  `tracker_uploads` shows `"firmware":"2.3"` with `rowsInserted == rowsSeen`,
  `rowsDuplicate: 0`, `httpStatus: 200` — the chunked body reassembles exactly.
- **Coverage pass (same firmware)**: every remaining decision point became a
  `wgate::` function so it could be asserted — `chunksLineAligned` (line-aligned
  POST budget), `assocWithinWindow` (deadline-edge association), `phaseName` /
  `phaseSeqOk` / `phaseSeqConnect` (the `phase=` table `main.cpp` now uses),
  `nextGapMs` (5 s drain vs base × ladder) and `selfHealNeeded` (fail count AND
  low heap). The simulator gained a per-chunk drain with injected failures plus a
  deduplicated phase trace. Totals: native **152/152**, device **51 records /
  50 passed / 1 skipped** (`multi_chunk_drain` skips on a drained queue). New
  on-device evidence: `rcState` walks `5 -> 3 -> 4` after `D` + `x`, the per-file
  `chunks=1` reconciles byte-for-byte with `file_bytes`, and the boot banner
  re-appears after `REBOOT` with the uptime restarting from ~3 s.
- **Header-extraction pass (same firmware)**: the remaining hand-computed
  decisions outside the uploader were extracted into header-only files that both
  the firmware and the host compile, each with its own suite —
  `src/button_logic.h` (`blogic`: debounce/press-length engine, screen and picker
  modulus, dose unit + decimals ladder) → `test_button_native` 11 cases;
  `src/gps_epoch.h` (`gepoch`: `composeUtcMs`, re-anchor gate, `millisAnchorFor`,
  `project`, `driftMs`, `MIN_VALID_TS_MS`) → `test_gps_epoch_native` 16 cases;
  `src/session_paths.h` (`spath`: pending-name grammar, day/pending classification
  disjointness, day-id recovery, `pendingCandidate`, the open/rotate pair) →
  `test_session_paths_native` 13 cases. `button.cpp`, `ui.cpp`, `gps_module.cpp`,
  `session_store.cpp` and `main.cpp` now call these instead of repeating the
  arithmetic. The extraction is semantically identical to the old inline forms
  (the suites pin every boundary), with one genuine fix on the GPS side: the
  `drift` term is now computed from the OLD anchor pair, whereas the pre-2.3 code
  evaluated it *after* overwriting `utcAnchorMs_`/`millisAnchor_` and therefore
  always printed `-age`. `MIN_VALID_TS_MS` also became a single constant
  (`gepoch::MIN_VALID_TS_MS`) shared by the three firmware writers. Totals: native
  **192/192** across 13 suites, device **50 records / 44 passed / 0 failed /
  6 skipped** (the skips are the legitimate idle states: empty queue after a
  drain, no GPS fix indoors, so no new samples and no cycle).
- **Rules for future code**:
  1. Keep `secrets.h` and `secrets.h.example` numerically in sync — the drift was
     only detectable arithmetically. Print the compiled budget at boot
     (`connect budget=`) so the log carries the truth.
  2. Any early-return path in `runOnce()` must record a machine-readable reason
     (`lastSkipReason_`) — a bare `return 0` makes "blocked" and "wedged"
     indistinguishable.
  3. A battery skip must not touch `consecutiveFailures` (it is not a link
     failure), or the retry ladder ratches to 16 min for no reason.
  4. Arduino WiFi setters that check `STA_STARTED_BIT` are no-ops until the
     driver's event task has run. Poll `WiFi.status() != WL_NO_SHIELD` first, or
     check the return value.

### Server Build Ran Ahead Of The Repo: API 0.9.2 + Explorer Mode (docs sync 2026-11-21)

- **Symptom**: the repo's `api/vega-tracker-ingest/tracker_ingest_api.py` declared
  `API_VERSION = "0.9.1"` with 25 routes, while `GET :8030/info` on the server
  reported `"version":"0.9.2"`, and `/openapi.json` listed 33 routes. The viewer
  likewise had two panel components on the server that were absent from the repo.
- **How it was detected**: compare like-for-like instead of trusting either side.
  `GET /openapi.json` (route list) vs `Select-String '^@app\.'` on the repo file;
  `md5sum` on the server tree vs `Get-FileHash` on the local tree, file by file.
  `docker-compose.yml`, `Dockerfile`, `requirements.txt`, `package.json` and six
  viewer panels matched exactly — so the drift was a *content* difference in eight
  files, not a different deployment line.
- **What the newer build adds**: `GET /sessions/area` (2dsphere bbox query),
  `POST /ingest/csv-merge`, `GET|POST /export/time-range*`, the `/missions*` CRUD set
  and the five `/explorer/*` coverage endpoints; in the viewer an **Explorer** mode
  (`ExplorerPanel.jsx`) plus the **Live Tracking** overlay (`LiveTrackingPanel.jsx`),
  and `nginx.conf` gained explicit `proxy_*_timeout` values because coverage analysis
  can run ~60 s.
- **Consequence for `deploy.ps1`**: it scp's the *local* tree over the server tree on
  every run, so a stale checkout silently reverts live features (same failure shape as
  the `.env` credentials lesson above). The eight drifted files were pulled from the
  server into the repo so the checkout matches the running containers.
- **Rule for future edits**:
  1. After any server-side change, copy it back into the repo in the same session and
     verify with `md5sum` (server) vs `Get-FileHash` (local) per file.
  2. `GET /sessions` has returned `{sessions:[...], total:N}` since 0.9.2 (a bare list
     before). Any script that walks it must normalise:
     `sessions = payload["sessions"] if isinstance(payload, dict) else payload`
     — both `scripts/test_api_ingest.py` and `scripts/test_api_recompute.py` do.
  3. When a doc lists routes or the mode bar, re-derive it from `openapi.json` and
     `App.jsx`'s `nav-mode-btn` list rather than from the previous doc text.


### LittleFS Volume 100% Full: ENOSPC Log Line Divides By cfg->block_count == 0 (v2.4) — CRITICAL

- **Symptom**: deterministic boot loop on 2026-11-23, same three-line signature
  as the v2.1 crash but with *healthy* geometry:
  ```
  HTIT-Tracker firmware v2.3 starting...
  [STORE] backend=LittleFS used=6160384 total=6160384
  Guru Meditation Error: Core  1 panic'ed (IntegerDivideByZero). Exception was unhandled.
  ```
  `EXCCAUSE=0x6`, `PC=0x42062c44` (in `lfs_alloc`, lfs.c:689), `A3=0`. The
  ELF hash `d50eb94d...` matched the local build, confirming the on-device binary.
  Unlike v2.1 the volume was **not** mis-mounted: `used==total==6160384`
  (752 x 8192-byte blocks) is genuine — the volume was simply 100% full, so the
  v2.1 geometry gate (`total != 0 && used <= total`) passed.
- **Root cause**: two facts about littlefs 2.9.1 (arduino-esp32 3.2.17 ships
  joltwallet/esp_littlefs v1.14.1, IDF v5.1):
  1. When a volume is full, the first commit that needs a fresh block hits
     `LFS_ERR_NO_SPACE`, and littlefs 2.9.1's *only* ENOSPC log line in
     `lfs_alloc` (lfs.c:689) computes `(start + next) % lfs->cfg->block_count`
     — a modulo by the **config** block count, not the on-disk one.
  2. On arduino-esp32's VFS mount `cfg->block_count` is the autodetect sentinel
     **0**: `lfs_mount` autodetects the real count from the superblock into
     `lfs->block_count` (lfs.c:4527) but leaves `cfg->block_count` untouched.
     Every code path that reaches that log line while the config count is 0
     does a `remu` by zero → `IntegerDivideByZero` panic. (The v2.1 crash was
     the *same* instruction, reached a different way: a bad superblock.)
- **Why the volume filled**: ~1 day of un-uploaded session CSVs at ~70 B/s
  (1 Hz samples, ~70 B/row) ≈ 6 MB — exactly the partition size (`0x5E0000`).
  The active `<day>.csv` + rotated `.up.csv` files left zero free blocks, and
  `/system.log`'s first write (`event_log::beginBoot()`) is the first file
  open after mount — so the panic landed before Wi-Fi/BLE init, every boot.
- **Fix (v2.4)** in `src/disk_gate.h` (new, header-only `dgate::`) +
  `src/session_store.{h,cpp}`:
  - **Reserve**: `cfg::DISK_RESERVE_PCT = 15` — keep 15% of the volume free at
    all times. `dgate::reserveBytes(total, pct)` and `dgate::freeBytes(total,
    used, pct)`.
  - **Append gate**: `dgate::appendAllowed(free, reserve, estRowBytes)` — when
    free space drops to the reserve, new CSV rows (and event rows) are dropped
    instead of written. A dropped row costs one sample; an ENOSPC panic costs
    a boot loop.
  - **Boot self-heal**: `dgate::selfHealNeeded(...)` — if the volume is still
    over the reserve at boot and there are pending `.up.csv` files,
    `SessionStore::selfHeal()` deletes the oldest one (filenames sort
    chronologically by day prefix) until back under the reserve. Runs in
    `gStore.begin()` **before** `event_log::beginBoot()` (main.cpp) — the
    log's first write is the would-be first ENOSPC panic.
  - `usedCache_` + `refreshUsedCache_()` in `SessionStore`: `LittleFS.usedBytes()`
    (lfs_fs_size, counts used blocks) is cheap and trustworthy; the SdFat
    backend's `usedBytes()` is slow so the gate is effectively a no-op there.
    Cache refreshed on every `removePendingUpload` / `removeSession` /
    `wipeAll` and seeded at all three `begin()` exits.
  - New suite `test/test_disk_gate_native` (11 cases): reserve arithmetic,
    append-row gate boundaries, `used >= total` guard, self-heal decision
    with boundary + zero-pending cases.
- **Why THIS device got erased instead of self-healed**: the volume was at
  100% (free = 0), so *nothing* could be deleted safely — littlefs needs free
  blocks to commit a delete. The rescue dump (`scripts/lfs_rescue_read.py`,
  chunked esptool `read_flash`) captured the raw partition to
  `data/littlefs_rescue_20261123.bin` first, then `erase_region 0x210000
  0x5E0000` cleared the volume and the v2.4 boot recreated a fresh one.
- **Rules for future code**:
  1. Keep the LittleFS volume permanently below 100%: the ENOSPC log line is
     the only fatal `cfg->block_count` use in littlefs 2.9.1, but it is
     *unreachable* while blocks are free — full is fatal, 99% is fine.
  2. Any new writer that opens a file on the volume before `event_log` must
     account for the reserve; the append gate is the backstop.
  3. `dgate::` decisions are header-only and compiled by both the firmware and
     `test_disk_gate_native` — keep new disk-space logic there.
  4. Native total is now **203/203** across 14 suites (was 192/192 across 13).
