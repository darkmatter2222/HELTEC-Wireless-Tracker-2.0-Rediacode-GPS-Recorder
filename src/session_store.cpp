#include "session_store.h"
#include "config.h"
#include "session_paths.h"
#include "gps_epoch.h"
#include "disk_gate.h"
#include "store_gate.h"

#include <LittleFS.h>
#include "event_log.h"
#include <SD.h>
#include <SD_MMC.h>
#include <SdFat.h>
#include <SPI.h>
#include <algorithm>
#include <time.h>

namespace {
// Dedicated SPI bus for the SD card. On ESP32-S3 the FSPI controller (SPI2)
// has IOMUX fast paths for low-numbered GPIOs (we're on 4-7), and tends to
// be more reliable for SD-over-SPI than the GPIO-matrix-only HSPI (SPI3).
// The TFT, when present, lives on GPIOs 38-42, so buses don't collide.
SPIClass gSdSpi(FSPI);

// SdFat instance for the diagnostic preflight. Templated on FAT16/32/exFAT
// so it handles modern SDHC/SDXC cards.
SdFs gSdFat;

// Send the SD-spec power-up sequence: with CS held HIGH, clock at least 74
// cycles so the card transitions from native-mode into SPI-mode. Many cheap
// cards don't latch onto SPI mode reliably without this. We bit-bang it
// since the SPI peripheral hasn't been configured for transactions yet.
void sdBitBangWakeup(uint8_t sckPin, uint8_t mosiPin, uint8_t csPin) {
    pinMode(sckPin,  OUTPUT);
    pinMode(mosiPin, OUTPUT);
    pinMode(csPin,   OUTPUT);
    digitalWrite(csPin,  HIGH);
    digitalWrite(mosiPin, HIGH);
    digitalWrite(sckPin,  LOW);
    delayMicroseconds(2000);  // Vdd ramp settle
    // 100 cycles, well over the 74 required.
    for (int i = 0; i < 100; ++i) {
        digitalWrite(sckPin, HIGH);
        delayMicroseconds(2);
        digitalWrite(sckPin, LOW);
        delayMicroseconds(2);
    }
    digitalWrite(csPin,  HIGH);
    digitalWrite(mosiPin, HIGH);
}
String makeSessionId() {
    // Legacy helper kept only because some old callers may reference it.
    // In the always-on v0.4.0+ model day-file naming is canonical and the
    // public API never generates synthetic boot ids.
    char buf[24];
    snprintf(buf, sizeof(buf), "boot_%lu", (unsigned long)millis());
    return String(buf);
}

String pathFor(const String& id) {
    // Bare id like "2026-05-11" -> /sessions/2026-05-11.csv
    // Id with embedded ".up" (rotated pending-upload) -> /sessions/<id>.csv
    return String(cfg::SESSIONS_DIR) + "/" + id + ".csv";
}

// The filename grammar lives in session_paths.h (namespace spath) so the host
// suite compiles the same pair of directions the device uses. These wrappers
// only adapt to Arduino Strings.
String pendingFilename(const String& dayId, uint32_t bootMs) {
    char buf[40];
    spath::pendingName(buf, sizeof(buf), dayId.c_str(), bootMs);
    return String(buf);
}

String stripCsvSuffix(const String& fname) {
    if (fname.endsWith(".csv")) return fname.substring(0, fname.length() - 4);
    return fname;
}

String fileBaseName(const String& path) {
    int slash = path.lastIndexOf('/');
    return (slash >= 0) ? path.substring(slash + 1) : path;
}

bool isPendingFilename(const String& name) {
    // matches "<day>.<digits>.up.csv"
    return spath::isPendingName(name.c_str());
}

bool isDayFilename(const String& name) {
    // matches "<day>.csv" only (no .up.). Note ".up.csv" also ends with ".csv"
    // so we explicitly exclude pending-upload files here.
    return spath::isDayName(name.c_str());
}

String dayIdFromFilename(const String& name) {
    // "<day>.csv"                 -> <day>
    // "<day>.<bootMs>.up.csv"     -> <day>
    char buf[24];
    if (!spath::dayIdFromName(buf, sizeof(buf), name.c_str())) return String();
    return String(buf);
}

// LittleFS volume sanity gate. total == 0 means the mount produced a
// zero-block volume; used > total is impossible for a coherent FS.
bool lfsGeometryOk(size_t total, size_t used) {
    return total != 0 && used <= total;
}
} // namespace

