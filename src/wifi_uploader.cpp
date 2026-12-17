#include "wifi_uploader.h"

#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <esp_system.h>
#include <esp_task_wdt.h>
#include <esp_mac.h>
#include <algorithm>

#include "config.h"
#include "event_log.h"
#include "session_store.h"
#include "store_gate.h"
#include "secrets.h"
#include "delivery.h"
#include "tracker_ca.h"
#include <memory>
#include <atomic>
#include <mbedtls/sha256.h>

// Defined in main.cpp: last sampled battery voltage (-1 until first sample).
extern float trackerLastVbat();

namespace {

// Concatenate the chip MAC into a stable id like "esp32-aabbccddeeff".
String chipIdString() {
    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    char buf[32];
    snprintf(buf, sizeof(buf), "esp32-%02x%02x%02x%02x%02x%02x",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    return String(buf);
}

// Returns true if a non-empty SSID + non-empty URL form a complete profile.
static bool hasProfile(const char* ssid, const char* url) {
    return ssid && ssid[0] != '\0' && url && url[0] != '\0';
}

// Returns true if this URL uses HTTPS.
static bool isHttpsUrl(const char* url) {
    // Compare the first 8 characters case-insensitively.
    if (!url) return false;
    const char prefix[] = "https://";
    for (int i = 0; i < 8; ++i) {
        char c = url[i];
        if (c >= 'A' && c <= 'Z') c += 32;  // tolower, no ctype dependency
        if (c != prefix[i]) return false;
    }
    return true;
}

} // namespace


static std::atomic<uint8_t> lastReason{0};
uint8_t WifiUploader::disconnectReason() const { return lastReason.load(); }

void WifiUploader::begin(SessionStore* store) {
    queued_ = store->listPendingUploads().size();
    WiFi.onEvent([](arduino_event_id_t, arduino_event_info_t info) {
        const uint8_t reason = info.wifi_sta_disconnected.reason;
        if (reason != WIFI_REASON_ASSOC_LEAVE) lastReason = reason;
    }, ARDUINO_EVENT_WIFI_STA_DISCONNECTED);
    store_ = store;

    // Feature requires at least one complete profile (SSID + URL pair).
    // Either home, or remote/hotspot, or both.
    const bool hasHome   = hasProfile(secrets::WIFI_SSID,  secrets::INGEST_URL);
    const bool hasRemote = hasProfile(secrets::WIFI_SSID2, secrets::INGEST_URL2);
    if (!hasHome && !hasRemote) {
        enabled_ = false;
        phase_ = (uint8_t)Phase::Disabled;
        Serial.println("[WIFI] disabled (no complete SSID+URL profile in secrets.h)");
        return;
    }
    enabled_ = true;
    phase_ = (uint8_t)Phase::Idle;

    // v0.9.5: Keep WiFi in WIFI_STA permanently for the lifetime of the
    // firmware. Every prior version cycled to WIFI_OFF between upload cycles
    // which, on ESP32-S3 with NimBLE actively connected, races with the BLE
    // radio IRQ during esp_wifi_stop(). That race manifests as either:
    //   - INT_WDT (raw0=8):  IRQ masked >800 ms while mode-change completes
    //   - PANIC  (raw0=12): coex arbiter assert/abort()
    // Both were confirmed in field logs at uptimes from 114 s to 3314 s.
    // Keeping WiFi in STA+disconnected state between uploads is fully
    // compatible with BLE modem-sleep coex (WIFI_PS_MIN_MODEM). The coex
    // arbiter always knows where both radios are and schedules them cleanly.
    WiFi.mode(WIFI_STA);
    // Keep PA current low to avoid brown-outs on battery with BLE coex.
    // v2.3: setTxPower() only works once the driver reports STA_STARTED, and
    // that bit is set ASYNCHRONOUSLY by the WiFi event task when it dequeues
    // ARDUINO_EVENT_WIFI_STA_START (WiFiGeneric.cpp:1043-1045). Calling the
    // setter on the line after mode() logged "Neither AP or STA has been
    // started" and returned false, so the PA silently stayed at the 19.5 dBm
    // default and the brown-out mitigation was never applied. WiFi.status()
    // only leaves WL_NO_SHIELD in that same event handler, so it is a reliable
    // readiness probe. 50 x 10 ms = 500 ms bound; the task isn't spawned yet.
    for (int i = 0; i < 50 && WiFi.status() == WL_NO_SHIELD; ++i) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    // Keep PA current low to avoid brown-outs on battery with BLE coex.
    const bool txSet = WiFi.setTxPower(WIFI_POWER_8_5dBm);
    // v0.4.8: persistent=true so the WiFi driver caches the AP info (BSSID,
    // channel, etc.) in NVS. Subsequent connects can use that cache to skip
    // a full scan. Was false, which forced a full active scan every cycle
    // and contributed to the 12 s timeout being too short.
    WiFi.persistent(true);
    WiFi.setAutoReconnect(false);
    // Start disconnected so the task's first cycle does a clean begin().
    WiFi.disconnect(false, false);

    // Pin the worker to core 0; the Arduino loop runs on core 1, so HTTP
    // POSTs and Wi-Fi connect timeouts can never freeze the UI/button polling.
    BaseType_t ok = xTaskCreatePinnedToCore(
        &WifiUploader::taskTrampoline,
        "wifi_up",
        12288,           // stack: HTTPClient + TLS-free POST is well under this
        this,
        1,              // priority: lower than NimBLE/loop
        &task_,
        0);             // core 0
    if (ok != pdPASS) {
        Serial.println("[WIFI] FATAL: failed to spawn uploader task");
        enabled_ = false;
        task_ = nullptr;
        return;
    }

    Serial.printf("[WIFI] uploader armed; home='%s' remote='%s' interval=%us trackerId=%s\n",
                  hasHome ? "enabled" : "disabled",
                  hasRemote ? "enabled" : "disabled",
                  (unsigned)(secrets::UPLOAD_INTERVAL_MS / 1000),
                  chipIdString().c_str());
    // v2.3: state the two numbers that decide whether an upload can happen at
    // all, so a boot log alone is enough to interpret later skip lines.
    // `tx_applied=0` means the PA stayed at the 19.5 dBm default. `tx_raw` is
    // the driver readback in 0.25 dBm units: 34 == 8.5 dBm, 78 == 19.5 dBm.
    Serial.printf("[WIFI] gate: vbat open>=%.2fV close<=%.2fV | connect budget=%ums/profile | tx_applied=%d tx_raw=%d\n",
                  (double)cfg::VBAT_MIN_FOR_WIFI, (double)cfg::VBAT_GATE_FLOOR,
                  (unsigned)secrets::WIFI_CONNECT_TIMEOUT_MS, (int)txSet,
                  (int)WiFi.getTxPower());
}

void WifiUploader::requestNow() {
    // v2.3: stamp the deadline as "now" so the STORAGE countdown flips to
    // "Next sync: soon" immediately. Previously nextAttempt_ kept the pre-poke
    // value, so the screen kept showing e.g. "Next sync: 3m 12s" while the
    // poked cycle was already running -- which read as "the button does nothing".
    nextAttempt_ = millis();
    if (task_) xTaskNotifyGive(task_);
}

void WifiUploader::taskTrampoline(void* arg) {
    static_cast<WifiUploader*>(arg)->taskLoop();
}

void WifiUploader::taskLoop() {
    // v0.6.0: subscribe this task to the global task watchdog. Pet it once
    // per outer iteration and just before each long-blocking call.
    if (esp_task_wdt_add(NULL) != ESP_OK) Serial.println("[WIFI] WDT subscription failed");
    esp_task_wdt_reset();
    // 5s post-boot grace so BLE/GPS finish coming up before we light Wi-Fi.
    // Was 15s in v0.4.1; reduced in v0.4.7 because reboots happen often
    // enough that the user was waiting 75+s for the first upload attempt
    // after each one.
    vTaskDelay(pdMS_TO_TICKS(5000));
    // Backoff state for repeated connect failures (e.g. when out of Wi-Fi
    // range for hours). Without backoff we churn the radio and PA every
    // 60 s, which on a marginal power supply triggers a brown-out reset.
    for (;;) {
        esp_task_wdt_reset();
        const uint32_t okBefore = uploadedCount_;
        const uint32_t failBefore = failedCount_;
        ++cycle_;
        request_ = 0;
        event_log::markRequest(cycle_, 0);
        runOnce();
        if (failedCount_ > failBefore && uploadedCount_ == okBefore) {
            ++consecutiveFailures_;
            // A service outage must not reboot the recorder or lose RAM queues.
            if (consecutiveFailures_ == cfg::WIFI_FAIL_REBOOT_THRESHOLD)
                TRACK_EVENT("WIFI", "cycle=%u %s", (unsigned)cycle_, "service unavailable, continuing recording");
        } else if (uploadedCount_ > okBefore) {
            consecutiveFailures_ = 0;
        }
        const bool gated = lastSkipReason_ == wgate::SkipBattery;
        const uint32_t mult = consecutiveFailures_ && !gated ? 2 : 1;
        const uint32_t sleepMs = delivery::retryDelay(
            secrets::UPLOAD_INTERVAL_MS, consecutiveFailures_, gated);
        nextAttempt_ = millis() + sleepMs;
        phase_ = (uint8_t)(mult > 1 ? Phase::Backoff : Phase::Idle);
        if (mult > 1) {
            TRACK_EVENT("RETRY", "cycle=%u failures=%u delayMs=%u remoteFirst=%d",
                        (unsigned)cycle_, (unsigned)consecutiveFailures_, (unsigned)sleepMs,
                        (int)preferRemote_);
            Serial.printf("[WIFI] backoff: %u consecutive failures, next attempt in %us\n",
                          (unsigned)consecutiveFailures_, (unsigned)(sleepMs / 1000));
        }
        // Sleep until either the cadence elapses or requestNow() pokes us.
        // v0.6.0: chunk the sleep into <= 20 s slices so the task watchdog
        // (30 s timeout) stays petted during long backoff intervals.
        uint32_t remaining = sleepMs;
        while (remaining > 0) {
            const uint32_t chunk = (remaining > 20000u) ? 20000u : remaining;
            const uint32_t got = ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(chunk));
            esp_task_wdt_reset();
            if (got) break;  // poked by requestNow()
            remaining -= chunk;
        }
    }
}


