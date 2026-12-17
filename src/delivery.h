#pragma once
#include <stdint.h>
#include <stddef.h>
#include <string.h>

namespace delivery {
enum class Result { Complete, ReadError, InvalidRow, Unconfirmed };

// The caller owns the scratch buffer. A successful post means a verified receipt.
// Only acknowledged, newline-aligned offsets may be used as resume points.
template<class Read, class Post>
Result transfer(uint8_t* buf, size_t capacity, size_t length, size_t& ack,
                Read read, Post post) {
    if (!capacity || !length || ack >= length) return Result::ReadError;
    size_t carry = 0;
    while (ack < length) {
        const size_t remaining = length - ack;
        const size_t target = remaining < capacity ? remaining : capacity;
        size_t n = carry;
        while (n < target) {
            const size_t got = read(buf + n, target - n);
            if (!got || got > target - n) return Result::ReadError;
            n += got;
        }
        size_t end = n;
        while (end && buf[end - 1] != '\n') --end;
        if (!end || (n == remaining && end != n)) return Result::InvalidRow;
        if (!post(buf, end, ack)) return Result::Unconfirmed;
        ack += end;
        carry = n - end;
        if (carry) memmove(buf, buf + end, carry);
    }
    return Result::Complete;
}

inline bool verified(int status, const char* digest, const char* receipt) {
    return status == 200 && digest && receipt && strlen(digest) == 64 &&
           strcmp(digest, receipt) == 0;
}

inline uint32_t retryDelay(uint32_t base, uint32_t failures, bool powerSkip) {
    if (powerSkip) return 15000;
    if (!failures) return base;
    const uint32_t limit = failures == 1 ? 15000 : failures == 2 ? 30000 : 60000;
    return base < limit ? base : limit;
}

inline bool due(uint32_t now, uint32_t deadline) {
    return static_cast<int32_t>(now - deadline) >= 0;
}
} // namespace delivery
