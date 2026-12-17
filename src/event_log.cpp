#include "event_log.h"

#include <LittleFS.h>
#include <atomic>
#include <esp_ota_ops.h>
#include <time.h>
#include "config.h"
#include <esp_system.h>
#include <esp_attr.h>
#include <rom/rtc.h>

// External: latest VBAT sample, defined in main.cpp.
extern float trackerLastVbat();

namespace {

constexpr const char* kLogPath    = "/system.log";
constexpr const char* kLogOldPath = "/system.log.old";
constexpr size_t      kLogMaxBytes = 12 * 1024;   // roll over at ~12 KB

bool g_ready = false;
uint32_t boot;
char elfId[17];
std::atomic<uint32_t> seq{0}, drops{0}, clips{0};
RTC_NOINIT_ATTR uint32_t rtcBoot, rtcCycle, rtcRequest;
struct Entry { char text[384]; };
QueueHandle_t records;
SemaphoreHandle_t logMutex;
struct Guard {
    bool locked = logMutex && xSemaphoreTake(logMutex, pdMS_TO_TICKS(500)) == pdTRUE;
    ~Guard() { if (locked) xSemaphoreGive(logMutex); }
};
bool g_lastResetWasCrash = false;  // set in beginBoot(); read by main.cpp

// RTC slow memory survives software resets, brown-outs, and watchdog
// reboots (cleared only by full power-off or deep sleep). We use it to
// pass forensic state forward from one boot to the next.
RTC_NOINIT_ATTR uint32_t g_rtcMagic;     // sentinel "TRKR"
RTC_NOINIT_ATTR uint32_t g_rtcUptimeMs;  // millis() of last successful tick
RTC_NOINIT_ATTR uint32_t g_rtcWifiFlag;  // 1 if Wi-Fi cycle was in-flight
RTC_NOINIT_ATTR uint32_t g_ackBytes, g_fileBytes;
RTC_NOINIT_ATTR char     g_rtcPhase[16]; // last marked phase tag

constexpr uint32_t kMagic = 0x544B5253;  // 'TKRR'

const char* resetReasonName(esp_reset_reason_t rr) {
    switch (rr) {
        case ESP_RST_POWERON:   return "POWERON";
        case ESP_RST_EXT:       return "EXT";
        case ESP_RST_SW:        return "SW";
        case ESP_RST_PANIC:     return "PANIC";
        case ESP_RST_INT_WDT:   return "INT_WDT";
        case ESP_RST_TASK_WDT:  return "TASK_WDT";
        case ESP_RST_WDT:       return "WDT";
        case ESP_RST_DEEPSLEEP: return "DEEPSLEEP";
        case ESP_RST_BROWNOUT:  return "BROWNOUT";
        case ESP_RST_SDIO:      return "SDIO";
        default:                return "UNKNOWN";
    }
}

// Roll /system.log -> /system.log.old when oversize. Keeps storage bounded.
bool appendLineRaw(const char* line) {
    Guard guard;
    if (!guard.locked) return false;
    const size_t n = strlen(line);
    if (LittleFS.exists(kLogPath)) {
        File old = LittleFS.open(kLogPath, FILE_READ);
        if (!old) return false;
        const size_t size = old.size();
        old.close();
        if (size + n + 1 > kLogMaxBytes) {
            if (LittleFS.exists(kLogOldPath) && !LittleFS.remove(kLogOldPath)) return false;
            if (!LittleFS.rename(kLogPath, kLogOldPath)) return false;
        }
    }
    const size_t total = LittleFS.totalBytes(), used = LittleFS.usedBytes();
    if (total <= used + 65536 + n) return false;
    File f = LittleFS.open(kLogPath, FILE_APPEND);
    if (!f) return false;
    const bool ok = f.print(line) == n && f.print('\n') == 1;
    f.close();
    return ok;
}

void journal(void*) {
    Entry entry;
    for (;;) {
        if (xQueueReceive(records, &entry, portMAX_DELAY) != pdTRUE) continue;
        if (!appendLineRaw(entry.text)) {
            ++drops;
            Serial.printf("[LOG] persist_failed %s\n", entry.text);
        }
    }
}

} // namespace