// One association attempt against one SSID. Uses the whole per-SSID budget
// (secrets::WIFI_CONNECT_TIMEOUT_MS) and reports both the measured duration
// and the driver status code so the caller can log why it failed.
bool WifiUploader::tryConnect(const char* ssid, const char* pass,
                              uint32_t* elapsedMs, int* statusCode) {
    Serial.printf("[WIFI] trying profile (budget %ums)...\n",
                  (unsigned)secrets::WIFI_CONNECT_TIMEOUT_MS);
    const uint32_t start    = millis();
    lastReason = 0;
    WiFi.begin(ssid, pass);
    const uint32_t deadline = start + secrets::WIFI_CONNECT_TIMEOUT_MS;
    while (WiFi.status() != WL_CONNECTED && (int32_t)(deadline - millis()) > 0) {
        esp_task_wdt_reset();   // v0.7.1: pet inside the blocking wait
        vTaskDelay(pdMS_TO_TICKS(200));
    }
    const uint32_t took = millis() - start;
    const int      st   = (int)WiFi.status();
    if (elapsedMs)  *elapsedMs  = took;
    if (statusCode) *statusCode = st;
    ++connectAttempts_;
    lastConnectMs_     = took;
    lastConnectStatus_ = st;
    if (st == (int)WL_CONNECTED) {
        Serial.printf("[WIFI] connected ip=%s rssi=%d dBm in %ums ch=%d\n",
                      WiFi.localIP().toString().c_str(), WiFi.RSSI(),
                      (unsigned)took, WiFi.channel());
        return true;
    }
    // v2.3: decode the driver status. `status=6(DISCONNECTED)` means the
    // supplicant never got past scan/assoc (AP absent or too weak), whereas
    // `4(CONNECT_FAILED)` is a wrong password / refused association. Those two
    // looked identical before and cost a full debug cycle to separate.
    Serial.printf("[WIFI] timeout status=%d(%s) after %ums\n",
                  st, wgate::statusName(st), (unsigned)took);
    // Between SSIDs: stop the current association attempt without cycling
    // the radio stack (that's what triggers INT_WDT on the second attempt).
    WiFi.disconnect(false, false);
    vTaskDelay(pdMS_TO_TICKS(wgate::INTER_SSID_SETTLE_MS));
    return false;
}


