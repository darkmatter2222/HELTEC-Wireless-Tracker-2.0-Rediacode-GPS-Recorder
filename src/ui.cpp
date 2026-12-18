#include "display_logic.h"
#include "event_log.h"
#include "ui.h"
#include "config.h"
#include "button_logic.h"
#include "gps_module.h"
#include "session_store.h"
#include "wifi_uploader.h"

#include <Adafruit_GFX.h>
#include <Adafruit_ST7735.h>
#include <SPI.h>
#include <algorithm>

namespace {
// Subclass exposes the protected setColRowStart() helper so we can apply the
// HTIT-Tracker mini panel's RAM offsets and kill the rainbow edges.
// V1.2: setColRowStart(26, 1).  V2: setColRowStart(24, 0).  These are the
// post-rotation memory addresses Heltec uses in their factory firmware.
class Tracker_ST7735 : public Adafruit_ST7735 {
public:
    using Adafruit_ST7735::Adafruit_ST7735;
    void applyMiniOffsets() {
#if defined(TRACKER_HW_V2)
        setColRowStart(24, 0);
#else
        setColRowStart(26, 1);
#endif
    }
};

#if defined(TRACKER_HW_V2)
SPIClass panelBus(HSPI);
Tracker_ST7735 panel(&panelBus, cfg::TFT_CS, cfg::TFT_DC, cfg::TFT_RST);
#else
Tracker_ST7735 panel(cfg::TFT_CS, cfg::TFT_DC, cfg::TFT_MOSI, cfg::TFT_SCLK, cfg::TFT_RST);
#endif
static_assert(cfg::TFT_W == lcd::W && cfg::TFT_H == lcd::H, "panel size");
enum : uint16_t { COL_BG, COL_FG, COL_DIM, COL_GREEN, COL_RED,
                  COL_AMBER, COL_CYAN, COL_HEADER, COL_PICK };

class Surface : public Adafruit_GFX {
public:
    Surface() : Adafruit_GFX(lcd::W, lcd::H) {}
    lcd::Frame* frame = nullptr;
    void drawPixel(int16_t x, int16_t y, uint16_t color) override {
        frame->put(x, y, color);
    }
} tft;

struct Image : lcd::Frame {
    uint32_t event, when, started, composed;
    int screen, type;
};
Image pool[3];
uint16_t stripe[lcd::W * lcd::Rows];
QueueHandle_t available, ready;
bool worker = false;
portMUX_TYPE metricsLock = portMUX_INITIALIZER_UNLOCKED;
Ui::Metrics stats{};

// Only this consumer owns the panel after initialization. The producer never
// changes an image until it comes back via available.
void present(Image* next, Image* previous) {
    uint32_t start = micros(), pixels = 0;
    for (int y = 0; y < lcd::H; y += lcd::Rows) {
        auto b = next->dirty(previous, y);
        if (!b.width) continue;
        next->expand(b, y, stripe);
        panel.startWrite();
        panel.setAddrWindow(b.x, y, b.width, lcd::Rows);
        panel.writePixels(stripe, b.width * lcd::Rows, true);
        panel.endWrite();
        pixels += b.width * lcd::Rows;
    }
    uint32_t finish = micros(), end = millis();
    if (!next->event) return;
    const uint32_t elapsed = end - next->when;
    portENTER_CRITICAL(&metricsLock);
    stats.painted = next->event;
    stats.screen = next->screen;
    stats.ms = elapsed;
    if (elapsed > stats.worst) stats.worst = elapsed;
    stats.compose = next->composed - next->started;
    stats.wait = start - next->composed;
    stats.transfer = finish - start;
    stats.pixels = pixels;
    portEXIT_CRITICAL(&metricsLock);
    Serial.printf("[INPUT] event=%u type=%d screen=%d latencyMs=%u composeUs=%u waitUs=%u spiUs=%u pixels=%u at=ui.cpp:%d\n",
                  next->event, next->type, next->screen, elapsed, next->composed-next->started,
                  start-next->composed, finish-start, pixels, __LINE__);
    static uint32_t lastSlow = 0;
    if (elapsed > 100 && (!lastSlow || end-lastSlow >= 10000)) {
        lastSlow = end;
        TRACK_EVENT("SLOW_UI", "event=%u screen=%d totalMs=%u composeUs=%u waitUs=%u spiUs=%u",
                    next->event, next->screen, elapsed, next->composed-next->started,
                    start-next->composed, finish-start);
    }
}

void displayTask(void*) {
    Image* previous = nullptr;
    for (;;) {
        Image* next;
        if (xQueueReceive(ready, &next, portMAX_DELAY) != pdTRUE) continue;
        present(next, previous);
        if (previous) xQueueSend(available, &previous, portMAX_DELAY);
        previous = next;
    }
}

constexpr int HEADER_H = 12;

const char* stateName(RadiaCode::State s) {
    switch (s) {
        case RadiaCode::State::Idle:         return "IDLE";
        case RadiaCode::State::Scanning:     return "SCAN";
        case RadiaCode::State::Connecting:   return "CONN";
        case RadiaCode::State::Initializing: return "INIT";
        case RadiaCode::State::Ready:        return "OK  ";
        case RadiaCode::State::Disconnected: return "DISC";
    }
    return "?";
}
uint16_t stateColor(RadiaCode::State s) {
    switch (s) {
        case RadiaCode::State::Ready:        return COL_GREEN;
        case RadiaCode::State::Connecting:
        case RadiaCode::State::Initializing:
        case RadiaCode::State::Scanning:     return COL_AMBER;
        default:                             return COL_RED;
    }
}
} // namespace