bool SessionStore::begin() {
    fs_ = nullptr;
    backend_ = Backend::None;
    cardSizeMb_ = 0;
    if (!mutex_) mutex_ = xSemaphoreCreateRecursiveMutex();
    if (!mutex_) { backend_ = Backend::Failed; return false; }

    // ---- Try SD first ------------------------------------------------------
    if (cfg::SD_ENABLED) {
        // ===== Preflight: SdFat (greiman) ===================================
        // SdFat ships its own SPI driver that bypasses ESP-IDF's sd_diskio
        // entirely. The stock arduino-esp32 SD driver has a long history of
        // 'no token received' regressions (see espressif/arduino-esp32#6081
        // and schreibfaul1/ESP32-audioI2S#245). On real-world testing both
        // SD and SD_MMC fail on cards that SdFat handles fine, even with
        // identical wiring and good 5V power. So SdFat is now the primary
        // backend - if it mounts we adopt it directly and skip the broken
        // stock drivers entirely.
        Serial.printf("[SD] trying SdFat on SCK=%u MISO=%u MOSI=%u CS=%u\n",
                      cfg::SD_SCK_PIN, cfg::SD_MISO_PIN, cfg::SD_MOSI_PIN,
                      cfg::SD_CS_PIN);
        pinMode(cfg::SD_MISO_PIN, INPUT_PULLUP);
        sdBitBangWakeup(cfg::SD_SCK_PIN, cfg::SD_MOSI_PIN, cfg::SD_CS_PIN);
        gSdSpi.begin(cfg::SD_SCK_PIN, cfg::SD_MISO_PIN, cfg::SD_MOSI_PIN, cfg::SD_CS_PIN);
        pinMode(cfg::SD_CS_PIN, OUTPUT);
        digitalWrite(cfg::SD_CS_PIN, HIGH);
        delay(50);
        // Try a few clocks. SdFat takes &gSdSpi so it shares our bus.
        // Once mounted we leave it at the mount clock; session writes are
        // tiny so there's nothing to gain from a faster bus.
        const uint32_t kSdFatClocks[] = { SD_SCK_MHZ(8), SD_SCK_MHZ(4),
                                          SD_SCK_MHZ(1), SD_SCK_HZ(400000) };
        // On battery cold-boot the HW-125 LDO sometimes needs more than 50ms
        // to ramp before the card responds. Retry the entire clock sweep a
        // few times with a short gap so we don't give up too early.
        for (uint8_t attempt = 0; attempt < cfg::SD_INIT_RETRIES; ++attempt) {
            if (attempt > 0) {
                Serial.printf("[SdFat] retry %u/%u after %ums\n",
                              (unsigned)attempt,
                              (unsigned)(cfg::SD_INIT_RETRIES - 1),
                              (unsigned)cfg::SD_INIT_RETRY_GAP_MS);
                delay(cfg::SD_INIT_RETRY_GAP_MS);
                sdBitBangWakeup(cfg::SD_SCK_PIN, cfg::SD_MOSI_PIN, cfg::SD_CS_PIN);
            }
            for (uint32_t hz : kSdFatClocks) {
                SdSpiConfig spiCfg(cfg::SD_CS_PIN, SHARED_SPI, hz, &gSdSpi);
                if (gSdFat.begin(spiCfg)) {
                    uint64_t cardSizeBytes =
                        (uint64_t)gSdFat.card()->sectorCount() * 512ULL;
                    cardSizeMb_ = cardSizeBytes / (1024ULL * 1024ULL);
                    Serial.printf("[SdFat] mounted at %u Hz attempt=%u: size=%lluMB fatType=%u\n",
                                  (unsigned)hz, (unsigned)attempt,
                                  (unsigned long long)cardSizeMb_,
                                  (unsigned)gSdFat.fatType());
                    sdFatPreflightOk_ = true;
                    backend_ = Backend::SdFat;
                    fs_ = nullptr;  // SdFat doesn't expose fs::FS
                    if (!gSdFat.exists(cfg::SESSIONS_DIR)) {
                        gSdFat.mkdir(cfg::SESSIONS_DIR);
                    }
                    refreshUsedCache_();
                    return true;
                }
                Serial.printf("[SdFat] %u Hz failed: errCode=0x%02X errData=0x%02X (attempt %u)\n",
                              (unsigned)hz, gSdFat.sdErrorCode(), gSdFat.sdErrorData(),
                              (unsigned)attempt);
            }
        }
        Serial.println("[SdFat] mount FAILED across all clocks and retries - "
                       "card not responding on this bus.");

        // ===== Attempt 2: SD_MMC peripheral, 1-bit mode =====================
        // The S3 has a dedicated SDMMC controller that is *not* SPI. It uses
        // a different driver, different DMA path, and different pin signaling
        // than the SD-over-SPI library. Many cards that fail in SPI mode work
        // here because the SDMMC peripheral's clock/timing is more forgiving.
        // 1-bit mode needs only CLK, CMD, D0 -- we map them onto the same
        // physical wires the user already soldered for SPI:
        //   SPI SCK  (GPIO 5) -> MMC CLK
        //   SPI MOSI (GPIO 6) -> MMC CMD
        //   SPI MISO (GPIO 4) -> MMC D0
        // SPI CS    (GPIO 7) is unused by MMC; we tie it HIGH so the card
        // sees a quiet line on that side.
        Serial.printf("[SD] trying SD_MMC 1-bit: CLK=%u CMD=%u D0=%u\n",
                      cfg::SD_SCK_PIN, cfg::SD_MOSI_PIN, cfg::SD_MISO_PIN);
        pinMode(cfg::SD_CS_PIN, OUTPUT);
        digitalWrite(cfg::SD_CS_PIN, HIGH);
        // setPins on ESP32-S3 takes (clk, cmd, d0) for 1-bit mode.
        if (SD_MMC.setPins(cfg::SD_SCK_PIN, cfg::SD_MOSI_PIN, cfg::SD_MISO_PIN)) {
            // mode=true selects 1-bit, format_if_mount_failed=false,
            // max_files=5, frequency=BOARD_MAX_SDMMC_FREQ (auto).
            if (SD_MMC.begin("/sdmmc", true, false, SDMMC_FREQ_DEFAULT, 5)) {
                uint8_t cardType = SD_MMC.cardType();
                const char* typeName = "UNKNOWN";
                switch (cardType) {
                    case CARD_NONE:  typeName = "NONE";  break;
                    case CARD_MMC:   typeName = "MMC";   break;
                    case CARD_SD:    typeName = "SD";    break;
                    case CARD_SDHC:  typeName = "SDHC";  break;
                }
                if (cardType != CARD_NONE) {
                    cardSizeMb_ = SD_MMC.cardSize() / (1024ULL * 1024ULL);
                    Serial.printf("[SD_MMC] mounted: type=%s size=%lluMB\n",
                                  typeName, (unsigned long long)cardSizeMb_);
                    fs_ = &SD_MMC;
                    backend_ = Backend::Sd;
                    if (!SD_MMC.exists(cfg::SESSIONS_DIR)) {
                        SD_MMC.mkdir(cfg::SESSIONS_DIR);
                    }
                    return true;
                }
                Serial.println("[SD_MMC] CARD_NONE after mount, ending");
                SD_MMC.end();
            } else {
                Serial.println("[SD_MMC] begin() failed, falling through to SPI");
            }
        } else {
            Serial.println("[SD_MMC] setPins() failed, falling through to SPI");
        }

        // ===== Attempt 3: SD over SPI =======================================
        Serial.printf("[SD] trying SPI: SCK=%u MISO=%u MOSI=%u CS=%u (init@1MHz)\n",
                      cfg::SD_SCK_PIN, cfg::SD_MISO_PIN, cfg::SD_MOSI_PIN,
                      cfg::SD_CS_PIN);
        // Cheap HW-125 modules + jumper wires often need an explicit pullup
        // on MISO so the line doesn't float when the card hasn't asserted it.
        pinMode(cfg::SD_MISO_PIN, INPUT_PULLUP);
        // Spec-mandated SPI-mode power-up sequence: 74+ clocks with CS HIGH.
        sdBitBangWakeup(cfg::SD_SCK_PIN, cfg::SD_MOSI_PIN, cfg::SD_CS_PIN);
        gSdSpi.begin(cfg::SD_SCK_PIN, cfg::SD_MISO_PIN, cfg::SD_MOSI_PIN, cfg::SD_CS_PIN);
        // Drive CS high before the first transaction so the card sees a clean
        // CS edge on its very first command.
        pinMode(cfg::SD_CS_PIN, OUTPUT);
        digitalWrite(cfg::SD_CS_PIN, HIGH);
        delay(50);  // Let Vdd settle and card finish its internal init.

        // Start at a conservative clock; jumper-wire setups rarely tolerate
        // 20MHz on first contact. We can raise it once mounted if we want.
        // Each attempt requires SD.end() between calls because the FATFS
        // driver caches state from failed mounts. Re-issue the wakeup
        // sequence between attempts to give the card a clean re-init.
        auto tryMount = [&](uint32_t hz, bool formatIfEmpty) {
            SD.end();
            delay(50);
            sdBitBangWakeup(cfg::SD_SCK_PIN, cfg::SD_MOSI_PIN, cfg::SD_CS_PIN);
            gSdSpi.begin(cfg::SD_SCK_PIN, cfg::SD_MISO_PIN, cfg::SD_MOSI_PIN, cfg::SD_CS_PIN);
            return SD.begin(cfg::SD_CS_PIN, gSdSpi, hz, "/sd", 5, formatIfEmpty);
        };
        bool mounted = tryMount(1000000, false);
        if (!mounted) {
            Serial.println("[SD] 1MHz init failed, retrying at 400kHz");
            mounted = tryMount(400000, false);
        }
        if (!mounted) {
            // Card may respond at SPI level but have an unreadable filesystem
            // (unformatted, exFAT on SDXC, corrupted). Preserve existing data.
            Serial.println("[SD] still failed, retrying at 400kHz without formatting");
            mounted = tryMount(400000, false);
        }
        if (!mounted) {
            Serial.println("[SD] retrying at 1MHz without formatting");
            mounted = tryMount(1000000, false);
        }
        if (!mounted) {
            Serial.println("[SD] retrying at 4MHz without formatting");
            mounted = tryMount(4000000, false);
        }
        if (mounted) {
            uint8_t cardType = SD.cardType();
            const char* typeName = "UNKNOWN";
            switch (cardType) {
                case CARD_NONE:  typeName = "NONE";  break;
                case CARD_MMC:   typeName = "MMC";   break;
                case CARD_SD:    typeName = "SD";    break;
                case CARD_SDHC:  typeName = "SDHC";  break;
            }
            cardSizeMb_ = SD.cardSize() / (1024ULL * 1024ULL);
            Serial.printf("[SD] mounted: type=%s size=%lluMB total=%lluMB used=%lluMB\n",
                          typeName, (unsigned long long)cardSizeMb_,
                          (unsigned long long)(SD.totalBytes()  / (1024ULL*1024ULL)),
                          (unsigned long long)(SD.usedBytes()   / (1024ULL*1024ULL)));
            if (cardType == CARD_NONE) {
                Serial.println("[SD] CARD_NONE after mount, falling back to LittleFS");
                SD.end();
                gSdSpi.end();
            } else {
                fs_ = &SD;
                backend_ = Backend::Sd;
                if (!SD.exists(cfg::SESSIONS_DIR)) {
                    SD.mkdir(cfg::SESSIONS_DIR);
                }
                refreshUsedCache_();
                return true;
            }
        } else {
            Serial.println("[SD] mount failed; falling back to LittleFS");
            gSdSpi.end();
        }
    }

    // ---- SD required gate -------------------------------------------------
    // If the user requires SD (default), refuse to silently fall through to
    // the on-chip 1.5MB LittleFS partition. They want a clear failure state
    // they can react to (reboot / reseat the card) rather than logging
    // hours of field data to a tiny internal partition by accident.
    if (cfg::SD_ENABLED && cfg::SD_REQUIRED) {
        Serial.println("[STORE] FATAL: SD_REQUIRED=true and SD did not mount. "
                       "Recording will stay disabled until reboot.");
        backend_ = Backend::Failed;
        fs_ = nullptr;
        return false;
    }

    // ---- Fallback: LittleFS -----------------------------------------------
    // Our partition table labels the LittleFS partition "littlefs" (subtype
    // "spiffs" because LittleFS reuses the SPIFFS subtype on ESP-IDF). The
    // Arduino LittleFS wrapper defaults to label "spiffs" — pass our actual
    // label so the mount succeeds.
    if (!LittleFS.begin(false, "/littlefs", 10, "littlefs") ||
        !lfsGeometryOk(LittleFS.totalBytes(), LittleFS.usedBytes())) {
        backend_ = Backend::Failed;
        log_e("LittleFS unavailable, preserving flash for recovery");
        return false;
    }
    fs_ = &LittleFS;
    backend_ = Backend::LittleFs;
    refreshUsedCache_();
    // Leave room for filesystem metadata. At critical capacity even an
    // event-log write or rename can panic the affected LittleFS version.
    recoveryOnly_ = dgate::freeBytes(totalBytes(), usedCache_) < 65536;
    if (recoveryOnly_) {
        Serial.println("[STORE] RECOVERY ONLY: export over serial before maintenance");
        return true;
    }
    if (!LittleFS.exists(cfg::SESSIONS_DIR) && !LittleFS.mkdir(cfg::SESSIONS_DIR)) {
        backend_ = Backend::Failed;
        fs_ = nullptr;
        return false;
    }
    return true;
}

