#include "event_log.h"
#include "gps_module.h"
#include "config.h"
#include "gps_epoch.h"
#include <math.h>

namespace {
HardwareSerial gpsSerial(cfg::GPS_UART_NUM);

// Days from 1970-01-01 (Thursday) to (year, month, day). Civil-date algorithm.
// Reference: Howard Hinnant.
int64_t daysFromCivil(int y, unsigned m, unsigned d) {
    y -= m <= 2;
    const int era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097LL + static_cast<int64_t>(doe) - 719468LL;
}
} // namespace

void GpsModule::begin() {
    // v0.6.0: enlarge the UART RX FIFO BEFORE begin(). Default is 256 bytes
    // (~22 ms at 115200 baud); long BLE callbacks or flash flushes can
    // overflow it and corrupt sentences. setRxBufferSize() must be called
    // before begin() or it has no effect.
    if (currentBaud_) gpsSerial.end();
    gpsSerial.setRxBufferSize(cfg::GPS_RX_BUFFER_BYTES);
    gpsSerial.begin(cfg::GPS_BAUD, SERIAL_8N1, cfg::GPS_RX_PIN, cfg::GPS_TX_PIN);
    currentBaud_ = cfg::GPS_BAUD;

    lastSentenceMs_ = millis();
    baudIndex_ = 0;
    locked_ = false;
}

void GpsModule::update() {
    while (gpsSerial.available()) {
        const int b = gpsSerial.read();
        if (b < 0) break;
        if (gps_.encode((char)b)) {
            lastSentenceMs_ = millis();
            locked_ = true;
        }
        ++bytesIn_;
        lastByteMs_ = millis();
    }
    // Nonblocking acquisition. Valid sentences without a position still
    // count as link health, so an indoor receiver stays on the same baud.
    const uint32_t timeout = locked_ ? cfg::GPS_FROZEN_FIX_RECOVERY_MS : 4000;
    if (millis() - lastSentenceMs_ >= timeout) {
        locked_ = false;
        lastSentenceMs_ = millis();
        baudIndex_ = (baudIndex_ + 1) % (sizeof(cfg::GPS_FALLBACK_BAUDS) / sizeof(uint32_t));
        currentBaud_ = cfg::GPS_FALLBACK_BAUDS[baudIndex_];
        gpsSerial.updateBaudRate(currentBaud_);
        Serial.printf("[GPS] checksum timeout, trying %u baud\n", (unsigned)currentBaud_);
    }
    // Push newly-decoded position into the bearing ring buffer on each new NMEA
    // sentence. isUpdated() is a plain getter (does NOT consume the flag); the
    // flag is cleared by TinyGPS++ itself when lat() / lng() are called below,
    // so this effectively fires once per new position sentence.
    if (gps_.location.isUpdated() && gps_.location.isValid()) {
        const uint8_t slots = (cfg::BEARING_HISTORY_POINTS < kMaxBearingHistory)
                            ? cfg::BEARING_HISTORY_POINTS : kMaxBearingHistory;
        bearingBuf_[bearingHead_] = { gps_.location.lat(), gps_.location.lng() };
        bearingHead_ = (bearingHead_ + 1) % slots;
        if (bearingCount_ < slots) ++bearingCount_;
    }
}

bool GpsModule::autoBaudIfSilent(uint32_t silenceMs) {
    if (lastByteMs_ != 0 && (millis() - lastByteMs_) < silenceMs) return true;
    // Re-run the begin() probe sequence.
    TRACK_EVENT("GPS", "reprobe silenceMs=%u", (unsigned)silenceMs);
    log_w("GPS: %u ms of silence, re-probing bauds...", (unsigned)silenceMs);
    begin();
    return (lastByteMs_ != 0 && (millis() - lastByteMs_) < 1000);
}

void GpsModule::passthru(Stream& out, uint32_t secs) {
    out.printf("[GPS-PASSTHRU] baud=%u for %u sec...\n", (unsigned)currentBaud_, (unsigned)secs);
    const uint32_t until = millis() + secs * 1000UL;
    uint32_t bytes = 0;
    while ((int32_t)(millis() - until) < 0) {
        while (gpsSerial.available()) {
            int b = gpsSerial.read();
            if (b < 0) break;
            // Mirror to TinyGPS so the rest of the system stays consistent.
            gps_.encode((char)b);
            ++bytesIn_;
            ++bytes;
            lastByteMs_ = millis();
            out.write((uint8_t)b);
        }
        yield();
    }
    out.printf("\n[GPS-PASSTHRU-END] bytes=%u\n", (unsigned)bytes);
}