// ---------------------------------------------------------------------------
void Ui::begin() {
#if defined(TRACKER_HW_V2)
    panelBus.begin(cfg::TFT_SCLK, -1, cfg::TFT_MOSI, -1);
#endif
    panel.initR(INITR_MINI160x80);
#if defined(TRACKER_HW_V2)
    panel.setSPISpeed(16000000);
#endif
    panel.setRotation(cfg::TFT_ROTATION);
    panel.applyMiniOffsets();
    panel.invertDisplay(cfg::TFT_INVERT);
    panel.fillScreen(0);
    tft.setTextWrap(false);
    available = xQueueCreate(3, sizeof(Image*));
    ready = xQueueCreate(3, sizeof(Image*));
    if (available && ready) {
        for (auto& image : pool) {
            Image* ptr = &image;
            xQueueSend(available, &ptr, 0);
        }
        worker = xTaskCreatePinnedToCore(displayTask, "panel", 4608, nullptr,
                                         2, nullptr, 0) == pdPASS;
    }
    Serial.printf("[UI] buffered=1 worker=%d frameBytes=%u\n", worker, unsigned(sizeof(Image)));
}

Ui::Metrics Ui::metrics() const {
    portENTER_CRITICAL(&metricsLock);
    auto copy = stats;
    portEXIT_CRITICAL(&metricsLock);
    return copy;
}

bool Ui::asynchronous() const { return worker; }
bool Ui::canAccept() const { return !worker || uxQueueMessagesWaiting(available); }

void Ui::setSources(GpsModule* gps, SessionStore* store, RadiaCode* rc) {
    gps_ = gps; store_ = store; rc_ = rc;
}

// ---------------------------------------------------------------------------
void Ui::onShortPress() {
    if (screen_ == SCREEN_PICKER) {
        if (pickList_.empty()) return;
        // cursor 0..N-1 = device index, N = "Cancel"
        pickerCursor_ = blogic::nextPickerCursor(pickerCursor_, (int)pickList_.size());
        return;
    }
    // Cycle STATS -> GPS -> STORAGE -> DOSE -> STATS
    screen_ = (Screen)blogic::nextScreen((int)screen_, SCREEN_NORMAL_COUNT);
}

void Ui::onLongPress() {
    switch (screen_) {
        case SCREEN_STATS:
            pendingAction_ = ACTION_START_PICKER;
            break;
        case SCREEN_GPS:
            // Long-press on GPS advances screen (same as short-press).
            screen_ = (Screen)blogic::nextScreen((int)screen_, SCREEN_NORMAL_COUNT);
            break;
        case SCREEN_STORAGE:
            // Long-press on STORAGE triggers an immediate Wi-Fi sync,
            // bypassing any exponential backoff countdown.
            pendingAction_ = ACTION_FORCE_SYNC;
            break;
        case SCREEN_DOSE:
            // Long-press on DOSE screen signals main.cpp to zero the accumulator.
            pendingAction_ = ACTION_RESET_DOSE;
            break;
        case SCREEN_PICKER:
            if (blogic::pickerCancelSlot(pickerCursor_, (int)pickList_.size())) {
                pendingAction_ = ACTION_CANCEL_PICKER;
            } else {
                // pickerCursor_ indexes the displayed (sorted) order, so map
                // through pickerOrder_ to get the real pickList_ entry.
                int realIdx = pickerCursor_;
                if (pickerCursor_ < (int)pickerOrder_.size()) {
                    realIdx = pickerOrder_[pickerCursor_];
                }
                if (realIdx >= 0 && realIdx < (int)pickList_.size()) {
                    pickedAddr_ = String(pickList_[realIdx].address.c_str());
                    pickedAddrType_ = pickList_[realIdx].addrType;
                    pendingAction_ = ACTION_PICK_DEVICE;
                }
            }
            break;
        default: break;
    }
}