bool WifiUploader::connectWifi() {
    // Reset per-cycle state so a stale pointer from a previous cycle is never
    // used if begin() was somehow called twice or in a weird order.
    activeIngestUrl_  = nullptr;
    activeIngestUser_ = nullptr;
    activeIngestPass_ = nullptr;
    activeNet_ = (uint8_t)ActiveNet::None;

    // ------------------------------------------------------------------ //
    // v0.9.5: WiFi stays in WIFI_STA for the entire firmware lifetime (set
    // once in begin()). We only flush the previous association here.
    // No mode() calls at all -- cycling WIFI_OFF<->WIFI_STA while NimBLE
    // has an active connection races with the BLE radio IRQ and causes
    // INT_WDT (raw0=8) or coex-arbiter PANIC (raw0=12). See begin() comment.
    //
    // v0.9.3: do NOT call WiFi.setSleep(false). On ESP32-S3 with NimBLE
    // active, the WiFi driver calls abort() if modem sleep is disabled
    // ("Error! Should enable WiFi modem sleep when both WiFi and Bluetooth
    // are enabled"). The BLE coexistence arbiter requires WIFI_PS_MIN_MODEM.
    // ------------------------------------------------------------------ //
    WiFi.disconnect(false, false);
    vTaskDelay(pdMS_TO_TICKS(wgate::CONNECT_SETTLE_MS));   // brief settle before begin()

    // Prefer the last successful endpoint, starting with home.
    const bool hasHome   = hasProfile(secrets::WIFI_SSID,   secrets::INGEST_URL);
    const bool hasRemote = hasProfile(secrets::WIFI_SSID2,  secrets::INGEST_URL2);
    const int  nProfiles = (hasHome ? 1 : 0) + (hasRemote ? 1 : 0);

    // v2.3: print the arithmetic budget up front. Comparing this number to the
    // observed cycle_start -> connect_fail delta is what identifies a burnt
    // timeout vs. an early success, straight from the persistent log.
    Serial.printf("[WIFI] profiles=%d timeout=%ums worst_case=%ums\n",
                  nProfiles, (unsigned)secrets::WIFI_CONNECT_TIMEOUT_MS,
                  (unsigned)wgate::worstCaseConnectMs(secrets::WIFI_CONNECT_TIMEOUT_MS,
                                                      nProfiles));

    uint32_t elapsed  = 0;
    int      status   = 0;
    for (int i = 0; i < 2; ++i) {
        const bool remote = (i == 0) == preferRemote_;
        if (remote ? !hasRemote : !hasHome) continue;
        Serial.printf("[WIFI] cycle=%u profile=%s\n", (unsigned)cycle_, remote ? "remote" : "home");
        if (!tryConnect(remote ? secrets::WIFI_SSID2 : secrets::WIFI_SSID,
                        remote ? secrets::WIFI_PASSWORD2 : secrets::WIFI_PASSWORD,
                        &elapsed, &status)) {
            TRACK_EVENT("ASSOC", "cycle=%u profile=%s status=%d reason=%u ms=%u",
                        (unsigned)cycle_, remote ? "remote" : "home", status,
                        (unsigned)disconnectReason(), (unsigned)elapsed);
            continue;
        }
        activeIngestUrl_ = remote ? secrets::INGEST_URL2 : secrets::INGEST_URL;
        activeNet_ = (uint8_t)(remote ? ActiveNet::Remote : ActiveNet::Home);
        if (remote && secrets::INGEST_USER && secrets::INGEST_USER[0]) {
            activeIngestUser_ = secrets::INGEST_USER;
            activeIngestPass_ = secrets::INGEST_PASS;
        }
        preferRemote_ = remote;
        char link[80];
        snprintf(link, sizeof(link), "connected net=%s ms=%u rssi=%d channel=%d",
                 remote ? "remote" : "home", (unsigned)elapsed, WiFi.RSSI(), WiFi.channel());
        TRACK_EVENT("WIFI", "cycle=%u %s", (unsigned)cycle_, link);
        Serial.printf("[WIFI] %s ok in %ums net=%s auth=%d\n",
                      remote ? "remote" : "home", (unsigned)elapsed,
                      remote ? "remote" : "home", activeIngestUser_ != nullptr);
        return true;
    }

    WiFi.disconnect(false, false);
    return false;
}