const char* SessionStore::backendName() const {
    switch (backend_) {
        case Backend::Sd:       return "SD";
        case Backend::SdFat:    return "SdFat";
        case Backend::LittleFs: return "LittleFS";
        case Backend::Failed:   return "FAILED";
        default:                return "none";
    }
}


// =============================================================================
// Locking helper: hold mutex_ for the duration of a scope. Safe to construct
// even before begin() runs (mutex_ may be null) -- becomes a no-op in that
// case so unit tests / cold paths don't crash.
// =============================================================================
namespace {
struct Lock {
    SemaphoreHandle_t s_;
    // v3.0-rc2: `maxAttempts > 1` retries the take with the sgate:: backoff
    // ladder instead of fast-failing on the first busy -- the uploader-path
    // ops (rotate/list/remove/stream) must never mistake a recorder-held lock
    // for an empty queue (the 2026-12 409-storm incident). `busyOut`, when
    // non-null, counts TERMINAL (unrecovered) busy outcomes so the uploader
    // can distinguish "queue empty" from "listing not authoritative".
    // Default maxAttempts=1 keeps every existing call site byte-identical.
    explicit Lock(SemaphoreHandle_t s, uint32_t waitMs = 250,
                  uint32_t maxAttempts = 1, volatile uint32_t* busyOut = nullptr) : s_(s) {
        // v0.6.0: bounded wait (250 ms by default) instead of portMAX_DELAY. If we genuinely
        // deadlock, the task watchdog will reboot us cleanly in <30 s --
        // better than blocking forever. The warning log makes any real
        // contention visible.
        uint32_t attempts = 0;
        bool held = false;
        const bool hadMutex = (s_ != nullptr);
        if (hadMutex) {
            for (;;) {
                if (xSemaphoreTakeRecursive(s_, pdMS_TO_TICKS(waitMs)) == pdTRUE) {
                    held = true;
                    break;
                }
                ++attempts;
                if (!sgate::shouldRetryLock(attempts, maxAttempts)) break;
                const uint32_t d = sgate::lockRetryDelayMs(attempts);
                log_w("SessionStore::Lock: busy, retry %u/%u in %u ms",
                      (unsigned)attempts, (unsigned)maxAttempts, (unsigned)d);
                vTaskDelay(pdMS_TO_TICKS(d));
            }
        }
        if (hadMutex && !held) {
            if (waitMs) log_w("SessionStore::Lock: busy, refusing unlocked operation");
            if (busyOut) ++(*busyOut);
            s_ = nullptr;  // skip Give in dtor
        }
    }
    explicit operator bool() const { return s_ != nullptr; }
    ~Lock() { if (s_) xSemaphoreGiveRecursive(s_); }
    Lock(const Lock&) = delete;
    Lock& operator=(const Lock&) = delete;
};
} // namespace

// =============================================================================
// Public: day-id derivation (local Eastern time)
// =============================================================================
String SessionStore::dayIdFromEpochMs(uint64_t epochMs) {
    constexpr uint64_t MIN_VALID_TS_MS = gepoch::MIN_VALID_TS_MS;
    if (epochMs < MIN_VALID_TS_MS) return String();
    time_t t = (time_t)(epochMs / 1000ULL);
    struct tm tmv;
    // localtime_r honours the TZ env var set in setup() to cfg::LOCAL_TZ
    // ("EST5EDT,M3.2.0,M11.1.0"). On ESP32 newlib supports the POSIX TZ
    // string fully including the DST start/end rules so this is correct
    // year-round without any NTP roundtrip.
    localtime_r(&t, &tmv);
    char buf[16];
    snprintf(buf, sizeof(buf), "%04d-%02d-%02d",
             tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday);
    return String(buf);
}