void Ui::setReading(const RadiaCode::Reading& r) {
    lastReading_ = r;
    if (r.battery > 0 && r.battery <= 100) {
        // RadiaCode reports its own battery; we treat it as the displayed value.
        // (USB-C powered ESP has its own divider but is less interesting here.)
    }
}
void Ui::setRadiaState(RadiaCode::State s, const String& addr) {
    if (s != RadiaCode::State::Ready) lastReading_.valid = false;
    rcState_ = s;
    rcAddr_  = addr;
}

void Ui::enterPicker(const std::vector<RadiaCode::ScanResult>& results) {
    pickList_ = results;
    if (screen_ != SCREEN_PICKER) {
        pickerCursor_ = 0;
        screen_ = SCREEN_PICKER;
    }
    // pickList_.size() entries + 1 Cancel row, so max valid cursor = size().
    if (pickerCursor_ > (int)pickList_.size()) pickerCursor_ = (int)pickList_.size();
}

// ---------------------------------------------------------------------------
void Ui::field(int idx, int x, int y, int w, int h,
               const char* str, uint16_t fg, uint16_t bg, uint8_t size) {
    if (idx < 0 || idx >= MAX_FIELDS) return;
    tft.fillRect(x, y, w, h, bg);
    tft.setTextColor(fg, bg);
    tft.setTextSize(size);
    tft.setCursor(x, y);
    tft.print(str);
}

void Ui::tick(uint32_t event, uint32_t when, int type) {
    Image* next = pool;
    if (worker && xQueueReceive(available, &next, 0) != pdTRUE) return;
    next->started = micros();
    next->when = when;
    next->event = event;
    next->screen = screen_;
    next->type = type;
    next->clear();
    tft.frame = next;
    if (lastReading_.valid && millis() - lastReading_.timestampMs > 5000)
        lastReading_.valid = false;
    renderHeader();
    switch (screen_) {
        case SCREEN_STATS:   renderStats();   break;
        case SCREEN_GPS:     renderGps();     break;
        case SCREEN_STORAGE: renderStorage(); break;
        case SCREEN_DOSE:    renderDose();    break;
        case SCREEN_PICKER:  renderPicker();  break;
        default: break;
    }
    next->composed = micros();
    if (worker) xQueueSend(ready, &next, portMAX_DELAY);
    else present(next, nullptr);
}

// ---------------------------------------------------------------------------
// Header layout (160 wide, 12 tall)
//   [0..32]  state badge   "OK  " / "SCAN"
//   [34..78] gps badge     "GPS 3D" / "GPS NO"
//   [80..134] battery      "BAT 87%"
//   [138..159] rec dot     filled red circle if recording
void Ui::renderHeader() {
    tft.fillRect(0, 0, cfg::TFT_W, HEADER_H, COL_HEADER);

    field(0, 2, 2, 30, 8,
          stateName(rcState_), stateColor(rcState_), COL_HEADER, 1);

    const bool fix = gps_ && gps_->hasFix();
    char gbuf[10]; snprintf(gbuf, sizeof(gbuf), "GPS %s", fix ? "3D" : "NO");
    // Red text on header bg when no fix; green text on header bg when locked.
    field(1, 36, 2, 44, 8, gbuf,
          fix ? COL_GREEN : COL_RED,
          COL_HEADER, 1);

    char bbuf[12];
    if (vbatPct_ >= 0) snprintf(bbuf, sizeof(bbuf), "BAT %3d%%", vbatPct_);
    else               snprintf(bbuf, sizeof(bbuf), "BAT --%%");
    // v0.4.9: green >= 40%, amber 20-39%, red < 20%, dim = unknown.
    uint16_t bcol = (vbatPct_ < 0) ? COL_DIM
                  : (vbatPct_ < 20 ? COL_RED
                  : (vbatPct_ < 40 ? COL_AMBER : COL_GREEN));
    field(2, 84, 2, 54, 8, bbuf, bcol, COL_HEADER, 1);

    // Recording dot: always draw the circle so the position is always visible.
    // Filled red = recording; dim outline = idle.
    const bool rec = store_ && store_->isRecording();
    {
        tft.fillRect(140, 1, 18, 10, COL_HEADER);
        if (rec) tft.fillCircle(149, 6, 4, COL_RED);
        else     tft.drawCircle(149, 6, 4, COL_DIM);
    }
}