void WifiUploader::disconnectWifi() {
    event_log::markPhase("WIFI_DISCO_IN");
    // v0.4.8: eraseAP=false so persistent cache survives between cycles.
    // v0.9.5: no WiFi.mode(WIFI_OFF) -- stay in STA+disconnected permanently.
    WiFi.disconnect(false, false);
    // Clear per-cycle networking state so stale pointers aren't used
    // if something goes wrong between cycles.
    activeIngestUrl_  = nullptr;
    activeIngestUser_ = nullptr;
    activeIngestPass_ = nullptr;
    activeNet_ = (uint8_t)ActiveNet::None;
    event_log::markPhase("WIFI_DISCO_OUT");
}


bool WifiUploader::reportFailure(const char* reason, int source) {
    result_ = reason;
    // v3.0-rc2: 176 -> 192 to fit the lockBusy= field. It exposes the
    // store's terminal lock-busy counter so a failure trace can be
    // correlated with mutex contention without a second command.
    char msg[192];
    snprintf(msg, sizeof(msg), "fail=%s net=%s ack=%u/%u chunks=%u http=%d link=%d reason=%u heap=%u lockBusy=%u",
             reason, activeNet() == ActiveNet::Remote ? "remote" : "home",
             (unsigned)ackBytes_, (unsigned)fileBytes_, (unsigned)lastChunks_,
             lastHttpStatus_, (int)WiFi.status(), (unsigned)disconnectReason(), (unsigned)ESP.getFreeHeap(),
             (unsigned)(store_ ? store_->lockBusyOps() : 0));
    Serial.printf("[UPLOAD] %s\n", msg);
    TRACK_EVENT("UPLOAD", "cycle=%u trace=%s origin=wifi_uploader.cpp:%d %s",
                (unsigned)cycle_, trace_, source, msg);
    return false;
}