// =============================================================================
// Internal helpers (called with mutex_ held)
// =============================================================================

// Create or reopen <dayId>.csv and recompute sampleCount_. Returns true if
// the file is ready for appending.
bool SessionStore::openDayFile_(const String& dayId) {
    activeId_   = dayId;
    sampleCount_ = 0;
    String path = pathFor(dayId);

    if (backend_ == Backend::SdFat) {
        bool existed = gSdFat.exists(path.c_str());
        FsFile f = gSdFat.open(path.c_str(),
                               existed ? (O_RDWR | O_APPEND) : (O_WRONLY | O_CREAT | O_TRUNC));
        if (!f) {
            log_e("openDayFile_: open failed for %s", path.c_str());
            activeId_ = "";
            recording_ = false;
            return false;
        }
        if (!existed) {
            f.println("timestampMs,uSvPerHour,cps,latitude,longitude,deviceId,speedKph,bearingDeg,altitudeM,hdop,event,accuracyM");
        }
        f.close();
        if (existed) {
            FsFile data = gSdFat.open(path.c_str(), O_RDONLY);
            if (data) {
                uint8_t buf[256];
                int n;
                while ((n = data.read(buf, sizeof(buf))) > 0) {
                    for (int i = 0; i < n; ++i) if (buf[i] == '\n') ++sampleCount_;
                }
                if (sampleCount_ > 0) --sampleCount_;
                data.close();
            }
        }
        recording_ = true;
        Serial.printf("[REC] open day file: %s existed=%d samples=%u\n",
                      dayId.c_str(), (int)existed, (unsigned)sampleCount_);
        return true;
    }

    if (!fs_) { activeId_ = ""; recording_ = false; return false; }
    bool existed = fs_->exists(path);
    File f = fs_->open(path, existed ? "a" : "w", true);
    if (!f) {
        log_e("openDayFile_: open failed for %s", path.c_str());
        activeId_ = "";
        recording_ = false;
        return false;
    }
    if (!existed) {
        f.println(F("timestampMs,uSvPerHour,cps,latitude,longitude,deviceId,speedKph,bearingDeg,altitudeM,hdop,event,accuracyM"));
    }
    f.close();
    if (existed) {
        // Pre-count rows so the UI sample counter reflects pre-existing data.
        File data = fs_->open(path, "r");
        if (data) {
            uint8_t buf[256];
            size_t n;
            while ((n = data.read(buf, sizeof(buf))) > 0) {
                for (size_t i = 0; i < n; ++i) if (buf[i] == '\n') ++sampleCount_;
            }
            if (sampleCount_ > 0) --sampleCount_;
            data.close();
        }
    }
    recording_ = true;
    Serial.printf("[REC] open day file: %s existed=%d samples=%u backend=%s\n",
                  dayId.c_str(), (int)existed, (unsigned)sampleCount_, backendName());
    return true;
}

// Rename the currently-open <activeId>.csv to <activeId>.<millis>.up.csv.
// Resets recording_ / activeId_ / sampleCount_. Returns true if a rename
// actually happened.
bool SessionStore::rotateActiveToPending_() {
    if (!recording_ || !activeId_.length()) return false;
    String oldName = activeId_ + ".csv";
    uint32_t seq = millis();
    String newName = pendingFilename(activeId_, seq++);
    String oldPath = String(cfg::SESSIONS_DIR) + "/" + oldName;
    String newPath = String(cfg::SESSIONS_DIR) + "/" + newName;
    while (backend_ == Backend::SdFat ? gSdFat.exists(newPath.c_str()) : fs_->exists(newPath)) {
        newName = pendingFilename(activeId_, seq++);
        newPath = String(cfg::SESSIONS_DIR) + "/" + newName;
    }

    bool ok = false;
    if (backend_ == Backend::SdFat) {
        ok = gSdFat.rename(oldPath.c_str(), newPath.c_str());
    } else if (fs_) {
        ok = fs_->rename(oldPath, newPath);
    }
    if (ok) {
        Serial.printf("[REC] rotate: %s -> %s (samples=%u)\n",
                      oldName.c_str(), newName.c_str(), (unsigned)sampleCount_);
    } else {
        Serial.printf("[REC] rotate FAILED: %s -> %s\n",
                      oldPath.c_str(), newPath.c_str());
    }
    if (!ok) return false;
    recording_ = false;
    activeId_ = "";
    sampleCount_ = 0;
    refreshUsedCache_();
    return true;
}

// Rename any non-today <day>.csv files to pending-upload state. Useful at
// boot after a power-cycle and at every upload cycle to make sure stale
// daily files don't accumulate. Returns count of files rotated.
uint32_t SessionStore::rotateStaleDayFiles_() {
    // "today" is computed from current best-known epoch ms. If we haven't
    // acquired UTC yet, todayId is empty and EVERY day file is considered
    // stale, which is the correct behaviour: we'd rather upload pre-reboot
    // data eagerly than risk overwriting it once UTC arrives.
    String todayId;
    {
        time_t now = time(nullptr);
        if (now > 1700000000) {
            todayId = dayIdFromEpochMs((uint64_t)now * 1000ULL);
        }
    }

    std::vector<String> toRotate;
    if (backend_ == Backend::SdFat) {
        FsFile dir = gSdFat.open(cfg::SESSIONS_DIR, O_RDONLY);
        if (!dir || !dir.isDir()) return 0;
        FsFile child;
        while (child.openNext(&dir, O_RDONLY)) {
            if (!child.isDir()) {
                char nameBuf[64];
                child.getName(nameBuf, sizeof(nameBuf));
                String name(nameBuf);
                if (isDayFilename(name)) {
                    String dayId = dayIdFromFilename(name);
                    if (spath::pendingCandidate(dayId.c_str(), todayId.c_str())) {
                        toRotate.push_back(name);
                    }
                }
            }
            child.close();
        }
    } else if (fs_) {
        File dir = fs_->open(cfg::SESSIONS_DIR);
        if (!dir || !dir.isDirectory()) return 0;
        File f = dir.openNextFile();
        while (f) {
            if (!f.isDirectory()) {
                String name = fileBaseName(String(f.name()));
                if (isDayFilename(name)) {
                    String dayId = dayIdFromFilename(name);
                    if (spath::pendingCandidate(dayId.c_str(), todayId.c_str())) {
                        toRotate.push_back(name);
                    }
                }
            }
            f = dir.openNextFile();
        }
    }

    uint32_t rotated = 0;
    uint32_t seq = millis();
    for (const auto& name : toRotate) {
        String dayId = dayIdFromFilename(name);
        String newName = pendingFilename(dayId, seq++);
        String oldPath = String(cfg::SESSIONS_DIR) + "/" + name;
        String newPath = String(cfg::SESSIONS_DIR) + "/" + newName;
        while (backend_ == Backend::SdFat ? gSdFat.exists(newPath.c_str()) : fs_->exists(newPath)) {
            newName = pendingFilename(dayId, seq++);
            newPath = String(cfg::SESSIONS_DIR) + "/" + newName;
        }
        bool ok;
        if (backend_ == Backend::SdFat) {
            ok = gSdFat.rename(oldPath.c_str(), newPath.c_str());
        } else {
            ok = fs_->rename(oldPath, newPath);
        }
        if (ok) {
            Serial.printf("[REC] rotate stale: %s -> %s\n",
                          name.c_str(), newName.c_str());
            ++rotated;
        }
    }
    return rotated;
}

