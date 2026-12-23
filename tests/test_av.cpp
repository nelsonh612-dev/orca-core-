// Video Interface, Serial Interface + standard controller, Audio Interface.
// VI register values are the documented NTSC/PAL defaults (YAGCD 5.3).
#include "orca/hw/audio_interface.hpp"
#include "orca/hw/serial_interface.hpp"
#include "orca/hw/video_interface.hpp"
#include "orca/system/system.hpp"
#include "test_framework.hpp"
#include "test_port.hpp"

#include <cstdio>
#include <fstream>
#include <iterator>
#include <vector>

using namespace orca;
using namespace orca::hw;

namespace {
struct Rig {
    mem::Bus bus;
    core::Scheduler sched;
    ProcessorInterface pi{bus, nullptr};
    VideoInterface vi{sched, pi, 486000000ULL};
    void w16(u32 o, u16 v) { CHECK(vi.mmio_write(o, 2, v)); }
    void w32(u32 o, u32 v) { CHECK(vi.mmio_write(o, 4, v)); }
    u32 r32(u32 o) { u64 v = 0; CHECK(vi.mmio_read(o, 4, v)); return static_cast<u32>(v); }
    u16 r16(u32 o) { u64 v = 0; CHECK(vi.mmio_read(o, 2, v)); return static_cast<u16>(v); }
    void ntsc(bool interlaced = true) {
        w16(vi::VTR, 0x0F06); w32(vi::HTR0, 0x476901AD); w32(vi::HTR1, 0x02EA5140);
        w32(vi::VTO, 0x00030018); w32(vi::VTE, 0x00020019);
        w16(vi::DCR, static_cast<u16>(0x0001 | (interlaced ? 0 : vi::DCR_NIN)));
    }
    void pal() {
        w16(vi::VTR, 0x11F5); w32(vi::HTR0, 0x4B6A01B0); w32(vi::VTO, 0x00010023); w32(vi::VTE, 0x00000024);
        w16(vi::DCR, 0x0101);
    }
};
constexpr u64 kNtscField = 525ULL * 429ULL * 36ULL; // 8,108,100 CPU cycles = 59.94 Hz
constexpr u64 kPalField = 625ULL * 432ULL * 36ULL;  // 9,720,000 CPU cycles = 50 Hz exactly
} // namespace

// ------------------------------------------------------------ VI
TEST_CASE(vi_timing_from_documented_ntsc_and_pal_defaults) {
    Rig t;
    t.ntsc();
    const VideoTiming n = t.vi.timing();
    CHECK(n.valid);
    CHECK_EQ(n.half_line_pixels, 429U);
    CHECK_EQ(n.odd_half_lines, 525U);
    CHECK_EQ(n.even_half_lines, 525U);
    CHECK_EQ(t.vi.cycles_per_line(), 858U * 36U);
    CHECK_EQ(486000000ULL * 1000ULL / kNtscField, 59940ULL); // 59.940 Hz field rate
    Rig p;
    p.pal();
    const VideoTiming q = p.vi.timing();
    CHECK(q.valid);
    CHECK_EQ(q.odd_half_lines, 625U);
    CHECK_EQ(q.even_half_lines, 625U);
    CHECK_EQ(486000000ULL % kPalField, 0ULL);
    CHECK_EQ(486000000ULL / kPalField, 50ULL);              // exactly 50 Hz
}