bool WifiUploader::uploadOne(const String& filename, const String& sessionId, size_t expectedBytes) {
    lastHttpStatus_ = 0;
    lastChunks_ = 0;
    fileBytes_ = expectedBytes;
    ackBytes_ = 0;
    result_ = "opening";
    strcpy(trace_, "none");
    event_log::markRequest(cycle_, 0);
    event_log::markUpload(0, expectedBytes);
    TRACK_EVENT("FILE", "cycle=%u file=%s bytes=%u resume=%u", (unsigned)cycle_,
                filename.c_str(), (unsigned)expectedBytes,
                (unsigned)(resumeFile_ == filename ? resumeOffset_ : 0));
    if (!expectedBytes || !sessionId.length()) return reportFailure("empty", __LINE__);
    const bool resume = resumeFile_ == filename && resumeOffset_ < expectedBytes;
    size_t ack = resume ? resumeOffset_ : 0;
    ackBytes_ = ack;
    size_t fileSize = 0;
    Stream* stream = store_->openPendingUploadStream(filename, fileSize, ack);
    struct Close {
        SessionStore* store;
        ~Close() { store->closeSessionStream(); }
    } close{store_};
    String fallback;
    if (!stream) {
        if (store_->backend() != SessionStore::Backend::SdFat ||
            !store_->readPendingUploadToString(filename, 1024 * 1024, fallback))
            return reportFailure("open", __LINE__);
        fileSize = fallback.length();
    }
    if (fileSize != expectedBytes) return reportFailure("length", __LINE__);
    std::unique_ptr<uint8_t[]> buf(new(std::nothrow) uint8_t[cfg::UPLOAD_CHUNK_BYTES]);
    if (!buf) return reportFailure("memory", __LINE__);

    // Transports outlive HTTPClient even on early exits and keep-alive.
    WiFiClient plain;
    WiFiClientSecure secure;
    HTTPClient http;
    const bool tls = isHttpsUrl(activeIngestUrl_);
    event_log::markUpload(ack, expectedBytes);
    if (tls) {
        if (time(nullptr) < 1700000000) {
            configTzTime(cfg::LOCAL_TZ, "pool.ntp.org", "time.cloudflare.com");
            for (int i = 0; i < 80 && time(nullptr) < 1700000000; ++i)
                vTaskDelay(pdMS_TO_TICKS(100));
            if (time(nullptr) < 1700000000) return reportFailure("clock", __LINE__);
        }
        secure.setCACert(TRACKER_TRUST_ROOTS);
        secure.setHandshakeTimeout(12);
    } else if (activeNet() == ActiveNet::Remote || activeIngestUser_) {
        return reportFailure("https_required", __LINE__);
    }
    WiFiClient& client = tls ? static_cast<WiFiClient&>(secure) : plain;
    if (!http.begin(client, activeIngestUrl_)) return reportFailure("url", __LINE__);
    http.setConnectTimeout(10000);
    http.setTimeout(15000);
    if (activeIngestUser_) http.setAuthorization(activeIngestUser_, activeIngestPass_);
    const char* keys[] = {"X-Tracker-Receipt"};
    http.collectHeaders(keys, 1);
    size_t offset = ack;
    const char* failure = "transport";
    auto read = [&](uint8_t* dst, size_t size) -> size_t {
        if (stream) return stream->readBytes((char*)dst, size);
        memcpy(dst, fallback.c_str() + offset, size);
        offset += size;
        return size;
    };
    auto post = [&](uint8_t* data, size_t n, size_t start) -> bool {
        esp_task_wdt_reset();
        uint8_t hash[32];
        char digest[65];
        if (mbedtls_sha256_ret(data, n, hash, 0) != 0) {
            failure = "hash";
            return false;
        }
        for (size_t i = 0; i < sizeof(hash); ++i)
            snprintf(digest + 2*i, 3, "%02x", hash[i]);
        ++request_;
        snprintf(trace_, sizeof(trace_), "%08x-%08x-%08x", (unsigned)event_log::bootId(),
                 (unsigned)cycle_, (unsigned)request_);
        event_log::markRequest(cycle_, request_);
        http.addHeader("X-Request-ID", trace_);
        http.addHeader("X-Tracker-Offset", String((unsigned)start));
        http.addHeader("Content-Type", "text/csv");
        http.addHeader("X-Session-Id", sessionId);
        http.addHeader("X-Tracker-Id", chipIdString());
        http.addHeader("X-Firmware", cfg::FW_VERSION);
        http.addHeader("X-Tracker-SHA256", digest);
        result_ = "posting";
        const uint32_t t0 = millis();
        Serial.printf("[POST] trace=%s offset=%u size=%u hash=%.12s at=wifi_uploader.cpp:%d\n",
                      trace_, (unsigned)start, (unsigned)n, digest, __LINE__ + 1);
        const int code = http.POST(data, n);
        lastHttpStatus_ = code;
        const String receipt = http.header("X-Tracker-Receipt");
        if (code > 0 && http.getSize() >= 0 && http.getSize() <= 2048)
            http.getString(); // drain the small JSON response before reuse
        else if (code > 0) {
            // Proxies may use chunked encoding. Never buffer an unbounded
            // response or reuse a socket with outstanding body bytes.
            client.stop();
        }
        esp_task_wdt_reset();
        const bool ok = delivery::verified(code, digest, receipt.c_str());
        Serial.printf("[UPLOAD] trace=%s net=%s offset=%u size=%u http=%d verified=%d ms=%u rssi=%d\n",
                      trace_, tls ? "tls" : "lan", (unsigned)start, (unsigned)n, code,
                      (int)ok, (unsigned)(millis() - t0), WiFi.RSSI());
        if (!ok) {
            TRACK_EVENT("POST_FAIL", "trace=%s offset=%u size=%u hash=%.12s http=%d receipt=%s ms=%u rssi=%d",
                        trace_, (unsigned)start, (unsigned)n, digest, code,
                        receipt.length() ? "mismatch" : "absent", (unsigned)(millis()-t0), WiFi.RSSI());
            failure = code <= 0 ? "transport" : code == 200 ? "receipt" : "http";
            return false;
        }
        ackBytes_ = start + n;
        event_log::markUpload(ackBytes_, fileSize);
        ++lastChunks_;
        if (ackBytes_ == fileSize || lastChunks_ % 32 == 0)
            TRACK_EVENT("ACK", "trace=%s ack=%u/%u chunks=%u", trace_,
                        (unsigned)ackBytes_, (unsigned)fileSize, (unsigned)lastChunks_);
        return true;
    };
    const auto result = delivery::transfer(buf.get(), cfg::UPLOAD_CHUNK_BYTES,
                                           fileSize, ack, read, post);
    http.end();
    if (result != delivery::Result::Complete) {
        if (ack && ack < fileSize) {
            resumeFile_ = filename;
            resumeOffset_ = ack;
        }
        if (result == delivery::Result::ReadError) return reportFailure("read", __LINE__);
        if (result == delivery::Result::InvalidRow) return reportFailure("framing", __LINE__);
        return reportFailure(failure, __LINE__);
    }
    if (resumeFile_ == filename) { resumeFile_ = ""; resumeOffset_ = 0; }
    Serial.printf("[UPLOAD] %s OK http=200 file_bytes=%u chunks=%u verified=1\n",
                  sessionId.c_str(), (unsigned)fileSize, (unsigned)lastChunks_);
    result_ = "verified";
    return true;
}

