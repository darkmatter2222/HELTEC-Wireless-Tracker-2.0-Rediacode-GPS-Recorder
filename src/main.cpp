// HTIT-Tracker firmware entry point.
// - Heltec WiFi LoRa 32 V3 (ESP32-S3) on the HTIT-Tracker V1.2 or V2 carrier
//   (selected at compile time via TRACKER_HW_V1_2 / TRACKER_HW_V2 build flags).
// - Connects (BLE central) to a RadiaCode dosimeter.
// - Logs CSV samples to LittleFS (V2, internal flash) or SD card (V1.2, HW-125)
//   in the same schema as the Android app:
//     timestampMs,uSvPerHour,cps,latitude,longitude,deviceId

#include <Arduino.h>
#include <esp_system.h>
#include <esp_task_wdt.h>
#include <Preferences.h>
#include <atomic>
#include "delivery.h"
#include "dose_gate.h"
#include "config.h"
#include "button.h"
#include "event_log.h"
#include "gps_epoch.h"
#include "gps_module.h"
#include "radiacode.h"
#include "session_store.h"
#include "ui.h"
#include "wifi_uploader.h"

namespace {
Button        gButton;
GpsModule     gGps;
RadiaCode     gRadia;
SessionStore  gStore;
Ui            gUi;
WifiUploader  gWifi;

// ---------------------------------------------------------------------------
// Cumulative trip dose accumulator (v0.5.0)
// Integrates uSv/hr * dt to produce total µSv since last user reset.
// Check every 30s and persist the delta or checkpoint at the five-minute ceiling.
float    gTripDoseMicroSv   = 0.0f;
float    gLastSavedDoseUSv  = 0.0f;  // most recent value actually written to NVS
uint32_t gLastDoseMs        = 0;     // millis() of most recent sample intake
uint32_t gLastDoseSaveMs    = 0;     // millis() of most recent NVS write

static void loadDoseFromNvs() {
    Preferences p;
    p.begin("dose", true);  // read-only
    gTripDoseMicroSv = p.getFloat("usv", 0.0f);
    p.end();
    gLastSavedDoseUSv = gTripDoseMicroSv;
    Serial.printf("[DOSE] loaded %.4f uSv from NVS\n", gTripDoseMicroSv);
}
static void saveDoseToNvs() {
    Preferences p;
    if (!p.begin("dose", false) || p.putFloat("usv", gTripDoseMicroSv) != sizeof(float)) {
        TRACK_EVENT("NVS", "dose_checkpoint_failed");
        Serial.println("[DOSE] checkpoint failed");
        return;
    }
    gLastDoseSaveMs = millis();
    p.end();
    gLastSavedDoseUSv = gTripDoseMicroSv;
}
static void resetDose() {
    TRACK_EVENT("DOSE", "reset_by_user");
    Serial.printf("[DOSE] reset by user (was %.4f uSv)\n", gTripDoseMicroSv);
    gTripDoseMicroSv = 0.0f;
    gLastDoseMs      = 0;
    saveDoseToNvs();
}

// FreeRTOS queues copy bytes. Keep their records fixed-size and non-owning.
struct Measurement { RadiaCode::Reading reading; char id[18]; };
struct Peer { RadiaCode::State state; char addr[18]; };
struct Press { Button::Event event; uint32_t when; };
struct RadioCommand { char kind; uint32_t arg; char value[65]; };
QueueHandle_t measurements, peers, presses, commands;
std::atomic<uint32_t> missedButtons{0}, droppedReadings{0}, worstPollMs{0};
std::atomic<bool> scanPending{false};
std::atomic<bool> setupDone{false};
std::atomic<uint32_t> setupPollMs{0}, runPollMs{0};
uint32_t maxDispatchMs = 0, dispatched = 0;
Peer currentPeer{};
bool inputWorker = false;

struct WriteRecord {
    uint64_t ts;
    char id[18];
    double lat, lng;
    float dose, cps, speed, bearing, altitude, hdop, accuracy;
    const char* event; // Only static string literals enter this queue.
};
QueueHandle_t writes = nullptr;
std::atomic<uint32_t> writeLoss{0};
static void enqueueWrite(const WriteRecord& row) {
    if (!writes || xQueueSend(writes, &row, 0) != pdTRUE) ++writeLoss;
}

static void writerWorker(void*) {
    WriteRecord row;
    for (;;) {
        if (xQueueReceive(writes, &row, portMAX_DELAY) != pdTRUE) continue;
        const uint32_t count = gStore.lifetimeSamples();
        if (row.event) {
            gStore.appendEvent(row.ts, row.event, String(row.id));
        } else gStore.append(0, row.ts, row.dose, row.cps, true, row.lat, row.lng,
                      String(row.id), row.speed, row.bearing, row.altitude,
                      row.hdop, row.accuracy);
        if (count == gStore.lifetimeSamples()) {
            const unsigned lost = ++writeLoss;
            if ((lost & (lost - 1)) == 0)
                TRACK_EVENT("WRITE_FAIL", "type=%s lost=%u diskDrops=%u queue=%u",
                            row.event ? row.event : "sample", lost, (unsigned)gStore.droppedByDiskFull(),
                            (unsigned)uxQueueMessagesWaiting(writes));
        }
    }
}

static void captureInput(void*) {
    TickType_t wake = xTaskGetTickCount();
    uint32_t previous = millis();
    for (;;) {
        const uint32_t now = millis();
        if (now - previous > worstPollMs.load()) worstPollMs = now - previous;
        auto& peak = setupDone.load() ? runPollMs : setupPollMs;
        if (now - previous > peak.load()) peak = now - previous;
        previous = now;
        const Press press{gButton.poll(), now};
        if (press.event != Button::NONE && xQueueSend(presses, &press, 0) != pdTRUE)
            ++missedButtons;
        vTaskDelayUntil(&wake, pdMS_TO_TICKS(5));
    }
}

static void radio(char kind, uint32_t arg = 0, const char* value = "") {
    RadioCommand command{kind, arg, {}};
    strlcpy(command.value, value, sizeof(command.value));
    if (kind == 's') scanPending = true;
    if (!commands || xQueueSend(commands, &command, 0) != pdTRUE) {
        if (kind == 's') scanPending = false;
        Serial.println("[BLE] command queue full");
    }
}

static void radioWorker(void*) {
    for (;;) {
        RadioCommand c;
        if (xQueueReceive(commands, &c, pdMS_TO_TICKS(5)) == pdTRUE) {
            switch (c.kind) {
                case 's': gRadia.startManualScan(c.arg); scanPending = false; break;
                case 'c': gRadia.connectTo(c.value, c.arg); break;
                case 'x': gRadia.cancelManualScan(); break;
                case 'f': gRadia.disconnectAndForget(); gRadia.requestScan(); break;
                case 'D': gRadia.disconnectKeepPin(); break;
                case 't': gRadia.setNameGrabPattern(c.value); break;
            }
        }
        gRadia.loop();
    }
}
} // namespace