// What the IPL / system menu leaves (Dolphin VideoInterface::Preset): an enabled
// 525-half-line interlaced timing, the format in DCR[9:8], the two display
// interrupts the SDK expects. The SDK's VIInit keeps an enabled VI (it rewrites
// the video mode word 0x800000CC to NTSC when it finds the VI off).
TEST_CASE(vi_preset_is_the_state_the_ipl_leaves) {
    Rig t;
    t.vi.preset(false);
    CHECK_EQ(t.r16(vi::DCR), 0x0001U);
    CHECK_EQ(t.r32(vi::HTR0), 0x476901ADU);                 // same as the documented NTSC value
    CHECK_EQ(t.r32(vi::HTR1), 0x02EA5140U);
    CHECK_EQ(t.r16(vi::VTR), 0x0006U);
    CHECK_EQ(t.r32(vi::DI0), 0x110701AEU);                 // ENB, VCT 263, HCT 430
    CHECK_EQ(t.r32(vi::DI1), 0x10010001U);
    CHECK_EQ(t.r16(vi::PICCONF), 0x2828U);
    const VideoTiming n = t.vi.timing();
    CHECK(n.valid);
    CHECK_EQ(n.odd_half_lines, 525U);
    CHECK_EQ(n.even_half_lines, 525U);
    CHECK_EQ(t.r16(vi::VICLK), 1U);                        // Dolphin: m_clock = IsNTSC(region): 54 MHz
    CHECK_EQ(t.vi.cycles_per_line(), 858U * 18U);
    Rig p;
    p.vi.preset(true);
    CHECK_EQ(p.r16(vi::DCR), 0x0101U);                     // format PAL
    CHECK_EQ(p.r16(vi::VICLK), 0U);                        // 27 MHz
    // DI0 (VCT 263, HCT 430 > HLW: the odd half line) fires when the counter
    // reaches half line 525, once a frame
    u64 fired = 0;
    while (auto e = t.sched.next_event_time()) {
        if (*e > 2U * 525U * 429U * 18U) break;
        t.sched.advance_to(*e);
        if ((t.r32(vi::DI0) & vi::DI_INT) != 0U) { fired = t.sched.now(); break; }
    }
    CHECK_EQ(fired, 525ULL * 429ULL * 18ULL);
}

TEST_CASE(vi_position_counters) {
    Rig t;
    CHECK_EQ(t.r16(vi::DPV), 1U); // counter at 0 (Dolphin: 1 + count / 2)
    t.ntsc();
    CHECK_EQ(t.r16(vi::DPV), 1U);
    CHECK_EQ(t.r16(vi::DPH), 1U);
    t.sched.advance_to(36 * 100);              // 100 pixels
    CHECK_EQ(t.r16(vi::DPH), 101U);
    t.sched.advance_to(36 * 858);              // one full line
    CHECK_EQ(t.r16(vi::DPV), 2U);
    CHECK_EQ(t.r16(vi::DPH), 1U);
    t.sched.advance_to(36ULL * 429 * 525);     // start of the second field: half line 525
    CHECK_EQ(t.r16(vi::DPV), 263U);
    CHECK_EQ(t.r16(vi::DPH), 430U);
    CHECK(t.vi.bottom_field());
    t.sched.advance_to(36ULL * 429 * 526);     // first full line of the second field
    CHECK_EQ(t.r16(vi::DPV), 264U);            // as documented: vcount 264
    t.sched.advance_to(36ULL * 429 * 1050 - 36);
    CHECK_EQ(t.r16(vi::DPV), 525U);            // last line of the frame
    t.sched.advance_to(36ULL * 429 * 1050);
    CHECK_EQ(t.r16(vi::DPV), 1U);              // wraps per frame
    CHECK(!t.vi.bottom_field());
    CHECK(t.vi.mmio_write(vi::DPV, 2, 77));    // read-only: ignored
    CHECK_EQ(t.r16(vi::DPV), 1U);
}

// Dolphin counts half lines over both fields whatever DCR[NIN] says, and
// changing the timing registers never moves the beam.
TEST_CASE(vi_counter_runs_over_both_fields_and_is_never_reset) {
    Rig t;
    t.ntsc(false);
    t.sched.advance_to(36ULL * 429 * 524);
    CHECK_EQ(t.r16(vi::DPV), 263U);
    t.sched.advance_to(36ULL * 429 * 525);
    CHECK_EQ(t.r16(vi::DPV), 263U);
    CHECK(t.vi.bottom_field());
    t.w16(vi::VTR, 0x0F06);                    // rewriting a timing register...
    t.w16(vi::DCR, 0x0001);                    // ...or DCR...
    CHECK_EQ(t.vi.half_line_count(), 525U);    // ...keeps the position
    t.w16(vi::DCR, 0x0000);                    // ENB off: the counter goes on (Dolphin)
    t.sched.advance_to(36ULL * 429 * 527);
    CHECK_EQ(t.vi.half_line_count(), 527U);
    t.w16(vi::DCR, vi::DCR_RST);               // RST clears the display interrupt registers, is not kept
    CHECK_EQ(t.r16(vi::DCR), 0U);
    CHECK_EQ(t.r32(vi::DI0), 0U);
}

