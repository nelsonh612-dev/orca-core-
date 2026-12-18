#include "orca/hw/video_interface.hpp"

#include <algorithm>

namespace orca::hw {

namespace {
constexpr u32 kSiPollHalfLines = 7U * 2U + 1U; // Dolphin NUM_HALF_LINES_FOR_SI_POLL
constexpr u16 kPoffHi = 0x1000U;               // TFBL bit 28 (in the high register)
constexpr u16 kClrPoffHi = 0xE000U;            // bits 29-31: writing any of them clears POFF
} // namespace

VideoInterface::VideoInterface(core::Scheduler& scheduler, ProcessorInterface& pi, u64 cpu_hz)
    : scheduler_(scheduler), pi_(pi), cpu_hz_(cpu_hz) {}

u32 VideoInterface::half_lines_odd() const {
    const u32 vtr = reg(vi::VTR), vto = reg32(vi::VTO);
    return 3U * (vtr & 0xFU) + (vto & 0x3FFU) + 2U * ((vtr >> 4U) & 0x3FFU) + ((vto >> 16U) & 0x3FFU);
}

u32 VideoInterface::half_lines_even() const {
    const u32 vtr = reg(vi::VTR), vte = reg32(vi::VTE);
    return 3U * (vtr & 0xFU) + (vte & 0x3FFU) + 2U * ((vtr >> 4U) & 0x3FFU) + ((vte >> 16U) & 0x3FFU);
}

VideoTiming VideoInterface::timing() const {
    VideoTiming t;
    t.half_line_pixels = reg32(vi::HTR0) & 0x1FFU;
    t.odd_half_lines = half_lines_odd();
    t.even_half_lines = half_lines_even();
    t.interlaced = (reg(vi::DCR) & vi::DCR_NIN) == 0U;
    t.pixel_hz = ((reg(vi::VICLK) & 1U) != 0U ? 54000000ULL : 27000000ULL) / 2U;
    t.valid = t.half_line_pixels != 0U && t.odd_half_lines + t.even_half_lines != 0U;
    return t;
}

// Dolphin GetTicksPerSample: 2 * ticks per second / clock; GetTicksPerHalfLine:
// that times HLW.
u64 VideoInterface::cycles_per_half_line() const {
    const u64 clock = (reg(vi::VICLK) & 1U) != 0U ? 54000000ULL : 27000000ULL;
    return 2U * cpu_hz_ / clock * (reg32(vi::HTR0) & 0x1FFU);
}

u64 VideoInterface::cycles_per_line() const { return 2U * cycles_per_half_line(); }

std::pair<u32, u32> VideoInterface::position() const {
    const u32 hlw = reg32(vi::HTR0) & 0x1FFU;
    const u64 per = cycles_per_half_line();
    u32 h = 1;
    if (per != 0U) {
        const u64 into = scheduler_.now() - last_line_start_;
        h = static_cast<u32>(std::clamp<u64>(1U + hlw * into / per, 1U, std::max<u64>(1U, 2U * hlw)));
    }
    return {1U + count_ / 2U, h};
}

bool VideoInterface::bottom_field() const { return count_ >= half_lines_odd(); }

u32 VideoInterface::xfb_address(bool bottom) const {
    const u32 fbb = reg32(bottom ? vi::BFBL : vi::TFBL) & 0x00FFFFFFU;
    // Dolphin GetXFBAddressBottom: "POFF for XFB bottom is connected to POFF for XFB top"
    return (reg(vi::TFBL) & kPoffHi) != 0U ? (fbb << 5U) : fbb;
}

XfbField VideoInterface::xfb_field(bool bottom) const {
    const u16 pic = reg(vi::PICCONF);
    XfbField f;
    f.address = xfb_address(bottom);
    f.width = ((pic >> 8U) & 0x7FU) * 16U;
    f.stride = (pic & 0xFFU) * 32U;
    f.height = (reg(vi::VTR) >> 4U) & 0x3FFU;
    return f;
}

void VideoInterface::update_interrupt() {
    bool any = false;
    for (u32 n = 0; n < 4; ++n) {
        const u32 di = reg32(vi::DI0 + n * 4U);
        any = any || ((di & vi::DI_INT) != 0U && (di & vi::DI_ENB) != 0U);
    }
    if (any) pi_.raise(pi::CAUSE_VI); else pi_.lower(pi::CAUSE_VI);
}

// Dolphin UpdateParameters: the first and last active half line of each field;
// the even field is moved by the difference of the PSBs so that both fields
// are output at the same pace.
void VideoInterface::update_parameters() {
    const u32 vtr = reg(vi::VTR), vto = reg32(vi::VTO), vte = reg32(vi::VTE);
    const u32 equ_hl = 3U * (vtr & 0xFU), acv_hl = 2U * ((vtr >> 4U) & 0x3FFU);
    const u32 prb_odd = vto & 0x3FFU, psb_odd = (vto >> 16U) & 0x3FFU;
    const u32 prb_even = vte & 0x3FFU, psb_even = (vte >> 16U) & 0x3FFU;
    odd_first_ = equ_hl + prb_odd;
    const u32 odd_end = odd_first_ + acv_hl;
    odd_last_ = odd_end - 1U;
    const auto diff = static_cast<s32>(psb_odd) - static_cast<s32>(psb_even);
    even_first_ = static_cast<u32>(static_cast<s32>(odd_end + psb_odd + equ_hl + prb_even) - diff);
    even_last_ = even_first_ + acv_hl - 1U;
    schedule_update();
}

void VideoInterface::schedule_update() { schedule_update_from(scheduler_.now()); }

// The next half line `cycles_per_half_line()` after `from` (Dolphin VICallback
// schedules it from the due time of the current one).
void VideoInterface::schedule_update_from(u64 from) {
    if (update_event_ != 0U) return; // the pending half line keeps its time; the next one uses the new length
    const u64 per = cycles_per_half_line();
    if (per == 0U) return;           // no HLW yet (Dolphin presets it at boot)
    update_event_ = scheduler_.schedule_at(from + per, "VI half line", [this](u64 due, u64) {
        update_event_ = 0;
        update(due);
        schedule_update_from(due);
    });
}

// Dolphin VideoInterfaceManager::Update, once per half line.
void VideoInterface::update(u64 ticks) {
    const u32 odd = half_lines_odd(), total = odd + half_lines_even();
    const bool boundary = count_ == 0U || count_ == odd;
    if (count_ == odd_first_) {
        ++fields_;
        if (field_listener_) field_listener_(false);
    } else if (count_ == even_first_) {
        ++fields_;
        if (field_listener_) field_listener_(true);
    }
    if (count_ == next_si_poll_) {
        if (si_poll_) si_poll_();
        next_si_poll_ += 2U * (si_x_lines_ ? si_x_lines_() : 0U);
    }
    if (boundary) next_si_poll_ = count_ + kSiPollHalfLines;
    ++count_;
    if (count_ == total) count_ = 0;
    if ((count_ & 1U) == 0U) last_line_start_ = ticks;
    const u32 hlw = reg32(vi::HTR0) & 0x1FFU;
    for (u32 n = 0; n < 4; ++n) {
        const u32 di = reg32(vi::DI0 + n * 4U);
        const u32 hct = di & 0x7FFU, vct = (di >> 16U) & 0x7FFU;
        const u32 target = hct > hlw ? 1U : 0U;
        if (1U + count_ / 2U == vct && (count_ & 1U) == target) regs_[(vi::DI0 + n * 4U) / 2U] |= 0x8000U;
    }
    update_interrupt();
}

u16 VideoInterface::read16(u32 off) const {
    if (off == vi::DPV) return static_cast<u16>(position().first);
    if (off == vi::DPH) return static_cast<u16>(position().second);
    return reg(off);
}

void VideoInterface::preset(bool pal) {
    // Dolphin VideoInterfaceManager::Preset
    regs_.fill(0);
    const auto set32 = [this](u32 off, u32 v) {
        regs_[off / 2U] = static_cast<u16>(v >> 16U);
        regs_[off / 2U + 1U] = static_cast<u16>(v);
    };
    regs_[vi::VTR / 2U] = 6U;                                          // EQU 6, ACV 0
    regs_[vi::DCR / 2U] = static_cast<u16>(vi::DCR_ENB | (pal ? 1U << 8U : 0U)); // FMT
    set32(vi::HTR0, 429U | 105U << 16U | 71U << 24U);                  // HLW 429, HCE 105, HCS 71
    set32(vi::HTR1, 64U | 162U << 7U | 373U << 17U);                   // HSY 64, HBE640 162, HBS640 373
    set32(vi::VTO, 502U | 5U << 16U);                                  // PRB 502, PSB 5
    set32(vi::VTE, 503U | 4U << 16U);                                  // PRB 503, PSB 4
    set32(vi::BBOI, 12U | 520U << 5U | 12U << 16U | 520U << 21U);
    set32(vi::BBEI, 13U | 519U << 5U | 13U << 16U | 519U << 21U);
    set32(vi::DI0, 430U | 263U << 16U | vi::DI_ENB);                   // HCT 430, VCT 263
    set32(vi::DI1, 1U | 1U << 16U | vi::DI_ENB);
    regs_[vi::PICCONF / 2U] = static_cast<u16>(40U | 40U << 8U);       // STD 40, WPL 40
    regs_[vi::VICLK / 2U] = pal ? 0U : 1U;                             // m_clock = IsNTSC(region)
    count_ = 0;
    last_line_start_ = scheduler_.now();
    next_si_poll_ = kSiPollHalfLines;
    if (update_event_ != 0U) { scheduler_.cancel(update_event_); update_event_ = 0; }
    update_interrupt();
    update_parameters();
}

bool VideoInterface::write16(u32 off, u16 v) {
    if (off >= 0x80U) return fail("VI: register offset beyond 0x7F not implemented");
    if (off == vi::DPV || off == vi::DPH) return true; // Dolphin: not implemented, ignored with a warning
    u16& r = regs_[off / 2U];
    if (off >= vi::DI0 && off < vi::DI0 + 16U) {
        r = v; // Dolphin: the high half is stored as written (INT included), then UpdateInterrupts
        if ((off & 2U) == 0U) update_interrupt();
        return true;
    }
    if (off == vi::DCR) {
        // Dolphin keeps ENB, NIN, DLR, LE0, LE1 and FMT; RST clears the display
        // interrupt registers and is not kept
        r = static_cast<u16>(v & ~vi::DCR_RST);
        if ((v & vi::DCR_RST) != 0U) {
            for (u32 n = 0; n < 8U; ++n) regs_[vi::DI0 / 2U + n] = 0;
            update_interrupt();
        }
        update_parameters();
        return true;
    }
    if (off == vi::TFBL || off == vi::BFBL || off == vi::TFBR || off == vi::BFBR) {
        r = v;
        if ((v & kClrPoffHi) != 0U) r = static_cast<u16>(r & ~kPoffHi);
        return true;
    }
    r = v;
    const bool timing_reg = off == vi::VTR || off == vi::HTR0 || off == vi::HTR0 + 2U || off == vi::VTO ||
                            off == vi::VTO + 2U || off == vi::VTE || off == vi::VTE + 2U;
    if (timing_reg) update_parameters();
    else if (off == vi::VICLK) schedule_update(); // read live for the next half line (Dolphin: direct register)
    return true;
}

bool VideoInterface::mmio_read(u32 offset, unsigned size, u64& value) {
    if (offset >= 0x80U) return fail("VI: register offset beyond 0x7F not implemented");
    if (size == 2U && (offset & 1U) == 0U) { value = read16(offset); return true; }
    if (size == 4U && (offset & 3U) == 0U) { value = (u64{read16(offset)} << 16U) | read16(offset + 2U); return true; }
    if (size == 1U) { // one byte of a 16-bit register (Dolphin's ReadToLarger<u8>)
        const u16 r = read16(offset & ~1U);
        value = (offset & 1U) != 0U ? (r & 0xFFU) : (r >> 8U);
        return true;
    }
    return fail("VI: only aligned 16/32-bit accesses and 8-bit reads are implemented");
}

bool VideoInterface::mmio_write(u32 offset, unsigned size, u64 value) {
    if (size == 2U && (offset & 1U) == 0U) return write16(offset, static_cast<u16>(value));
    if (size == 4U && (offset & 3U) == 0U)
        return write16(offset, static_cast<u16>(value >> 16U)) && write16(offset + 2U, static_cast<u16>(value));
    return fail("VI: only aligned 16/32-bit accesses are implemented");
}

} // namespace orca::hw
