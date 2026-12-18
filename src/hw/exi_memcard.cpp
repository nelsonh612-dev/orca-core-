#include "orca/hw/exi_memcard.hpp"

#include <algorithm>

#include <cstdio>

namespace orca::hw {

namespace memcard {
namespace {
void put16(std::vector<u8>& d, std::size_t o, u16 v) { d[o] = static_cast<u8>(v >> 8); d[o + 1U] = static_cast<u8>(v); }
// Dolphin CalculateMemcardChecksums: sum and inverted sum of big-endian u16
// words; 0xFFFF is stored as 0.
void checksums(std::vector<u8>& d, std::size_t from, std::size_t to, std::size_t at) {
    u16 sum = 0, inv = 0;
    for (std::size_t i = from; i < to; i += 2U) {
        const auto w = static_cast<u16>((d[i] << 8) | d[i + 1U]);
        sum = static_cast<u16>(sum + w);
        inv = static_cast<u16>(inv + static_cast<u16>(w ^ 0xFFFFU));
    }
    put16(d, at, sum == 0xFFFFU ? 0U : sum);
    put16(d, at + 2U, inv == 0xFFFFU ? 0U : inv);
}
} // namespace

void format(std::vector<u8>& image, const std::array<u8, 12>& flash_id, u32 size_mbit, bool shift_jis, u32 rtc_bias,
            u32 language, u64 format_time) {
    constexpr std::size_t B = kSectorSize;
    std::fill(image.begin(), image.begin() + static_cast<std::ptrdiff_t>(5U * B), u8{0xFF});
    // header (block 0)
    u64 rand = format_time;
    for (std::size_t i = 0; i < 12U; ++i) {
        rand = ((rand * 0x41C64E6DULL) + 0x3039ULL) >> 16U;
        image[i] = static_cast<u8>(flash_id[i] + static_cast<u32>(rand));
        rand = ((rand * 0x41C64E6DULL) + 0x3039ULL) >> 16U;
        rand &= 0x7FFFU;
    }
    for (std::size_t i = 0; i < 8U; ++i) image[0x0CU + i] = static_cast<u8>(format_time >> (56U - 8U * i));
    // m_sram_bias is a plain u32 in Dolphin's struct (host order); the SDK and the
    // SRAM hold it big-endian, which is how it is written here
    for (std::size_t i = 0; i < 4U; ++i) image[0x14U + i] = static_cast<u8>(rtc_bias >> (24U - 8U * i));
    for (std::size_t i = 0; i < 4U; ++i) image[0x18U + i] = static_cast<u8>(language >> (24U - 8U * i));
    for (std::size_t i = 0; i < 4U; ++i) image[0x1CU + i] = 0;            // DTV status
    put16(image, 0x20U, 0);                                                // device ID (slot A)
    put16(image, 0x22U, static_cast<u16>(size_mbit));
    put16(image, 0x24U, shift_jis ? 1U : 0U);
    checksums(image, 0x00U, 0x1FCU, 0x1FCU);
    // directories (blocks 1, 2): entries 0xFF, update counter 0, checksums 0xF003 / 0
    for (std::size_t blk = 1; blk <= 2U; ++blk) {
        const std::size_t o = blk * B;
        put16(image, o + 0x1FFAU, 0);
        put16(image, o + 0x1FFCU, 0xF003U);
        put16(image, o + 0x1FFEU, 0);
    }
    // block allocation maps (blocks 3, 4)
    const auto free_blocks = static_cast<u16>(size_mbit * ((1024U * 1024U) / (B * 8U)) - 5U);
    for (std::size_t blk = 3; blk <= 4U; ++blk) {
        const std::size_t o = blk * B;
        std::fill(image.begin() + static_cast<std::ptrdiff_t>(o), image.begin() + static_cast<std::ptrdiff_t>(o + B), u8{0});
        put16(image, o + 6U, free_blocks);
        put16(image, o + 8U, 4U);
        checksums(image, o + 4U, o + B, o);
    }
}
} // namespace memcard

std::unique_ptr<MemoryCard> MemoryCard::create(core::Scheduler& scheduler, u64 cpu_hz, u32 size_mbit,
                                               std::vector<u8> image, std::string& error) {
    if (!memcard::valid_size(size_mbit)) {
        error = "memory card size must be 4, 8, 16, 32, 64 or 128 Mbit";
        return nullptr;
    }
    const std::size_t bytes = static_cast<std::size_t>(size_mbit) * memcard::kBytesPerMbit;
    if (image.empty()) image.assign(bytes, 0xFF);
    if (image.size() != bytes) {
        char buf[128];
        std::snprintf(buf, sizeof buf, "memory card image is %zu bytes; a %u Mbit card needs %zu", image.size(), size_mbit,
                      bytes);
        error = buf;
        return nullptr;
    }
    return std::unique_ptr<MemoryCard>(new MemoryCard(scheduler, cpu_hz, size_mbit, std::move(image)));
}

MemoryCard::MemoryCard(core::Scheduler& scheduler, u64 cpu_hz, u32 mbit, std::vector<u8> image)
    : scheduler_(scheduler), cpu_hz_(cpu_hz), mbit_(mbit), data_(std::move(image)) {}

void MemoryCard::command_done() {
    status_ = static_cast<u8>((status_ | memcard::STATUS_READY) & ~memcard::STATUS_BUSY);
    interrupt_set_ = true; // Dolphin CmdDone: the line stays set until 0x89
    if (interrupt_switch_ != 0U && on_interrupt_) on_interrupt_();
}

void MemoryCard::deselect() {
    if (command_ == 0xF1 && position_ > 2U) { // sector erase
        const u32 base = (address_ & mask()) & ~(memcard::kSectorSize - 1U);
        for (u32 i = 0; i < memcard::kSectorSize; ++i) data_[base + i] = 0xFF;
        dirty_ = true;
        status_ = static_cast<u8>((status_ | memcard::STATUS_BUSY) & ~memcard::STATUS_READY);
        scheduler_.schedule_in(memcard::kCommandDoneCycles, "memcard erase", [this](u64, u64) { command_done(); });
    } else if (command_ == 0xF4 && position_ > 2U) { // chip erase (Dolphin: immediate, not BUSY)
        std::fill(data_.begin(), data_.end(), u8{0xFF});
        dirty_ = true;
        status_ = static_cast<u8>(status_ & ~memcard::STATUS_BUSY);
    } else if (command_ == 0xF2 && position_ >= 5U) { // page program from the buffer
        u32 count = position_ - 5U;
        u32 i = 0;
        status_ = static_cast<u8>(status_ & ~memcard::STATUS_BUSY);
        while (count-- != 0U) {
            data_[address_ & mask()] = program_buffer_[i];
            i = (i + 1U) & 127U;
            address_ = (address_ & ~0x1FFU) | ((address_ + 1U) & 0x1FFU);
            dirty_ = true;
        }
        scheduler_.schedule_in(memcard::kCommandDoneCycles, "memcard program", [this](u64, u64) { command_done(); });
    }
    position_ = 0;
}

bool MemoryCard::transfer(u8 in, u8& out, std::string& error) {
    (void)error; // every command byte is accepted, as in Dolphin
    out = 0xFF;
    if (position_ == 0U) {
        if (in == 0x89) { // clear status (Dolphin: also drops the interrupt line)
            status_ = static_cast<u8>((status_ & ~(memcard::STATUS_PROGRAM_ERROR | memcard::STATUS_ERASE_ERROR)) |
                                      memcard::STATUS_READY);
            interrupt_set_ = false;
            command_ = in;
            position_ = 0; // Dolphin restarts at position 0 (and then counts this byte)
            ++position_;
            return true;
        }
        command_ = in;
        ++position_;
        return true;
    }
    const u32 pos = position_;
    switch (command_) {
    case 0x00: // EXI ID
        out = pos == 1U ? static_cast<u8>(0x80U) : static_cast<u8>(mbit_ >> (24U - ((pos - 2U) & 3U) * 8U));
        break;
    case 0x52: // read array
        if (pos == 1U) address_ = static_cast<u32>(in) << 17;
        else if (pos == 2U) address_ |= static_cast<u32>(in) << 9;
        else if (pos == 3U) address_ |= static_cast<u32>(in & 3U) << 7;
        else if (pos == 4U) address_ |= in & 0x7FU;
        if (pos > 1U) {
            out = data_[address_ & mask()];
            if (pos >= 9U) address_ = (address_ & ~0x1FFU) | ((address_ + 1U) & 0x1FFU);
        }
        break;
    case 0x83: out = status_; break;
    case 0x85: // read ID: Dolphin m_card_id 0xC221
        out = pos == 1U ? static_cast<u8>(kCardId >> 8U)
                        : static_cast<u8>((pos & 1U) != 0U ? kCardId : (kCardId >> 8U));
        break;
    case 0xF1:
        if (pos == 1U) address_ = static_cast<u32>(in) << 17;
        else if (pos == 2U) address_ |= static_cast<u32>(in) << 9;
        break;
    case 0x81:
        if (pos == 1U) interrupt_switch_ = in;
        break;
    case 0xF2:
        if (pos == 1U) address_ = static_cast<u32>(in) << 17;
        else if (pos == 2U) address_ |= static_cast<u32>(in) << 9;
        else if (pos == 3U) address_ |= static_cast<u32>(in & 3U) << 7;
        else if (pos == 4U) address_ |= in & 0x7FU;
        else program_buffer_[(pos - 5U) & 0x7FU] = in;
        break;
    default: break; // 0x89, 0xF4 and commands Dolphin does not handle: 0xFF
    }
    ++position_;
    return true;
}

bool MemoryCard::write(std::span<const u8> bytes, std::string& error) {
    u8 out = 0;
    for (u8 b : bytes)
        if (!transfer(b, out, error)) return false;
    return true;
}

bool MemoryCard::read(std::span<u8> bytes, std::string& error) {
    for (u8& b : bytes)
        if (!transfer(0x00, b, error)) return false;
    return true;
}

bool MemoryCard::dma_read(std::span<u8> bytes, std::string& error) {
    const u32 a = address_ & mask();
    if (static_cast<u64>(a) + bytes.size() > data_.size()) {
        error = "DMA read past the end of the card";
        return false;
    }
    for (std::size_t i = 0; i < bytes.size(); ++i) bytes[i] = data_[a + i];
    return true;
}

bool MemoryCard::dma_write(std::span<const u8> bytes, std::string& error) {
    const u32 a = address_ & mask();
    if (static_cast<u64>(a) + bytes.size() > data_.size()) {
        error = "DMA write past the end of the card";
        return false;
    }
    for (std::size_t i = 0; i < bytes.size(); ++i) data_[a + i] = bytes[i];
    dirty_ = true;
    return true;
}

u64 MemoryCard::dma_cycles(bool is_write, u32 bytes, u64) const {
    return static_cast<u64>(bytes) * (cpu_hz_ / (is_write ? 98432ULL : 524288ULL));
}

} // namespace orca::hw