// LiPo single-cell OCV-based discharge table (settled, ~20 °C, slow-to-moderate
// discharge).  Source: published TI fuel-gauge reference data / Adafruit LC709203
// equivalents.  The board has no coulomb counter, so voltage is all we have.
// Higher resolution at the top end (4.05–4.20 V) reduces the apparent "sharp drop"
// seen immediately after unplugging from a full charge.
static const struct { float v; int pct; } kLipoTable[] = {
    {4.20f, 100},
    {4.17f,  97},
    {4.14f,  94},
    {4.11f,  91},
    {4.08f,  87},
    {4.05f,  83},
    {4.02f,  79},
    {3.98f,  74},
    {3.95f,  70},
    {3.91f,  65},
    {3.87f,  60},
    {3.83f,  55},
    {3.79f,  50},
    {3.75f,  45},
    {3.71f,  40},
    {3.67f,  35},
    {3.61f,  29},
    {3.55f,  23},
    {3.49f,  17},
    {3.42f,  12},
    {3.36f,   7},
    {3.30f,   3},
    {3.27f,   0},
};
static int kLipoTableLen = (int)(sizeof(kLipoTable) / sizeof(kLipoTable[0]));

// The uploader reads the last complete measurement, never a partial sum.
static std::atomic<float> g_lastVbat{-1.0f};
float trackerLastVbat() { return g_lastVbat.load(); }

static int batteryPercent(uint32_t sumMv) {
    // Reconstruct battery voltage (V), compensating for the resistor divider.
    const float volts = (sumMv / 4.0f / 1000.0f) * cfg::VBAT_DIV_MULT;
    g_lastVbat = volts;

    // Clamp to table extremes.
    if (volts >= kLipoTable[0].v)             return kLipoTable[0].pct;
    if (volts <= kLipoTable[kLipoTableLen-1].v) return kLipoTable[kLipoTableLen-1].pct;

    // Linear interpolation between the two bracketing entries.
    for (int i = 0; i < kLipoTableLen - 1; i++) {
        if (volts >= kLipoTable[i + 1].v) {
            const float span = kLipoTable[i].v - kLipoTable[i + 1].v;
            const float frac = (volts - kLipoTable[i + 1].v) / span;
            return (int)(kLipoTable[i + 1].pct
                        + frac * (kLipoTable[i].pct - kLipoTable[i + 1].pct)
                        + 0.5f);
        }
    }
    return 0;
}

// Let the divider settle and space four calibrated reads across loop turns.
// Only setup waits for the first complete sample before enabling the radio.
static bool sampleBattery(uint32_t now) {
    static bool active = false;
    static uint32_t last = 0, sum = 0, samples = 0;
    if (!active) {
        digitalWrite(cfg::VBAT_EN_PIN, HIGH);
        active = true;
        samples = sum = 0;
        last = now;
        return false;
    }
    if (now - last < (samples ? 2u : 10u)) return false;
    sum += analogReadMilliVolts(cfg::VBAT_ADC_PIN);
    last = now;
    if (++samples < 4) return false;
    digitalWrite(cfg::VBAT_EN_PIN, LOW);
    active = false;
    gUi.setBatteryPercent(batteryPercent(sum));
    return true;
}

static void enablePeripherals() {
    // VTFT/VGNSS rail. The Heltec HT_st7735 library (used by the reference
    // darkmatter HTIT-Tracker firmware) drives this pin HIGH to enable the
    // 3.3V rail feeding both the ST7735 panel and the UC6580 GNSS module.
    pinMode(cfg::VGNSS_CTRL_PIN, OUTPUT);
    digitalWrite(cfg::VGNSS_CTRL_PIN, HIGH);

    // TFT backlight (active HIGH).
    pinMode(cfg::BL_CTRL_PIN, OUTPUT);
    digitalWrite(cfg::BL_CTRL_PIN, HIGH);

    // Battery divider control (idle LOW; pulsed HIGH only when sampling).
    pinMode(cfg::VBAT_EN_PIN, OUTPUT);
    digitalWrite(cfg::VBAT_EN_PIN, LOW);

    delay(250);   // let regulator + GNSS settle
}

