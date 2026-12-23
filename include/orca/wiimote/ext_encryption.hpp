#pragma once
// Wii Remote extension encryption (first-party extensions), as the extension applies
// it to its register reads once 0xAA is written to register 0xF0.
#include <array>
#include <cstdint>

namespace orca::wiimote {
using u8 = std::uint8_t;
using u32 = std::uint32_t;

struct ExtCipher {
    std::array<u8, 8> ft{}, sb{};
    int matched_index{-1}; // answer set the console used (0-6), -1 = fallback tables
    // from the 16 bytes the console wrote to registers 0x40-0x4F
    static ExtCipher from_key_area(const std::array<u8, 16>& area);
    // the 16 bytes a console writes for these random bytes and answer set (tests)
    static std::array<u8, 16> console_key_area(const std::array<u8, 10>& random, unsigned idx);
    void encrypt(u8* data, u32 address, u32 count) const;
    void decrypt(u8* data, u32 address, u32 count) const;
};
} // namespace orca::wiimote
