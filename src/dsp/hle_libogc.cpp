// Orca Core — HLE of the two DSP ucodes of devkitPro's libogc, used by homebrew:
// libaesnd's mixer (AESND) and libasnd's (ASND). Ported from Dolphin's
// DSPHLE/UCodes/AESnd.cpp and ASnd.cpp (GPL-2.0-or-later, Dolphin Emulator Project),
// whose comments name the ucode's own labels; the libraries themselves are Zlib
// (libaesnd) and BSD-3-Clause (libasnd).
#include "orca/dsp/hle.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <utility>

namespace orca::dsp::hle {
namespace {

// Big-endian main memory (physical addresses)
struct Mem {
    Dsp& dsp;
    bool ok = true;
    u32 r32(u32 a) {
        std::array<u8, 4> b{};
        ok = ok && dsp.host().ram_read(a & 0x1FFFFFFFU, b);
        return u32{b[0]} << 24 | u32{b[1]} << 16 | u32{b[2]} << 8 | b[3];
    }
    u16 r16(u32 a) {
        std::array<u8, 2> b{};
        ok = ok && dsp.host().ram_read(a & 0x1FFFFFFFU, b);
        return static_cast<u16>(b[0] << 8 | b[1]);
    }
    void w32(u32 a, u32 v) {
        const std::array<u8, 4> b{static_cast<u8>(v >> 24), static_cast<u8>(v >> 16), static_cast<u8>(v >> 8), static_cast<u8>(v)};
        ok = ok && dsp.host().ram_write(a & 0x1FFFFFFFU, b);
    }
    void w16(u32 a, u16 v) {
        const std::array<u8, 2> b{static_cast<u8>(v >> 8), static_cast<u8>(v)};
        ok = ok && dsp.host().ram_write(a & 0x1FFFFFFFU, b);
    }
    // 16-bit words from / to main memory
    void read_words(u32 a, u16* out, std::size_t n) {
        std::vector<u8> b(2U * n);
        ok = ok && dsp.host().ram_read(a & 0x1FFFFFFFU, b);
        for (std::size_t i = 0; i < n; ++i) out[i] = static_cast<u16>(b[2 * i] << 8 | b[2 * i + 1]);
    }
    void write_words(u32 a, const u16* in, std::size_t n) {
        std::vector<u8> b(2U * n);
        for (std::size_t i = 0; i < n; ++i) { b[2 * i] = static_cast<u8>(in[i] >> 8); b[2 * i + 1] = static_cast<u8>(in[i]); }
        ok = ok && dsp.host().ram_write(a & 0x1FFFFFFFU, b);
    }
};

// The mail protocol both share: task switches and resets as the AX ucodes
class LibogcUcode : public Ucode {
public:
    using Ucode::Ucode;
    void start() override { dsp_.push_mail(kMailInit, false); }
    void mail(u32 m) override {
        if (task_switching()) { task_switch_param(m); return; }
        if ((m & 0xFFFF0000U) == 0xCDD10000U) {
            if (m == kCpuNewUcode) begin_task_switch();
            else if (m == kCpuReset) dsp_.reset(false);
            else warn_once("unknown 0xCDD1 command");
            return; // no mail in response
        }
        command(m);
    }
    void update() override { send_resume_if_needed(); }

protected:
    virtual void command(u32 m) = 0;
    void warn_once(const char* what) {
        char b[120];
        std::snprintf(b, sizeof b, "DSP HLE %s: %s", name(), what);
        dsp_.warn(b);
    }
    void check(Mem& mem) {
        if (!mem.ok) {
            char b[120];
            std::snprintf(b, sizeof b, "DSP HLE %s: a parameter or sample address is outside RAM", name());
            dsp_.fail(b);
        }
    }
};

// ---------------------------------------------------------------- AESND
constexpr u32 kAesndHash2010 = 0x008366AFU, kAesndHash2012 = 0x078066ABU, kAesndHashEduke32 = 0x5AD4D933U,
              kAesndHash2020 = 0x84C680A9U, kAesndHash2020Pad = 0xA02A6131U, kAesndHash2022Pad = 0x2E5E4100U,
              kAesndHash2023 = 0x002E5E41U;

class Aesnd final : public LibogcUcode {
public:
    using LibogcUcode::LibogcUcode;
    const char* name() const noexcept override { return "AESND (libogc)"; }

private:
    static constexpr u32 kFirstVoice = 0xFACE0010U, kNextVoice = 0xFACE0020U, kGetPb = 0xFACE0080U, kSend = 0xFACE0100U,
                         kTerminate = 0xFACEDEADU;
    static constexpr u32 kSamples = 96;              // 2 ms of 48 kHz stereo

