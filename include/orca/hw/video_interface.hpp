// Orca Core — Video Interface (VI), physical 0x0C002000.
//
// Registers: YAGCD chapter 5.3 and the NetBSD Wii driver (vireg.h). Registers are
// 16-bit; 32-bit accesses cover two consecutive registers (big-endian).
//
// Timing follows Dolphin's VideoInterface.cpp (VideoInterfaceManager::Update,
// UpdateParameters and the VI MMIO handlers), the reference for this emulator:
//   * one event per half line, all the time (SystemTimers' VICallback), lasting
//     HLW samples of 2 * cpu_hz / clock ticks (clock 27 MHz, or 54 MHz with
//     VICLK bit 0);
//   * a free-running half-line counter that wraps after the odd plus the even
//     field's half lines (3*EQU + PRB + 2*ACV + PSB each). Writing a timing
//     register or DCR only recomputes the parameters: the beam is never reset;
//   * the field output (BeginField with Dolphin's default early XFB output) at
//     the first active half line of each field: odd = top (TFBL), even = bottom
//     (BFBL); the page-offset bit of TFBL applies to both;
//   * after each half line DIn[INT] is set when 1 + count/2 == VCT and the count's
//     parity is 1 when HCT > HLW (half-line granularity), whatever DIn[ENB]; the PI
//     VI cause is raised while any DIn has INT and ENB. Writes store INT as written;
//   * DPV = 1 + count/2, DPH = 1 + HLW * ticks into the line / ticks per half line,
//     clamped to 1..2*HLW;
//   * the SI is polled at the half lines Dolphin uses: 15 half lines after each
//     field boundary, then every 2 * SIPOLL[X] half lines.
// Picture configuration (0x48): STD bits 0-7 (stride, 16-pixel units), WPL
// bits 8-14 (width, 16-pixel units).
#pragma once
#include "orca/core/scheduler.hpp"
#include "orca/hw/processor_interface.hpp"

#include <array>
#include <functional>
#include <optional>
#include <string>

namespace orca::hw {

namespace vi {
inline constexpr u32 kBase = 0x0C002000U;
inline constexpr u32 VTR = 0x00, DCR = 0x02, HTR0 = 0x04, HTR1 = 0x08, VTO = 0x0C, VTE = 0x10;
inline constexpr u32 BBOI = 0x14, BBEI = 0x18, TFBL = 0x1C, TFBR = 0x20, BFBL = 0x24, BFBR = 0x28;
inline constexpr u32 PICCONF = 0x48;
inline constexpr u32 DPV = 0x2C, DPH = 0x2E, DI0 = 0x30, DI1 = 0x34, DI2 = 0x38, DI3 = 0x3C, DL0 = 0x40, VICLK = 0x6C;
inline constexpr u16 DCR_ENB = 0x0001, DCR_RST = 0x0002, DCR_NIN = 0x0004;
inline constexpr u32 DI_INT = 0x80000000U, DI_ENB = 0x10000000U;
} // namespace vi

// What the VI scans out for one field (Dolphin VideoInterface.cpp OutputField, without its
// "force progressive" option): width = WPL * 16 pixels, bytes between lines = STD * 32,
// lines = ACV; the bottom (even) field reads BFBL, the top (odd) field TFBL.
struct XfbField {
    u32 address{0};
    u32 width{0};
    u32 stride{0};
    u32 height{0};
};

struct VideoTiming {
    bool valid{false};         // HLW and the field lengths are not 0
    u32 half_line_pixels{0};   // HLW
    u32 odd_half_lines{0};
    u32 even_half_lines{0};
    bool interlaced{true};     // DCR[NIN] = 0
    u64 pixel_hz{0};           // samples per second: clock / 2
};

class VideoInterface final : public mem::MmioDevice {
public:
    VideoInterface(core::Scheduler& scheduler, ProcessorInterface& pi, u64 cpu_hz);

    // The state the IPL / system menu leaves (Dolphin VideoInterface::Preset): an
    // enabled interlaced 525-half-line timing, format NTSC (`pal` false) or PAL,
    // the two display interrupts the SDK uses, and a 640-pixel picture. The SDK's
    // VIInit keeps an enabled VI and takes the format from DCR; a disabled one it
    // resets to NTSC, also rewriting the video mode word at 0x800000CC.
    void preset(bool pal);

    VideoTiming timing() const;
    // Current beam position (DPV, DPH), both 1-based.
    std::pair<u32, u32> position() const;
    bool bottom_field() const;      // the half-line counter is in the even (second) field
    u64 cycles_per_line() const;    // CPU cycles per video line (two half lines), 0 without HLW
    u64 cycles_per_half_line() const;
    u32 half_line_count() const noexcept { return count_; }
    // Diagnostics: where each field starts, the half lines of a frame, and the
    // pending half-line event (0 = none scheduled; its due time if any).
    u32 odd_field_first() const noexcept { return odd_first_; }
    u32 even_field_first() const noexcept { return even_first_; }
    u32 half_lines_total() const { return half_lines_odd() + half_lines_even(); }
    bool update_scheduled() const noexcept { return update_event_ != 0U; }
    std::optional<u64> update_due() const { return scheduler_.due_time(update_event_); }
    u32 xfb_address(bool bottom) const; // physical address of the field's frame buffer
    XfbField xfb_field(bool bottom) const;

    // Called when a field's output starts (`bottom` = the even field).
    void set_field_listener(std::function<void(bool bottom)> f) { field_listener_ = std::move(f); }
    u64 fields_started() const noexcept { return fields_; }
    // SI polling (Dolphin: SerialInterface UpdateDevices / GetPollXLines).
    void set_si_poll(std::function<u32()> x_lines, std::function<void()> poll) {
        si_x_lines_ = std::move(x_lines);
        si_poll_ = std::move(poll);
    }

    bool mmio_read(u32 offset, unsigned size, u64& value) override;
    bool mmio_write(u32 offset, unsigned size, u64 value) override;
    const char* mmio_name() const noexcept override { return "VI"; }
    std::string mmio_error() const override { return last_error_; }

private:
    u16 reg(u32 off) const { return regs_[off / 2U]; }
    u32 reg32(u32 off) const { return (u32{regs_[off / 2U]} << 16U) | regs_[off / 2U + 1U]; }
    u16 read16(u32 off) const;
    bool write16(u32 off, u16 v);
    u32 half_lines_odd() const;
    u32 half_lines_even() const;
    void update_parameters();
    void update(u64 ticks);
    void schedule_update();
    void schedule_update_from(u64 from);
    void update_interrupt();
    bool fail(std::string why) { last_error_ = std::move(why); return false; }

    core::Scheduler& scheduler_;
    ProcessorInterface& pi_;
    u64 cpu_hz_;
    std::array<u16, 0x40> regs_{};
    u32 count_{0};                   // half-line counter
    u64 last_line_start_{0};         // ticks at the start of the current line
    u32 next_si_poll_{15};           // half line of the next SI poll
    u32 odd_first_{0}, odd_last_{0}, even_first_{0}, even_last_{0};
    core::Scheduler::EventId update_event_{0};
    std::function<void(bool)> field_listener_;
    std::function<u32()> si_x_lines_;
    std::function<void()> si_poll_;
    u64 fields_{0};
    std::string last_error_;
};

} // namespace orca::hw