// ---------------------------------------------------------------------------
// STATS screen (160 x 68 below header)
//   y=14: "DOSE nSv/h"  (x=4..63)   | "Smp NNNNN"  (x=100..157)
//   y=22: big nSv/h value (size 3) ~24px tall
//   y=46: "CPS"   small dim    + count rate (size 2) ~16px
//   y=66: footer (errors / addr last 5)
void Ui::renderStats() {
    field(10, 4, 14, 60, 8, "DOSE nSv/h", COL_DIM, COL_BG, 1);

    // Sample counter — right side of the DOSE label row (96 px free).
    // Shows sampleCount(): rises as samples are recorded; drops to 0 after
    // each upload cycle when the active file is rotated. This gives the user
    // a live "currently buffered / awaiting upload" count without the data-
    // loss confusion of the monotonic lifetimeSamples counter.
    // Green when recording + RC ready (actively filling); dim otherwise.
    {
        char sbuf[12];
        const uint32_t sc = store_ ? store_->sampleCount() : 0;
        snprintf(sbuf, sizeof(sbuf), "Smp%5lu", (unsigned long)sc);
        const bool rcOk = (rcState_ == RadiaCode::State::Ready);
        const bool rec  = store_ && store_->isRecording();
        field(17, 100, 14, 58, 8, sbuf, (rec && rcOk) ? COL_GREEN : COL_DIM, COL_BG, 1);
    }

    char buf[24];
    if (lastReading_.valid) {
        const float nsv = lastReading_.uSvPerHour * 1000.0f;
        if (nsv < 100)        snprintf(buf, sizeof(buf), "%5.2f", nsv);
        else if (nsv < 1000)  snprintf(buf, sizeof(buf), "%5.1f", nsv);
        else                  snprintf(buf, sizeof(buf), "%5.0f", nsv);
    } else {
        strcpy(buf, " --- ");
    }
    field(11, 4, 22, 110, 22, buf, COL_GREEN, COL_BG, 3);

    if (lastReading_.valid) {
        char e[12]; snprintf(e, sizeof(e), "+/-%2.0f%%", lastReading_.doseErrPct);
        field(12, 116, 26, 42, 8, e, COL_DIM, COL_BG, 1);
    } else {
        field(12, 116, 26, 42, 8, "", COL_DIM, COL_BG, 1);
    }

    field(13, 4, 46, 30, 8, "CPS", COL_DIM, COL_BG, 1);

    if (lastReading_.valid) snprintf(buf, sizeof(buf), "%5.1f", lastReading_.cps);
    else strcpy(buf, " --- ");
    field(14, 36, 46, 80, 16, buf, COL_FG, COL_BG, 2);

    if (lastReading_.valid) {
        char e[12]; snprintf(e, sizeof(e), "+/-%2.0f%%", lastReading_.cpsErrPct);
        field(15, 116, 50, 42, 8, e, COL_DIM, COL_BG, 1);
    } else {
        field(15, 116, 50, 42, 8, "", COL_DIM, COL_BG, 1);
    }

    // Footer: GPS accuracy when RC connected + fix; searching prompt or pick hint otherwise.
    char foot[28];
    uint16_t footCol = COL_DIM;
    if (rcState_ != RadiaCode::State::Ready) {
        snprintf(foot, sizeof(foot), "Hold: pick RC");
    } else if (gps_ && gps_->hasFix()) {
        const float hdopF = (float)gps_->hdop();
        const float acc   = (float)gps_->accuracyMeters();
        snprintf(foot, sizeof(foot), "+/-%4.1fm  hdop %.1f", acc, hdopF);
        footCol = (acc > 15.0f) ? COL_RED : (acc > 6.0f ? COL_AMBER : COL_GREEN);
    } else {
        snprintf(foot, sizeof(foot), "GPS: searching...");
        footCol = COL_AMBER;
    }
    field(16, 4, 66, 156, 8, foot, footCol, COL_BG, 1);
}