    bool swap_lr() const { return hash_ != kAesndHash2010; }
    bool new_flags() const { return hash_ != kAesndHash2010 && hash_ != kAesndHash2012; }

    struct Pb {
        u32 out_buf, buf_start, buf_end, buf_curr;
        u16 yn1, yn2, pds;
        u32 freq;
        u16 counter;
        s16 left, right;
        u16 volume_l, volume_r;
        u32 delay, flags;
    };

    void command(u32 m) override {
        if (next_is_pb_) { pb_addr_ = m; next_is_pb_ = false; return; }
        switch (m) {
        case kFirstVoice:
            pb_in();
            out_.fill(0);
            mix();
            break;
        case kNextVoice:
            pb_in();
            mix();
            break;
        case kGetPb: next_is_pb_ = true; break;
        case kSend: {
            Mem mem{dsp_};
            std::array<u16, kSamples * 2> w{};
            for (std::size_t i = 0; i < w.size(); ++i) w[i] = static_cast<u16>(out_[i]);
            mem.write_words(pb_.out_buf, w.data(), w.size());
            check(mem);
            dsp_.push_mail(kMailSync, true);
            break;
        }
        case kTerminate:
            // MAIL_TERMINATE: broken before the 2022/2023 versions (the ucode never answers;
            // AESND_Reset would hang); answered always, as Dolphin does
            if (hash_ != kAesndHash2022Pad && hash_ != kAesndHash2023) warn_once("MAIL_TERMINATE is broken in this version (answered anyway)");
            dsp_.push_mail(kMailDone, true);
            break;
        default: warn_once("unknown command"); break; // no mail
        }
    }

    void pb_in() {
        Mem mem{dsp_};
        const u32 a = pb_addr_;
        pb_.out_buf = mem.r32(a + 0); pb_.buf_start = mem.r32(a + 4); pb_.buf_end = mem.r32(a + 8); pb_.buf_curr = mem.r32(a + 12);
        pb_.yn1 = mem.r16(a + 16); pb_.yn2 = mem.r16(a + 18); pb_.pds = mem.r16(a + 20);
        pb_.freq = mem.r32(a + 22); pb_.counter = mem.r16(a + 26);
        pb_.left = static_cast<s16>(mem.r16(a + 28)); pb_.right = static_cast<s16>(mem.r16(a + 30));
        pb_.volume_l = mem.r16(a + 32); pb_.volume_r = mem.r16(a + 34);
        pb_.delay = mem.r32(a + 36); pb_.flags = mem.r32(a + 40);
        check(mem);
    }
    void pb_out() {
        Mem mem{dsp_};
        const u32 a = pb_addr_;
        mem.w32(a + 0, pb_.out_buf); mem.w32(a + 4, pb_.buf_start); mem.w32(a + 8, pb_.buf_end); mem.w32(a + 12, pb_.buf_curr);
        mem.w16(a + 16, pb_.yn1); mem.w16(a + 18, pb_.yn2); mem.w16(a + 20, pb_.pds);
        mem.w32(a + 22, pb_.freq); mem.w16(a + 26, pb_.counter);
        mem.w16(a + 28, static_cast<u16>(pb_.left)); mem.w16(a + 30, static_cast<u16>(pb_.right));
        mem.w16(a + 32, pb_.volume_l); mem.w16(a + 34, pb_.volume_r);
        mem.w32(a + 36, pb_.delay); mem.w32(a + 40, pb_.flags);
        check(mem);
    }

