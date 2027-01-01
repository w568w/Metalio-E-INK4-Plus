#pragma once
#include <cstddef>
#include <cstdint>
static inline uint32_t esp_random() { return 0x12345678u; }
static inline void esp_fill_random(void* buf, size_t len) {
    auto* out = static_cast<uint8_t*>(buf);
    for (size_t i = 0; i < len; ++i) out[i] = static_cast<uint8_t>(0x5Au + i);
}