// ---------------------------------------------------------------------------
// GPS screen (160 x 68)
//   col1 (4..78): SAT count, HDOP, fix
//   col2 (82..156): LAT, LON, ALT, SPD
void Ui::renderGps() {
    if (!gps_) return;
    char buf[24];

    // FIX badge: green text on black when locked; red text on black when not.
    const bool hasFix = gps_->hasFix();
    snprintf(buf, sizeof(buf), "FIX %s", hasFix ? "3D" : "NO");
    field(20, 4, 14, 76, 8, buf,
          hasFix ? COL_GREEN : COL_RED,
          COL_BG, 1);

    // Satellites: red < 4, amber 4-6, green >= 7
    const uint8_t sats = gps_->satellites();
    const uint16_t satCol = (sats < 4) ? COL_RED : (sats < 7 ? COL_AMBER : COL_GREEN);
    snprintf(buf, sizeof(buf), "Sats %u", (unsigned)sats);
    field(21, 4, 26, 76, 8, buf, satCol, COL_BG, 1);

    // HDOP: red > 5, amber 2-5, green <= 2
    const float hdop = (float)gps_->hdop();
    const uint16_t hdopCol = (hdop > 5.0f) ? COL_RED : (hdop > 2.0f ? COL_AMBER : COL_GREEN);
    snprintf(buf, sizeof(buf), "HDOP %.1f", hdop);
    field(22, 4, 38, 76, 8, buf, hdopCol, COL_BG, 1);

    // Accuracy: HDOP * ~3m UERE; red > 15m, amber 6-15m, green <= 6m
    if (hasFix && hdop < 50.0f) {
        const float acc = hdop * 3.0f;
        const uint16_t accCol = (acc > 15.0f) ? COL_RED : (acc > 6.0f ? COL_AMBER : COL_GREEN);
        snprintf(buf, sizeof(buf), "+/-%4.1fm", acc);
        field(23, 4, 50, 76, 8, buf, accCol, COL_BG, 1);
    } else {
        field(23, 4, 50, 76, 8, "+/- ---", COL_DIM, COL_BG, 1);
    }

    if (hasFix) {
        snprintf(buf, sizeof(buf), "%.5f", gps_->latitude());
        field(24, 84, 14, 76, 8, buf, COL_FG, COL_BG, 1);
        snprintf(buf, sizeof(buf), "%.5f", gps_->longitude());
        field(25, 84, 26, 76, 8, buf, COL_FG, COL_BG, 1);
        snprintf(buf, sizeof(buf), "%.0fm", gps_->altitudeMeters());
        field(26, 84, 38, 76, 8, buf, COL_FG, COL_BG, 1);
        snprintf(buf, sizeof(buf), "%.1fkph", gps_->speedKph());
        field(27, 84, 50, 76, 8, buf, COL_FG, COL_BG, 1);
    } else {
        field(24, 84, 14, 76, 8, "  ---  ", COL_DIM, COL_BG, 1);
        field(25, 84, 26, 76, 8, "  ---  ", COL_DIM, COL_BG, 1);
        field(26, 84, 38, 76, 8, "  ---  ", COL_DIM, COL_BG, 1);
        field(27, 84, 50, 76, 8, "  ---  ", COL_DIM, COL_BG, 1);
    }

    // Footer: show smoothed bearing when fix locked, else nudge to go outside.
    if (!hasFix) {
        field(28, 4, 66, 156, 8, "Acquiring fix outdoors", COL_DIM, COL_BG, 1);
    } else {
        const double brg = gps_->bearingFromHistory();
        if (brg >= 0.0) {
            snprintf(buf, sizeof(buf), "Hdg %3.0f deg", brg);
            field(28, 4, 66, 156, 8, buf, COL_DIM, COL_BG, 1);
        } else {
            field(28, 4, 66, 156, 8, "Fix OK", COL_GREEN, COL_BG, 1);
        }
    }
}