    // the accelerator, as setup_accl leaves it: PCM, all coefficients 0
    void acc_setup(u16 format, u16 gain) {
        DspCore& c = dsp_.host().core();
        c.accelerator_write(0xFFD1U, format); // FORMAT
        c.accelerator_write(0xFFD4U, static_cast<u16>(pb_.buf_start >> 16)); c.accelerator_write(0xFFD5U, static_cast<u16>(pb_.buf_start));
        c.accelerator_write(0xFFD6U, static_cast<u16>(pb_.buf_end >> 16)); c.accelerator_write(0xFFD7U, static_cast<u16>(pb_.buf_end));
        c.accelerator_write(0xFFD8U, static_cast<u16>(pb_.buf_curr >> 16)); c.accelerator_write(0xFFD9U, static_cast<u16>(pb_.buf_curr));
        for (u16 k = 0; k < 16; ++k) c.accelerator_write(static_cast<u16>(0xFFA0U + k), 0);
        c.accelerator_write(0xFFDAU, pb_.pds); // PRED_SCALE
        c.accelerator_write(0xFFDBU, pb_.yn1);
        c.accelerator_write(0xFFDCU, pb_.yn2);
        c.accelerator_write(0xFFDEU, gain); // GAIN
        c.clear_pending_exceptions();
    }
    s16 acc_sample() {
        DspCore& c = dsp_.host().core();
        u16 v = 0;
        if (!c.accelerator_read(0xFFDDU, v)) { dsp_.fail(std::string("DSP HLE AESND: accelerator: ") + c.error()); return 0; }
        if ((c.pending_exceptions() & (1U << 5)) != 0U) {
            // exception 5 (end of the sample): the ucode's handler writes back the
            // accelerator's own state, which lets it read on
            c.clear_pending_exceptions();
            u16 y1 = 0, y2 = 0, ps = 0;
            c.accelerator_read(0xFFDBU, y1);
            c.accelerator_read(0xFFDCU, y2);
            c.accelerator_read(0xFFDAU, ps);
            c.accelerator_write(0xFFDBU, y1);
            c.accelerator_write(0xFFDCU, y2);
            c.accelerator_write(0xFFDAU, ps);
        }
        return static_cast<s16>(v);
    }

    void mix() {
        const u32 pause = new_flags() ? 0x08U : 0x04U;
        const u32 fmask = new_flags() ? 7U : 3U;
        const bool paused = (pb_.flags & pause) != 0U, running = (pb_.flags & 0x40000000U) != 0U;
        if (!paused && running && pb_.buf_start != 0U) {
            const u32 format = pb_.flags & fmask;
            const bool b16 = (format & 2U) != 0U;
            if (hash_ == kAesndHashEduke32 && format != 1U && format != 3U && format != 5U)
                warn_once("the EDuke32 version does not handle this sample format correctly");
            acc_setup(b16 ? 0x000AU : 0x0019U, b16 ? 0x0800U : 0x0100U);
            u32 delay = pb_.delay, index = 0, remaining = kSamples;
            if (delay != 0U) {
                while (remaining != 0U) {
                    --remaining;
                    --delay;
                    if (delay == 0U) break;
                    ++index;
                }
                pb_.delay = delay;
            }
            while (remaining != 0U) {
                --remaining;
                s32 r = out_[index * 2 + 0] + pb_.right, l = out_[index * 2 + 1] + pb_.left;
                out_[index * 2 + 0] = static_cast<s16>(std::clamp(r, -32768, 32767));
                out_[index * 2 + 1] = static_cast<s16>(std::clamp(l, -32768, 32767));
                ++index;
                const u32 counter = u32{pb_.counter} + pb_.freq;
                pb_.counter = static_cast<u16>(counter);
                u16 steps = static_cast<u16>(counter >> 16);
                if (steps >= 1U) {
                    s16 nl = 0, nr = 0;
                    const bool stereo = (format & 1U) != 0U, unsig = (format & 4U) != 0U;
                    while (steps >= 1U) {
                        --steps;
                        nr = acc_sample();
                        nl = stereo ? acc_sample() : nr;
                    }
                    if (unsig) { nr = static_cast<s16>(nr ^ 0x8000); nl = static_cast<s16>(nl ^ 0x8000); }
                    if (swap_lr()) std::swap(nr, nl);
                    pb_.left = static_cast<s16>(std::clamp((s32{nl} * pb_.volume_l) >> 8, -32768, 32767));
                    pb_.right = static_cast<s16>(std::clamp((s32{nr} * pb_.volume_r) >> 8, -32768, 32767));
                }
            }
            DspCore& c = dsp_.host().core();
            u16 hi = 0, lo = 0;
            c.accelerator_read(0xFFDAU, pb_.pds);
            c.accelerator_read(0xFFDCU, pb_.yn2);
            c.accelerator_read(0xFFDBU, pb_.yn1);
            c.accelerator_read(0xFFD8U, hi);
            c.accelerator_read(0xFFD9U, lo);
            pb_.buf_curr = u32{hi} << 16 | lo;
        }
        pb_.flags |= 0x00100000U; // VOICE_FINISHED
        pb_out();
        dsp_.push_mail(kMailSync, true);
    }

