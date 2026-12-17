#pragma once
#include <stdint.h>
inline bool shouldSaveDose(float current, float lastSaved, uint32_t msSinceLastSave,
                    float deltaThresholdUSv, uint32_t maxIntervalMs) {
    const float diff = current - lastSaved;
    const float absDiff = diff < 0.0f ? -diff : diff;
    if (absDiff >= deltaThresholdUSv) return true;
    if (msSinceLastSave >= maxIntervalMs) return true;
    return false;
}