// =============================================================================
// Public: resume + append + rotate
// =============================================================================

bool SessionStore::resumeIfActive() {
    if (!hasUsableBackend()) return false;
    Lock lk(mutex_);
    if (!lk || recoveryOnly_) return false;

    // No legacy /active.txt marker any more -- day file naming is canonical.
    // If today's day file exists we reopen it; any other stale day files
    // get rotated to pending-upload state so the next upload cycle picks
    // them up.
    rotateStaleDayFiles_();

    // Best effort: only open today's file if we already know today's date.
    // First append() will (re-)open it once GPS UTC anchors otherwise.
    time_t now = time(nullptr);
    if (now > 1700000000) {
        String today = dayIdFromEpochMs((uint64_t)now * 1000ULL);
        if (today.length() == 10) {
            String path = pathFor(today);
            bool exists = (backend_ == Backend::SdFat) ? gSdFat.exists(path.c_str())
                                                       : (fs_ && fs_->exists(path));
            if (exists) {
                openDayFile_(today);
                return true;
            }
        }
    }
    return false;
}

// Single writer. Each rejection site reports the first failure and then
// powers of two to bound flash wear during long storage outages.
#define STORE_REJECT() do { \
    static uint32_t failures = 0; \
    ++failures; \
    if ((failures & (failures-1)) == 0) \
        TRACK_EVENT("STORE_REJECT", "siteCount=%u", (unsigned)failures); \
} while (0)

void SessionStore::append(uint32_t /*tsLow*/, uint64_t timestampMsFull,
                          float uSvPerHour, float cps,
                          bool hasGps, double lat, double lng,
                          const String& deviceId,
                          float speedKph, float bearingDeg,
                          float altitudeM, float hdop, float accuracyM) {
    if (!hasUsableBackend()) { STORE_REJECT(); return; }

    // ---- Always-on contract gates ----------------------------------------
    // No GPS fix => sample is discarded entirely. The device's purpose is
    // geo-tagged radiation logging; rows without coordinates have no value
    // and would pad the database with noise.
    if (!hasGps) {
        static uint32_t skippedNoGps = 0;
        if ((++skippedNoGps % 60) == 1) {
            Serial.printf("[REC] skip: no GPS fix (skipped=%u)\n",
                          (unsigned)skippedNoGps);
        }
        STORE_REJECT(); return;
    }
    constexpr uint64_t MIN_VALID_TS_MS = gepoch::MIN_VALID_TS_MS;
    if (timestampMsFull < MIN_VALID_TS_MS) { STORE_REJECT(); return; }

    String day = dayIdFromEpochMs(timestampMsFull);
    if (day.length() != 10) { STORE_REJECT(); return; }

    Lock lk(mutex_);
    if (!lk || recoveryOnly_) { STORE_REJECT(); return; }
    event_log::markPhase("ST_APPEND");

    if ((lifetimeSamples_ & 63u) == 0) refreshUsedCache_();
    // ---- Disk-reserve gate (v2.4) ---------------------------------------
    // Drop the row BEFORE opening the day file: on a near-full volume the
    // open is itself a metadata commit, and that is the operation that
    // ENOSPC-panics (2026-11-23 incident). The estimate is the worst-case
    // row size (conservative: triggers a hair early, never late) and the
    // usage figure is the O(1) cache -- a live usedBytes() query walks every
    // file's CTZ metadata, which is too heavy at 1 Hz.
    if (!dgate::appendAllowed(totalBytes(), usedCache_,
                              cfg::MAX_LINE_BYTES, cfg::DISK_RESERVE_PCT)) {
        ++droppedByDisk_;
        if ((droppedByDisk_ % 60) == 1) {
            Serial.printf("[REC] skip: disk reserve (dropped=%u used=%u%% "
                          "reserve=%d%%)\n",
                          (unsigned)droppedByDisk_, (unsigned)percentUsed(),
                          cfg::DISK_RESERVE_PCT);
        }
        STORE_REJECT(); return;
    }

    // ---- Auto-rotate on day rollover / first sample ---------------------
    // Both decisions are spath:: helpers (session_paths.h) so the native suite
    // pins the "no UTC yet" and "boundary crossed" branches.
    const bool needOpen   = !recording_ ||
                            spath::shouldOpenDay(activeId_.c_str(), day.c_str());
    const bool needRotate = recording_ &&
                            spath::shouldRotateDay(activeId_.c_str(), day.c_str());
    if (needOpen) {
        if (needRotate) {
            // Day boundary crossed mid-trip. Rotate previous day's file
            // immediately so the uploader can post it without waiting.
            event_log::markPhase("ST_ROTATE_DAY");
            if (!rotateActiveToPending_()) { STORE_REJECT(); return; }
        }
        event_log::markPhase("ST_OPEN_DAY");
        if (!openDayFile_(day)) {
            event_log::markPhase("ST_OPEN_FAIL");
            STORE_REJECT(); return;
        }
    }

    // ---- Format the CSV row ---------------------------------------------
    char spd[12] = "", brg[12] = "", alt[12] = "", hdp[12] = "", acc[12] = "";
    if (speedKph   >= 0.f)     snprintf(spd, sizeof(spd), "%.2f", speedKph);
    if (bearingDeg >= 0.f)     snprintf(brg, sizeof(brg), "%.1f", bearingDeg);
    if (altitudeM  > -9000.f)  snprintf(alt, sizeof(alt), "%.1f", altitudeM);
    if (hdop       >= 0.f)     snprintf(hdp, sizeof(hdp), "%.2f", hdop);
    if (accuracyM  >= 0.f)     snprintf(acc, sizeof(acc), "%.2f", accuracyM);

    char line[cfg::MAX_LINE_BYTES];
    // v0.8.0: 12-column schema. Column 11 (`event`) is empty on normal samples;
    // column 12 (`accuracyM`) carries the estimated horizontal accuracy.
    int len = snprintf(line, sizeof(line), "%llu,%.6f,%.3f,%.7f,%.7f,%s,%s,%s,%s,%s,,%s\n",
                       (unsigned long long)timestampMsFull,
                       uSvPerHour, cps, lat, lng, deviceId.c_str(),
                       spd, brg, alt, hdp, acc);
    if (len <= 0 || (size_t)len >= sizeof(line)) { log_e("invalid CSV row length"); STORE_REJECT(); return; }

    String path = pathFor(activeId_);
    if (backend_ == Backend::SdFat) {
        FsFile f = gSdFat.open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND);
        if (!f) { log_w("append: open failed"); STORE_REJECT(); return; }
        if (f.write((const uint8_t*)line, (size_t)len) != (size_t)len) { log_e("short write"); f.close(); STORE_REJECT(); return; }
        f.close();
        usedCache_ += (size_t)len;   // disk-reserve gate (v2.4), O(1) at 1 Hz
        ++sampleCount_;
        ++lifetimeSamples_;
        return;
    }
    if (!fs_) { STORE_REJECT(); return; }
    event_log::markPhase("ST_OPEN_APPEND");
    File f = fs_->open(path, "a");
    if (!f) { log_w("append: open failed"); event_log::markPhase("ST_OPEN_FAIL2"); STORE_REJECT(); return; }
    event_log::markPhase("ST_WRITE");
    size_t written = f.print(line);
    event_log::markPhase("ST_CLOSE");
    f.close();
    event_log::markPhase("ST_DONE");
    if ((int)written < len) {
        Serial.printf("[REC] WRITE ERR: tried %d bytes wrote %u heap=%u\n",
                      len, (unsigned)written, (unsigned)ESP.getFreeHeap());
        STORE_REJECT(); return;
    }
    usedCache_ += (size_t)len;   // disk-reserve gate (v2.4), O(1) at 1 Hz
    ++sampleCount_;
    ++lifetimeSamples_;
    if ((sampleCount_ % 100) == 0) {
        Serial.printf("[REC] %u samples written today=%s heap=%u\n",
                      (unsigned)sampleCount_, activeId_.c_str(),
                      (unsigned)ESP.getFreeHeap());
    }
}