void setup() {
    Serial.begin(115200);
    // Heltec V3 uses native USB CDC; give the host a moment to enumerate so
    // the first prints aren't lost.
    const uint32_t cdcDeadline = millis() + 1500;
    while (!Serial && millis() < cdcDeadline) { delay(10); }
    Serial.println();
    Serial.printf("HTIT-Tracker firmware v%s starting...\n", cfg::FW_VERSION);

    // Task watchdog (v0.6.0). Arms a 30 s timer on the Arduino loop task.
    // Any subsystem that wedges the main loop (deadlocked mutex, infinite
    // BLE callback, etc.) will trigger a clean ESP_RST_TASK_WDT reset
    // rather than the device silently going unresponsive. The Wi-Fi
    // uploader task subscribes itself in its own taskLoop().
    const auto wdtInit = esp_task_wdt_init(cfg::TASK_WDT_TIMEOUT_S, true);
    const auto wdtAdd = esp_task_wdt_add(NULL);
    if (wdtInit != ESP_OK || wdtAdd != ESP_OK)
        Serial.printf("[BOOT] WDT error init=%d add=%d\n", wdtInit, wdtAdd);
    else
        Serial.printf("[BOOT] task_wdt armed: %us, panic-on-timeout\n",
                  (unsigned)cfg::TASK_WDT_TIMEOUT_S);

    // Log the previous reset reason so out-of-range / brown-out / watchdog
    // resets are immediately visible in the boot log instead of looking
    // like a normal power-on. Critical for diagnosing field reboots.
    {
        const esp_reset_reason_t rr = esp_reset_reason();
        const char* name = "unknown";
        switch (rr) {
            case ESP_RST_POWERON:   name = "POWERON";       break;
            case ESP_RST_EXT:       name = "EXT";           break;
            case ESP_RST_SW:        name = "SW";            break;
            case ESP_RST_PANIC:     name = "PANIC";         break;
            case ESP_RST_INT_WDT:   name = "INT_WDT";       break;
            case ESP_RST_TASK_WDT:  name = "TASK_WDT";      break;
            case ESP_RST_WDT:       name = "WDT";           break;
            case ESP_RST_DEEPSLEEP: name = "DEEPSLEEP";     break;
            case ESP_RST_BROWNOUT:  name = "BROWNOUT";      break;
            case ESP_RST_SDIO:      name = "SDIO";          break;
            default: break;
        }
        Serial.printf("[BOOT] reset reason: %s (%d)\n", name, (int)rr);
    }

    // Configure the local timezone so SessionStore::dayIdFromEpochMs() returns
    // local Eastern-time YYYY-MM-DD instead of UTC. Done once at boot so all
    // subsequent localtime_r() calls (in any task) see the same TZ.
    setenv("TZ", cfg::LOCAL_TZ, 1);
    tzset();
    Serial.printf("[BOOT] timezone set to %s (always-on day-bucketed recording)\n",
                  cfg::LOCAL_TZ);

    enablePeripherals();
    gButton.begin(cfg::BUTTON_PIN, cfg::BUTTON_DEBOUNCE_MS, cfg::BUTTON_LONG_PRESS_MS);

    presses = xQueueCreate(16, sizeof(Press));
    measurements = xQueueCreate(32, sizeof(Measurement));
    peers = xQueueCreate(1, sizeof(Peer));
    commands = xQueueCreate(8, sizeof(RadioCommand));
    inputWorker = presses && xTaskCreatePinnedToCore(captureInput, "input", 2048,
                                                     nullptr, 6, nullptr, 1) == pdPASS;
    if (!inputWorker) Serial.println("[UI] input task unavailable, fallback polling");
    gUi.begin();
    gGps.begin();

    if (!gStore.begin()) {
        if (gStore.storageFailed()) {
            Serial.println("[STORE] FATAL: SD card required but not detected.");
            Serial.println("[STORE]        Recording is DISABLED until reboot.");
            Serial.println("[STORE]        Reseat the card / check 5V on HW-125 VCC, then power-cycle.");
        } else {
            Serial.println("[STORE] FATAL: no backend available -- recording disabled");
        }
    } else {
        Serial.printf("[STORE] backend=%s used=%u total=%u",
                      gStore.backendName(),
                      (unsigned)gStore.usedBytes(), (unsigned)gStore.totalBytes());
        if (gStore.sdMounted()) {
            Serial.printf(" cardSizeMB=%llu", (unsigned long long)gStore.cardSizeMb());
        }
        Serial.println();
        gStore.resumeIfActive();
    }

    // Initialise the persistent event log on LittleFS. Reads RTC slow
    // memory markers from the previous boot, appends a BOOT record (incl.
    // reset reason + wifiInFlight flag) so we can diagnose battery
    // brown-outs that happen while the user isn't watching serial.
    while (!sampleBattery(millis())) delay(1);
    event_log::beginBoot(gStore.canLog());

    // Reload the cumulative trip dose from NVS so crashes don't wipe the
    // user's accumulated total.  Done after gStore.begin() so LittleFS is
    // already mounted and the NVS partition is accessible.
    loadDoseFromNvs();

    if (!gStore.storageFailed() && !gStore.recoveryOnly()) {
        writes = xQueueCreate(24, sizeof(WriteRecord));
        if (!writes || xTaskCreatePinnedToCore(writerWorker, "recorder", 8192,
                                               nullptr, 1, nullptr, 1) != pdPASS) {
            if (writes) vQueueDelete(writes);
            writes = nullptr;
            Serial.println("[STORE] FATAL recorder unavailable");
        }
        gWifi.begin(&gStore);
    }

    TRACK_EVENT("INIT", "input=%d writer=%d recovery=%d wifi=%d heap=%u",
                inputWorker, writes != nullptr, gStore.recoveryOnly(), gWifi.enabled(),
                (unsigned)ESP.getFreeHeap());
    gUi.setSources(&gGps, &gStore, &gRadia);
    gUi.setWifi(&gWifi);
    gUi.setRadiaState(RadiaCode::State::Idle, String());

    if (!commands || !measurements || !peers) {
        Serial.println("[BLE] FATAL queue allocation failed");
        return;
    }
    gRadia.begin(
        [](const RadiaCode::Reading& r) {
            Measurement m{r, {}};
            strlcpy(m.id, gRadia.peerAddress().c_str(), sizeof(m.id));
            if (xQueueSend(measurements, &m, 0) != pdTRUE) ++droppedReadings;
        },
        [](RadiaCode::State state, const String& addr) {
            Peer peer{state, {}};
            strlcpy(peer.addr, addr.c_str(), sizeof(peer.addr));
            xQueueOverwrite(peers, &peer);
            Serial.printf("[RC] state=%d addr=%s\n", (int)state, peer.addr);
        });
    if (xTaskCreatePinnedToCore(radioWorker, "ble_ctrl", 10240, nullptr, 1,
                                nullptr, 1) != pdPASS)
        Serial.println("[BLE] FATAL worker unavailable");

    setupDone = true;
    Serial.println("Setup complete");
}

