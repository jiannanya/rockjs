#pragma once

#include <arm_neon.h>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace rockjs::byte_text {

inline void encodeHexBlock(const std::byte *source, char *destination, uint8x16_t alphabet) {
    const auto bytes = vld1q_u8(reinterpret_cast<const uint8_t *>(source));
    const uint8x16x2_t characters{{vqtbl1q_u8(alphabet, vshrq_n_u8(bytes, 4)),
                                    vqtbl1q_u8(alphabet, vandq_u8(bytes, vdupq_n_u8(15)))}};
    vst2q_u8(reinterpret_cast<uint8_t *>(destination), characters);
}

inline void encodeBase64Block(const std::byte *source, char *destination, const uint8x16x4_t &alphabet) {
    const auto bytes = vld3q_u8(reinterpret_cast<const uint8_t *>(source));
    const auto mask = vdupq_n_u8(63);
    const uint8x16x4_t characters{{vqtbl4q_u8(alphabet, vshrq_n_u8(bytes.val[0], 2)),
                                    vqtbl4q_u8(alphabet, vandq_u8(mask, vorrq_u8(vshlq_n_u8(bytes.val[0], 4),
                                                                                vshrq_n_u8(bytes.val[1], 4)))),
                                    vqtbl4q_u8(alphabet, vandq_u8(mask, vorrq_u8(vshlq_n_u8(bytes.val[1], 2),
                                                                                vshrq_n_u8(bytes.val[2], 6)))),
                                    vqtbl4q_u8(alphabet, vandq_u8(mask, bytes.val[2]))}};
    vst4q_u8(reinterpret_cast<uint8_t *>(destination), characters);
}

inline void encodeBase64Twelve(const std::byte *source, char *destination,
                               const uint8x16x4_t &alphabet) {
    static constexpr uint8_t first[] = {0, 0, 1, 2, 3, 3, 4, 5, 6, 6, 7, 8, 9, 9, 10, 11};
    static constexpr uint8_t second[] = {255, 1, 2, 255, 255, 4, 5, 255, 255, 7, 8, 255, 255, 10, 11, 255};
    static constexpr int8_t left[] = {-2, 4, 2, 0, -2, 4, 2, 0, -2, 4, 2, 0, -2, 4, 2, 0};
    static constexpr int8_t right[] = {0, -4, -6, 0, 0, -4, -6, 0, 0, -4, -6, 0, 0, -4, -6, 0};
    const auto input = vld1q_u8(reinterpret_cast<const uint8_t *>(source));
    const auto a = vshlq_u8(vqtbl1q_u8(input, vld1q_u8(first)), vld1q_s8(left));
    const auto b = vshlq_u8(vqtbl1q_u8(input, vld1q_u8(second)), vld1q_s8(right));
    const auto sixBits = vandq_u8(vorrq_u8(a, b), vdupq_n_u8(63));
    vst1q_u8(reinterpret_cast<uint8_t *>(destination), vqtbl4q_u8(alphabet, sixBits));
}

class Base64Decoder {
    uint8x16x4_t lower, upper;

    uint8x16_t digit(uint8x16_t code) const {
        return vorrq_u8(vqtbl4q_u8(lower, code), vqtbl4q_u8(upper, vsubq_u8(code, vdupq_n_u8(64))));
    }

  public:
    explicit Base64Decoder(const std::array<uint8_t, 128> &table)
        : lower(vld1q_u8_x4(table.data())), upper(vld1q_u8_x4(table.data() + 64)) {}

    bool decode(const char *source, std::byte *destination) const {
        const auto input = vld4q_u8(reinterpret_cast<const uint8_t *>(source));
        auto a = digit(input.val[0]), b = digit(input.val[1]);
        auto c = digit(input.val[2]), d = digit(input.val[3]);
        if (vminvq_u8(vminq_u8(vminq_u8(a, b), vminq_u8(c, d))) == 0)
            return false;
        const auto one = vdupq_n_u8(1);
        a = vsubq_u8(a, one);
        b = vsubq_u8(b, one);
        c = vsubq_u8(c, one);
        d = vsubq_u8(d, one);
        const uint8x16x3_t bytes{{vorrq_u8(vshlq_n_u8(a, 2), vshrq_n_u8(b, 4)),
                                    vorrq_u8(vshlq_n_u8(b, 4), vshrq_n_u8(c, 2)),
                                    vorrq_u8(vshlq_n_u8(c, 6), d)}};
        vst3q_u8(reinterpret_cast<uint8_t *>(destination), bytes);
        return true;
    }
    bool decodeSixteen(const char *source, std::byte *destination) const {
        static constexpr uint8_t first[] = {0, 1, 2, 4, 5, 6, 8, 9, 10, 12, 13, 14, 255, 255, 255, 255};
        static constexpr uint8_t second[] = {1, 2, 3, 5, 6, 7, 9, 10, 11, 13, 14, 15, 255, 255, 255, 255};
        static constexpr int8_t left[] = {2, 4, 6, 2, 4, 6, 2, 4, 6, 2, 4, 6, 0, 0, 0, 0};
        static constexpr int8_t right[] = {-4, -2, 0, -4, -2, 0, -4, -2, 0, -4, -2, 0, 0, 0, 0, 0};
        const auto biased = digit(vld1q_u8(reinterpret_cast<const uint8_t *>(source)));
        if (!vminvq_u8(biased))
            return false;
        const auto input = vsubq_u8(biased, vdupq_n_u8(1));
        const auto a = vshlq_u8(vqtbl1q_u8(input, vld1q_u8(first)), vld1q_s8(left));
        const auto b = vshlq_u8(vqtbl1q_u8(input, vld1q_u8(second)), vld1q_s8(right));
        const auto bytes = vorrq_u8(a, b);
        vst1_u8(reinterpret_cast<uint8_t *>(destination), vget_low_u8(bytes));
        const auto last = vgetq_lane_u32(vreinterpretq_u32_u8(bytes), 2);
        std::memcpy(destination + 8, &last, sizeof(last));
        return true;
    }
};

inline uint8x16_t decodeHexDigits(uint8x16_t input) {
    const auto decimal = vsubq_u8(input, vdupq_n_u8('0'));
    auto alpha = vsubq_u8(vorrq_u8(input, vdupq_n_u8(0x20)), vdupq_n_u8('a'));
    alpha = vbslq_u8(vcleq_u8(alpha, vdupq_n_u8(5)), vaddq_u8(alpha, vdupq_n_u8(10)), vdupq_n_u8(255));
    return vbslq_u8(vcleq_u8(decimal, vdupq_n_u8(9)), decimal, alpha);
}

inline bool decodeHexBlock(const char *source, std::byte *destination) {
    const auto input = vld2q_u8(reinterpret_cast<const uint8_t *>(source));
    const auto high = decodeHexDigits(input.val[0]), low = decodeHexDigits(input.val[1]);
    if (vmaxvq_u8(vorrq_u8(high, low)) > 15)
        return false;
    const auto bytes = vorrq_u8(vshlq_n_u8(high, 4), low);
    vst1q_u8(reinterpret_cast<uint8_t *>(destination), bytes);
    return true;
}
} // namespace rockjs::byte_text