TEST_CASE(vi_display_interrupt_fires_every_field_and_clears) {
    Rig t;
    std::vector<u64> times;
    t.pi.mmio_write(0x04, 4, pi::CAUSE_VI);
    t.ntsc();
    t.w32(vi::DI0, 0x110701AE);                // documented default: ENB, VCT 263, HCT 430 = field 2 start
    for (int i = 0; i < 3; ++i) {
        const u64 before = t.sched.now();
        while (!t.pi.line() && t.sched.now() < before + 2 * kNtscField) t.sched.advance_to(t.sched.now() + 1000);
        // find the exact firing time with the scheduler's next event logic
        times.push_back(t.sched.now());
        CHECK((t.r32(vi::DI0) & vi::DI_INT) != 0U);
        t.w32(vi::DI0, 0x110701AE | vi::DI_INT); // writing 1 to INT does not clear...
        CHECK(t.pi.line());
        t.w32(vi::DI0, 0x110701AE);              // ...writing 0 does
        CHECK(!t.pi.line());
    }
    CHECK(times[0] >= kNtscField && times[0] < kNtscField + 1000); // half line 525 = start of field 2
    CHECK(times[1] - times[0] > kNtscField * 2 - 2000 && times[1] - times[0] < kNtscField * 2 + 2000); // once per frame
    // exact period via the scheduler
    Rig e;
    e.pi.mmio_write(0x04, 4, pi::CAUSE_VI);
    e.ntsc();
    e.w32(vi::DI1, 0x10010001);                // VCT 1, HCT 1: frame start
    e.w32(vi::DI0, 0x110701AE);
    std::vector<u64> fires;
    for (int i = 0; i < 4; ++i) {
        while (e.sched.next_event_time() && !e.pi.line()) e.sched.advance_to(*e.sched.next_event_time());
        fires.push_back(e.sched.now());
        e.w32(vi::DI0, 0x110701AE); e.w32(vi::DI1, 0x10010001); // acknowledge both
    }
    CHECK_EQ(fires[1] - fires[0], kNtscField);  // DI1 (frame start) -> DI0 (field 2) = exactly one field
    CHECK_EQ(fires[2] - fires[1], kNtscField);
    CHECK_EQ(fires[3] - fires[2], kNtscField);
}

TEST_CASE(vi_byte_reads_give_one_half_of_a_register) {
    Rig t;
    t.ntsc();
    const u32 v = t.r32(0x00); // VTR and DCR
    u64 b = 0;
    for (u32 i = 0; i < 4; ++i) {
        CHECK(t.vi.mmio_read(i, 1, b));
        CHECK_EQ(b, (v >> (24U - 8U * i)) & 0xFFU);
    }
    CHECK(!t.vi.mmio_write(0x00, 1, 0)); // byte writes: not implemented (Dolphin: invalid)
}

// Dolphin stores the display interrupt register's high half as written,
// INT included, and updates the interrupt.
TEST_CASE(vi_display_interrupt_register_is_stored_as_written) {
    Rig t;
    t.pi.mmio_write(0x04, 4, pi::CAUSE_VI);
    t.ntsc();
    t.w32(vi::DI2, vi::DI_INT | vi::DI_ENB | (300U << 16) | 1U);
    CHECK_EQ(t.r32(vi::DI2), vi::DI_INT | vi::DI_ENB | (300U << 16) | 1U);
    CHECK(t.pi.line());
    t.w32(vi::DI2, vi::DI_INT | (300U << 16) | 1U); // mask off: no interrupt
    CHECK(!t.pi.line());
}