// =============================================================================
// Public: appendEvent (v0.7.0)
// A transition may begin a day file, including after a sync rotation.
// =============================================================================
void SessionStore::appendEvent(uint64_t timestampMsFull,
                               const char* eventTag,
                               const String& deviceId) {
    if (!hasUsableBackend()) { STORE_REJECT(); return; }
    if (!eventTag || !eventTag[0]) { STORE_REJECT(); return; }
    constexpr uint64_t MIN_VALID_TS_MS = gepoch::MIN_VALID_TS_MS;
    if (timestampMsFull < MIN_VALID_TS_MS) { STORE_REJECT(); return; }

    String day = dayIdFromEpochMs(timestampMsFull);
    if (day.length() != 10) { STORE_REJECT(); return; }

    Lock lk(mutex_);
    if (!lk || recoveryOnly_) { STORE_REJECT(); return; }
    // Disk-reserve gate (v2.4), same rationale as append(): on a near-full
    // volume the open below is the commit that would ENOSPC-panic.
    if (!dgate::appendAllowed(totalBytes(), usedCache_,
                              cfg::MAX_LINE_BYTES, cfg::DISK_RESERVE_PCT)) {
        ++droppedByDisk_;
        STORE_REJECT(); return;
    }

    if (recording_ && activeId_ != day && !rotateActiveToPending_()) { STORE_REJECT(); return; }
    if (!recording_ && !openDayFile_(day)) { STORE_REJECT(); return; }
    // Schema: timestamp, uSv, cps, lat, lng, deviceId, speed, bearing, alt,
    // hdop, event, accuracyM. Numerics are 0/empty; deviceId is preserved so
    // the row can be associated with the same tracker. accuracyM trailing
    // field is empty on event rows (no GPS fix at the time of transition).
    char line[cfg::MAX_LINE_BYTES];
    int len = snprintf(line, sizeof(line), "%llu,,,,,%s,,,,,%s,\n",
                       (unsigned long long)timestampMsFull,
                       deviceId.c_str(), eventTag);
    if (len <= 0 || (size_t)len >= sizeof(line)) { log_e("invalid CSV row length"); STORE_REJECT(); return; }

    String path = pathFor(activeId_);
    if (backend_ == Backend::SdFat) {
        FsFile f = gSdFat.open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND);
        if (!f) { log_w("appendEvent: open failed"); STORE_REJECT(); return; }
        if (f.write((const uint8_t*)line, (size_t)len) != (size_t)len) { log_e("short write"); f.close(); STORE_REJECT(); return; }
        f.close();
    } else if (fs_) {
        File f = fs_->open(path, "a");
        if (!f) { log_w("appendEvent: open failed"); STORE_REJECT(); return; }
        if (f.print(line) != (size_t)len) { log_e("short write"); f.close(); STORE_REJECT(); return; }
        f.close();
    } else {
        STORE_REJECT(); return;
    }
    usedCache_ += (size_t)len;   // disk-reserve gate (v2.4)
    ++sampleCount_;
    ++lifetimeSamples_;
    Serial.printf("[EVT] %s ts=%llu day=%s\n",
                  eventTag, (unsigned long long)timestampMsFull, activeId_.c_str());
}
#undef STORE_REJECT

// =============================================================================
// Public: storage stats
// =============================================================================

size_t SessionStore::totalBytes() const {
    if (backend_ == Backend::Sd)       return (size_t)std::min<uint64_t>(SD.totalBytes(),       SIZE_MAX);
    if (backend_ == Backend::SdFat)    return (size_t)std::min<uint64_t>(cardSizeMb_ * 1024ULL * 1024ULL, SIZE_MAX);
    if (backend_ == Backend::LittleFs) return LittleFS.totalBytes();
    return 0;
}

size_t SessionStore::usedBytes() const {
    if (backend_ == Backend::Sd)       return (size_t)std::min<uint64_t>(SD.usedBytes(), SIZE_MAX);
    if (backend_ == Backend::SdFat)    return 0;     // SdFat freeClusterCount() is slow
    if (backend_ == Backend::LittleFs) return LittleFS.usedBytes();
    return 0;
}

int SessionStore::percentUsed() const {
    const size_t t = totalBytes();
    if (!t) return 0;
    return (int)((usedBytes() * 100ULL) / t);
}

void SessionStore::refreshUsedCache_() {
    usedCache_ = usedBytes();
}

// =============================================================================
String SessionStore::activeId() const {
    Lock lk(mutex_, 0); // Display metadata must never stall navigation.
    return lk ? activeId_ : String();
}

int SessionStore::sessionCount() const {
    if (backend_ == Backend::SdFat) {
        FsFile dir = gSdFat.open(cfg::SESSIONS_DIR, O_RDONLY);
        if (!dir || !dir.isDir()) return 0;
        int n = 0;
        FsFile child;
        while (child.openNext(&dir, O_RDONLY)) {
            if (!child.isDir()) ++n;
            child.close();
        }
        return n;
    }
    if (!fs_) return 0;
    File dir = fs_->open(cfg::SESSIONS_DIR);
    if (!dir || !dir.isDirectory()) return 0;
    int n = 0;
    File f = dir.openNextFile();
    while (f) {
        if (!f.isDirectory()) ++n;
        f = dir.openNextFile();
    }
    return n;
}

// =============================================================================
// Public: upload integration
// =============================================================================