uint64_t GpsModule::utcEpochMs() {
    if (!hasUtc()) return 0;
    return gepoch::composeUtcMs(daysFromCivil(gps_.date.year(),
                                             gps_.date.month(),
                                             gps_.date.day()),
                                gps_.time.hour(), gps_.time.minute(),
                                gps_.time.second(), gps_.time.centisecond());
}

uint64_t GpsModule::bestEpochMs() {
    // Re-anchor while we have a *fresh* GPS time fix (age < 5s). This keeps
    // long sessions accurate against millis() drift. We cap re-anchors to
    // once per 30s so we don't churn the anchor on every NMEA sentence.
    const uint32_t now = millis();
    if (gepoch::shouldReanchor(hasUtc(), gps_.time.age(), lastUtcSyncMs_, now)) {
        const uint64_t fresh = utcEpochMs();
        if (fresh != 0) {
            const bool firstAnchor = (utcAnchorMs_ == 0);
            // The instant this sentence describes, on the monotonic clock.
            const uint32_t sentMs = gepoch::millisAnchorFor(now, gps_.time.age());
            // v2.3: the disagreement is computed from the OLD anchor pair,
            // before the fields are overwritten -- the pre-2.3 order compared
            // the fresh value with itself and always printed exactly -age.
            const int64_t drift = gepoch::driftMs(fresh, utcAnchorMs_,
                                                 millisAnchor_, sentMs);
            utcAnchorMs_   = fresh;
            millisAnchor_  = sentMs;
            lastUtcSyncMs_ = now;
            if (firstAnchor) {
                Serial.printf("[GPS] UTC anchor set: %llu ms (millis=%u age=%u)\n",
                              (unsigned long long)utcAnchorMs_, now, gps_.time.age());
            } else {
                Serial.printf("[GPS] UTC anchor refreshed: %llu ms (drift %lld ms)\n",
                              (unsigned long long)utcAnchorMs_, (long long)drift);
            }
        }
    }
    if (utcAnchorMs_ == 0) return 0;
    // Project forward using the monotonic millis() clock so timestamps keep
    // advancing during GPS outages (indoors, tunnels, etc.).
    return gepoch::project(utcAnchorMs_, millisAnchor_, now);
}

// Forward azimuth (great-circle bearing) from oldest to newest position in
// the ring buffer, in degrees [0, 360). Uses the standard spherical bearing
// formula: atan2(cos(lat2)*sin(dLon), cos(lat1)*sin(lat2) - sin(lat1)*cos(lat2)*cos(dLon)).
double GpsModule::bearingFromHistory() {
    const uint8_t slots = (cfg::BEARING_HISTORY_POINTS < kMaxBearingHistory)
                        ? cfg::BEARING_HISTORY_POINTS : kMaxBearingHistory;
    if (bearingCount_ < 2) return -1.0;

    // Oldest and newest indices in the circular buffer.
    const int oldIdx = (int(bearingHead_) + int(slots) - int(bearingCount_)) % int(slots);
    const int newIdx = (int(bearingHead_) + int(slots) - 1) % int(slots);

    const double lat1 = bearingBuf_[oldIdx].lat * DEG_TO_RAD;
    const double lon1 = bearingBuf_[oldIdx].lng * DEG_TO_RAD;
    const double lat2 = bearingBuf_[newIdx].lat * DEG_TO_RAD;
    const double lon2 = bearingBuf_[newIdx].lng * DEG_TO_RAD;

    const double dLon = lon2 - lon1;
    const double x    = cos(lat2) * sin(dLon);
    const double y    = cos(lat1) * sin(lat2) - sin(lat1) * cos(lat2) * cos(dLon);
    double deg = atan2(x, y) * RAD_TO_DEG;
    if (deg < 0.0) deg += 360.0;
    return deg;
}