bool WifiUploader::vbatGateAllows() {
    const float vbat = trackerLastVbat();
    const bool  ok   = vbat > 0.f && wgate::vbatGateOk(vbat, vbatGateOpen_,
                                          cfg::VBAT_MIN_FOR_WIFI,
                                          cfg::VBAT_GATE_FLOOR);
    // 60 s between cycles; the charger's CC phase moves a 1S cell ~20 mV/min,
    // so the 10 mV dead band separates "rising" from ADC noise cleanly.
    const bool rising = wgate::voltageRising(vbatPrev_, vbat, cfg::VBAT_CHARGE_DELTA_V);
    chargeRun_ = wgate::chargeRun(chargeRun_, rising);
    vbatPrev_  = vbat;
    charging_  = (uint8_t)(chargeRun_ >= (uint32_t)cfg::VBAT_CHARGE_RUN ? 1u : 0u);

    if (ok != vbatGateOpen_) {
        Serial.printf("[WIFI] gate %s vbat=%.2fV (opens>=%.2fV closes<=%.2fV) chg=%u\n",
                      ok ? "OPEN" : "CLOSED", (double)vbat,
                      (double)cfg::VBAT_MIN_FOR_WIFI, (double)cfg::VBAT_GATE_FLOOR,
                      (unsigned)charging_);
    }
    vbatGateOpen_ = ok;
    return ok;
}


