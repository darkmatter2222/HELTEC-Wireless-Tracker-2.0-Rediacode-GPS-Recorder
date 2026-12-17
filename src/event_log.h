#pragma once
#include <Arduino.h>

// =============================================================================
// Bounded forensic journal. See docs/TRACING.md for the field contract.
// Capture call sites rather than the logging helper's own location.
#define TRACK_EVENT(tag, ...) event_log::record(tag, __FILE__, __LINE__, __func__, __VA_ARGS__)

namespace event_log {

// Initialize. Reads the RTC slow-mem markers planted by the previous boot,
// appends a boot-record line, and resets the markers for this cycle.
// Safe to call even if LittleFS isn't ready - logs are then suppressed.
void beginBoot(bool writable);

void record(const char* tag, const char* path, int line, const char* fn,
            const char* fmt, ...) __attribute__((format(printf,5,6)));
uint32_t bootId();
const char* buildId();
uint32_t lost();
uint32_t truncated();
void markRequest(uint32_t cycle, uint32_t request);

// RTC-memory markers. wifi_uploader uses these so a brown-out *during* the
// connect attempt can be attributed correctly on the next boot.
void markUpload(size_t ack, size_t total);
void markWifiInFlight(bool inFlight);

// Record a short "current phase" tag in RTC memory. The next boot will
// include it in the BOOT record so we can pinpoint where a panic happened
// even when serial isn't connected. Max 15 chars; longer strings are
// truncated. Examples: "GPS_FIX", "RC_SAMPLE", "WIFI_DISCO", "ROTATE".
void markPhase(const char* phase);

// Stream the entire log file to a Stream (typically Serial). Returns the
// total bytes printed.
size_t dump(Stream& out);

// Erase the log file (and rotated old file). Used by the LOGCLEAR command.
void clear();

// True once beginBoot(bool writable) has been called.
bool ready();

// True if the PREVIOUS boot ended due to a crash (PANIC, INT_WDT, TASK_WDT,
// BROWNOUT, WDT) rather than a clean power-on or deliberate software reset.
// Used by main.cpp to emit GPS_LOST+REGAINED gap markers on first post-crash
// GPS fix so the viewer does not draw a straight line across the crash gap.
bool wasLastResetCrash();

} // namespace event_log
