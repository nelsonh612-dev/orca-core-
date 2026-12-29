#pragma once
// Shared by the game-like bench tests (tests/programs/game_bench.c, game_bench_wii.c):
// the program for each console, the frame count the program reads, and a System for it.
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "orca/system/system.hpp"
#include "test_port.hpp"

namespace orca::test::bench {

#if defined(__SANITIZE_ADDRESS__)
inline constexpr unsigned kFrames = 4; // ASan/UBSan debug builds run some 20x slower
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
inline constexpr unsigned kFrames = 4;
#else
inline constexpr unsigned kFrames = 32;
#endif
#else
inline constexpr unsigned kFrames = 32;
#endif

struct Program {
    const char* file;
    const char* name;
    system::Console console;
};
inline constexpr Program kPrograms[] = {{"game_bench.dol", "GameCube", system::Console::GameCube},
                                        {"game_bench_wii.dol", "Wii", system::Console::Wii}};

inline std::vector<u8> read_program(const char* dir, const char* file) {
    std::ifstream in(std::string(dir) + "/" + file, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

// Loads the program and tells it how many frames to run (the word at 0x80002F00).
inline bool load(system::System& sys, const std::vector<u8>& file, std::string& err) {
    if (!sys.load_executable(file, err)) return false;
    const u8 n[4] = {0, 0, 0, static_cast<u8>(kFrames)};
    return sys.bus().dma_write(0x00002F00U, n) == mem::BusStatus::Ok;
}

// The log ends with frames, checksum, 0x600D.
inline unsigned frames_done(const std::vector<u32>& log) {
    return log.size() >= 3U && log.back() == 0x600DU ? log[log.size() - 3U] : 0U;
}

} // namespace orca::test::bench