// --- Serial command interface ----------------------------------------------
// Lets the host PC drive the device without physical button presses:
//   s         start a manual BLE scan (15s)
//   l         list current scan results (with index, addrType, rssi, name)
//   c <idx>   connect to scan-result index (uses captured addrType)
//   x         cancel scan / disconnect
//   f         forget last peer (and trigger rescan)
//   ?         help
static String  gCmdBuf;
static bool    gManualScanArmedSerial = false;

static void handleSerialCommand(const String& line) {
    if (line.length() == 0) return;
    const char c = line[0];
    if (c == '?' || c == 'h') {
        Serial.println("[CMD] commands: s, l, c <idx|addr [type]>, x, f, D, t <pat>");
        Serial.println("[CMD]           LS                  - list sessions");
        Serial.println("[CMD]           DUMP <id>           - stream one session csv");
        Serial.println("[CMD]           DUMPALL             - stream all sessions");
        Serial.println("[CMD]           WIPE <count>        - delete all sessions (count must match LS)");
        Serial.println("[CMD]           STATFS              - show filesystem usage");
        Serial.println("[CMD]           GPASSTHRU [secs]    - dump raw GPS NMEA");
        Serial.println("[CMD]           GREBAUD             - re-probe GPS bauds");
        Serial.println("[CMD]           g                   - GPS quick status");
        Serial.println("[CMD]           SYNC                - force Wi-Fi upload now");
        Serial.println("[CMD]           DIAG / UITAP        - health snapshot / inject short press");
        Serial.println("[CMD]           WIFISTAT            - Wi-Fi uploader status");
        Serial.println("[CMD]           SDSTAT              - SD/LittleFS backend status");
        Serial.println("[CMD]           LOG                 - dump persistent event log");
        Serial.println("[CMD]           LOGCLEAR            - erase persistent event log");
        Serial.println("[CMD]           REBOOT              - soft-reset device (data safe)");
        return;
    }

    // Multi-char keyword commands (case-insensitive). Handled before the
    // single-letter fallthrough so e.g. `LS` doesn't get matched as `l`.
    String upper = line; upper.toUpperCase(); upper.trim();
    if (upper == "LS") {
        auto sessions = gStore.listSessions();
        Serial.printf("[LS] %u sessions on /sessions:\n", (unsigned)sessions.size());
        for (const auto& s : sessions) {
            Serial.printf("  %s  bytes=%u  samples=%u%s\n",
                          s.id.c_str(), (unsigned)s.sizeBytes, (unsigned)s.samples,
                          (gStore.activeId() == s.id) ? "  (active)" : "");
        }
        Serial.printf("[LS-END] count=%u\n", (unsigned)sessions.size());
        return;
    }
    if (upper.startsWith("DUMP ")) {
        String id = line.substring(5); id.trim();
        gStore.dumpSession(id, Serial);
        return;
    }
    if (upper == "DUMPALL") {
        gStore.dumpAll(Serial);
        return;
    }
    if (upper == "STATFS") {
        Serial.printf("[STATFS] backend=%s used=%u total=%u pct=%d sessions=%d",
                      gStore.backendName(),
                      (unsigned)gStore.usedBytes(), (unsigned)gStore.totalBytes(),
                      gStore.percentUsed(), gStore.sessionCount());
        if (gStore.sdMounted()) {
            Serial.printf(" cardSizeMB=%llu", (unsigned long long)gStore.cardSizeMb());
        }
        Serial.println();
        return;
    }
    if (upper == "LOG") {
        event_log::dump(Serial);
        return;
    }
    if (upper == "LOGCLEAR") {
        event_log::clear();
        return;
    }
    if (upper == "SDSTAT") {
        Serial.printf("[SDSTAT] backend=%s mounted=%d cardSizeMB=%llu used=%u total=%u\n",
                      gStore.backendName(), (int)gStore.sdMounted(),
                      (unsigned long long)gStore.cardSizeMb(),
                      (unsigned)gStore.usedBytes(), (unsigned)gStore.totalBytes());
        return;
    }
    if (upper.startsWith("GPASSTHRU")) {
        // Pipe raw GPS UART bytes to USB serial for ground-truth diagnosis.
        String args = line.substring(9); args.trim();
        uint32_t secs = (args.length() > 0) ? (uint32_t)args.toInt() : 10;
        if (secs == 0 || secs > 120) secs = 10;
        gGps.passthru(Serial, secs);
        return;
    }
    if (upper == "GREBAUD") {
        Serial.println("[CMD] re-probing GPS bauds...");
        gGps.begin();
        Serial.printf("[GPS] now @ %u baud, lastByteMs=%u\n",
                      (unsigned)gGps.baud(), (unsigned)gGps.lastByteMs());
        return;
    }
    if (upper == "SYNC") {
        // Force an immediate Wi-Fi upload cycle, regardless of the cadence.
        if (!gWifi.enabled()) {
            Serial.println("[SYNC] uploader disabled (set WIFI_SSID + INGEST_URL in secrets.h)");
            return;
        }
        Serial.println("[SYNC] kicking upload task...");
        TRACK_EVENT("SYNC", "from=serial");
        gWifi.requestNow();
        Serial.println("[SYNC] (running in background; check WIFISTAT)");
        return;
    }
    if (upper == "DIAG") {
        const auto m = gUi.metrics();
        const auto f = gWifi.failures();
        Serial.printf("[DIAG] fw=%s uptime=%u screen=%u input=%d events=%u lost=%u pollMax=%u dispatchMax=%u sampleDrops=%u diskDrops=%u recovery=%d stage=%s ack=%u total=%u http=%d uploaded=%u failed=%u storage=%d enabled=%d pending=%u samples=%u net=%u reason=%u gate=%d mv=%d heap=%u boot=%08x elf=%s journal=%d logLost=%u clipped=%u known=%d clean=%u cleanNet=%u review=%u retained=%u rate=%u fix=%d ble=%d recorded=%u minHeap=%u largest=%u "
                      "display=%d painted=%u paintScreen=%u paintMs=%u paintMax=%u composeUs=%u waitUs=%u spiUs=%u pixels=%u bootPoll=%u runPoll=%u "
                      "assocFail=%u fileFail=%u removeFail=%u failAt=%u failCycle=%u failHttp=%d failStage=%s failTrace=%s\n",
                      cfg::FW_VERSION, (unsigned)millis(), (unsigned)gUi.screen(), (int)inputWorker,
                      (unsigned)dispatched, (unsigned)missedButtons.load(),
                      (unsigned)worstPollMs.load(), (unsigned)maxDispatchMs,
                      (unsigned)(droppedReadings.load() + writeLoss.load()), (unsigned)gStore.droppedByDiskFull(),
                      (int)gStore.recoveryOnly(), gWifi.result(), (unsigned)gWifi.ackBytes(),
                      (unsigned)gWifi.fileBytes(), gWifi.lastHttpStatus(),
                      (unsigned)gWifi.uploadedCount(), f.count(),
                      (int)(writes != nullptr), (int)gWifi.enabled(), (unsigned)gWifi.queued(),
                      (unsigned)gStore.sampleCount(), (unsigned)gWifi.activeNet(),
                      (unsigned)gWifi.disconnectReason(), (int)gWifi.vbatGateOpen(),
                      (int)(trackerLastVbat() * 1000), (unsigned)ESP.getFreeHeap(),
                      (unsigned)event_log::bootId(), event_log::buildId(), event_log::ready(), (unsigned)event_log::lost(),
                      (unsigned)event_log::truncated(), (int)gWifi.known(), (unsigned)gWifi.cleanCycle(),
                      (unsigned)gWifi.cleanNet(), (unsigned)gWifi.reviews(), (unsigned)gWifi.deferredCount(),
                      (unsigned)gWifi.rate(), (int)gGps.hasFix(), (int)currentPeer.state,
                      (unsigned)gStore.lifetimeSamples(), (unsigned)ESP.getMinFreeHeap(),
                      (unsigned)ESP.getMaxAllocHeap(), int(gUi.asynchronous()), m.painted, m.screen,
                      m.ms, m.worst, m.compose, m.wait, m.transfer, m.pixels,
                      setupPollMs.load(), runPollMs.load(), f.association, f.file, f.removal,
                      f.at, f.cycle, f.http, f.stage, f.trace);
        return;
    }
    if (upper == "UITAP") {
        const Press p{Button::SHORT_PRESS, millis()};
        Serial.println(inputWorker && xQueueSend(presses, &p, 0) == pdTRUE ?
                       "[UITAP] queued" : "[UITAP] busy");
        return;
    }
    if (upper == "WIFISTAT") {
        const char* netStr = "none";
        switch (gWifi.activeNet()) {
            case WifiUploader::ActiveNet::Home:   netStr = "home";   break;
            case WifiUploader::ActiveNet::Remote: netStr = "remote"; break;
            default: break;
        }
        // v2.3: phase decoded instead of numeric, plus the two numbers that
        // explain a stall at a glance (gate state + last skip reason). The
        // decode table lives in wgate:: so the native suite covers it.
        const char* phaseStr = wgate::phaseName((uint8_t)gWifi.phase());
        Serial.printf("[WIFI] enabled=%d busy=%d phase=%s net=%s uploaded=%u failed=%u "
                      "consec=%u lastAttempt=%ums lastSuccess=%ums lastHttp=%d heap_free=%u\n",
                      (int)gWifi.enabled(), (int)gWifi.busy(), phaseStr,
                      netStr,
                      (unsigned)gWifi.uploadedCount(), (unsigned)gWifi.failedCount(),
                      (unsigned)gWifi.consecutiveFailures(),
                      (unsigned)gWifi.lastAttemptMs(), (unsigned)gWifi.lastSuccessMs(),
                      gWifi.lastHttpStatus(), (unsigned)ESP.getFreeHeap());
        // Line 2: the battery gate, which is the single most common reason for
        // "no uploads" on this hardware. `lastAttempt=0` + gate=close == the
        // cycle never reached the radio.
        Serial.printf("[WIFI] gate=%s vbat=%.2fV open>=%.2fV close<=%.2fV chg=%u "
                      "skip=%s(%d) skipMv=%d batterySkips=%u\n",
                      gWifi.vbatGateOpen() ? "open" : "close",
                      (double)trackerLastVbat(),
                      (double)cfg::VBAT_MIN_FOR_WIFI, (double)cfg::VBAT_GATE_FLOOR,
                      (unsigned)gWifi.charging(),
                      wgate::skipName(gWifi.lastSkipReason()),
                      (int)gWifi.lastSkipReason(),
                      gWifi.lastSkipVbatMv(),
                      (unsigned)gWifi.skippedByBattery());
        // Line 3: link + drain accounting. nextIn lets you confirm the poked
        // countdown without watching the TFT.
        const uint32_t nextMs = gWifi.nextAttemptMs();
        const int32_t  nextIn = (nextMs == 0) ? -1 : (int32_t)(nextMs - millis());
        Serial.printf("[WIFI] connect attempts=%u last=%ums status=%d(%s) | "
                      "cycle ms=%u bytes=%u chunks=%u nextIn=%dms\n",
                      (unsigned)gWifi.connectAttempts(), (unsigned)gWifi.lastConnectMs(),
                      gWifi.lastConnectStatus(), wgate::statusName(gWifi.lastConnectStatus()),
                      (unsigned)gWifi.lastCycleMs(), (unsigned)gWifi.lastCycleBytes(),
                      (unsigned)gWifi.lastChunks(), (int)nextIn);
        return;
    }
    if (upper == "REBOOT") {
        Serial.println("[REBOOT] soft-resetting device — LittleFS data is safe");
        vTaskDelay(pdMS_TO_TICKS(500)); // let serial flush
        ESP.restart();
        return;
    }
    if (upper.startsWith("WIPE")) {
        if (gWifi.busy() || gStore.recoveryOnly()) {
            Serial.println("[WIPE-ABORT] busy or recovery only");
            return;
        }
        // Require the user to pass the current session count as a guard
        // against accidental invocation. `WIPE 0` will clear an empty fs;
        // `WIPE` (no arg) prints help.
        String args = line.substring(4); args.trim();
        if (args.length() == 0) {
            Serial.println("[WIPE] usage: WIPE <expected-count>  (run LS first)");
            return;
        }
        int expected = args.toInt();
        int have = gStore.sessionCount();
        if (expected != have) {
            Serial.printf("[WIPE-ABORT] expected=%d have=%d (run LS, retry with matching count)\n",
                          expected, have);
            return;
        }
        uint32_t removed = gStore.wipeAll();
        TRACK_EVENT("WIPE", "removed=%u", (unsigned)removed);
        Serial.printf("[WIPE-DONE] removed=%u\n", (unsigned)removed);
        return;
    }

    if (c == 's') {
        // Optional arg: duration in seconds (default 15)
        uint32_t ms = 15000;
        String sargs = (line.length() > 2) ? line.substring(2) : String();
        sargs.trim();
        if (sargs.length() > 0) {
            int secs = sargs.toInt();
            if (secs > 0 && secs < 600) ms = (uint32_t)secs * 1000;
        }
        Serial.printf("[CMD] starting manual scan (%ums)\n", (unsigned)ms);
        radio('s', ms);
        gManualScanArmedSerial = true;
        return;
    }
    if (c == 'l') {
        const auto& rs = gRadia.getScanResults();
        Serial.printf("[CMD] %u scan results:\n", (unsigned)rs.size());
        for (size_t i = 0; i < rs.size(); ++i) {
            Serial.printf("  [%u] %s type=%u rssi=%d likely=%d name='%s'\n",
                (unsigned)i, rs[i].address.c_str(), (unsigned)rs[i].addrType,
                rs[i].rssi, rs[i].likelyMatch ? 1 : 0, rs[i].name.c_str());
        }
        return;
    }
    if (c == 'c') {
        // c <idx>                    -> connect to scan result at index
        // c <addr> <type>            -> connect to raw address with type
        // c <addr>                   -> connect to raw address, type=1 (random)
        String args = (line.length() > 2) ? line.substring(2) : String();
        args.trim();
        // Address contains colons; index does not.
        if (args.indexOf(':') >= 0) {
            int sp = args.indexOf(' ');
            String addr = (sp > 0) ? args.substring(0, sp) : args;
            uint8_t aType = 1;  // default random for raw connects (RadiaCode 110)
            if (sp > 0) aType = (uint8_t) args.substring(sp + 1).toInt();
            addr.toLowerCase();
            std::string saddr(addr.c_str());
            Serial.printf("[CMD] connecting to raw %s type=%u\n",
                          saddr.c_str(), (unsigned)aType);
            radio('c', aType, saddr.c_str());
            return;
        }
        int idx = args.toInt();
        const auto& rs = gRadia.getScanResults();
        if (idx < 0 || idx >= (int)rs.size()) {
            Serial.printf("[CMD] bad idx %d (have %u)\n", idx, (unsigned)rs.size());
            return;
        }
        const auto& r = rs[idx];
        Serial.printf("[CMD] connecting to [%d] %s type=%u name='%s'\n",
                      idx, r.address.c_str(), (unsigned)r.addrType, r.name.c_str());
        radio('c', r.addrType, r.address.c_str());
        return;
    }
    if (c == 'x') {
        Serial.println("[CMD] cancel scan / disconnect");
        radio('x');
        return;
    }
    if (c == 'f') {
        Serial.println("[CMD] forget peer + rescan");
        radio('f');
        return;
    }
    if (c == 'D') {
        Serial.println("[CMD] disconnect (keep pin)");
        radio('D');
        return;
    }
    if (c == 't') {
        // t <pattern>     -> auto-grab any connectable peer with name matching
        // t                -> clear grab pattern
        String pat = (line.length() > 2) ? line.substring(2) : String();
        pat.trim();
        radio('t', 0, pat.c_str());
        if (pat.length()) Serial.printf("[CMD] auto-grab armed for name~='%s'\n", pat.c_str());
        else              Serial.println("[CMD] auto-grab cleared");
        return;
    }
    if (c == 'g') {
        // GPS quick status. Use 'GPASSTHRU [secs]' for raw NMEA.
        const uint32_t now = millis();
        const uint32_t age = gGps.lastByteMs() ? (now - gGps.lastByteMs()) : 0;
        Serial.printf("[GPS] baud=%u bytes=%u lastChar=%ums ago fix=%d sats=%u hdop=%.2f\n",
                      (unsigned)gGps.baud(), (unsigned)gGps.bytesIn(),
                      (unsigned)age, (int)gGps.hasFix(),
                      (unsigned)gGps.satellites(), gGps.hdop());
        Serial.printf("[GPS] checksum pass=%u fail=%u sentencesWithFix=%u\n",
                      (unsigned)gGps.passedChecksum(), (unsigned)gGps.failedChecksum(),
                      (unsigned)gGps.sentencesWithFix());
        if (gGps.hasFix()) {
            Serial.printf("[GPS] lat=%.7f lng=%.7f alt=%.1fm spd=%.1fkph\n",
                          gGps.latitude(), gGps.longitude(),
                          gGps.altitudeMeters(), gGps.speedKph());
        } else if (gGps.bytesIn() == 0) {
            Serial.println("[GPS] *** NO BYTES from module. Check VGNSS rail (GPIO3) "
                           "and RX/TX wiring. Try GREBAUD or GPASSTHRU 5.");
        } else if (gGps.passedChecksum() == 0 && gGps.bytesIn() > 100) {
            Serial.println("[GPS] *** bytes arriving but no valid NMEA. Wrong baud? Try GREBAUD.");
        } else {
            Serial.println("[GPS] *** valid NMEA flowing but no fix yet. Move outdoors with clear sky view, "
                           "cold-start may need 30-90 seconds.");
        }
        return;
    }
    Serial.println("[CMD] unknown (use ?)");
}

