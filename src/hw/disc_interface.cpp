#include "orca/hw/disc_interface.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <vector>

namespace orca::hw {

using di::DriveError;
using di::DriveState;

namespace {
// One DTK sample: predictor from the header's high nibble, shift from its low nibble;
// history kept with 6 fractional bits.
s16 dtk_sample(s32 nibble, u8 header, s32& h1, s32& h2) noexcept {
    s32 pred = 0;
    switch (header >> 4) {
    case 0: pred = 0; break;
    case 1: pred = h1 * 0x3C; break;
    case 2: pred = h1 * 0x73 - h2 * 0x34; break;
    default: pred = h1 * 0x62 - h2 * 0x37; break; // only 0-3 exist (2-bit filter number)
    }
    pred = std::clamp((pred + 0x20) >> 6, -0x200000, 0x1FFFFF);
    const s32 cur = ((static_cast<s32>(static_cast<s16>(static_cast<u16>(nibble << 12))) >> (header & 0xFU)) << 6) + pred;
    h2 = h1;
    h1 = cur;
    return static_cast<s16>(std::clamp(cur >> 6, -0x8000, 0x7FFF));
}
} // namespace

void decode_dtk_block(const u8* block, s16* out, s32* hist) noexcept {
    for (unsigned i = 0; i < 28; ++i) {
        const u8 b = block[4 + i];
        out[2 * i] = dtk_sample(b & 0xF, block[0], hist[0], hist[1]);
        out[2 * i + 1] = dtk_sample(b >> 4, block[1], hist[2], hist[3]);
    }
}

DiscInterface::DiscInterface(mem::Bus& bus, core::Scheduler& scheduler, ProcessorInterface& pi)
    : bus_(bus), scheduler_(scheduler), pi_(pi) {}

void DiscInterface::insert(std::unique_ptr<disc::DiscReader> disc) {
    disc_ = std::move(disc);
    state_ = disc_ ? DriveState::DiscIdNotRead : DriveState::NoMediumPresent;
    error_ = DriveError::None;
    dtk_enabled_ = false;
    stream_ = false;
}

void DiscInterface::after_ipl_boot(bool streaming, u8 size) {
    // BS2 enables DTK from header byte 8 with the size in byte 9 (0 = its default 10)
    dtk_enabled_ = streaming;
    dtk_buffer_ = streaming ? (size == 0U ? u8{10} : size) : u8{0};
    state_ = DriveState::Ready;
}

void DiscInterface::update_interrupt() {
    const bool tc = (disr_ & di::DISR_TCINT) != 0U && (disr_ & di::DISR_TCINTMASK) != 0U;
    const bool de = (disr_ & di::DISR_DEINT) != 0U && (disr_ & di::DISR_DEINTMASK) != 0U;
    const bool br = (disr_ & di::DISR_BRKINT) != 0U && (disr_ & di::DISR_BRKINTMASK) != 0U;
    const bool cv = (dicvr_ & di::DICVR_CVRINT) != 0U && (dicvr_ & di::DICVR_CVRINTMASK) != 0U;
    if (wii_) return; // Starlet's interrupt (see set_wii_mode)
    if (tc || de || br || cv) pi_.raise(pi::CAUSE_DI); else pi_.lower(pi::CAUSE_DI);
}

bool DiscInterface::mmio_read(u32 offset, unsigned size, u64& value) {
    if (size != 4U) return fail("DI: only 32-bit accesses are implemented");
    switch (offset) {
    case 0x00: value = disr_; return true;
    case 0x04: value = dicvr_ | (disc_ ? 0U : di::DICVR_CVR); return true; // open without a disc
    case 0x08: case 0x0C: case 0x10: value = cmd_[(offset - 0x08U) / 4U]; return true;
    case 0x14: value = dimar_; return true;
    case 0x18: value = dilength_; return true;
    case 0x1C: value = dicr_; return true;
    case 0x20: value = diimmbuf_; return true;
    // DICFG: configuration, read-only. Bits 0-7 CONFIG; after the boot ROM has run
    // (the state Orca starts games in) the descrambler is disabled: CONFIG = 1, as
    // Dolphin's DVDInterface sets it.
    case 0x24: value = di::kDicfgAfterBoot; return true;
    default: return fail("DI: register not implemented");
    }
}

bool DiscInterface::mmio_write(u32 offset, unsigned size, u64 value) {
    if (size != 4U) return fail("DI: only 32-bit accesses are implemented");
    const auto v = static_cast<u32>(value);
    switch (offset) {
    case 0x00: {
        // Dolphin: the masks and BREAK are stored as written (a break is not acted on)
        const u32 masks = di::DISR_DEINTMASK | di::DISR_TCINTMASK | di::DISR_BRKINTMASK | di::DISR_BRK;
        const u32 ints = di::DISR_DEINT | di::DISR_TCINT | di::DISR_BRKINT;
        disr_ = (disr_ & ~masks) | (v & masks);
        disr_ &= ~(v & ints); // write 1 to clear
        update_interrupt();
        return true;
    }
    case 0x04:
        dicvr_ = (dicvr_ & ~di::DICVR_CVRINTMASK) | (v & di::DICVR_CVRINTMASK);
        dicvr_ &= ~(v & di::DICVR_CVRINT);
        update_interrupt();
        return true;
    case 0x08: case 0x0C: case 0x10: cmd_[(offset - 0x08U) / 4U] = v; return true;
    case 0x14: dimar_ = v & (wii_ ? ~0x1FU : di::kAddressMask); return true;
    case 0x18: dilength_ = v & ~0x1FU; return true;
    case 0x1C:
        // Dolphin: DICR = val & 7; TSTART executes the command in CMDBUF (DMA and RW
        // are not looked at)
        dicr_ = v & (di::DICR_TSTART | di::DICR_DMA | di::DICR_RW);
        if ((dicr_ & di::DICR_TSTART) != 0U && !start_command()) { dicr_ = 0; return false; }
        return true;
    case 0x20: diimmbuf_ = v; return true;
    case 0x24: return true; // DICFG is read only (Dolphin InvalidWrite: ignored)
    default: return fail("DI: register not implemented");
    }
}

bool DiscInterface::read_preconditions() {
    if (!disc_) { error_ = DriveError::MediumNotPresent; return false; }
    if (state_ == DriveState::DiscChangeDetected) { error_ = DriveError::MediumChanged; return false; }
    if (state_ == DriveState::MotorStopped) { error_ = DriveError::MotorStopped; return false; }
    if (state_ == DriveState::DiscIdNotRead) { error_ = DriveError::NoDiscId; return false; }
    return true;
}

bool DiscInterface::start_command() {
    const u32 command = cmd_[0] >> 24U, sub = cmd_[0] & 0xFFU, sub16 = (cmd_[0] >> 16U) & 0xFFU;
    if (command != 0xE0U) error_ = DriveError::None; // 0xE0 reports the previous command's error
    // Dolphin writes the data of DMA commands to RAM whatever DICR says; a destination
    // outside RAM is a panic there and an error here.
    auto dma_only = [&]() -> bool {
        if (dilength_ != 0U && !bus_.is_ram(dimar_, dilength_)) return fail("DI: DMA destination is not RAM");
        return true;
    };

    // Dolphin: a command that does not read completes MINIMUM_COMMAND_LATENCY_US (300 us)
    // later; reads follow the drive model (timed_read)
    auto done = [&](bool ok, u32 from_disc = 0, u64 off = 0) {
        const u64 delay = ticks_per_second_ != 0U ? kMinimumCommandLatencyUs * (ticks_per_second_ / 1000000U) : latency_;
        scheduler_.schedule_in(delay, "DI command", [this, ok, from_disc, off](u64, u64) { finish(ok, from_disc, off); });
        return true;
    };
    auto read = [&](u64 off, u32 len) { return ticks_per_second_ != 0U ? timed_read(off, len) : done(true, len, off); };
    // Dolphin: commands a retail drive rejects end with "invalid command" and DEINT
    auto invalid = [&]() { error_ = DriveError::InvalidCommand; return done(false); };
    switch (command) {
    case 0x12: { // inquiry: revision level/device code, release date, version (a drive's report)
        if (!dma_only()) return false;
        const u32 words[3] = {0x00000002U, 0x20060526U, 0x41000000U};
        if (!bus_.is_ram(dimar_, 12U)) return fail("DI: inquiry destination is not RAM");
        for (unsigned k = 0; k < 3; ++k) (void)bus_.write32(dimar_ + 4U * k, words[k]); // Dolphin writes all 12 bytes
        return done(true);
    }
    case di::kCommandRead: break;
    case 0xAB: return done(true); // seek: no drive model, nothing else to do
    case 0xA4: // report key: a retail drive rejects it (games use it to tell retail
               // hardware from a development drive; Dolphin DVDInterface.cpp)
    case 0x55: // SetExtension (patched-drive command used by libogc)
    case 0xAD: case 0xD0: case 0xD1: case 0xD2: case 0xD9: case 0xDB: case 0xDC: case 0xDD: case 0xDF:
    case 0xEE: case 0xFE: // DVD metadata/read/config, stop laser, offset, disc status, retry
                          // number, max rotation, SerMeasControl, SetStatus, debug
        return invalid();
    case 0xDA: { // ReadBCA: 0x40 bytes of zeros with byte 0x33 = 1 (Dolphin)
        if (!bus_.is_ram(dimar_, 0x40U)) return fail("DI: BCA destination is not RAM");
        for (u32 k = 0; k < 0x40U; ++k) (void)bus_.write8(dimar_ + k, k == 0x33U ? 1U : 0U);
        return done(true);
    }
    case 0xFF: return done(true); // debug unlock: accepted, nothing to do (Dolphin)
    case 0xE0: { // request error
        const u32 st = state_ == DriveState::Ready ? 0U : static_cast<u32>(state_) - 1U;
        diimmbuf_ = (st << 24) | static_cast<u32>(error_);
        error_ = DriveError::None;
        return done(true);
    }
    case 0xE1: case 0xE2: { // audio stream / audio status
        if (!read_preconditions()) return done(false);
        if (!dtk_enabled_) { error_ = DriveError::NoAudioBuffer; return done(false); }
        if (command == 0xE1) {
            if (state_ == DriveState::ReadyNoReadsMade) state_ = DriveState::Ready;
            if (sub16 == 0U) {
                const u64 off = u64{cmd_[1]} << 2;
                const u32 len = cmd_[2];
                if (off == 0U && len == 0U) {
                    stop_at_track_end_ = true;
                } else if (!stop_at_track_end_) {
                    next_start_ = off;
                    next_length_ = len;
                    if (!stream_) {
                        current_start_ = next_start_;
                        current_length_ = next_length_;
                        audio_position_ = current_start_;
                        std::fill(std::begin(hist_), std::end(hist_), 0);
                        stream_ = true;
                    }
                }
            } else if (sub16 == 1U) {
                stop_at_track_end_ = false;
                stream_ = false;
            } else {
                error_ = DriveError::InvalidAudioCommand;
                return done(false);
            }
            return done(true);
        }
        switch (sub16) {
        case 0: diimmbuf_ = stream_ ? 1U : 0U; break;
        case 1: diimmbuf_ = static_cast<u32>((audio_position_ & ~u64{0x7FFF}) >> 2); break;
        case 2: diimmbuf_ = static_cast<u32>(current_start_ >> 2); break;
        case 3: diimmbuf_ = current_length_; break;
        default: error_ = DriveError::InvalidAudioCommand; return done(false);
        }
        return done(true);
    }
    case 0xE3: // stop motor (bit 17 = eject, bit 20 = "kill")
        if (state_ == DriveState::Ready || state_ == DriveState::ReadyNoReadsMade || state_ == DriveState::DiscIdNotRead)
            state_ = DriveState::MotorStopped;
        if ((cmd_[0] & (1U << 17)) != 0U && (cmd_[0] & (1U << 20)) == 0U) // Dolphin EjectDisc: removed at once
            scheduler_.schedule_in(0, "DI eject", [this](u64, u64) { eject(); });
        return done(true);
    case 0xE4: // audio buffer config: only right after reading the disc ID
        if (!read_preconditions()) return done(false);
        if (state_ == DriveState::Ready) { error_ = DriveError::InvalidPeriod; return done(false); }
        dtk_enabled_ = ((cmd_[0] >> 16) & 1U) != 0U;
        dtk_buffer_ = static_cast<u8>(cmd_[0] & 0xFU);
        return done(true);
    default:
        // Dolphin: "Unknown DVD command - fatal error" (panic alert), then invalid
        // command / DEINT; counted here and kept in the command history.
        ++unknown_commands_;
        return invalid();
    }
    // 0xA8 read
    if (!dma_only()) return false;
    if (sub == 0x40U) { // disc ID: the state moves on, then the read checks as any other
        if (state_ == DriveState::DiscIdNotRead) state_ = DriveState::ReadyNoReadsMade;
        else if (state_ == DriveState::ReadyNoReadsMade) state_ = DriveState::Ready;
        if (!read_preconditions()) return done(false);
        return read(0, std::min<u32>(0x20U, dilength_));
    }
    if (sub != 0x00U) return done(true); // Dolphin: other read sub-commands do nothing (TCINT)
    if (!read_preconditions()) return done(false);
    if (state_ == DriveState::ReadyNoReadsMade) state_ = DriveState::Ready;
    const u64 offset = u64{cmd_[1]} << 2;
    const u32 length = std::min(cmd_[2], dilength_);
    if (offset + length > disc_end_offset()) { error_ = DriveError::BlockOutOfBounds; return done(false); }
    return read(offset, length);
}

namespace {
// Dolphin DVDMath.cpp: the head position (radius) for a disc offset, seek time,
// rotational latency and raw read time of a DVD.
constexpr u64 kWiiDiscLayerSize = 0x118240000ULL;
constexpr double kInnerRadius = 0.024, kWiiOuterRadius = 0.058, kGcOuterRadius = 0.038, kTrackPitch = 0.00000074;
constexpr double kGcInnerSpeed = 1024 * 1024 * 2.1, kGcOuterSpeed = 1024 * 1024 * 3.325;
constexpr double kWiiInnerSpeed = 1024 * 1024 * 3.48, kWiiOuterSpeed = 1024 * 1024 * 8.41;
constexpr double kGcRotationsPerSecond = 28.5, kWiiRotationsPerSecond = 57;

double physical_position(u64 offset) {
    offset %= kWiiDiscLayerSize * 2;
    if (offset > kWiiDiscLayerSize) offset = kWiiDiscLayerSize * 2 - offset;
    return std::sqrt(static_cast<double>(offset) / static_cast<double>(kWiiDiscLayerSize) *
                         (kWiiOuterRadius * kWiiOuterRadius - kInnerRadius * kInnerRadius) +
                     kInnerRadius * kInnerRadius);
}
double seek_time(u64 from, u64 to) {
    const double distance = std::fabs(physical_position(from) - physical_position(to));
    return distance < 0.001 ? distance * 50 + 0.035 : distance * 4.5 + 0.075;
}
double rotational_latency(u64 offset, double time, bool wii_disc) {
    const double rps = wii_disc ? kWiiRotationsPerSecond : kGcRotationsPerSecond;
    const double target = std::fmod(physical_position(offset) / kTrackPitch, 1.0);
    const double start = std::fmod(time * rps, 1.0);
    return std::fmod(target + 1.0 - start, 1.0) / rps;
}
double raw_read_time(u64 offset, u64 length, bool wii_disc) {
    const double pos = physical_position(offset + length / 2);
    const double speed = wii_disc ? (pos - kInnerRadius) / (kWiiOuterRadius - kInnerRadius) * (kWiiOuterSpeed - kWiiInnerSpeed) + kWiiInnerSpeed
                                  : (pos - kInnerRadius) / (kGcOuterRadius - kInnerRadius) * (kGcOuterSpeed - kGcInnerSpeed) + kGcInnerSpeed;
    return static_cast<double>(length) / speed;
}
u64 align_down(u64 v, u64 a) { return v - v % a; }
u64 align_up(u64 v, u64 a) { return align_down(v + a - 1U, a); }
} // namespace

std::vector<DiscInterface::ReadChunk> DiscInterface::schedule_reads(u64 offset, u32 length, bool partition, u64 data_offset) {
    // Dolphin DVDInterface::ScheduleReads: a 1 MiB read-ahead buffer that the drive
    // keeps filling after each read; buffered data moves at 32 MiB/s, the rest
    // costs a seek, the rotational latency and the raw read time per ECC block.
    constexpr u64 kEcc = 16U * 2048U, kStreamingBuffer = 1024U * 1024U, kBufferRate = 32U * 1024U * 1024U;
    constexpr u64 kBackwardLimit = kEcc * 2U;
    constexpr u64 kWiiBlockData = 0x7C00U, kWiiBlockTotal = 0x8000U;
    const u64 now = scheduler_.now();
    const double tps = static_cast<double>(ticks_per_second_);
    const bool wii_disc = wii_;
    bool seek = false;
    u64 head = 0, buffer_start = 0, buffer_end = 0;
    u64 dvd_offset = partition ? data_offset + offset / kWiiBlockData * kWiiBlockTotal + offset % kWiiBlockData : offset;
    dvd_offset = align_down(dvd_offset, kEcc);
    const u64 first_block = dvd_offset;
    if (fast_disc_speed_) {
        // Dolphin "Speed Up Disc Transfer Rate" (FastDiscSpeed): every read acts as buffered
        buffer_start = 0;
        buffer_end = ~u64{0};
        head = 0;
    } else if (read_buffer_start_time_ != read_buffer_end_time_) {
        buffer_start = read_buffer_end_offset_ > kStreamingBuffer ? read_buffer_end_offset_ - kStreamingBuffer : 0U;
        if (now >= read_buffer_end_time_) {
            buffer_end = read_buffer_end_offset_;
        } else {
            buffer_end = read_buffer_start_offset_ +
                         align_down((now - read_buffer_start_time_) * (read_buffer_end_offset_ - read_buffer_start_offset_) /
                                        (read_buffer_end_time_ - read_buffer_start_time_),
                                    kEcc);
        }
        head = buffer_end;
        if (dvd_offset < buffer_start) buffer_start = buffer_end = 0; // reading before the buffer destroys it
    }
    u64 ticks = kReadCommandLatencyUs * (ticks_per_second_ / 1000000U);
    const u64 bytes_per_chunk = partition ? kWiiBlockData : kEcc;
    std::vector<ReadChunk> chunks;
    do {
        u32 chunk = static_cast<u32>(align_up(offset + 1U, bytes_per_chunk) - offset);
        chunk = std::min(chunk, length);
        if (dvd_offset >= buffer_start && dvd_offset < buffer_end) {
            ticks += static_cast<u64>(chunk) * ticks_per_second_ / kBufferRate;
        } else {
            if (dvd_offset != head) {
                seek = true;
                ticks += static_cast<u64>(tps * seek_time(head, dvd_offset));
                const double after_seek = static_cast<double>(now + ticks) / tps;
                ticks += static_cast<u64>(tps * rotational_latency(dvd_offset, after_seek, wii_disc));
            } else {
                ticks += static_cast<u64>(tps * raw_read_time(dvd_offset, kEcc, wii_disc));
            }
            head = dvd_offset + kEcc;
        }
        chunks.push_back({offset, chunk, ticks});
        offset += chunk;
        length -= chunk;
        dvd_offset += kEcc;
    } while (length > 0U);
    const u64 last_block = dvd_offset;
    if (!(last_block - buffer_start <= kBackwardLimit && buffer_start != buffer_end)) {
        read_buffer_start_offset_ = last_block >= buffer_end ? last_block : buffer_end;
        read_buffer_end_offset_ = last_block + kStreamingBuffer - kBackwardLimit;
        if (seek) read_buffer_end_offset_ = std::max(read_buffer_end_offset_, first_block + kStreamingBuffer);
        read_buffer_start_time_ = now + ticks;
        read_buffer_end_time_ = read_buffer_start_time_ +
                                static_cast<u64>(tps * raw_read_time(read_buffer_start_offset_,
                                                                     read_buffer_end_offset_ - read_buffer_start_offset_, wii_disc));
    }
    return chunks;
}

bool DiscInterface::timed_read(u64 offset, u32 length) {
    const std::vector<ReadChunk> chunks = schedule_reads(offset, length, false, 0);
    read_failed_ = false;
    for (std::size_t i = 0; i < chunks.size(); ++i) {
        const ReadChunk c = chunks[i];
        const bool last = i + 1U == chunks.size();
        scheduler_.schedule_in(c.ticks, "DI read", [this, c, last](u64, u64) { read_chunk(c.offset, c.length, last); });
    }
    return true;
}

void DiscInterface::read_chunk(u64 offset, u32 length, bool last) {
    // Dolphin FinishExecutingCommand: each chunk lands in RAM at its time and moves
    // DIMAR/DILENGTH on; the last one ends the command (DIMAR += what is left).
    if (!read_failed_ && length != 0U) {
        std::vector<u8> data(length);
        if (!disc_ || !disc_->read(offset, data)) {
            read_failed_ = true;
            if (disc_ && offset + length <= disc_->size()) {
                char b[96];
                std::snprintf(b, sizeof b, "DI: the disc image could not deliver 0x%X bytes at 0x%llX", length, static_cast<unsigned long long>(offset));
                image_failure_ = b;
                const std::string why = disc_->failure_reason();
                if (!why.empty()) image_failure_ += ": " + why;
            }
        } else {
            (void)bus_.dma_write(dimar_, data);
            if (!last) { dimar_ += length; dilength_ -= length; }
        }
    }
    if (!last) return;
    if (read_failed_) error_ = DriveError::BlockOutOfBounds;
    finish(!read_failed_, 0, 0);
}

u64 DiscInterface::schedule_partition_read(u64 offset, u32 length, u64 data_offset) {
    if (ticks_per_second_ == 0U) return 0;
    const std::vector<ReadChunk> chunks = schedule_reads(offset, length, true, data_offset);
    return chunks.back().ticks;
}

std::string DiscInterface::recent_commands() const {
    std::string out;
    for (const auto& h : history_) out += (out.empty() ? "" : " ") + h;
    return out;
}

void DiscInterface::finish(bool ok, u32 from_disc, u64 offset) {
    {
        char b[80];
        // the command, and for a transfer the memory it goes to and its length
        if (from_disc != 0U) std::snprintf(b, sizeof b, "[%08X %08X %08X -> %08X+%X]", cmd_[0], cmd_[1], cmd_[2], dimar_, from_disc);
        else std::snprintf(b, sizeof b, "[%08X %08X %08X]", cmd_[0], cmd_[1], cmd_[2]);
        history_.push_back(b);
    }
    if (ok && from_disc != 0U) {
        std::vector<u8> data(from_disc);
        if (!disc_ || !disc_->read(offset, data)) {
            ok = false;
            error_ = DriveError::BlockOutOfBounds;
            if (disc_ && offset + from_disc <= disc_->size()) {
                char b[96];
                std::snprintf(b, sizeof b, "DI: the disc image could not deliver 0x%X bytes at 0x%llX", from_disc, static_cast<unsigned long long>(offset));
                image_failure_ = b;
                const std::string why = disc_->failure_reason();
                if (!why.empty()) image_failure_ += ": " + why;
            }
        }
        else (void)bus_.dma_write(dimar_, data);
    }
    history_.back() += ok ? "ok" : "error";
    if (history_.size() > 12U) history_.pop_front();
    if (ok) {
        dimar_ += dilength_;
        dilength_ = 0;
        disr_ |= di::DISR_TCINT;
    } else {
        disr_ |= di::DISR_DEINT;
    }
    dicr_ &= ~di::DICR_TSTART;
    update_interrupt();
    if (completion_) completion_(ok);
}

bool DiscInterface::begin_host_read() {
    error_ = DriveError::None;
    if (!read_preconditions()) return false;
    if (state_ == DriveState::ReadyNoReadsMade) state_ = DriveState::Ready;
    return true;
}

void DiscInterface::reset_drive(bool spinup) {
    // Dolphin ResetDrive: the drive's own state only, not the DI registers
    stream_ = false;
    stop_at_track_end_ = false;
    audio_position_ = next_start_ = current_start_ = 0;
    next_length_ = current_length_ = 0;
    dtk_enabled_ = false; // configured again after the disc ID is read
    dtk_buffer_ = 0;
    if (!disc_) state_ = DriveState::CoverOpened;
    else if (!spinup) state_ = DriveState::DiscChangeDetected;
    else state_ = DriveState::DiscIdNotRead;
    error_ = DriveError::None;
    // the read-ahead buffer is empty
    read_buffer_start_offset_ = read_buffer_end_offset_ = 0;
    read_buffer_start_time_ = read_buffer_end_time_ = 0;
}

void DiscInterface::eject() {
    // Dolphin SetDisc(nullptr): the disc goes, the cover reads open (CVRINT on the
    // change), and the drive is reset without spin-up.
    const bool had = static_cast<bool>(disc_);
    disc_.reset();
    if (had) dicvr_ |= di::DICVR_CVRINT;
    reset_drive(false);
    update_interrupt();
}

u64 DiscInterface::disc_end_offset() const {
    // Dolphin GetDiscEndOffset: nominal sizes of the disc type, not the image size
    constexpr u64 kMiniDvd = 1459978240ULL, kSlDvd = 4699979776ULL, kSlDvdR = 4707319808ULL, kDlDvd = 8511160320ULL;
    if (!disc_) return 0;
    const u64 size = disc_->size();
    if (!wii_ && size <= kMiniDvd) return kMiniDvd;
    if (size <= kSlDvdR) return kSlDvd;
    return kDlDvd;
}

std::size_t DiscInterface::dtk_pull(std::span<s16> out, std::size_t frames) {
    std::size_t done = 0;
    u8 block[32];
    while (done + 28U <= frames && 2U * (done + 28U) <= out.size() && stream_) {
        if (audio_position_ >= current_start_ + current_length_) {
            audio_position_ = next_start_;
            current_start_ = next_start_;
            current_length_ = next_length_;
            if (stop_at_track_end_) { stop_at_track_end_ = false; stream_ = false; break; }
            std::fill(std::begin(hist_), std::end(hist_), 0);
        }
        if (!disc_ || !disc_->read(audio_position_, block)) {
            if (disc_ && audio_position_ + sizeof block <= disc_->size()) {
                image_failure_ = "DI: streaming audio: the disc image could not deliver its data";
                const std::string why = disc_->failure_reason();
                if (!why.empty()) image_failure_ += ": " + why;
            }
            stream_ = false;
            break;
        } // past the disc: the stream ends
        decode_dtk_block(block, out.data() + 2U * done, hist_);
        audio_position_ += 32U;
        done += 28U;
    }
    return done;
}

} // namespace orca::hw