TEST_CASE(vi_field_listener_and_xfb) {
    Rig t;
    std::vector<std::pair<u64, bool>> fields;
    t.vi.set_field_listener([&](bool bottom) { fields.emplace_back(t.sched.now(), bottom); });
    t.ntsc();
    t.sched.advance_to(kNtscField * 4);
    // output at the first active half line of each field (Dolphin BeginField):
    // odd 3*EQU + PRB = 42, even 42 + 2*ACV + PSB(odd) + 3*EQU + PRB(even) - (PSB odd - even) = 567;
    // the half line n is processed by the event at (n + 1) half lines
    constexpr u64 hl = 36ULL * 429ULL;
    CHECK_EQ(fields.size(), 4U);
    if (fields.size() == 4U) {
        CHECK(!fields[0].second); CHECK(fields[1].second); CHECK(!fields[2].second); CHECK(fields[3].second);
        CHECK_EQ(fields[0].first, 43U * hl);
        CHECK_EQ(fields[1].first, 568U * hl);
        CHECK_EQ(fields[2].first - fields[0].first, 2U * kNtscField);
    }
    t.w32(vi::TFBL, 0x10000000U | (0x00300000U >> 5));
    t.w32(vi::BFBL, 0x10000000U | (0x00300500U >> 5));
    CHECK_EQ(t.vi.xfb_address(false), 0x00300000U);
    CHECK_EQ(t.vi.xfb_address(true), 0x00300500U);
    t.w32(vi::TFBL, 0x00123400U);
    CHECK_EQ(t.vi.xfb_address(false), 0x00123400U);
    // the bottom field uses the page-offset bit of TFBL (Dolphin: "POFF for XFB bottom is
    // connected to POFF for XFB top"): TFBL without it -> BFBL is a byte address
    CHECK_EQ(t.vi.xfb_address(true), 0x00300500U >> 5);

    // scan-out description: PICCONF STD 40 (x 32 = 1280 bytes), WPL 40 (x 16 = 640 pixels), ACV 240
    t.w16(vi::PICCONF, static_cast<u16>((40U << 8) | 40U));
    t.w16(vi::VTR, static_cast<u16>((240U << 4) | 6U));
    const hw::XfbField f = t.vi.xfb_field(false);
    CHECK_EQ(f.address, 0x00123400U); CHECK_EQ(f.width, 640U); CHECK_EQ(f.stride, 1280U); CHECK_EQ(f.height, 240U);
    t.w32(vi::TFBL, 0x10000000U | (0x00300000U >> 5));
    t.w16(vi::TFBL, 0x9000U);                  // bit 31 (CLRPOFF) clears POFF (Dolphin)
    CHECK_EQ(t.r16(vi::TFBL) & 0x1000U, 0U);
}

TEST_CASE(vi_clock_select_and_invalid_accesses) {
    Rig t;
    t.ntsc();
    CHECK(t.vi.mmio_write(vi::VICLK, 2, 1));   // 54 MHz: twice the pixel rate
    CHECK_EQ(t.vi.cycles_per_line(), 858U * 18U);
    u64 v = 0;
    CHECK(!t.vi.mmio_read(0x80, 2, v));
    CHECK(!t.vi.mmio_read(0x01, 2, v));
    CHECK(!t.vi.mmio_write(0x00, 1, 0));
}

// ------------------------------------------------------------ SI
namespace {
struct SiRig {
    mem::Bus bus;
    core::Scheduler sched;
    ProcessorInterface pi{bus, nullptr};
    VideoInterface vi{sched, pi, 486000000ULL};
    SerialInterface si{sched, pi};
    std::shared_ptr<StandardController> pad = std::make_shared<StandardController>();
    SiRig() { si.connect(0, pad); }
    void w(u32 o, u32 v) { CHECK(si.mmio_write(o, 4, v)); }
    u32 r(u32 o) { u64 v = 0; CHECK(si.mmio_read(o, 4, v)); return static_cast<u32>(v); }
    void transfer(unsigned ch, std::vector<u8> out, u32 in_len) {
        for (std::size_t i = 0; i < out.size(); i += 4) {
            u32 word = 0;
            for (std::size_t k = 0; k < 4; ++k) word = (word << 8) | (i + k < out.size() ? out[i + k] : 0);
            w(0x80 + static_cast<u32>(i), word);
        }
        const u32 masks = r(0x34) & (si::TCINTMSK | si::RDSTINTMSK); // keep the interrupt masks
        w(0x34, masks | (static_cast<u32>(out.size()) << 16) | (in_len << 8) | (ch << 1) | si::TSTART);
        CHECK((r(0x34) & si::TSTART) != 0U);
        sched.advance_to(sched.now() + 1);
        CHECK((r(0x34) & si::TSTART) == 0U);
    }
};
} // namespace