// ---------------------------------------------------------------------------
// STORAGE screen
void Ui::renderStorage() {
    if (!store_) return;
    char buf[40];

    // Hard-failure mode: SD was required and didn't mount. Show a single
    // unambiguous message so the user knows recording is disabled and the
    // device needs a power cycle. No half-measures.
    if (store_->storageFailed() || store_->recoveryOnly()) {
        field(28, 4, 14, 156, 8, "STORAGE RECOVERY", COL_RED, COL_BG, 1);
        field(29, 4, 26, 156, 8, "Preserve data", COL_AMBER, COL_BG, 1);
        field(30, 4, 40, 156, 8, "Check serial DIAG", COL_FG, COL_BG, 1);
        field(31, 4, 54, 156, 8, "Export before repair", COL_DIM, COL_BG, 1);
        field(32, 4, 66, 156, 8, "Recording is DISABLED", COL_RED, COL_BG, 1);
        return;
    }

    const bool rec = store_->isRecording();
    const bool fix = gps_ && gps_->hasFix();
    field(30, 4, 14, 24, 8, "REC", COL_DIM, COL_BG, 1);
    // v0.4.0: "AUTO" replaces ON/OFF since recording is no longer user-toggled.
    // GREEN  = day file open AND GPS fix (samples being written)
    // AMBER  = day file open but no GPS fix right now (samples being dropped)
    // DIM    = waiting for the first valid GPS sample to open today's file
    // Labels are <= 7 chars (7 * 6 = 42px) so they fit in the 50px field
    // without overlapping the adjacent "Samp" field.
    // "NO GPS" replaces the old "AUTO -gps" which was 9 chars and bled into
    // the sample-count field.
    const char*    autoLabel = rec ? (fix ? "AUTO ok" : "NO GPS") : "WAIT...";
    const uint16_t autoCol   = rec ? (fix ? COL_GREEN : COL_AMBER) : COL_DIM;
    field(31, 30, 14, 50, 8, autoLabel, autoCol, COL_BG, 1);

    // v0.4.9: show sampleCount() not lifetimeSamples().  lifetimeSamples was
    // chosen to avoid a user seeing 326->0 on upload; but now users *want* the
    // counter to show "how many samples are on the device now" so they know when
    // the last upload cycle cleared everything.  sampleCount() resets to 0 when
    // rotateForUpload() renames the active file to .up.csv, matching the point
    // where Disk usage also drops to near-zero.
    snprintf(buf, sizeof(buf), "Samp %lu", (unsigned long)store_->sampleCount());
    field(32, 82, 14, 74, 8, buf, COL_FG, COL_BG, 1);

    if (rec) {
        snprintf(buf, sizeof(buf), "Day %s", store_->activeId().c_str());
    } else {
        strcpy(buf, "(awaiting GPS UTC)");
    }
    field(33, 4, 26, 156, 8, buf, COL_FG, COL_BG, 1);

    // Disk bar
    const size_t used = store_->cachedUsage();
    const size_t total = store_->totalBytes();
    const int pct = total ? (int)(used * 100ULL / total) : 0;
    snprintf(buf, sizeof(buf), "Disk %d%%  %lu/%luK",
             pct,
             (unsigned long)(used / 1024),
             (unsigned long)(total / 1024));
    field(34, 4, 38, 156, 8, buf, COL_DIM, COL_BG, 1);

    // Disk usage bar
    {
        const int barX = 4, barY = 50, barW = cfg::TFT_W - 8, barH = 6;
        tft.drawRect(barX, barY, barW, barH, COL_DIM);
        tft.fillRect(barX + 1, barY + 1, barW - 2, barH - 2, COL_BG);
        const int fill = (barW - 2) * pct / 100;
        tft.fillRect(barX + 1, barY + 1, fill, barH - 2,
                     pct > 85 ? COL_RED : (pct > 60 ? COL_AMBER : COL_GREEN));
    }



    // v0.4.9: "Pending" shows files awaiting upload (total - active), colored
    // green when clean, amber when data is queued.  Replaced the old
    // "Files on disk: N" label which was confusing to users.
    const int rawPending = wifi_ ? (int)wifi_->queued() : 0;
    const int pending    = rawPending < 0 ? 0 : rawPending;
    const bool known = wifi_ && wifi_->known();
    if (!known) snprintf(buf, sizeof(buf), "Pending: checking");
    else if (wifi_->reviews()) snprintf(buf, sizeof(buf), "Pending:%d Review:%u", pending, (unsigned)wifi_->reviews());
    else snprintf(buf, sizeof(buf), "Pending: %d", pending);
    field(35, 4, 56, 156, 8, buf,
          !known || pending > 0 || wifi_->reviews() ? COL_AMBER : COL_GREEN,
          COL_BG, 1);

    // v0.4.7: granular Wi-Fi state. The previous "busy = uploading..." lied
    // to the user during the 12-second connect attempts (most of which fail
    // after a reboot), so they thought uploads were stuck when they were
    // actually still trying to associate with the AP.
    char wifiBuf[40];
    uint16_t wifiCol = COL_DIM;
    if (!wifi_ || !wifi_->enabled()) {
        snprintf(wifiBuf, sizeof(wifiBuf), "Wi-Fi: disabled");
    } else {
        const auto ph = wifi_->phase();
        switch (ph) {
        case WifiUploader::Phase::Connecting:
            snprintf(wifiBuf, sizeof(wifiBuf), "Wi-Fi: connecting...");
            wifiCol = COL_AMBER;
            break;
        case WifiUploader::Phase::Posting:
            snprintf(wifiBuf, sizeof(wifiBuf), "%s %u%% %u KiB/s",
                     wifi_->activeNet() == WifiUploader::ActiveNet::Remote ? "Phone" : "Home",
                     (unsigned)(100ULL * wifi_->ackBytes() / (wifi_->fileBytes() ? wifi_->fileBytes() : 1)),
                     (unsigned)(wifi_->rate()/1024));
            wifiCol = COL_GREEN;
            break;
        case WifiUploader::Phase::Disconnecting:
            snprintf(wifiBuf, sizeof(wifiBuf), "Wi-Fi: cleanup...");
            wifiCol = COL_DIM;
            break;
        default: {
            // v2.3: when the last cycle ended on the battery gate, say so
            // explicitly. A bare "Next sync: 42s" looked like a stuck uploader;
            // the gate is an intentional pause and the reason is now on screen.
            if (wifi_->lastSkipReason() == wgate::SkipBattery &&
                wifi_->lastSkipVbatMv() > 0) {
                snprintf(wifiBuf, sizeof(wifiBuf), "Wi-Fi: batt low %.2fV",
                         (double)(wifi_->lastSkipVbatMv() / 1000.0f));
                wifiCol = COL_AMBER;
                break;
            }
            if (!known || wifi_->deferredCount() || ph == WifiUploader::Phase::Backoff) {
                if (!known) snprintf(wifiBuf, sizeof(wifiBuf), "Store: %s", wifi_->result());
                else if (wifi_->deferredCount()) snprintf(wifiBuf, sizeof(wifiBuf), "Kept %u: retry later", (unsigned)wifi_->deferredCount());
                else snprintf(wifiBuf, sizeof(wifiBuf), "Retry %s %d", wifi_->result(), wifi_->lastHttpStatus());
                wifiCol = COL_AMBER;
                break;
            }
            // Idle -> show countdown.
            const uint32_t next = wifi_->nextAttemptMs();
            const uint32_t now  = millis();
            const bool inBackoff = (ph == WifiUploader::Phase::Backoff);
            if ((int32_t)(next - now) > 0) {
                uint32_t remainMs = next - now;
                uint32_t remainS  = (remainMs + 999) / 1000;
                const char* prefix = inBackoff ? "Retry" : "Next sync";
                if (remainS >= 60) {
                    snprintf(wifiBuf, sizeof(wifiBuf), "%s: %um %02us",
                             prefix, (unsigned)(remainS / 60), (unsigned)(remainS % 60));
                } else {
                    snprintf(wifiBuf, sizeof(wifiBuf), "%s: %us", prefix, (unsigned)remainS);
                }
                wifiCol = inBackoff ? COL_AMBER : COL_GREEN;
            } else {
                snprintf(wifiBuf, sizeof(wifiBuf), inBackoff ? "Retrying..." : "Next sync: soon");
                wifiCol = COL_GREEN;
            }
            break;
        }
        }
    }
    field(36, 4, 64, 156, 8, wifiBuf, wifiCol, COL_BG, 1);
    // Hold-to-sync hint.
    // v2.3: while the battery gate is closed a poke cannot do anything, so the
    // hint changes to the action that actually unblocks the uploader.
    if (wifi_ && wifi_->enabled()) {
        const bool gated = (wifi_->lastSkipReason() == wgate::SkipBattery);
        const bool retry = wifi_->consecutiveFailures() && !wifi_->busy();
        if (retry) snprintf(buf, sizeof(buf), "%s %d | Hold:sync",
                            wifi_->result(), wifi_->lastHttpStatus());
        field(37, 4, 72, 156, 8,
              gated ? "Charge pack to sync" : retry ? buf : "Hold: sync now",
              gated || retry ? COL_AMBER : COL_DIM, COL_BG, 1);
    } else {
        field(37, 4, 72, 156, 8, "", COL_DIM, COL_BG, 1);
    }
}