    bool next_is_pb_{false};
    u32 pb_addr_{0};
    Pb pb_{};
    std::array<s16, kSamples * 2> out_{};
};

// ---------------------------------------------------------------- ASND
constexpr u32 kAsndHash2008 = 0x8D69A19BU, kAsndHash2009 = 0xCC2FD441U, kAsndHash2011 = 0xA81582E2U, kAsndHash2020 = 0xDBBEEB61U,
              kAsndHash2020Pad = 0xBAD876EFU, kAsndHashDesertBus2011 = 0xFA9C576FU, kAsndHashDesertBus2012 = 0x614DD145U,
              kAsndHash2024 = 0x5DBF8BF1U, kAsndHash2024Pad = 0x373A950EU;

class Asnd final : public LibogcUcode {
public:
    using LibogcUcode::LibogcUcode;
    const char* name() const noexcept override { return "ASND (libogc)"; }

private:
    static constexpr u32 kSamples = 1024, kRate = 48000;
    static constexpr u32 kInBytes = 0x20, kInByteMask = kInBytes - 1U, kInWordMask = kInBytes / 2U - 1U;

    bool swap_lr() const {
        return hash_ == kAsndHash2008 || hash_ == kAsndHash2009 || hash_ == kAsndHash2011 || hash_ == kAsndHash2020 || hash_ == kAsndHash2020Pad;
    }
    bool new_flags() const { return hash_ != kAsndHash2008 && hash_ != kAsndHash2009; }

    struct Voice {
        u32 out_buf, delay, flags, start, end, freq;
        s16 left, right;
        u32 counter;
        u16 vol_l, vol_r;
        u32 start2, end2;
        u16 vol2_l, vol2_r;
        u32 backup, ticks, cb, pad;
    };

    void command(u32 m) override {
        if (next_is_voice_) { voice_addr_ = m; next_is_voice_ = false; return; }
        switch (m & 0xFFFFU) {
        case 0x0111: voice_in(); out_.fill(0); mix(); break;               // input samples
        case 0x0112: {                                                      // input samples 2 (unused)
            voice_in();
            Mem mem{dsp_};
            mem.read_words(v_.out_buf, out_.data(), out_.size());
            check(mem);
            mix();
            break;
        }
        case 0x0123: next_is_voice_ = true; break;                          // voice data address next
        case 0x0222: voice_in(); mix(); break;                              // next samples
        case 0x0666: {                                                      // send samples
            Mem mem{dsp_};
            mem.write_words(v_.out_buf, out_.data(), out_.size());
            check(mem);
            dsp_.push_mail(kMailSync, true);
            break;
        }
        case 0x0777: dsp_.push_mail(0x00000000U, false); break;             // ROM dump word (unused)
        case 0x0888: dsp_.push_mail(0x22640000U, false); break;             // test (unused)
        case 0x0999:                                                        // terminate
            dsp_.push_mail(hash_ != kAsndHash2008 ? kMailDone : kMailSync, true);
            break;
        default: warn_once("unknown command"); dsp_.push_mail(kMailSync, true); break;
        }
    }