TEST_CASE(si_identify_origin_poll) {
    SiRig t;
    t.transfer(0, {0x00}, 3);
    CHECK_EQ(t.r(0x80) & 0xFFFFFF00U, 0x09000000U);  // Dolphin CreateStatusResponse(SI_GC_CONTROLLER): 09 00 00
    CHECK((t.r(0x34) & si::TCINT) != 0U);
    CHECK((t.r(0x34) & si::COMERR) == 0U);
    t.pad->state.stick_x = 0x84; t.pad->state.stick_y = 0x7A;
    t.transfer(0, {0x41}, 10);
    // origin (never calibrated: the power-on neutral state): [0x00][0x80] stick 0x80 0x80
    CHECK_EQ(t.r(0x80), 0x00808080U);
    CHECK(!t.pad->need_origin);
    t.pad->state.buttons = PadButtons::A | PadButtons::START | PadButtons::Z | PadButtons::LEFT;
    t.pad->state.trigger_r = 0xC0;
    t.transfer(0, {0x40, 0x03, 0x00}, 8);
    // [000 START Y X B A] = 0x11 (need-origin now clear), [1 L R Z U D R L] = 0x80|Z|LEFT = 0x91, stick 0x84 0x7A
    CHECK_EQ(t.r(0x80), 0x1191847AU);
    CHECK_EQ(t.r(0x84), 0x80800000U | 0xC0U);         // cstick centred, L = 0, R = 0xC0
}

TEST_CASE(si_errors_and_interrupts) {
    SiRig t;
    t.pi.mmio_write(0x04, 4, pi::CAUSE_SI);
    t.w(0x34, si::TCINTMSK);
    t.transfer(1, {0x00}, 3);                          // nothing on channel 1
    CHECK((t.r(0x34) & si::COMERR) != 0U);
    CHECK((t.r(0x38) & (si::SR_NOREP << si::sisr_shift(1))) != 0U);
    CHECK(t.pi.line());                                // TCINT & TCINTMSK
    t.w(0x34, si::TCINTMSK | si::TCINT);               // ack
    CHECK(!t.pi.line());
    t.w(0x38, si::SR_NOREP << si::sisr_shift(1));      // w1c
    CHECK_EQ(t.r(0x38), 0U);
    // Dolphin RunSIBuffer: a response of another length than INLNGTH is only logged;
    // COMERR is the result of the last transfer (no response), with no OVRUN/UNRUN
    t.transfer(0, {0x00}, 2);                          // device answers 3 bytes, 2 expected
    CHECK_EQ(t.r(0x38), 0U);
    CHECK_EQ(t.r(0x34) & si::COMERR, 0U);              // cleared by the successful transfer
    CHECK_EQ(t.r(0x80) >> 16, 0x0900U);                // first 2 bytes of the status
    t.transfer(0, {0x40, 0x03, 0x00}, 10);             // 8 bytes for 10 expected
    CHECK_EQ(t.r(0x38), 0U);
    CHECK_EQ(t.r(0x34) & si::COMERR, 0U);
    t.transfer(0, {0x40, 0x00, 0x00}, 8);              // Dolphin CMD_DIRECT: data in the current mode
    CHECK_EQ(t.r(0x84) & 0xFFFF0000U, 0x80800000U);
    CHECK_EQ(t.pad->analog_mode, 3U);
    CHECK(t.si.mmio_write(0x80, 4, 0x55000000U));
    CHECK(!t.si.mmio_write(0x34, 4, (1U << 16) | (8U << 8) | si::TSTART));
    CHECK(t.si.mmio_error().find("0x55") != std::string::npos);
    CHECK(t.si.mmio_write(0x04, 4, 0x12345678U));      // INBUF can be written (Dolphin: plain store)
    u64 inb = 0;
    CHECK(t.si.mmio_read(0x04, 4, inb));
    CHECK_EQ(inb, 0x12345678U);
}