static void pollSerialCommands() {
    while (Serial.available() > 0) {
        const int ci = Serial.read();
        if (ci < 0) break;
        const char ch = (char)ci;
        if (ch == '\r') continue;
        if (ch == '\n') {
            String line = gCmdBuf;
            gCmdBuf = "";
            line.trim();
            handleSerialCommand(line);
        } else {
            gCmdBuf += ch;
            if (gCmdBuf.length() > 64) gCmdBuf = "";  // overflow guard
        }
    }
}

void loop() {
    esp_task_wdt_reset();
    pollSerialCommands();
    gGps.update();

    // Share a credible GNSS wall clock with TLS and the detector. Never
    // replace a valid network clock with a stale fix.
    if (time(nullptr) < 1700000000 && gGps.hasFix()) {
        const uint64_t utc = gGps.bestEpochMs();
        if (utc > 1700000000000ULL && utc < 4102444800000ULL) {
            struct timeval tv = {(time_t)(utc / 1000), (long)((utc % 1000) * 1000)};
            settimeofday(&tv, nullptr);
        }
    }
    if (peers && xQueueReceive(peers, &currentPeer, 0) == pdTRUE)
        gUi.setRadiaState(currentPeer.state, String(currentPeer.addr));
    gWifi.tick();

    // v0.7.0: GPS fix transition tracking. When the device walks under a
    // bridge / into a building / loses sky view, we don't want the viewer
    // to draw a straight line from the last good fix to wherever we
    // re-emerge. Emit an explicit GPS_LOST event row at the moment of
    // transition (and GPS_REGAINED when the fix comes back) so the viewer
    // can break its polyline cleanly at the gap.
    //
    // A transition requires a prior fix and a peer. The writer checks UTC.
    {
        static bool hadFix = false;
        static bool seenFix = false;
        const bool fix = gGps.hasFix();
        if (fix != hadFix)
            TRACK_EVENT("GPS", "fix=%d sats=%u baud=%u", fix, (unsigned)gGps.satellites(), (unsigned)gGps.baud());
        if (fix != hadFix && seenFix && currentPeer.addr[0]) {
            WriteRecord transition{};
            transition.ts = gGps.bestEpochMs();
            transition.event = fix ? "GPS_REGAINED" : "GPS_LOST";
            String id(currentPeer.addr);
            id.replace(":", "");
            strlcpy(transition.id, id.c_str(), sizeof(transition.id));
            enqueueWrite(transition);
        }
        seenFix |= fix;
        hadFix = fix;
    }

    // Drain a pending sample from the BLE callback.
    // The writer owns append operations. The UI never waits on flash writes.
    Measurement m;
    if (measurements && xQueueReceive(measurements, &m, 0) == pdTRUE) {
        const auto& r = m.reading;
        gUi.setReading(r);
        const uint64_t nowUtc = gGps.bestEpochMs();
        const uint32_t age = millis() - r.timestampMs;
        const uint64_t ts = nowUtc > age ? nowUtc - age : 0;
        String id(m.id);
        id.replace(":", "");
        if (ts >= gepoch::MIN_VALID_TS_MS && age < 5000 && gGps.hasFix()) {
            WriteRecord row{};
            row.ts = ts;
            strlcpy(row.id, id.c_str(), sizeof(row.id));
            row.dose = r.uSvPerHour;
            row.cps = r.cps;
            row.lat = gGps.latitude();
            row.lng = gGps.longitude();
            row.speed = cfg::FIELD_SPEED_KPH ? gGps.speedKph() : -1.f;
            row.bearing = cfg::FIELD_BEARING_DEG ? gGps.bearingFromHistory() : -1.f;
            row.altitude = cfg::FIELD_ALTITUDE_M ? gGps.altitudeMeters() : -9999.f;
            row.hdop = cfg::FIELD_HDOP ? gGps.hdop() : -1.f;
            row.accuracy = cfg::FIELD_ACCURACY_M ? gGps.accuracyMeters() : -1.f;
            static bool crashGap = event_log::wasLastResetCrash();
            if (crashGap) {
                // The writer opens the day on the first sample. Store the
                // discontinuity before it, even if GPS took minutes to lock.
                row.ts = ts - 2;
                row.event = "GPS_LOST";
                enqueueWrite(row);
                row.ts = ts - 1;
                row.event = "GPS_REGAINED";
                enqueueWrite(row);
                row.ts = ts;
                row.event = nullptr;
                crashGap = false;
            }
            enqueueWrite(row);
        } else {
            static uint32_t skipped = 0;
            ++skipped;
            if ((skipped & (skipped-1)) == 0)
                TRACK_EVENT("SKIP", "count=%u validTime=%d ageMs=%u fix=%d", (unsigned)skipped,
                            ts >= gepoch::MIN_VALID_TS_MS, (unsigned)age, gGps.hasFix());
        }
        const uint32_t dt = r.timestampMs - gLastDoseMs;
        if (gLastDoseMs && dt < 10000 && r.uSvPerHour > 0)
            gTripDoseMicroSv += r.uSvPerHour * dt / 3600000.f;
        gLastDoseMs = r.timestampMs;
        event_log::markPhase("MAIN_LOOP");
    } else {
        // v0.4.7: keep the RTC uptime marker fresh even when there is no
        // GPS fix (samples skipped) so that lastUptimeMs in BOOT records
        // is a useful crash timestamp. Throttle to once per second.
        static uint32_t lastIdleMark = 0;
        uint32_t now = millis();
        if (now - lastIdleMark >= 1000) {
            event_log::markPhase("MAIN_IDLE");
            lastIdleMark = now;
        }
    }

    // If a manual scan was kicked off and just completed, hand the results
    // to the UI so the picker is populated.
    static bool manualScanArmed = false;
    if (manualScanArmed && !scanPending && !gRadia.isManualScanActive()) {
        manualScanArmed = false;
        gUi.enterPicker(gRadia.getScanResults());
    }

    // Button events
    Press press{Button::NONE, millis()};
    // Only the loop consumes free images. Leave taps queued while both
    // outstanding images are still owned by the panel task.
    if (gUi.canAccept()) {
        if (inputWorker) xQueueReceive(presses, &press, 0);
        else press.event = gButton.poll();
    }
    if (press.event != Button::NONE) {
        ++dispatched;
        const uint32_t latency = millis() - press.when;
        if (latency > maxDispatchMs) maxDispatchMs = latency;
    }
    switch (press.event) {
        case Button::SHORT_PRESS:
            gUi.onShortPress();
            break;
        case Button::LONG_PRESS:
            gUi.onLongPress();
            switch (gUi.lastLongAction()) {
                // ACTION_TOGGLE_REC is gone in v0.4.0 (always-on recording).
                // Slow radio actions go through the worker queue.
                case Ui::ACTION_START_PICKER:
                    Serial.println("[UI] starting RadiaCode picker scan");
                    radio('s', 15000);
                    gUi.enterPicker({});      // show "Scanning..." placeholder
                    manualScanArmed = true;
                    break;
                case Ui::ACTION_PICK_DEVICE: {
                    String addr = gUi.pickedAddress();
                    uint8_t aType = gUi.pickedAddrType();
                    Serial.printf("[UI] picker chose %s (type=%u)\n", addr.c_str(), (unsigned)aType);
                    manualScanArmed = false;
                    radio('c', aType, addr.c_str());
                    gUi.exitPicker();
                    break;
                }
                case Ui::ACTION_CANCEL_PICKER:
                    manualScanArmed = false;
                    radio('x');
                    gUi.exitPicker();
                    break;
                case Ui::ACTION_RESET_DOSE:
                    resetDose();
                    break;
                case Ui::ACTION_FORCE_SYNC:
                    Serial.println("[UI] STORAGE long-press: forcing sync now");
                    TRACK_EVENT("SYNC", "from=ui");
                    gWifi.requestNow();
                    break;
                default: break;
            }
            break;
        default: break;
    }

    static uint32_t lastDraw = 0;
    if (press.event != Button::NONE) {
        lastDraw = millis();
        gUi.setTripDose(gTripDoseMicroSv);
        gUi.tick(dispatched, press.when, int(press.event));
    }

    // While in picker mode, push the (possibly growing) list to the UI ~2 Hz.
    // The UI itself decides if anything actually changed and only redraws then.
    if (manualScanArmed && gRadia.isManualScanActive()) {
        static uint32_t lastListPush = 0;
        const uint32_t now2 = millis();
        if ((now2 - lastListPush) > 500) {
            lastListPush = now2;
            gUi.enterPicker(gRadia.getScanResults());
        }
    }

    // Battery refresh + heartbeat log
    static uint32_t lastBat = 0;
    static uint32_t lastBeat = 0;
    const uint32_t now = millis();
    if (now - lastBat > 5000 && sampleBattery(now)) lastBat = now;
    // Persist cumulative dose to NVS only when the value has changed by at
    // least DOSE_NVS_DELTA_USV or the safety ceiling DOSE_NVS_MAX_INTERVAL_MS
    // has elapsed. Reduces flash wear from ~1M writes/year to a few
    // hundred/day in typical use.
    static uint32_t lastCheck = 0;
    if ((now - lastCheck) >= cfg::DOSE_NVS_SAVE_INTERVAL_MS) {
        lastCheck = now;
        if (shouldSaveDose(gTripDoseMicroSv, gLastSavedDoseUSv,
                           now - gLastDoseSaveMs,
                           cfg::DOSE_NVS_DELTA_USV,
                           cfg::DOSE_NVS_MAX_INTERVAL_MS)) {
            saveDoseToNvs();
        }

    }
    if ((now - lastBeat) > cfg::HEARTBEAT_MS) {
        lastBeat = now;
        static uint32_t previousLoss = 0;
        const uint32_t losses = droppedReadings.load() + missedButtons.load() + writeLoss.load();
        if (losses != previousLoss) {
            TRACK_EVENT("LOSS", "ble=%u buttons=%u writes=%u disk=%u heap=%u",
                        (unsigned)droppedReadings.load(), (unsigned)missedButtons.load(),
                        (unsigned)writeLoss.load(), (unsigned)gStore.droppedByDiskFull(),
                        (unsigned)ESP.getFreeHeap());
            previousLoss = losses;
        }
        Serial.printf("[HB] uptime=%lus fix=%d sats=%u hdop=%.2f acc=%.1fm gpsB=%u gpsAge=%ums baud=%u rcState=%d rec=%d samples=%u life=%u dose=%.4fuSv\n",
                      (unsigned long)(now / 1000),
                      (int)gGps.hasFix(),
                      (unsigned)gGps.satellites(),
                      gGps.hdop(),
                      gGps.accuracyMeters(),
                      (unsigned)gGps.bytesIn(),
                      (unsigned)(gGps.lastByteMs() ? (now - gGps.lastByteMs()) : 0),
                      (unsigned)gGps.baud(),
                      (int)currentPeer.state,
                      (int)gStore.isRecording(),
                      (unsigned)gStore.sampleCount(),
                      (unsigned)gStore.lifetimeSamples(),
                      gTripDoseMicroSv);
    }

    gUi.setTripDose(gTripDoseMicroSv);
    if (press.event == Button::NONE && now - lastDraw >= cfg::UI_TICK_MS && gUi.canAccept()) {
        lastDraw = now;
        gUi.tick();
    }
    delay(2);
}