    void voice_in() {
        Mem mem{dsp_};
        const u32 a = voice_addr_;
        v_.out_buf = mem.r32(a); v_.delay = mem.r32(a + 4); v_.flags = mem.r32(a + 8); v_.start = mem.r32(a + 12);
        v_.end = mem.r32(a + 16); v_.freq = mem.r32(a + 20);
        v_.left = static_cast<s16>(mem.r16(a + 24)); v_.right = static_cast<s16>(mem.r16(a + 26));
        v_.counter = mem.r32(a + 28); v_.vol_l = mem.r16(a + 32); v_.vol_r = mem.r16(a + 34);
        v_.start2 = mem.r32(a + 36); v_.end2 = mem.r32(a + 40); v_.vol2_l = mem.r16(a + 44); v_.vol2_r = mem.r16(a + 46);
        v_.backup = mem.r32(a + 48); v_.ticks = mem.r32(a + 52); v_.cb = mem.r32(a + 56); v_.pad = mem.r32(a + 60);
        check(mem);
    }
    void voice_out() {
        Mem mem{dsp_};
        const u32 a = voice_addr_;
        mem.w32(a, v_.out_buf); mem.w32(a + 4, v_.delay); mem.w32(a + 8, v_.flags); mem.w32(a + 12, v_.start);
        mem.w32(a + 16, v_.end); mem.w32(a + 20, v_.freq);
        mem.w16(a + 24, static_cast<u16>(v_.left)); mem.w16(a + 26, static_cast<u16>(v_.right));
        mem.w32(a + 28, v_.counter); mem.w16(a + 32, v_.vol_l); mem.w16(a + 34, v_.vol_r);
        mem.w32(a + 36, v_.start2); mem.w32(a + 40, v_.end2); mem.w16(a + 44, v_.vol2_l); mem.w16(a + 46, v_.vol2_r);
        mem.w32(a + 48, v_.backup); mem.w32(a + 52, v_.ticks); mem.w32(a + 56, v_.cb); mem.w32(a + 60, v_.pad);
        check(mem);
    }
    void change_buffer() {
        v_.vol_l = v_.vol2_l; v_.vol_r = v_.vol2_r;
        v_.end = v_.end2; v_.start = v_.start2; v_.backup = v_.start2;
        if ((v_.flags & (new_flags() ? (1U << 8) : (1U << 2))) == 0U) { v_.start2 = 0; v_.end2 = 0; }
    }
    void load_samples(u32 addr) {
        Mem mem{dsp_};
        mem.read_words(addr, in_.data(), kInBytes / 2U);
        check(mem);
    }

    std::pair<s16, s16> read_sample(u32 format) const {
        const u32 i = (v_.start >> 1) & kInWordMask;
        const auto swap16 = [](u16 x) { return static_cast<s16>(static_cast<u16>(x << 8 | x >> 8)); };
        switch (format) {
        case 0: { s16 r = static_cast<s16>(in_[i]); if ((v_.start & 1U) == 0U) r = static_cast<s16>(r >> 8); r = static_cast<s16>(r << 8); return {r, r}; }
        case 1: { const s16 r = static_cast<s16>(in_[i]); return {r, r}; }
        case 2: { const u16 s = in_[i]; return {static_cast<s16>(s & 0xFF00U), static_cast<s16>(s << 8)}; }
        case 3: return {static_cast<s16>(in_[i]), static_cast<s16>(in_[i + 1])};
        case 4: { s16 r = static_cast<s16>(in_[i]); if ((v_.start & 1U) == 0U) r = static_cast<s16>(r >> 8); r = static_cast<s16>(r << 8); r = static_cast<s16>(r ^ 0x8000); return {r, r}; }
        case 5: { const s16 r = swap16(in_[i]); return {r, r}; }
        case 6: { const u16 s = static_cast<u16>(in_[i] ^ 0x8080U); return {static_cast<s16>(s & 0xFF00U), static_cast<s16>(s << 8)}; }
        default: return {swap16(in_[i]), swap16(in_[i + 1])};
        }
    }