uint32_t SessionStore::rotateForUpload() {
    if (!hasUsableBackend()) return 0;
    // v3.0-rc2 uploader-path op: retry the lock with the sgate ladder so a
    // recorder-held mutex is waited out, not mistaken for "nothing to do".
    // The nested listPendingUploads() at the end re-enters this same
    // recursive mutex inside one task -- safe by design.
    Lock lk(mutex_, 250, sgate::LOCK_RETRY_MAX_ATTEMPTS, &lockBusyOps_);
    if (!lk || recoveryOnly_) return 0;
    event_log::markPhase("ST_ROT_FOR_UP");
    if (recording_ && sampleCount_ > 0) {
        if (!rotateActiveToPending_()) return 0;
    }
    rotateStaleDayFiles_();
    event_log::markPhase("ST_ROT_DONE");
    return (uint32_t)listPendingUploads().size();
}

std::vector<SessionStore::PendingUpload> SessionStore::listPendingUploads() const {
    // v3.0-rc2: retry the lock. An empty result here is AMBIGUOUS by design
    // (a busy lock also returns {}); the uploader disambiguates it with the
    // lockBusyOps_ counter, never by guessing.
    Lock lk(mutex_, 250, sgate::LOCK_RETRY_MAX_ATTEMPTS, &lockBusyOps_);
    if (!lk || recoveryOnly_) return {};
    std::vector<PendingUpload> out;
    if (backend_ == Backend::SdFat) {
        FsFile dir = gSdFat.open(cfg::SESSIONS_DIR, O_RDONLY);
        if (!dir || !dir.isDir()) return out;
        FsFile child;
        while (child.openNext(&dir, O_RDONLY)) {
            if (!child.isDir()) {
                char nameBuf[64];
                child.getName(nameBuf, sizeof(nameBuf));
                String name(nameBuf);
                if (isPendingFilename(name)) {
                    PendingUpload p;
                    p.filename  = name;
                    p.sessionId = dayIdFromFilename(name);
                    p.sizeBytes = (size_t)child.size();
                    out.push_back(p);
                }
            }
            child.close();
        }
        return out;
    }
    if (!fs_) return out;
    File dir = fs_->open(cfg::SESSIONS_DIR);
    if (!dir || !dir.isDirectory()) return out;
    File f = dir.openNextFile();
    while (f) {
        if (!f.isDirectory()) {
            String name = fileBaseName(String(f.name()));
            if (isPendingFilename(name)) {
                PendingUpload p;
                p.filename  = name;
                p.sessionId = dayIdFromFilename(name);
                p.sizeBytes = (size_t)f.size();
                out.push_back(p);
            }
        }
        f = dir.openNextFile();
    }
    return out;
}

bool SessionStore::removePendingUpload(const String& filename) {
    // v3.0-rc2 uploader-path op: retry the lock (see listPendingUploads).
    Lock lk(mutex_, 250, sgate::LOCK_RETRY_MAX_ATTEMPTS, &lockBusyOps_);
    if (!lk || recoveryOnly_) return false;
    if (filename.length() == 0 || !hasUsableBackend()) return false;
    if (!isPendingFilename(filename)) return false;
    String path = String(cfg::SESSIONS_DIR) + "/" + filename;
    bool ok = false;
    if (backend_ == Backend::SdFat) {
        ok = gSdFat.remove(path.c_str());
    } else if (fs_) {
        ok = fs_->remove(path);
    }
    if (ok) refreshUsedCache_();   // freed blocks -> disk-reserve gate (v2.4)
    return ok;
}

Stream* SessionStore::openPendingUploadStream(const String& filename, size_t& outSizeBytes, size_t offset) {
    // v3.0-rc2 uploader-path op: retry the lock. The returned stream outlives
    // this lock by design (the upload task reads it chunk-by-chunk).
    Lock lk(mutex_, 250, sgate::LOCK_RETRY_MAX_ATTEMPTS, &lockBusyOps_);
    if (!lk || recoveryOnly_) return nullptr;
    if ((backend_ == Backend::LittleFs || backend_ == Backend::Sd) && fs_) {
        String path = String(cfg::SESSIONS_DIR) + "/" + filename;
        openedStreamFile_ = fs_->open(path, "r");
        if (!openedStreamFile_) {
            log_w("openPendingUploadStream: open failed for %s", filename.c_str());
            return nullptr;
        }
        outSizeBytes = (size_t)openedStreamFile_.size();
        if (offset && !openedStreamFile_.seek(offset)) {
            openedStreamFile_.close();
            return nullptr;
        }
        return &openedStreamFile_;
    }
    return nullptr;
}

void SessionStore::closeSessionStream() {
    if (openedStreamFile_) openedStreamFile_.close();
}

bool SessionStore::readPendingUploadToString(const String& filename, size_t maxBytes, String& out) const {
    if (!hasUsableBackend()) return false;
    String path = String(cfg::SESSIONS_DIR) + "/" + filename;
    if (backend_ == Backend::SdFat) {
        FsFile f = gSdFat.open(path.c_str(), O_RDONLY);
        if (!f) return false;
        size_t sz = (size_t)f.size();
        if (sz > maxBytes) { f.close(); return false; }
        out.reserve(sz);
        uint8_t buf[256];
        int n;
        while ((n = f.read(buf, sizeof(buf))) > 0) {
            for (int i = 0; i < n; ++i) out += (char)buf[i];
        }
        f.close();
        return true;
    }
    if (!fs_) return false;
    File f = fs_->open(path, "r");
    if (!f) return false;
    if (f.size() > maxBytes) { f.close(); return false; }
    out.reserve((size_t)f.size());
    uint8_t buf[256];
    while (f.available()) {
        size_t n = f.read(buf, sizeof(buf));
        for (size_t i = 0; i < n; ++i) out += (char)buf[i];
    }
    f.close();
    return true;
}

// =============================================================================
// Public: diagnostic listing / dumping / wiping
// =============================================================================

std::vector<SessionStore::SessionInfo> SessionStore::listSessions() const {
    std::vector<SessionInfo> out;
    if (backend_ == Backend::SdFat) {
        FsFile dir = gSdFat.open(cfg::SESSIONS_DIR, O_RDONLY);
        if (!dir || !dir.isDir()) return out;
        FsFile child;
        while (child.openNext(&dir, O_RDONLY)) {
            if (!child.isDir()) {
                char nameBuf[64];
                child.getName(nameBuf, sizeof(nameBuf));
                String name(nameBuf);
                if (name.endsWith(".csv")) {
                    SessionInfo info;
                    info.id        = stripCsvSuffix(name);
                    info.sizeBytes = (size_t)child.size();
                    info.samples   = 0;
                    uint8_t buf[256];
                    int n;
                    child.seek(0);
                    while ((n = child.read(buf, sizeof(buf))) > 0) {
                        for (int i = 0; i < n; ++i) if (buf[i] == '\n') ++info.samples;
                    }
                    if (info.samples > 0) --info.samples;
                    out.push_back(info);
                }
            }
            child.close();
        }
        return out;
    }
    if (!fs_) return out;
    File dir = fs_->open(cfg::SESSIONS_DIR);
    if (!dir || !dir.isDirectory()) return out;
    File f = dir.openNextFile();
    while (f) {
        if (!f.isDirectory()) {
            String name = fileBaseName(String(f.name()));
            if (name.endsWith(".csv")) {
                SessionInfo info;
                info.id        = stripCsvSuffix(name);
                info.sizeBytes = f.size();
                info.samples   = 0;
                if (info.id == activeId_) {
                    // Active day file: use in-memory count instead of reading
                    // through the global LittleFS mutex.
                    info.samples = sampleCount_;
                } else {
                    File data = fs_->open(String(cfg::SESSIONS_DIR) + "/" + name, "r");
                    if (data) {
                        uint8_t buf[256];
                        size_t n;
                        while ((n = data.read(buf, sizeof(buf))) > 0) {
                            for (size_t i = 0; i < n; ++i) if (buf[i] == '\n') ++info.samples;
                        }
                        if (info.samples > 0) --info.samples;
                        data.close();
                    }
                }
                out.push_back(info);
            }
        }
        f = dir.openNextFile();
    }
    return out;
}

