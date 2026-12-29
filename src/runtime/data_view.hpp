#pragma once
#include <array>
#include <cstdint>

namespace rockjs {
uint16_t encodeHalf(double);
double decodeHalf(uint16_t);
enum class DataFormat {
    Int8,
    Uint8,
    Int16,
    Uint16,
    Int32,
    Uint32,
    Float16,
    Float32,
    Float64,
    BigInt64,
    BigUint64
};
struct DataFormatInfo {
    const char *name;
    unsigned width;
};
// The getter and setter native IDs use the same order as the wire formats.
inline constexpr auto dataFormats = std::to_array<DataFormatInfo>({{"Int8", 1},
                                                                   {"Uint8", 1},
                                                                   {"Int16", 2},
                                                                   {"Uint16", 2},
                                                                   {"Int32", 4},
                                                                   {"Uint32", 4},
                                                                   {"Float16", 2},
                                                                   {"Float32", 4},
                                                                   {"Float64", 8},
                                                                   {"BigInt64", 8},
                                                                   {"BigUint64", 8}});
static_assert(int(DataFormat::BigUint64) + 1 == dataFormats.size());
} // namespace rockjs