// Dolphin: the VI polls the SI 15 half lines after each field boundary, then
// every 2 * X half lines; every channel answers or reports no response.
TEST_CASE(si_automatic_polling_follows_the_vi) {
    SiRig t;
    t.vi.set_si_poll([&] { return t.si.poll_x_lines(); }, [&] { t.si.poll(); });
    t.pad->state.buttons = PadButtons::B;
    t.w(0x30, (10U << 16) | 0x80U);                    // every 10 lines, channel 0 enabled
    t.w(0x00, 0x00400200U);                            // mode 2, sent while EN0 = 1: mode stays
    t.w(0x38, si::SISR_WR);
    CHECK_EQ(t.pad->analog_mode, 3U);
    t.w(0x30, 10U << 16);
    t.w(0x38, si::SISR_WR);                            // EN0 = 0: mode 2
    CHECK_EQ(t.pad->analog_mode, 2U);
    t.w(0x00, 0x00400300U);
    t.w(0x38, si::SISR_WR);
    CHECK_EQ(t.pad->analog_mode, 3U);
    t.w(0x30, (10U << 16) | 0x80U);
    t.sched.advance_to(t.sched.now() + 100000000);
    CHECK_EQ(t.r(0x38) & (si::SR_RDST << si::sisr_shift(0)), 0U); // no HLW yet: no half lines, no polling
    t.vi.mmio_write(vi::VTR, 2, 0x0F06); t.vi.mmio_write(vi::HTR0, 4, 0x476901AD);
    t.vi.mmio_write(vi::VTO, 4, 0x00030018); t.vi.mmio_write(vi::VTE, 4, 0x00020019);
    t.vi.mmio_write(vi::DCR, 2, 0x0001);
    const u64 start = t.sched.now(), hl = 36ULL * 429ULL;
    t.sched.advance_to(start + 16U * hl - 1U);
    CHECK_EQ(t.r(0x38) & (si::SR_RDST << si::sisr_shift(0)), 0U);
    t.sched.advance_to(start + 16U * hl);             // half line 15 processed
    CHECK((t.r(0x38) & (si::SR_RDST << si::sisr_shift(0))) != 0U);
    CHECK((t.r(0x34) & si::RDSTINT) != 0U);
    CHECK((t.r(0x38) & (si::SR_NOREP << si::sisr_shift(1))) != 0U); // nothing on channel 1
    CHECK_EQ(t.r(0x10) & 0xC0000000U, 0xC0000000U);   // its ERRSTAT and ERRLATCH
    CHECK_EQ(t.r(0x04), 0x22808080U);                 // B + need-origin bit; reading clears RDST0
    CHECK_EQ(t.r(0x38) & (si::SR_RDST << si::sisr_shift(0)), 0U);
    CHECK_EQ(t.r(0x34) & si::RDSTINT, 0U);
    t.sched.advance_to(start + 36U * hl);             // the next poll, 2 * 10 half lines later
    CHECK((t.r(0x38) & (si::SR_RDST << si::sisr_shift(0))) != 0U);
}

// ------------------------------------------------------------ AI
TEST_CASE(ai_sample_counter_rates_and_interrupt) {
    mem::Bus bus;
    core::Scheduler sched;
    ProcessorInterface pi(bus, nullptr);
    AudioInterface ai(sched, pi, 486000000ULL);
    auto w = [&](u32 o, u32 v) { CHECK(ai.mmio_write(o, 4, v)); };
    auto r = [&](u32 o) { u64 v = 0; CHECK(ai.mmio_read(o, 4, v)); return static_cast<u32>(v); };
    sched.advance_to(1000);
    CHECK_EQ(r(0x08), 0U);
    CHECK_EQ(r(0x00), ai::AISFR | ai::AIDFR);         // Dolphin Init: streaming 48 kHz, DMA 32 kHz
    // GameCube "48 kHz" = 108 MHz / 2248: one sample every 486e6 * 2248 / 108e6 = 10115.999.. cycles
    w(0x00, ai::PSTAT | ai::AISFR);
    sched.advance_to(1000 + 4855680 - 1);              // 480 samples = 480 * 2248 * 4.5 cycles = 4,855,680
    CHECK_EQ(r(0x08), 479U);
    sched.advance_to(1000 + 4855680);
    CHECK_EQ(r(0x08), 480U);
    w(0x00, 0);                                        // stop: counter frozen
    sched.advance_to(sched.now() + 1000000);
    CHECK_EQ(r(0x08), 480U);
    w(0x00, ai::SCRESET);
    CHECK_EQ(r(0x08), 0U);
    // 32 kHz with AIIT interrupt
    pi.mmio_write(0x04, 4, pi::CAUSE_AI);
    w(0x0C, 320);
    const u64 t0 = sched.now();
    w(0x00, ai::PSTAT | ai::AIINTMSK);                 // AISFR = 0: "32 kHz" = 108 MHz / 3372
    while (!pi.line() && sched.next_event_time()) sched.advance_to(*sched.next_event_time());
    CHECK(pi.line());
    CHECK_EQ(sched.now() - t0, 4855680ULL);            // 320 * 3372 * 4.5 cycles
    CHECK_EQ(r(0x08), 320U);
    CHECK((r(0x00) & ai::AIINT) != 0U);
    w(0x00, ai::PSTAT | ai::AIINTMSK | ai::AIINT);    // ack
    CHECK(!pi.line());
    // AIINTVLD is stored; the match still raises AIINT (Dolphin)
    w(0x00, ai::PSTAT | ai::AIINTMSK | ai::AIINTVLD);
    w(0x0C, r(0x08) + 10);
    sched.advance_to(sched.now() + 15187 * 20);
    CHECK((r(0x00) & ai::AIINTVLD) != 0U);
    CHECK((r(0x00) & ai::AIINT) != 0U);
    CHECK(ai.mmio_write(0x08, 4, 1000));               // AISCNT can be set; it counts on from there
    CHECK(r(0x08) >= 1000U && r(0x08) < 1010U);
}