bool SessionStore::dumpSession(const String& id, Stream& out) const {
    if (!hasUsableBackend()) {
        out.printf("[DUMP-ERR] id=%s reason=no-backend\n", id.c_str());
        return false;
    }
    String path = String(cfg::SESSIONS_DIR) + "/" + id + ".csv";
    if (backend_ == Backend::SdFat) {
        FsFile f = gSdFat.open(path.c_str(), O_RDONLY);
        if (!f) {
            out.printf("[DUMP-ERR] id=%s reason=open-failed\n", id.c_str());
            return false;
        }
        uint32_t bytes = (uint32_t)f.size();
        uint32_t samples = 0;
        {
            FsFile counter = gSdFat.open(path.c_str(), O_RDONLY);
            if (counter) {
                uint8_t cbuf[256];
                int n;
                while ((n = counter.read(cbuf, sizeof(cbuf))) > 0) {
                    for (int i = 0; i < n; ++i) if (cbuf[i] == '\n') ++samples;
                }
                if (samples > 0) --samples;
                counter.close();
            }
        }
        out.printf("[DUMP-BEGIN] id=%s bytes=%u samples=%u\n",
                   id.c_str(), (unsigned)bytes, (unsigned)samples);
        uint8_t buf[256];
        int n;
        while ((n = f.read(buf, sizeof(buf))) > 0) {
            out.write(buf, (size_t)n);
            yield();
        }
        f.close();
        out.print('\n');
        out.printf("[DUMP-END] id=%s\n", id.c_str());
        return true;
    }
    if (!fs_) {
        out.printf("[DUMP-ERR] id=%s reason=no-backend\n", id.c_str());
        return false;
    }
    File f = fs_->open(path, "r");
    if (!f) {
        out.printf("[DUMP-ERR] id=%s reason=open-failed\n", id.c_str());
        return false;
    }
    uint32_t samples = 0;
    File counter = fs_->open(path, "r");
    if (counter) {
        uint8_t cbuf[256];
        size_t cn;
        while ((cn = counter.read(cbuf, sizeof(cbuf))) > 0) {
            for (size_t ci = 0; ci < cn; ++ci) if (cbuf[ci] == '\n') ++samples;
        }
        if (samples > 0) --samples;
        counter.close();
    }
    out.printf("[DUMP-BEGIN] id=%s bytes=%u samples=%u\n",
               id.c_str(), (unsigned)f.size(), (unsigned)samples);
    uint8_t buf[256];
    while (f.available()) {
        size_t n = f.read(buf, sizeof(buf));
        if (n > 0) out.write(buf, n);
        yield();
    }
    f.close();
    out.print('\n');
    out.printf("[DUMP-END] id=%s\n", id.c_str());
    return true;
}

void SessionStore::dumpAll(Stream& out) const {
    auto sessions = listSessions();
    out.printf("[DUMP-ALL-BEGIN] count=%u\n", (unsigned)sessions.size());
    uint32_t ok = 0;
    for (const auto& s : sessions) {
        if (dumpSession(s.id, out)) ++ok;
    }
    out.printf("[DUMP-DONE] ok=%u total=%u\n", (unsigned)ok, (unsigned)sessions.size());
}

uint32_t SessionStore::wipeAll() {
    if (!hasUsableBackend()) return 0;
    Lock lk(mutex_);
    if (!lk || recoveryOnly_) return 0;
    recording_   = false;
    activeId_    = "";
    sampleCount_ = 0;

    if (backend_ == Backend::SdFat) {
        FsFile dir = gSdFat.open(cfg::SESSIONS_DIR, O_RDONLY);
        if (!dir || !dir.isDir()) return 0;
        std::vector<String> paths;
        FsFile child;
        while (child.openNext(&dir, O_RDONLY)) {
            if (!child.isDir()) {
                char nameBuf[64];
                child.getName(nameBuf, sizeof(nameBuf));
                paths.push_back(String(cfg::SESSIONS_DIR) + "/" + String(nameBuf));
            }
            child.close();
        }
        uint32_t removed = 0;
        for (const auto& p : paths) {
            if (gSdFat.remove(p.c_str())) ++removed;
        }
        if (removed) refreshUsedCache_();
        return removed;
    }
    if (!fs_) return 0;
    uint32_t removed = 0;
    File dir = fs_->open(cfg::SESSIONS_DIR);
    if (!dir || !dir.isDirectory()) return 0;
    std::vector<String> paths;
    File f = dir.openNextFile();
    while (f) {
        if (!f.isDirectory()) {
            paths.push_back(String(cfg::SESSIONS_DIR) + "/" + fileBaseName(String(f.name())));
        }
        f = dir.openNextFile();
    }
    for (const auto& p : paths) {
        if (fs_->remove(p)) ++removed;
    }
    if (removed) refreshUsedCache_();
    return removed;
}

bool SessionStore::removeSession(const String& id) {
    Lock lk(mutex_);
    if (!lk || recoveryOnly_) return false;
    if (id.length() == 0 || !hasUsableBackend()) return false;
    if (recording_ && activeId_ == id) return false;
    String path = String(cfg::SESSIONS_DIR) + "/" + id + ".csv";
    bool ok = false;
    if (backend_ == Backend::SdFat) {
        ok = gSdFat.remove(path.c_str());
    } else if (fs_) {
        ok = fs_->remove(path);
    }
    if (ok) refreshUsedCache_();
    return ok;
}

bool SessionStore::readSessionToString(const String& id, size_t maxBytes, String& out) const {
    if (!hasUsableBackend()) return false;
    String path = String(cfg::SESSIONS_DIR) + "/" + id + ".csv";
    if (backend_ == Backend::SdFat) {
        FsFile f = gSdFat.open(path.c_str(), O_RDONLY);
        if (!f) return false;
        size_t sz = (size_t)f.size();
        if (sz > maxBytes) { f.close(); return false; }
        out.reserve(sz);
        uint8_t buf[256];
        int n;
        while ((n = f.read(buf, sizeof(buf))) > 0) {
            for (int i = 0; i < n; ++i) out += (char)buf[i];
        }
        f.close();
        return true;
    }
    if (!fs_) return false;
    File f = fs_->open(path, "r");
    if (!f) return false;
    if (f.size() > maxBytes) { f.close(); return false; }
    out.reserve((size_t)f.size());
    uint8_t buf[256];
    while (f.available()) {
        size_t n = f.read(buf, sizeof(buf));
        for (size_t i = 0; i < n; ++i) out += (char)buf[i];
    }
    f.close();
    return true;
}