namespace event_log {

bool ready()             { return g_ready; }
bool wasLastResetCrash() { return g_lastResetWasCrash; }

void beginBoot(bool writable) {
    // CRITICAL: do NOT call LittleFS.begin() here. SessionStore already
    // mounted LittleFS with a custom partition label ("littlefs"). The
    // Arduino LittleFS singleton can only mount one partition at a time,
    // and calling begin() again with the default "spiffs" label silently
    // UNMOUNTS the previously-mounted partition before failing to find
    // "spiffs" -- this is what caused the v0.4.2 boot loop (sessions/*.csv
    // suddenly returned "no permits for creation" and the nimble_host task
    // stack-canary'd while error-handling the SessionStore append failure).
    // We trust the caller to have invoked gStore.begin() first.
    boot = esp_random();
    if (writable) {
        logMutex = xSemaphoreCreateMutex();
        records = xQueueCreate(12, sizeof(Entry));
        g_ready = logMutex && records &&
                  xTaskCreate(journal, "journal", 4608, nullptr, 1, nullptr) == pdPASS;
    }
    if (!g_ready) Serial.println("[LOG] journal unavailable");

    const esp_reset_reason_t rr = esp_reset_reason();
    const char* rname = resetReasonName(rr);
    // Record whether this boot follows a crash so main.cpp can emit GPS gap
    // markers. Treat clean power-on, deliberate SW reset (serial REBOOT cmd),
    // and USB-JTAG cycling as non-crash boots; everything else is a crash.
    g_lastResetWasCrash = (rr == ESP_RST_PANIC    ||
                           rr == ESP_RST_INT_WDT  ||
                           rr == ESP_RST_TASK_WDT ||
                           rr == ESP_RST_WDT      ||
                           rr == ESP_RST_BROWNOUT);
    // v0.4.7: also capture the raw hardware reset reason for each CPU.
    // esp_reset_reason() returns ESP_RST_UNKNOWN when the IDF couldn't
    // classify the reset; the raw register usually still gives us a clue.
    const int rawRr0 = (int)rtc_get_reset_reason(0);
    const int rawRr1 = (int)rtc_get_reset_reason(1);

    // Capture forensic state from RTC memory.
    bool magicValid = (g_rtcMagic == kMagic);
    uint32_t lastUptime = magicValid ? g_rtcUptimeMs : 0u;
    uint32_t wifiInFlight = magicValid ? g_rtcWifiFlag : 0u;
    char lastPhase[16] = {0};
    if (magicValid) {
        memcpy(lastPhase, g_rtcPhase, sizeof(lastPhase));
        lastPhase[15] = '\0';
        // Sanitize so we never crash on garbage RTC contents.
        for (int i = 0; i < 15 && lastPhase[i]; ++i) {
            char c = lastPhase[i];
            if (c < 32 || c > 126 || c == ',' || c == '\n') { lastPhase[i] = '?'; }
        }
    }

    // Reset RTC state for the new boot cycle.
    g_rtcMagic     = kMagic;
    g_rtcUptimeMs  = 0;
    g_rtcWifiFlag  = 0;
    memset((void*)g_rtcPhase, 0, sizeof(g_rtcPhase));
    strncpy((char*)g_rtcPhase, "BOOTED", sizeof(g_rtcPhase) - 1);

    // Battery voltage at boot (mV). If the ADC hasn't been sampled yet
    // (likely on the first call), -1 is fine; main loop will sample within
    // a few seconds and subsequent events will have it.
    const float vbat = trackerLastVbat();
    int vbatMv = (vbat > 0.0f) ? (int)(vbat * 1000.0f + 0.5f) : -1;

    const auto* elf = esp_ota_get_app_description()->app_elf_sha256;
    for (int i=0; i<8; ++i) snprintf(elfId+i*2, 3, "%02x", elf[i]);
    char buf[384];
    snprintf(buf, sizeof(buf),
             "%u,%u,BOOT,%s,raw0=%d,raw1=%d,vbatMv=%d,lastUptimeMs=%u,wifiInFlight=%u,lastPhase=%s,ack=%u/%u,boot=%08x fw=%s elf=%s previous=%08x-%08x-%08x",
             (unsigned)millis(), (unsigned)millis(), rname,
             rawRr0, rawRr1,
             vbatMv, (unsigned)lastUptime, (unsigned)wifiInFlight,
             lastPhase[0] ? lastPhase : "NONE",
             (unsigned)(wifiInFlight ? g_ackBytes : 0), (unsigned)(wifiInFlight ? g_fileBytes : 0),
             (unsigned)boot, cfg::FW_VERSION, elfId, magicValid ? (unsigned)rtcBoot : 0,
             wifiInFlight ? (unsigned)rtcCycle : 0, wifiInFlight ? (unsigned)rtcRequest : 0);
    rtcBoot = boot;
    rtcCycle = rtcRequest = 0;
    if (g_ready && !appendLineRaw(buf)) ++drops;

    // Also print to serial so anyone tailing sees it immediately.
    Serial.printf("[LOG] %s\n", buf);
}

void markPhase(const char* phase) {
    if (!phase) phase = "";
    if (g_rtcWifiFlag && strncmp(phase, "WIFI_", 5) != 0) return;
    // Write directly into RTC slow memory; survives a panic on the next
    // instruction.
    size_t i = 0;
    for (; i < sizeof(g_rtcPhase) - 1 && phase[i]; ++i) {
        g_rtcPhase[i] = phase[i];
    }
    g_rtcPhase[i] = '\0';
    g_rtcMagic = kMagic;
}

uint32_t bootId() { return boot; }
const char* buildId() { return elfId; }
uint32_t lost() { return drops.load(); }
uint32_t truncated() { return clips.load(); }
void markRequest(uint32_t cycle, uint32_t request) {
    rtcCycle = cycle;
    rtcRequest = request;
    g_rtcUptimeMs = millis();
}

void record(const char* tag, const char* path, int line, const char* fn,
            const char* fmt, ...) {
    if (!g_ready) { ++drops; return; }
    const char* base = strrchr(path, '/');
    base = base ? base + 1 : path;
    const char* win = strrchr(base, '\\');
    if (win) base = win + 1;
    Entry e{};
    const time_t epoch = time(nullptr);
    const uint32_t now = millis();
    const int n = snprintf(e.text, sizeof(e.text),
        "%u,%u,%s,vbatMv=%d,boot=%08x seq=%u utc=%lld at=%s:%d:%s ",
        (unsigned)now, (unsigned)now, tag, (int)(trackerLastVbat()*1000),
        (unsigned)boot, (unsigned)++seq, epoch >= 1700000000 ? (long long)epoch : 0LL,
        base, line, fn);
    if (n < 0 || size_t(n) >= sizeof(e.text)) { ++drops; return; }
    va_list ap;
    va_start(ap, fmt);
    int len = vsnprintf(e.text+n, sizeof(e.text)-n, fmt, ap);
    va_end(ap);
    if (len < 0) { ++drops; return; }
    if (size_t(len) >= sizeof(e.text)-n) {
        ++clips;
        strcpy(e.text+sizeof(e.text)-sizeof(" clipped=1"), " clipped=1");
    }
    for (char* c=e.text+n; *c; ++c)
        if (*c == ',' || (unsigned char)*c < 32) *c = ' ';
    if (xQueueSend(records, &e, 0) != pdTRUE) ++drops;
}

void markUpload(size_t ack, size_t total) {
    g_fileBytes = total;
    g_ackBytes = ack;
    g_rtcUptimeMs = millis();
}

void markWifiInFlight(bool inFlight) {
    if (inFlight) markUpload(0, 0);
    g_rtcWifiFlag = inFlight ? 1u : 0u;
    // Also record the current uptime so the *next* boot can see how far we
    // got before the reset (useful for diagnosing whether the reset happens
    // mid-connect, mid-POST, etc.).
    g_rtcUptimeMs = millis();
    g_rtcMagic    = kMagic;
}

size_t dump(Stream& out) {
    if (!g_ready) {
        out.println("[LOG] event log not ready");
        return 0;
    }
    Guard guard;
    if (!guard.locked) { out.println("[LOG] busy"); return 0; }
    out.printf("[LOG] boot=%08x dropped=%u clipped=%u queued=%u\n",
               (unsigned)boot, (unsigned)lost(), (unsigned)truncated(),
               (unsigned)uxQueueMessagesWaiting(records));
    size_t total = 0;
    if (LittleFS.exists(kLogOldPath)) {
        File f = LittleFS.open(kLogOldPath, FILE_READ);
        if (f) {
            out.println("--- /system.log.old ---");
            while (f.available()) {
                char c = f.read();
                out.write(c);
                ++total;
            }
            f.close();
        }
    }
    if (LittleFS.exists(kLogPath)) {
        File f = LittleFS.open(kLogPath, FILE_READ);
        if (f) {
            out.println("--- /system.log ---");
            while (f.available()) {
                char c = f.read();
                out.write(c);
                ++total;
            }
            f.close();
        }
    } else {
        out.println("[LOG] empty");
    }
    out.printf("\n--- (%u bytes total) ---\n", (unsigned)total);
    return total;
}

void clear() {
    if (!g_ready) { Serial.println("[LOG] unavailable"); return; }
    Guard guard;
    if (!guard.locked) { Serial.println("[LOG] busy"); return; }
    if ((LittleFS.exists(kLogPath) && !LittleFS.remove(kLogPath)) ||
        (LittleFS.exists(kLogOldPath) && !LittleFS.remove(kLogOldPath))) {
        Serial.println("[LOG] clear failed");
        return;
    }
    Serial.println("[LOG] cleared");
}

} // namespace event_log