uint32_t WifiUploader::runOnce() {
    if (!enabled_ || !store_) return 0;

    // v2.3: list the queue first (cheap, ~16 entries) so BOTH the gated and
    // the ungated path can report the backlog size, and the rotate decision
    // below needs only one listing. Read-only, so the "no pending -> never
    // open the radio" optimization is unchanged.
    //
    // v3.0-rc2: an EMPTY listing is only trusted when the store lock was not
    // terminally busy during it. In the 2026-12 incident the recorder's
    // append() held mutex_ while listPendingUploads() returned {} for a
    // non-empty queue; the uploader concluded "nothing queued" and later
    // re-POSTed files the server already held (409 storm). The store-side
    // retry lock absorbs transient contention; the bounded relist below is
    // the second line of defense and the terminal lock_busy skip after the
    // battery gate is the last resort.
    uint32_t busyMark = store_->lockBusyOps();
    auto pending = store_->listPendingUploads();
    for (uint32_t relists = 0;
         pending.empty() && store_->lockBusyOps() != busyMark
         && sgate::shouldRelistEmpty(relists, sgate::EMPTY_RELIST_MAX);
         ++relists) {
        vTaskDelay(pdMS_TO_TICKS(sgate::RELIST_DELAY_MS));
        esp_task_wdt_reset();   // pet during the relist pause (WDT window arithmetic)
        busyMark = store_->lockBusyOps();
        pending = store_->listPendingUploads();
    }
    // Publish queued_ only when the listing is authoritative (predicate
    // lives in store_gate.h so the native suite pins it): a non-empty result
    // always means the lock was acquired; an empty result is trusted only if
    // no terminal busy was recorded during the window. Untrusted -> leave
    // queued_ at its last known value instead of overwriting it with a guess
    // (the terminal skip below keeps the cycle honest regardless).
    if (sgate::listingAuthoritative(pending.empty(), busyMark, store_->lockBusyOps()))
        queued_ = pending.size();
    size_t pendingBytes = 0;
    for (const auto& p : pending) pendingBytes += p.sizeBytes;

    // v0.4.2 / v2.3: VBAT gate with hysteresis. The Wi-Fi PA spikes (200-400
    // mA) collapse a weak battery rail and brown-out the MCU mid-cycle, leading
    // to reboots every 1-2 minutes on a partially discharged pack. Recording
    // (BLE + GPS, ~80 mA steady) is fine; only the radio is risky. Skip the
    // cycle and try again next interval -- pending files stay queued.
    if (!vbatGateAllows()) {
        result_ = "battery";
        ++skippedCount_;
        lastSkipReason_ = wgate::SkipBattery;
        lastSkipMv_     = (int)(trackerLastVbat() * 1000.0f + 0.5f);
        char msg[176];
        snprintf(msg, sizeof(msg),
                 "skip vbat=%.2fV<%.2fV gate=closed floor=%.2fV chg=%u pend=%u bytes=%u",
                 (double)trackerLastVbat(), (double)cfg::VBAT_MIN_FOR_WIFI,
                 (double)cfg::VBAT_GATE_FLOOR,
                 (unsigned)charging_, (unsigned)pending.size(), (unsigned)pendingBytes);
        Serial.printf("[WIFI] %s -- recording continues\n", msg);
        TRACK_EVENT("WIFI", "cycle=%u %s", (unsigned)cycle_, msg);
        return 0;
    }

    // v3.0-rc2: terminal lock-busy. The queue listing was never
    // authoritative (empty + a terminal busy recorded during the window),
    // so we must NOT conclude "nothing to do" -- that guess caused the
    // 409 storm. The negation of the SAME listingAuthoritative() predicate
    // that guards the queued_ publish above, so the two can never disagree.
    // Like a battery skip, this does not touch failedCount_/consecutiveFailures_
    // (contention is not a link failure, so it cannot ramp the retry ladder)
    // and does not touch uploadedCount_ either.
    if (!sgate::listingAuthoritative(pending.empty(), busyMark, store_->lockBusyOps())) {
        result_ = "lock_busy";
        lastSkipReason_ = wgate::SkipLockBusy;
        lastSkipMv_     = -1;
        char msg[96];
        snprintf(msg, sizeof(msg),
                 "skip=lock_busy pend_unknown busyOps=%u heap_free=%u",
                 (unsigned)store_->lockBusyOps(), (unsigned)ESP.getFreeHeap());
        Serial.printf("[WIFI] %s -- recording continues\n", msg);
        TRACK_EVENT("WIFI", "cycle=%u %s", (unsigned)cycle_, msg);
        return 0;
    }

    // Let a small active file grow during an outage. Rotate after a
    // successful association below so an old rejection cannot starve it.
    if (pending.empty()) {
        store_->rotateForUpload();
        pending = store_->listPendingUploads();
        queued_ = pending.size();
        pendingBytes = 0;
        for (const auto& p : pending) pendingBytes += p.sizeBytes;
    }

    if (pending.empty()) {
        // Nothing queued; don't bring up the radio at all.
        result_ = "empty_queue";
        lastSkipReason_ = wgate::SkipNoPending;
        lastSkipMv_     = -1;
        // v2.3: print it. Before this, an idle device emitted nothing at all
        // around a poked SYNC, which made "nothing to send" indistinguishable
        // from "uploader wedged" on serial. One line per cadence is cheap next
        // to the 3 s heartbeat.
        Serial.printf("[WIFI] skip=no_pending radio=off heap_free=%u\n",
                      (unsigned)ESP.getFreeHeap());
        return 0;
    }

    busy_ = true;
    phase_ = (uint8_t)Phase::Connecting;
    lastAttempt_ = millis();
    lastSkipReason_ = wgate::SkipNone;
    // v2.3: `bytes=` lets the drain be reconciled against LS byte-for-byte,
    // and `vbat=` puts the gate input next to the outcome in one line.
    Serial.printf("[UPLOAD] cycle start; %u file(s) pending bytes=%u heap_free=%u "
                  "vbat=%.2fV gate=open chg=%u\n",
                  (unsigned)pending.size(), (unsigned)pendingBytes,
                  (unsigned)ESP.getFreeHeap(),
                  (double)trackerLastVbat(), (unsigned)charging_);

    // Plant the RTC marker BEFORE turning on the radio. If we brown-out
    // during connect, the next boot will see wifiInFlight=1 in the log
    // and we can correlate the reset reason to the PA current spike.
    event_log::markWifiInFlight(true);
    event_log::markPhase("WIFI_CONNECT");
    {
        // v2.3: put the queue size in the persistent log too. Before this a
        // `cycle_start` line told you nothing about how much work was queued,
        // so a partial drain could not be identified without `LS`.
        char startMsg[48];
        snprintf(startMsg, sizeof(startMsg), "cycle_start files=%u bytes=%u",
                 (unsigned)pending.size(), (unsigned)pendingBytes);
        TRACK_EVENT("WIFI", "cycle=%u %s", (unsigned)cycle_, startMsg);
    }

    lastHttpStatus_ = 0;
    result_ = "associating";
    const uint32_t before = connectAttempts_;
    if (!connectWifi()) {
        result_ = "association";
        ++failedCount_;
        busy_ = false;
        phase_ = (uint8_t)Phase::Idle;
        event_log::markWifiInFlight(false);
        // v2.3: record the driver status of the last attempt. `status=6`
        // (DISCONNECTED) means no association happened at all; 4 is a refused
        // association. Distinguishing "AP absent" from "wrong password" from
        // the persistent log saves a whole debug cycle next time.
        char failMsg[100];
        snprintf(failMsg, sizeof(failMsg), "connect_fail attempts=%u last_status=%d(%s) reason=%u",
                 (unsigned)(connectAttempts_ - before), lastConnectStatus_,
                 wgate::statusName(lastConnectStatus_), (unsigned)disconnectReason());
        TRACK_EVENT("WIFI", "cycle=%u %s", (unsigned)cycle_, failMsg);
        Serial.printf("[WIFI] no network; %u attempt(s) this cycle last_status=%d(%s)\n",
                      (unsigned)(connectAttempts_ - before), lastConnectStatus_,
                      wgate::statusName(lastConnectStatus_));
        return 0;
    }

    if (store_->sampleCount() > 0 && store_->rotateForUpload()) {
        auto sealed = store_->listPendingUploads();
        if (!sealed.empty()) pending.swap(sealed);
        queued_ = pending.size();
    }
    uint32_t ok = 0;
    size_t   bytesSent  = 0;
    uint32_t totalChunks = 0;
    const uint32_t cycleT0 = millis();
    for (const auto& p : pending) {
        event_log::markPhase("WIFI_POST");
        phase_ = (uint8_t)Phase::Posting;
        if (uploadOne(p.filename, p.sessionId, p.sizeBytes)) {

            bytesSent   += p.sizeBytes;
            totalChunks += lastChunks_;
            lastSuccess_ = millis();
            // v0.4.0: always delete after confirmed server receipt.
            // The "never duplicate data on device" contract is the whole
            // point of the rotate-then-delete model.
            if (store_->removePendingUpload(p.filename)) {
                ++ok;
                TRACK_EVENT("REMOVED", "trace=%s file=%s", trace_, p.filename.c_str());
                ++uploadedCount_;
                if (queued_) --queued_;
                Serial.printf("[UPLOAD] %s: removed from device (%s)\n",
                              p.sessionId.c_str(), p.filename.c_str());
            } else {
                result_ = "remove_failed";
                TRACK_EVENT("REMOVE_FAIL", "trace=%s file=%s", trace_, p.filename.c_str());
                Serial.printf("[UPLOAD] %s: server OK but local remove failed (%s)\n",
                              p.sessionId.c_str(), p.filename.c_str());
                ++failedCount_;
            }
        } else {
            ++failedCount_;
            // Isolate bad files. Stop on link, authentication and service failures.
            if ((lastHttpStatus_ <= 0 && (!strcmp(result_, "transport") ||
                !strcmp(result_, "clock") || !strcmp(result_, "memory"))) ||
                lastHttpStatus_ == 401 || lastHttpStatus_ == 403 ||
                lastHttpStatus_ == 429 || lastHttpStatus_ >= 500 ||
                !strcmp(result_, "receipt")) {
                preferRemote_ = activeNet() != ActiveNet::Remote;
                break;
            }
        }
        vTaskDelay(pdMS_TO_TICKS(50));
        // v0.7.1: pet the WDT between files. A backlog of N files each
        // taking up to 30 s would otherwise WDT-panic on the 2nd file.
        esp_task_wdt_reset();
    }

    phase_ = (uint8_t)Phase::Disconnecting;
    disconnectWifi();
    esp_task_wdt_reset();
    busy_ = false;
    phase_ = (uint8_t)Phase::Idle;
    event_log::markWifiInFlight(false);
    const uint32_t cycleMs = (uint32_t)(millis() - cycleT0);
    lastCycleMs_ = cycleMs;
    lastCycleBytes_ = bytesSent;
    char done[128];
    snprintf(done, sizeof(done), "cycle_done ok=%u/%u bytes=%u chunks=%u ms=%u",
             (unsigned)ok, (unsigned)pending.size(), (unsigned)bytesSent,
             (unsigned)totalChunks, (unsigned)cycleMs);
    TRACK_EVENT("WIFI", "cycle=%u %s", (unsigned)cycle_, done);
    Serial.printf("[UPLOAD] %s heap_free=%u\n", done, (unsigned)ESP.getFreeHeap());
    return ok;
}