// ------------------------------------------------------------ whole program
#ifdef ORCA_PROGRAMS_DIR
TEST_CASE(av_suite_program_video_input_audio) {
    std::ifstream in(ORCA_PROGRAMS_DIR "/av_suite.dol", std::ios::binary);
    const std::vector<u8> file((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    system::System sys({});
    test::TestPort port;
    port.cpu = &sys.cpu();
    sys.bus().map_mmio("test-port", test::TestPort::kPhysical, 0x1000, port);
    auto pad = std::make_shared<StandardController>();
    pad->state.buttons = PadButtons::A | PadButtons::START;
    pad->state.stick_x = 0xA0; pad->state.stick_y = 0x60;
    sys.si().connect(0, pad);
    std::string err;
    CHECK(sys.load_executable(file, err));
    const auto r = sys.run(400000000ULL);
    if (r.stop != ppc::StepResult::Halted)
        std::fprintf(stderr, "    av_suite stopped: %s (%s) pc=%08X\n", ppc::to_string(r.stop), sys.cpu().last_stop().reason.c_str(), sys.cpu().last_stop().pc);
    CHECK(r.stop == ppc::StepResult::Halted);
    const auto& L = port.log;
    for (u32 v : L) std::printf("    av_suite value %08X (%u)\n", v, v);
    CHECK_EQ(L.size(), 12U);
    if (L.size() != 12U) return;
    CHECK_EQ(L[0], 0x09000000U);                // SI identify: standard controller (Dolphin: 09 00 00)
    CHECK_EQ(L[1] >> 16, 0x0080U);              // origin buttons word
    CHECK_EQ(L[2], 0x1180A060U);                // poll: [START|A] [0x80] stick 0xA0 0x60
    CHECK_EQ(L[3] & 0x00080000U, 0x00080000U);  // channel 1: NOREP
    CHECK_EQ(L[4], 0x1180A060U);                // automatic polling: SIC0INBUFH (same bytes)
    CHECK_EQ(L[5], 3U);                         // three DI0 interrupts (field 2 start)
    CHECK(L[6] >= 2 * 675675U - 20U && L[6] <= 2 * 675675U + 20U); // one frame = 2 fields = 1,351,350 TB ticks
    CHECK(L[7] >= 2 * 675675U - 20U && L[7] <= 2 * 675675U + 20U);
    CHECK_EQ(L[8], 263U);                       // DPV latched in the handler at field 2 start
    CHECK_EQ(L[9], 1U);                         // AI interrupt flag seen
    CHECK(L[10] >= 480U && L[10] < 490U);       // AISCNT after the AIIT match
    CHECK(L[11] >= 404560U && L[11] <= 404660U); // 480 samples at 108 MHz / 2248 = 9.9911 ms = 404,640 TB ticks (40.5 MHz)
}
#endif

TEST_MAIN("av")