    void mix() {
        const u32 format = v_.flags & (new_flags() ? 7U : 3U);
        const u32 step = v_.flags >> 16;
        const u32 pause = new_flags() ? (1U << 9) : (1U << 5);
        if ((v_.flags & pause) == 0U) {
            bool skip = false;
            if (v_.start == 0U) {
                change_buffer();
                skip = v_.start == 0U;
            }
            if (!skip) {
                u32 off = 0;
                u16 remaining = kSamples;
                if (v_.delay != 0U) {
                    v_.right = 0; v_.left = 0;
                    u16 rd = remaining;
                    while (true) {
                        off += 2;
                        --rd;
                        if (rd == 0U) { remaining = 0; break; }
                        --v_.delay;
                        if (v_.delay == 0U) { remaining = 0; break; }
                    }
                }
                load_samples(v_.start & ~kInByteMask);
                while (remaining > 0U) {
                    --remaining;
                    s32 r = static_cast<s16>(out_[off]) + v_.right;
                    out_[off++] = static_cast<u16>(std::clamp(r, -32768, 32767));
                    s32 l = static_cast<s16>(out_[off]) + v_.left;
                    out_[off++] = static_cast<u16>(std::clamp(l, -32768, 32767));
                    v_.counter += v_.freq;
                    if (v_.counter >= kRate) {
                        if (v_.freq <= kRate) {
                            v_.counter -= kRate;
                            v_.start += step;
                        } else {
                            while (v_.counter >= kRate) {
                                v_.counter -= kRate;
                                v_.start += step;
                                if ((v_.start & kInByteMask) == 0U) load_samples(v_.start & ~kInByteMask);
                            }
                        }
                        if (v_.start >= v_.end) {
                            change_buffer();
                            if (v_.start == 0U) { v_.right = 0; v_.left = 0; continue; }
                            load_samples(v_.start & ~kInByteMask);
                        }
                        if (((v_.start >> 1) & kInWordMask) == 0U) load_samples(v_.start);
                        auto [nl, nr] = read_sample(format);
                        if (swap_lr()) std::swap(nr, nl);
                        v_.left = static_cast<s16>((s32{nl} * v_.vol_l) >> 8);
                        v_.right = static_cast<s16>((s32{nr} * v_.vol_r) >> 8);
                    }
                }
                if (v_.start == 0U) change_buffer();
            }
        }
        voice_out();
        dsp_.push_mail(kMailSync, true);
    }

    bool next_is_voice_{false};
    u32 voice_addr_{0};
    Voice v_{};
    std::array<u16, kInBytes> in_{}; // 0x20 words, of which 0x10 are used (one more may be read)
    std::array<u16, kSamples * 2> out_{};
};

} // namespace

std::unique_ptr<Ucode> make_libogc_ucode(Dsp& dsp, u32 hash) {
    switch (hash) {
    case kAesndHash2010: case kAesndHash2012: case kAesndHashEduke32: case kAesndHash2020: case kAesndHash2020Pad:
    case kAesndHash2022Pad: case kAesndHash2023:
        return std::make_unique<Aesnd>(dsp, hash);
    case kAsndHash2008: case kAsndHash2009: case kAsndHash2011: case kAsndHash2020: case kAsndHash2020Pad:
    case kAsndHashDesertBus2011: case kAsndHashDesertBus2012: case kAsndHash2024: case kAsndHash2024Pad:
        return std::make_unique<Asnd>(dsp, hash);
    default: return nullptr;
    }
}

} // namespace orca::dsp::hle