// ---------------------------------------------------------------------------
// DOSE screen (160 x 68 below header)
//
// Pixel layout — all measurements from top-left of the 160x80 panel.
// Header occupies y=0..11.  Body starts at y=12.
//
//  y=14  "TOTAL DOSE"          DIM  size-1  x=4   w=78   (left label)
//  y=14  "since reset"         DIM  size-1  x=94  w=62   (right context)
//  y=24  5-char value          GREEN size-3  x=4   w=90   (24 px tall: y=24..47)
//  y=32  unit "uSv"/"mSv"      DIM  size-1  x=96  w=30   (vertically centred)
//  y=50  separator line        DIM  1px     x=4..155
//  y=56  "Rate: X.XXX uSv/h"   FG   size-1  x=4   w=156
//  y=68  "Hold: reset dose"    DIM  size-1  x=4   w=156
//
// Hold=long-press emits ACTION_RESET_DOSE, handled in main.cpp.
void Ui::renderDose() {
    // Static labels ---------------------------------------------------------
    field(10, 4,  14, 78, 8, "TOTAL DOSE",   COL_DIM,   COL_BG, 1);
    field(11, 94, 14, 62, 8, "since reset",  COL_DIM,   COL_BG, 1);

    // Big accumulated dose value (auto-scales µSv → mSv at 1 000 µSv) -------
    // The scaling threshold and the decimals ladder are blogic:: helpers so the
    // native suite can pin the 5-char field behaviour without a panel.
    char val[10];
    char unit[5];
    const float dose = tripDoseMicroSv_;
    if (!blogic::useMillisievert(dose)) {
        snprintf(val, sizeof(val), "%5.*f", blogic::mantissaDecimals(dose), (double)dose);
        snprintf(unit, sizeof(unit), "uSv");
    } else {
        const float mSv = dose / 1000.0f;
        snprintf(val, sizeof(val), "%5.*f", blogic::mantissaDecimals(mSv), (double)mSv);
        snprintf(unit, sizeof(unit), "mSv");
    }
    field(12, 4,  24, 90, 24, val,  COL_GREEN, COL_BG, 3);
    field(13, 96, 32, 30,  8, unit, COL_DIM,   COL_BG, 1);

    // Separator line
    {
        tft.drawFastHLine(4, 50, 152, COL_DIM);
    }

    // Current instantaneous rate for context --------------------------------
    char rateBuf[28];
    if (lastReading_.valid) {
        snprintf(rateBuf, sizeof(rateBuf), "Rate: %6.3f uSv/h",
                 lastReading_.uSvPerHour);
        field(14, 4, 56, 156, 8, rateBuf, COL_FG, COL_BG, 1);
    } else {
        field(14, 4, 56, 156, 8, "Rate: ---", COL_DIM, COL_BG, 1);
    }

    // Footer hint -----------------------------------------------------------
    field(15, 4, 68, 156, 8, "Hold: reset dose", COL_DIM, COL_BG, 1);
}

// ---------------------------------------------------------------------------
// PICKER screen: list of nearby BLE devices found during scan.
// RadiaCode 110 sometimes advertises with no name, so we list ALL nearby
// advertisers sorted by signal strength. Likely RadiaCode matches (name or
// service UUID) are prefixed with '*' in green.
void Ui::renderPicker() {
    tft.fillRect(0, HEADER_H, cfg::TFT_W, cfg::TFT_H - HEADER_H, COL_BG);

    if (pickList_.empty()) {
        tft.setTextSize(1);
        tft.setTextColor(COL_AMBER, COL_BG);
        tft.setCursor(4, 16); tft.print("Scanning...");
        tft.setTextColor(COL_DIM, COL_BG);
        tft.setCursor(4, 30); tft.print("no devices yet");
        tft.setCursor(4, 46); tft.print("long press = cancel");
        return;
    }

    // Build sorted view (descending RSSI, likely matches first within tie).
    auto& order = pickerOrder_;
    order.resize(pickList_.size());
    for (size_t i = 0; i < pickList_.size(); ++i) order[i] = (int)i;
    std::sort(order.begin(), order.end(), [&](int a, int b){
        const auto& ra = pickList_[a];
        const auto& rb = pickList_[b];
        if (ra.likelyMatch != rb.likelyMatch) return ra.likelyMatch && !rb.likelyMatch;
        return ra.rssi > rb.rssi;
    });

    const int rowH = 12;
    const int total = (int)pickList_.size() + 1;       // +1 for Cancel
    const int show = total < 5 ? total : 5;

    char line[40];
    const int first = blogic::pickerStart(pickerCursor_, show);
    for (int row = first; row < first + show; ++row) {
        const int y = HEADER_H + 1 + (row - first) * rowH;
        const bool selected = (row == pickerCursor_);
        const uint16_t bg = selected ? COL_PICK : COL_BG;
        tft.fillRect(0, y, cfg::TFT_W, rowH, bg);
        tft.setTextSize(1);

        if (row < (int)pickList_.size()) {
            const auto& r = pickList_[order[row]];
            // Label: name if present; if it's a likely RadiaCode without a
            // resolved name, show "RadiaCode?" so the user knows to pick it.
            // Otherwise fall back to last 3 octets of the MAC.
            char label[20];
            if (!r.name.empty()) {
                snprintf(label, sizeof(label), "%-16.16s", r.name.c_str());
            } else if (r.likelyMatch) {
                snprintf(label, sizeof(label), "%-16.16s", "RadiaCode?");
            } else {
                std::string a = r.address;
                std::string tail = a.length() >= 8
                    ? a.substr(a.length() - 8) : a;     // "xx:xx:xx"
                char tmp[20];
                snprintf(tmp, sizeof(tmp), "?%s", tail.c_str());
                snprintf(label, sizeof(label), "%-16.16s", tmp);
            }
            const uint16_t fg = r.likelyMatch ? COL_GREEN : COL_FG;
            const char marker = r.likelyMatch ? '*' : (selected ? '>' : ' ');
            snprintf(line, sizeof(line), "%c%s", marker, label);
            tft.setTextColor(fg, bg);
            tft.setCursor(2, y + 2); tft.print(line);
            // RSSI right-aligned
            char rs[8]; snprintf(rs, sizeof(rs), "%4d", r.rssi);
            tft.setTextColor(COL_FG, bg);
            tft.setCursor(cfg::TFT_W - 26, y + 2); tft.print(rs);
        } else {
            snprintf(line, sizeof(line), "%c [Cancel]",
                     selected ? '>' : ' ');
            tft.setTextColor(COL_FG, bg);
            tft.setCursor(2, y + 2); tft.print(line);
        }
    }
}
