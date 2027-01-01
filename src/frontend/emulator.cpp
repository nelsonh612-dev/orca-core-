#include "orca/frontend/emulator.hpp"
#include <filesystem>
#include <ctime>

#include "orca/video/xfb.hpp"

#include <algorithm>
#include <array>
#include <fstream>
#include <iterator>
#include <optional>
#include "orca/core/host_timer.hpp"

#include <cstdio>
#include <cstring>

namespace orca::frontend {

namespace {
constexpr u32 kGekkoPvr = 0x00083214U, kBroadwayPvr = 0x00087102U;
constexpr std::size_t kMaxAudio = 48000U * 2U / 2U; // half a second of stereo samples
} // namespace

Emulator::Emulator(Settings settings) : settings_(std::move(settings)) {}
Emulator::~Emulator() { flush_memory_cards(); }

namespace {
// Seconds since 2000-01-01 in local time (Dolphin: GetLocalTimeSinceJan1970 - GC_EPOCH).
u32 local_seconds_since_2000() {
    const std::time_t now = std::time(nullptr);
    std::tm local{}, utc{};
#if defined(_WIN32)
    localtime_s(&local, &now);
    gmtime_s(&utc, &now);
#else
    localtime_r(&now, &local);
    gmtime_r(&now, &utc);
#endif
    local.tm_isdst = 0;
    utc.tm_isdst = 0;
    const auto offset = static_cast<long long>(std::difftime(std::mktime(&local), std::mktime(&utc)));
    return static_cast<u32>(static_cast<long long>(now) + offset - 946684800LL);
}
} // namespace

// Dolphin's default slot A device: a memory card formatted with the SRAM's flash
// ID for slot A, its counter bias and language (EXI.cpp, GCMemcard::Format).
bool Emulator::insert_default_memory_card(std::string& error) {
    const u32 mbit = hw::memcard::kMbit2043;
    std::vector<u8> image;
    if (!settings_.memcard_dir.empty() && game_id_.size() >= 4U) {
        const char r = game_id_[3];
        const char* region = r == 'P' || r == 'D' || r == 'F' || r == 'S' || r == 'I' || r == 'X' || r == 'Y' ? "EUR"
                             : r == 'J' ? "JAP" : "USA";
        std::error_code ec;
        std::filesystem::create_directories(settings_.memcard_dir, ec);
        memcard_path_ = settings_.memcard_dir + "/MemoryCardA." + region + ".raw";
        std::ifstream in(memcard_path_, std::ios::binary);
        if (in) image.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        if (!image.empty() && image.size() != static_cast<std::size_t>(mbit) * hw::memcard::kBytesPerMbit) {
            error = "memory card file " + memcard_path_ + " does not hold a 2043-block card";
            return false;
        }
    }
    const bool fresh = image.empty();
    if (fresh) {
        image.assign(static_cast<std::size_t>(mbit) * hw::memcard::kBytesPerMbit, 0xFF);
        const auto& sram = sys_->ipl().sram();
        std::array<u8, 12> flash_id{};
        for (std::size_t i = 0; i < 12U; ++i) flash_id[i] = sram[0x14U + i];
        const u32 bias = (u32{sram[0x0C]} << 24) | (u32{sram[0x0D]} << 16) | (u32{sram[0x0E]} << 8) | sram[0x0F];
        const bool shift_jis = game_id_.size() >= 4U && game_id_[3] == 'J';
        hw::memcard::format(image, flash_id, mbit, shift_jis, bias, sram[0x12], local_seconds_since_2000());
    }
    if (!sys_->insert_memory_card(0, mbit, std::move(image), error, false)) return false;
    if (fresh && !memcard_path_.empty()) {
        if (auto* c = sys_->memory_card(0)) {
            // written now so the card the game sees is the one kept
            std::ofstream out(memcard_path_, std::ios::binary | std::ios::trunc);
            out.write(reinterpret_cast<const char*>(c->image().data()), static_cast<std::streamsize>(c->image().size()));
        }
    }
    return true;
}

void Emulator::flush_memory_cards() {
    if (!sys_ || memcard_path_.empty()) return;
    hw::MemoryCard* c = sys_->memory_card(0);
    if (c == nullptr || !c->dirty()) return;
    const std::string tmp = memcard_path_ + ".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(c->image().data()), static_cast<std::streamsize>(c->image().size()));
        if (!out) return; // kept dirty: tried again later
    }
    std::error_code ec;
    std::filesystem::rename(tmp, memcard_path_, ec);
    if (!ec) c->clear_dirty();
}

u64 Emulator::cpu_hz() const noexcept { return sys_ ? sys_->clocks().cpu_hz : 0; }

bool Emulator::make_system(bool wii, std::string& error) {
    system::SystemConfig cfg;
    cfg.console = wii ? system::Console::Wii : system::Console::GameCube;
    cfg.pvr = wii ? kBroadwayPvr : kGekkoPvr;
    cfg.use_jit = settings_.jit;
    cfg.fast_disc_speed = settings_.fast_disc_speed;
    cfg.jit_overshoot = settings_.jit_overshoot;
    cfg.jit_fast_fp = settings_.jit_fast_fp;
    cfg.jit_fastmem = settings_.jit_fastmem;
    // DSP ROM dumps (big-endian 16-bit words)
    std::vector<u16> irom, coef;
    const auto words = [](const std::string& path, std::size_t n, std::vector<u16>& out) {
        if (path.empty()) return false;
        std::ifstream in(path, std::ios::binary);
        const std::vector<u8> b((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        if (b.size() != n * 2U) return false;
        out.resize(n);
        for (std::size_t i = 0; i < n; ++i) out[i] = static_cast<u16>(b[2 * i] << 8 | b[2 * i + 1]);
        return true;
    };
    const bool roms = words(settings_.dsp_irom_file, dsp::kIromWords, irom) && words(settings_.dsp_coef_file, dsp::kCoefWords, coef);
    if (!roms && (!settings_.dsp_irom_file.empty() || !settings_.dsp_coef_file.empty())) {
        error = "DSP: the ROM dumps must be 8192 (IROM) and 4096 (COEF) bytes";
        return false;
    }
    cfg.dsp_hle = roms ? false : settings_.dsp_hle;
    if (wii) {
        if (settings_.nand_dir.empty()) { error = "Wii: no NAND directory configured"; return false; }
        ios::NandFs nand(settings_.nand_dir);
        if (!nand.load(error)) return false;
        ios::FsMeta m;
        if (nand.metadata(0, 0, "/shared2/sys/SYSCONF", m) != 0 && !ios::create_nand(nand, settings_.new_nand, error))
            return false;
        cfg.nand_root = settings_.nand_dir;
        cfg.key_dirs = settings_.key_dirs;
        // keys are needed only by encrypted partitions; WiiPartition names the missing one
        if (!settings_.wii_key_file.empty() && !disc::load_wii_key_file(settings_.wii_key_file, cfg.wii_keys, 0, error)) return false;
    }
    sys_ = std::make_unique<system::System>(cfg);
    // Dolphin's IPL device: the SRAM language from the settings, the RTC at the
    // host's local time (GetEmulatedTime with GC_EPOCH)
    sys_->ipl().set_sram(hw::exi_ipl::default_sram(settings_.gc_language));
    sys_->ipl().set_rtc(local_seconds_since_2000());
    if (roms && !(sys_->dsp().core().load_irom(irom) && sys_->dsp().core().load_coef(coef))) {
        error = "DSP: the ROM dumps were rejected";
        sys_.reset();
        return false;
    }
    if (wii && !sys_->nand_error().empty()) { error = "NAND: " + sys_->nand_error(); sys_.reset(); return false; }
    wii_ = wii;
    for (unsigned p = 0; p < 4; ++p) pads_[p] = std::make_shared<hw::StandardController>();
    sys_->si().connect(0, pads_[0]); // one controller plugged in; others when they send input
    sys_->set_field_listener([this](bool bottom) {
        field_seen_ = true;
        field_bottom_ = bottom;
        ++fields_seen_;
    });
    sys_->mixer().set_sink([this](std::span<const s16> f) {
        std::lock_guard<std::mutex> lock(audio_mutex_);
        audio_.insert(audio_.end(), f.begin(), f.end());
        while (audio_.size() > kMaxAudio) { audio_.pop_front(); ++dropped_; }
    });
    return true;
}

bool Emulator::load_disc(std::unique_ptr<disc::DiscReader> file, std::string& error) {
    // the image file's format (ISO/GCM, CISO, WBFS, GCZ) is detected here
    auto d = disc::open_image(std::move(file), &format_, error);
    if (!d) return false;
    std::array<u8, 0x20> id{};
    if (!d->read(0, id)) { error = "the disc image is unreadable"; return false; }
    const auto word = [&](std::size_t o) { return static_cast<u32>(id[o]) << 24 | static_cast<u32>(id[o + 1]) << 16 | static_cast<u32>(id[o + 2]) << 8 | id[o + 3]; };
    const bool wii = word(0x18) == disc::kWiiMagic;
    if (!wii && word(0x1C) != disc::kGameCubeMagic) { error = "not a GameCube or Wii disc image (no magic word)"; return false; }
    if (!make_system(wii, error)) return false;
    game_id_.assign(reinterpret_cast<const char*>(id.data()), 6);
    memcard_path_.clear();
    if (!wii && !insert_default_memory_card(error)) { sys_.reset(); return false; }
    sys_->insert_disc(std::move(d));
    if (!(wii ? sys_->boot_wii_disc(error) : sys_->boot_disc(error))) { sys_.reset(); return false; }
    return true;
}

bool Emulator::load_executable(std::vector<u8> file, bool wii, std::string& error) {
    if (!make_system(wii, error)) return false;
    if (!sys_->load_executable(file, error)) { sys_.reset(); return false; }
    game_id_.clear();
    return true;
}

bool Emulator::capture_frame() {
    if (!sys_) return false;
    // the field the VI started last (Dolphin OutputField: odd = top, even = bottom)
    const hw::XfbField f = sys_->vi().xfb_field(field_bottom_);
    char b[160];
    if (f.width == 0U || f.height == 0U) {
        std::snprintf(b, sizeof b, "the VI shows a %ux%u field", f.width, f.height);
        capture_failure_ = b;
        return false;
    }
    if (deferred_present_) {
        frame_.gpu = {};
        frame_.rgba.clear();
        frame_.width = f.width;
        frame_.height = f.height;
        frame_field_ = f;
        ++frame_.number;
        ++captured_;
        return true;
    }
    if (gpu_presenter_) {
        const gpu::Gpu::GpuField g = sys_->gpu().gpu_field(f.address, f.width, f.height, f.stride);
        if (g.valid && gpu_presenter_(g.handle)) {
            frame_.gpu = g;
            frame_.rgba.clear();
            frame_.width = f.width;
            frame_.height = f.height;
            frame_field_ = f;
            ++frame_.number;
            ++gpu_frames_;
            ++captured_;
            return true;
        }
    }
    frame_.gpu = {};
    frame_field_ = f;
    if (!decode_field()) return false;
    frame_.width = f.width;
    frame_.height = f.height;
    ++frame_.number;
    ++captured_;
    return true;
}

bool Emulator::decode_field() {
    const hw::XfbField& f = frame_field_;
    char b[160];
    std::vector<u8> raw(static_cast<std::size_t>(f.stride) * f.height);
    if (const mem::BusStatus st = sys_->bus().dma_read(f.address, raw); st != mem::BusStatus::Ok) {
        std::snprintf(b, sizeof b, "XFB %ux%u stride %u at %08X: bus status %d", f.width, f.height, f.stride, f.address,
                      static_cast<int>(st));
        capture_failure_ = b;
        return false;
    }
    if (!video::decode_xfb(raw, f.width, f.height, f.stride, frame_.rgba)) {
        std::snprintf(b, sizeof b, "XFB %ux%u stride %u at %08X: rows do not fit the stride", f.width, f.height, f.stride,
                      f.address);
        capture_failure_ = b;
        return false;
    }
    return true;
}

bool Emulator::frame_rgba() {
    if (!sys_ || frame_.width == 0U) return false;
    if (!frame_.rgba.empty()) return true;
    return decode_field();
}

bool Emulator::run_frame() {
    if (!sys_) { error_ = "nothing loaded"; return false; }
    const u64 slice = sys_->clocks().cpu_hz / 2000U; // 0.5 ms
    const u64 limit = sys_->clocks().cpu_hz / 10U;
    field_seen_ = false;
    u64 ran = 0;
    while (!field_seen_ && ran < limit) {
        system::RunResult r;
        {
            const core::HostTimer timer(run_ns_);
            r = sys_->run(slice);
        }
        if (pc_samples_.size() < 4096U) { ++pc_samples_[sys_->cpu().state().pc]; ++pc_sample_total_; }
        ran += r.cycles;
        cycles_ += r.cycles;
        if (r.device_stop) { error_ = r.device_error; return false; }
        if (r.stop != ppc::StepResult::Executed) {
            const auto& st = sys_->cpu().last_stop();
            char where[48];
            std::snprintf(where, sizeof where, " at %08X (%08X)", st.pc, st.instruction);
            error_ = std::string("the CPU stopped: ") + ppc::to_string(r.stop) + where;
            if (!st.reason.empty()) error_ += ": " + st.reason;
            return false;
        }
        if (r.cycles == 0U) { error_ = "no progress"; return false; }
        if (halted_by_guest()) return false;
    }
    if (field_seen_) {
        (void)capture_frame();
        if (++fields_since_flush_ >= 300U) { // about every 5 s of emulated video
            fields_since_flush_ = 0;
            flush_memory_cards();
        }
    }
    return true;
}

namespace {
// Physical address of an effective address in the usual BAT layout games use
// (0x8/0x9 cached, 0xC/0xD uncached).
std::optional<u32> bat_physical(u32 ea) {
    if (ea < 0x80000000U) return std::nullopt;
    return ea & 0x3FFFFFFFU;
}
} // namespace

bool Emulator::read_guest32(u32 ea, u32& v) {
    const auto pa = bat_physical(ea);
    return pa && sys_->bus().read32(*pa, v) == mem::BusStatus::Ok;
}

// OSPanic(file, line, format, ...) is variadic, so its prologue stores r3-r10 in
// its frame, one after another: find file, line and format (a text with '%')
// next to each other above r1 and print the format with the words that follow
// (r6-r10; integer and string conversions; floating-point ones are in FPRs).
std::string Emulator::panic_message(u32 sp) {
    const auto raw = [&](u32 ea, std::string& out) {
        out.clear();
        const auto pa = bat_physical(ea);
        if (!pa) return false;
        for (u32 i = 0; i < 256U; ++i) {
            u8 c = 0;
            if (sys_->bus().read8(*pa + i, c) != mem::BusStatus::Ok) return false;
            if (c == 0U) return true;
            if (c != '\n' && c != '\t' && (c < 0x20U || c > 0x7EU)) return false;
            out += static_cast<char>(c);
        }
        return true;
    };
    std::string fmt, t;
    for (u32 a = sp; a < sp + 0x800U; a += 4) {
        u32 file = 0, line = 0, f = 0;
        if (!read_guest32(a, file) || !read_guest32(a + 4U, line) || !read_guest32(a + 8U, f)) return {};
        if (line > 100000U || guest_text(file).empty() || !raw(f, fmt) || fmt.find('%') == std::string::npos) continue;
        std::string out;
        u32 next = a + 12U, used = 0;
        for (std::size_t i = 0; i < fmt.size(); ++i) {
            if (fmt[i] != '%') { out += fmt[i] == '\n' ? std::string("\\n") : std::string(1, fmt[i]); continue; }
            std::size_t j = i + 1;
            while (j < fmt.size() && std::strchr("-+ #0123456789.lhz", fmt[j]) != nullptr) ++j;
            if (j >= fmt.size()) break;
            const char c = fmt[j];
            const std::string spec = fmt.substr(i, j - i);
            i = j;
            if (c == '%') { out += '%'; continue; }
            if (c == 'f' || c == 'g' || c == 'e') { out += "<float>"; continue; }
            u32 v = 0;
            if (used >= 5U || !read_guest32(next, v)) { out += "<?>"; continue; }
            next += 4U;
            ++used;
            char b[48];
            switch (c) {
            case 'd': case 'i': std::snprintf(b, sizeof b, "%d", static_cast<int>(v)); out += b; break;
            case 'u': std::snprintf(b, sizeof b, "%u", v); out += b; break;
            case 'x': std::snprintf(b, sizeof b, "%x", v); out += b; break;
            case 'X': std::snprintf(b, sizeof b, "%X", v); out += b; break;
            case 'p': std::snprintf(b, sizeof b, "%08X", v); out += b; break;
            case 'c': out += static_cast<char>(v & 0x7FU); break;
            case 's': out += raw(v, t) ? t : std::string("<?>"); break;
            default: out += spec + c; break;
            }
        }
        return out;
    }
    return {};
}

std::string Emulator::guest_text(u32 ea) {
    // a NUL-terminated printable string of at least 4 characters, cut at 80
    const auto pa = bat_physical(ea);
    if (!pa) return {};
    std::string out;
    for (u32 i = 0; i < 80U; ++i) {
        u8 c = 0;
        if (sys_->bus().read8(*pa + i, c) != mem::BusStatus::Ok) return {};
        if (c == 0U) break;
        if (c == '\n') { out += "\\n"; continue; }
        if (c == '\t') { out += ' '; continue; }
        if (c < 0x20U || c > 0x7EU) return {};
        out += static_cast<char>(c);
    }
    return out.size() >= 4U ? out : std::string();
}

Emulator::LoopKind Emulator::closed_loop(u32 pc, std::string* words, u32* length) {
    // instructions from pc up to a branch back to pc (at most 16)
    bool loads = false;
    for (u32 n = 0; n < 16U; ++n) {
        u32 ins = 0;
        if (!read_guest32(pc + 4U * n, ins)) return LoopKind::None;
        if (words != nullptr) {
            char b[12];
            std::snprintf(b, sizeof b, " %08X", ins);
            *words += b;
        }
        const u32 op = ins >> 26;
        bool ok = false;
        switch (op) {
        case 32: case 34: case 40: case 42: loads = true; ok = true; break;      // lwz lbz lhz lha
        case 10: case 11: case 14: case 15: case 21: case 24: case 25: case 26: case 27: case 28: case 29: ok = true; break;
        case 16: case 18: ok = (ins & 1U) == 0U; break;                          // branches without link
        case 19: ok = ((ins >> 1) & 0x3FFU) == 150U; break;                       // isync
        case 31: {
            const u32 xo = (ins >> 1) & 0x3FFU;
            if (xo == 23U || xo == 87U || xo == 279U || xo == 343U) { loads = true; ok = true; }
            else ok = xo == 0U || xo == 32U || xo == 28U || xo == 60U || xo == 124U || xo == 444U || xo == 412U ||
                      xo == 316U || xo == 598U;
            break;
        }
        default: break;
        }
        if (!ok) return LoopKind::None;
        if ((op == 16U || op == 18U) && (ins & 2U) == 0U) {
            const s32 disp = op == 18U ? static_cast<s32>((ins & 0x03FFFFFCU) << 6) >> 6 : static_cast<s32>(static_cast<s16>(ins & 0xFFFCU));
            const bool always = op == 18U || ((ins >> 21) & 0x14U) == 0x14U;
            if (pc + 4U * n + static_cast<u32>(disp) == pc && always) {
                if (length != nullptr) *length = n + 1U;
                return loads ? LoopKind::ReadsMemory : LoopKind::NoMemory;
            }
        }
    }
    return LoopKind::None;
}

bool Emulator::halted_by_guest() {
    // A loop proven not to change anything, reading no memory, with external
    // interrupts disabled, can never be left (no decrementer, no external
    // interrupt, nothing it reads can change):
    // the way Nintendo's SDK stops the console after a fatal error (PPCHalt:
    // sync, then nop / li / nop / b back, after OSPanic). Report it with the
    // call chain and any text the registers point to (OSPanic's file and message).
    const auto& st = sys_->cpu().state();
    if ((st.msr & 0x8000U) != 0U) return false;
    // proven by the system's idle-loop check (one iteration changed nothing),
    // not by the loop's shape alone: a delay loop that counts down looks alike
    const u32 loop_pc = sys_->endless_loop_pc();
    if (loop_pc == 0U || st.pc < loop_pc || st.pc >= loop_pc + 4U * sys_->endless_loop_length()) return false;
    char b[256];
    std::snprintf(b, sizeof b, "the game stopped itself: endless loop with interrupts off at %08X", loop_pc);
    error_ = b;
    error_ += " (how Nintendo's SDK halts after a fatal error, e.g. OSPanic). Calls:";
    std::snprintf(b, sizeof b, " %08X", st.lr);
    error_ += b;
    u32 sp = st.gpr[1];
    for (int i = 0; i < 8; ++i) {
        u32 next = 0, lr = 0;
        if (!read_guest32(sp, next) || next == 0U || next == 0xFFFFFFFFU || next <= sp) break;
        if (!read_guest32(next + 4U, lr) || lr == 0U) break;
        std::snprintf(b, sizeof b, " <- %08X", lr);
        error_ += b;
        sp = next;
    }
    // The call into the function that panicked (the first LR saved on the stack is
    // the return address in its caller): rebuild r3-r6 from the instructions just
    // before that call (lis/addi/ori/li, also relative to r2 and r13), which gives
    // OSPanic's file, line and message.
    {
        u32 caller_lr = 0, sp0 = 0;
        if (read_guest32(st.gpr[1], sp0) && sp0 > st.gpr[1] && read_guest32(sp0 + 4U, caller_lr) && caller_lr >= 0x80000000U) {
            const u32 call = caller_lr - 4U;
            std::array<std::optional<u32>, 32> v{};
            v[2] = st.gpr[2];
            v[13] = st.gpr[13];
            for (u32 a = call - 4U * 24U; a < call; a += 4) {
                u32 ins = 0;
                if (!read_guest32(a, ins)) continue;
                const u32 op = ins >> 26, d = (ins >> 21) & 31U, ra = (ins >> 16) & 31U;
                const auto simm = static_cast<u32>(static_cast<s32>(static_cast<s16>(ins & 0xFFFFU)));
                const u32 xo = (ins >> 1) & 0x3FFU, rb = (ins >> 11) & 31U;
                if (op == 15U) v[d] = ra == 0U ? std::optional<u32>((ins & 0xFFFFU) << 16) : (v[ra] ? std::optional<u32>(*v[ra] + ((ins & 0xFFFFU) << 16)) : std::nullopt); // addis
                else if (op == 14U) v[d] = ra == 0U ? std::optional<u32>(simm) : (v[ra] ? std::optional<u32>(*v[ra] + simm) : std::nullopt); // addi
                else if (op == 24U) v[ra] = v[d] ? std::optional<u32>(*v[d] | (ins & 0xFFFFU)) : std::nullopt; // ori rA,rS
                else if (op == 18U || op == 16U) { if ((ins & 1U) != 0U) for (unsigned i = 3; i <= 12; ++i) v[i].reset(); } // a call clobbers r3-r12
                else if (op == 31U && xo == 444U && d == rb) v[ra] = v[d];                 // mr rA,rS
                else if (op >= 20U && op <= 29U) v[ra].reset();                            // rotate/logical: rA
                else if (op == 31U) { v[ra].reset(); v[d].reset(); }                      // X-form: rD or rA
                else if (op == 10U || op == 11U || op == 19U || (op >= 36U && op <= 39U) || (op >= 44U && op <= 47U) ||
                         op >= 48U) {}                                                     // compares, CR ops, stores, FP
                else v[d].reset();                                                         // loads and the rest write rD
            }
            std::snprintf(b, sizeof b, ". Panic call at %08X:", call);
            std::string args = b;
            bool any = false;
            for (unsigned rnum = 3; rnum <= 6; ++rnum) {
                if (!v[rnum]) continue;
                any = true;
                const std::string t = guest_text(*v[rnum]);
                if (!t.empty()) args += " r" + std::to_string(rnum) + "=\"" + t + "\"";
                else {
                    std::snprintf(b, sizeof b, " r%u=%u", rnum, *v[rnum]);
                    args += b;
                }
            }
            if (any) error_ += args;
        }
    }
    std::string texts;
    for (unsigned rnum = 3; rnum <= 10; ++rnum) {
        const std::string t = guest_text(st.gpr[rnum]);
        if (!t.empty()) texts += " r" + std::to_string(rnum) + "=\"" + t + "\"";
    }
    // OSPanic is variadic: its frame keeps copies of r3-r10 (file, line, format and
    // the format's arguments). Strings pointed to from the first three stack frames.
    {
        // the first 2 KiB of the stack above r1 (the frames of PPCHalt, OSPanic and
        // its caller, whatever their sizes)
        const u32 frame = st.gpr[1], end = st.gpr[1] + 0x800U;
        for (u32 a = frame; a < end && texts.size() < 400U; a += 4) {
            u32 v = 0;
            if (!read_guest32(a, v)) break;
            const std::string t = guest_text(v);
            if (!t.empty() && texts.find(t) == std::string::npos) texts += " \"" + t + "\"";
        }
    }
    if (!texts.empty()) error_ += ". Text (from the stack; may include earlier calls):" + texts;
    if (const std::string m = panic_message(st.gpr[1]); !m.empty()) error_ += ". Message: \"" + m + "\"";
    error_ += ". " + video_mode_word();
    // an exception taken on the way (the SDK's unhandled-exception handler also
    // ends in PPCHalt): where it happened
    std::snprintf(b, sizeof b, ". SRR0 %08X SRR1 %08X DAR %08X DSISR %08X", st.srr0, st.srr1, st.dar, st.dsisr);
    error_ += b;
    if (u32 w = 0; read_guest32(st.srr0, w)) {
        std::snprintf(b, sizeof b, " (instruction at SRR0: %08X)", w);
        error_ += b;
    }
    // the last fault the CPU raised, with its registers and call chain at that moment
    if (const auto& f = sys_->cpu().last_fault()) {
        const auto& fs = f->state;
        const char* kind = f->kind == ppc::Exception::DSI ? "DSI" : f->kind == ppc::Exception::ISI ? "ISI"
                         : f->kind == ppc::Exception::Alignment ? "alignment" : "program";
        std::snprintf(b, sizeof b, ". Last %s exception at %08X: LR %08X r1 %08X", kind, fs.pc, fs.lr, fs.gpr[1]);
        error_ += b;
        for (unsigned rn = 3; rn <= 6; ++rn) {
            std::snprintf(b, sizeof b, " r%u %08X", rn, fs.gpr[rn]);
            error_ += b;
        }
        std::snprintf(b, sizeof b, " HID2 %08X DBAT3 %08X/%08X; calls %08X", fs.hid2, fs.dbat[3].upper, fs.dbat[3].lower, fs.lr);
        error_ += b;
        u32 fsp = fs.gpr[1];
        for (int i = 0; i < 6; ++i) {
            u32 next = 0, lr = 0;
            if (!read_guest32(fsp, next) || next <= fsp || !read_guest32(next + 4U, lr) || lr == 0U) break;
            std::snprintf(b, sizeof b, " <- %08X", lr);
            error_ += b;
            fsp = next;
        }
    }
    if (auto* k = sys_->ios(); k != nullptr && !k->history().empty()) error_ += ". Last IOS requests: " + k->history();
    if (auto* k = sys_->ios(); k != nullptr && !k->di_history().empty()) error_ += ". Last /dev/di requests (length position -> buffer): " + k->di_history();
    if (const std::string di = sys_->di().recent_commands(); !di.empty()) error_ += ". Last disc commands: " + di;
    // the code that led to the last fault: the words before each return address of its
    // call chain (the call itself and how its arguments were made)
    if (const auto& f = sys_->cpu().last_fault()) {
        std::vector<u32> where{f->state.pc, f->state.lr};
        u32 fsp = f->state.gpr[1];
        for (int i = 0; i < 4; ++i) {
            u32 next = 0, lr = 0;
            if (!read_guest32(fsp, next) || next <= fsp || !read_guest32(next + 4U, lr) || lr == 0U) break;
            where.push_back(lr);
            fsp = next;
        }
        error_ += ". Code";
        for (std::size_t k = 0; k < where.size(); ++k) {
            // the function the fault returned to: from up to 0x480 bytes before the call
            const u32 at = where[k] - (k == 0U ? 16U : k == 1U ? 0x480U : 40U);
            std::snprintf(b, sizeof b, " [%08X:", at);
            error_ += b;
            for (u32 a = at; a < where[k] + (k == 0U ? 8U : 4U); a += 4) {
                u32 w = 0;
                if (!read_guest32(a, w)) break;
                std::snprintf(b, sizeof b, " %08X", w);
                error_ += b;
            }
            error_ += "]";
        }
        error_ += ". Registers at the fault:";
        for (unsigned rn = 0; rn < 32U; ++rn) {
            std::snprintf(b, sizeof b, " r%u %08X", rn, f->state.gpr[rn]);
            error_ += b;
        }
        std::snprintf(b, sizeof b, " CR %08X CTR %08X DBAT4 %08X/%08X DBAT5 %08X/%08X", f->state.cr, f->state.ctr, f->state.dbat[4].upper,
                      f->state.dbat[4].lower, f->state.dbat[5].upper, f->state.dbat[5].lower);
        error_ += b;
        std::snprintf(b, sizeof b, " DBAT0 %08X/%08X DBAT1 %08X/%08X DBAT2 %08X/%08X", f->state.dbat[0].upper, f->state.dbat[0].lower,
                      f->state.dbat[1].upper, f->state.dbat[1].lower, f->state.dbat[2].upper, f->state.dbat[2].lower);
        error_ += b;
        // the structures the faulting code works on
        for (unsigned rn : {28U, 29U, 30U, 31U}) {
            const u32 base = f->state.gpr[rn];
            std::snprintf(b, sizeof b, ". Memory at r%u", rn);
            error_ += b;
            for (u32 a = base; a < base + 32U; a += 4) {
                u32 w = 0;
                if (!read_guest32(a, w)) break;
                std::snprintf(b, sizeof b, " %08X", w);
                error_ += b;
            }
        }
    }
    {
        u32 lo = 0, hi = 0, sz = 0;
        if (read_guest32(0x80000030U, lo) && read_guest32(0x80000034U, hi) && read_guest32(0x80003110U, sz)) {
            std::snprintf(b, sizeof b, ". Arena low/high %08X %08X, MEM1 arena end %08X", lo, hi, sz);
            error_ += b;
        }
    }
    return true;
}

std::string Emulator::diagnostics() {
    if (!sys_) return {};
    const auto& st = sys_->cpu().state();
    char b[320];
    std::snprintf(b, sizeof b, "PC %08X LR %08X EE%u", st.pc, st.lr, (st.msr >> 15) & 1U);
    std::string out = b;
    // most sampled PCs (where a waiting game loops)
    std::vector<std::pair<u32, u32>> hot(pc_samples_.begin(), pc_samples_.end());
    std::sort(hot.begin(), hot.end(), [](const auto& a, const auto& c) { return a.second > c.second; });
    if (pc_sample_total_ != 0U) {
        out += " hot";
        for (std::size_t i = 0; i < hot.size() && i < 3U; ++i) {
            std::snprintf(b, sizeof b, " %08X:%u%%", hot[i].first, hot[i].second * 100U / pc_sample_total_);
            out += b;
        }
    }
    if (!hot.empty()) {
        std::string words;
        const LoopKind k = closed_loop(hot[0].first, &words);
        out += k == LoopKind::None ? "\ncode" : (k == LoopKind::NoMemory ? "\nloop (no reads)" : "\nloop (reads memory)");
        out += words;
    }
    if (!hot.empty()) out += polling_loop(hot[0].first);
    // the code around the two most sampled PCs (from 6 words before): what a game that is
    // slow on the CPU spends its time in, to read offline
    for (std::size_t i = 0; i < hot.size() && i < 2U; ++i) {
        std::snprintf(b, sizeof b, "\nhot code %08X:", hot[i].first - 24U);
        out += b;
        for (u32 a = hot[i].first - 24U; a < hot[i].first + 40U; a += 4) {
            u32 w = 0;
            if (!read_guest32(a, w)) break;
            std::snprintf(b, sizeof b, " %08X", w);
            out += b;
        }
    }
    pc_samples_.clear();
    pc_sample_total_ = 0;
    const hw::XfbField f = sys_->vi().xfb_field(false);
    u64 dcr64 = 0;
    (void)sys_->vi().mmio_read(0x02, 2, dcr64); // display configuration (bit 0: enabled)
    const auto dcr = static_cast<unsigned>(dcr64);
    std::snprintf(b, sizeof b, "\nVI %ux%u xfb %08X DCR %04X | PI cause %08X mask %08X", f.width, f.height, f.address,
                  dcr, sys_->pi().causes(), sys_->pi().mask());
    out += b;
    {   // the beam: where it is, where each field starts, and the next half-line event
        const auto& vi = sys_->vi();
        const auto due = vi.update_due();
        const u64 now_c = sys_->scheduler().now();
        std::snprintf(b, sizeof b,
                      "\nVI beam half line %u of %u (odd field from %u, even from %u), %llu cycles per half line, next update %s%lld",
                      vi.half_line_count(), vi.half_lines_total(), vi.odd_field_first(), vi.even_field_first(),
                      static_cast<unsigned long long>(vi.cycles_per_half_line()),
                      due ? "in " : (vi.update_scheduled() ? "LOST id " : "none "),
                      due ? static_cast<long long>(*due) - static_cast<long long>(now_c) : 0LL);
        out += b;
    }
    // interrupts raised so far, by source (a game waiting on a flag that an
    // interrupt handler sets shows which source never came)
    static constexpr const char* kNames[] = {"ERR", "RSW", "DI", "SI", "EXI", "AI", "DSP", "MEM",
                                             "VI", "PETOKEN", "PEFINISH", "CP", "DEBUG", "HSP", "IPC"};
    std::string irq;
    for (unsigned i = 0; i < std::size(kNames); ++i)
        if (const u64 n = sys_->pi().raised(i); n != 0U) {
            std::snprintf(b, sizeof b, " %s:%llu", kNames[i], static_cast<unsigned long long>(n));
            irq += b;
        }
    out += "\nirq" + (irq.empty() ? std::string(" none") : irq);
    {
        auto& dsp = sys_->dsp();
        std::snprintf(b, sizeof b, "\nDSP CSR %04X", dsp.csr());
        out += b;
        if (auto* h = dsp.hle_dsp()) {
            if (const auto* u = h->ucode()) {
                std::snprintf(b, sizeof b, " %s (%08X)", u->name(), u->hash());
                out += b;
            }
            out += " cpu->dsp";
            for (const u32 m : h->mails_from_cpu()) { std::snprintf(b, sizeof b, " %08X", m); out += b; }
            out += " dsp->cpu";
            for (const u32 m : h->mails_to_cpu()) { std::snprintf(b, sizeof b, " %08X", m); out += b; }
            std::snprintf(b, sizeof b, " pending %zu", h->pending_mails());
            out += b;
        } else {
            out += " (low-level)";
        }
    }
    out += "\n" + video_mode_word();
    {   // host time per emulated second since the last report: where a slow game goes
        HostMark now;
        now.cycles = cycles_;
        now.run = run_ns_;
        now.gpu = sys_->command_processor().host_ns();
        now.dsp = sys_->dsp().host_ns();
        now.events_ns = sys_->events_host_ns();
        now.slices = sys_->run_slices();
        now.fired = sys_->scheduler().fired();
        now.copies = sys_->gpu().copies();
        now.readback = sys_->gpu().copy_times().readback;
        now.encode = sys_->gpu().copy_times().encode;
        now.upload = sys_->gpu().copy_times().upload;
        if (const auto* j = sys_->jit()) {
            const auto& js = j->stats();
            now.jit_steps = js.block_steps;
            now.jit_runs = js.block_runs;
            now.interp = js.interpreter_steps;
            now.compiled = js.blocks_compiled;
            now.invalidations = js.invalidations;
            now.helper = js.helper_steps;
            now.fallbacks = js.fallback_exits;
            now.resumed = js.resumed;
            now.mmio = js.mmio_loads;
            now.tlb_calls = js.tlb_fill_calls;
            now.tlb_fills = js.tlb_fills;
            now.tlb_swaps = j->tlb_context_swaps();
            now.links = js.links;
            now.busy = js.busy_wait_returns;
            now.overshoots = js.overshoots;
            if (const auto* cb = j->code_buffer()) now.protects = cb->protection_changes();
        }
        now.by_name = sys_->scheduler().fired_by_name();
        now.paths = sys_->gpu().copy_paths();
        now.fields = fields_seen_;
        now.captured = captured_;
        now.vi_started = sys_->vi().fields_started();
        now.gpu_syncs = sys_->command_processor().sync_runs();
        now.reg_syncs = sys_->command_processor().register_syncs();
        now.blocks = sys_->command_processor().blocks_run();
        now.gpu_events = sys_->command_processor().event_host_ns();
        if (const auto* j = sys_->jit()) {
            now.helper_ops = j->helper_ops();
            now.fallback_ops = j->fallback_ops();
        }
        const u64 dc = now.cycles - host_mark_.cycles;
        if (dc != 0U && host_mark_.cycles != 0U) {
            const double es = static_cast<double>(dc) / static_cast<double>(sys_->clocks().cpu_hz);
            const auto ms = [es](u64 ns) { return static_cast<double>(ns) / 1e6 / es; };
            const auto per = [es](u64 n) { return static_cast<double>(n) / es; };
            const double run = ms(now.run - host_mark_.run), gpu = ms(now.gpu - host_mark_.gpu), dsp = ms(now.dsp - host_mark_.dsp);
            // event time includes the DSP and the GPU sync events (the GPU's own time is counted under GPU)
            const double ev = ms(now.events_ns - host_mark_.events_ns), gpu_ev = ms(now.gpu_events - host_mark_.gpu_events);
            const double other = std::max(0.0, ev - dsp - gpu_ev);
            std::snprintf(b, sizeof b, "\nhost ms per emulated s: %.0f (GPU %.0f, DSP %.0f, other device events %.0f, CPU %.0f)",
                          run, gpu, dsp, other, std::max(0.0, run - gpu - dsp - other));
            out += b;
            std::snprintf(b, sizeof b, "\nGPU EFB copies %.0f/s: readback %.0f ms, encode %.0f ms, clear upload %.0f ms (per emulated s)",
                          per(now.copies - host_mark_.copies), ms(now.readback - host_mark_.readback),
                          ms(now.encode - host_mark_.encode), ms(now.upload - host_mark_.upload));
            out += b;
            {
                const gpu::Gpu& g = sys_->gpu();
                std::snprintf(b, sizeof b, "\nGPU copies kept on the GPU: %llu display, %llu texture; fields shown from the GPU: %llu; CPU path with a GPU backend: %llu%s%s",
                              static_cast<unsigned long long>(g.gpu_xfb_copies()), static_cast<unsigned long long>(g.gpu_texture_copies()),
                              static_cast<unsigned long long>(gpu_frames_.load(std::memory_order_relaxed)),
                              static_cast<unsigned long long>(g.cpu_fallback_copies()),
                              g.last_fallback().empty() ? "" : " (last: ", g.last_fallback().empty() ? "" : g.last_fallback().c_str());
                out += b;
                if (!g.last_fallback().empty()) out += ")";
                // command-stream cases Dolphin warns about and skips (totals since boot)
                if (g.unknown_opcodes() + g.recursive_display_lists() + g.ignored_draw_done() + g.cp_quirk_loads() +
                        g.xf_out_of_range_loads() != 0U) {
                    std::snprintf(b, sizeof b,
                                  "\nGPU stream skipped as Dolphin: unknown opcodes %llu (last %02X), nested display lists %llu, "
                                  "draw done other than 02 %llu, unknown CP loads %llu, XF loads out of range %llu",
                                  static_cast<unsigned long long>(g.unknown_opcodes()), g.last_unknown_opcode(),
                                  static_cast<unsigned long long>(g.recursive_display_lists()),
                                  static_cast<unsigned long long>(g.ignored_draw_done()),
                                  static_cast<unsigned long long>(g.cp_quirk_loads()),
                                  static_cast<unsigned long long>(g.xf_out_of_range_loads()));
                    out += b;
                }
            }
            {
                const gpu::Gpu::CopyPaths p = sys_->gpu().copy_paths(), &q = host_mark_.paths;
                std::snprintf(b, sizeof b,
                              "\nEFB copies per s by path: GPU display %.0f, GPU texture %.0f, no RAM written %.0f, outside EFB %.0f, "
                              "CPU with GPU backend %.0f (no texture encoder %.0f), without GPU copies %.0f, software %.0f",
                              per(p.gpu_display - q.gpu_display), per(p.gpu_texture - q.gpu_texture),
                              per(p.no_destination - q.no_destination), per(p.ignored - q.ignored),
                              per(p.cpu_with_gpu - q.cpu_with_gpu), per(p.no_encoder - q.no_encoder),
                              per(p.no_gpu_copies - q.no_gpu_copies), per(p.software - q.software));
                out += b;
                std::snprintf(b, sizeof b, "\nVI fields %.0f/s (started by the VI %.0f/s), captured %.0f/s",
                              per(fields_seen_ - host_mark_.fields), per(now.vi_started - host_mark_.vi_started),
                              per(captured_ - host_mark_.captured));
                out += b;
                if (!capture_failure_.empty()) out += " (last capture failure: " + capture_failure_ + ")";
            }
            // the CPU side: how much ran as translated blocks, per emulated second
            const u64 js = now.jit_steps - host_mark_.jit_steps, ip = now.interp - host_mark_.interp;
            if (sys_->jit() != nullptr) {
                const u64 runs = now.jit_runs - host_mark_.jit_runs;
                std::snprintf(b, sizeof b,
                              "\nCPU JIT: %.1f%% of %.0fM instr in blocks (%.1f per block run; %.0f%% of those by in-block interpreter), "
                              "%.0f slices, %.0f blocks compiled, %.0f invalidations, %.0f fallbacks (%.0f interpreted in place), %.0f register loads in blocks",
                              js + ip != 0U ? 100.0 * static_cast<double>(js) / static_cast<double>(js + ip) : 0.0,
                              per(js + ip) / 1e6, runs != 0U ? static_cast<double>(js) / static_cast<double>(runs) : 0.0,
                              js != 0U ? 100.0 * static_cast<double>(now.helper - host_mark_.helper) / static_cast<double>(js) : 0.0,
                              per(now.slices - host_mark_.slices), per(now.compiled - host_mark_.compiled),
                              per(now.invalidations - host_mark_.invalidations), per(now.fallbacks - host_mark_.fallbacks),
                              per(now.resumed - host_mark_.resumed), per(now.mmio - host_mark_.mmio));
                out += b;
                const auto* cb = sys_->jit()->code_buffer();
                std::snprintf(b, sizeof b,
                              "\nJIT memory: translation-cache fill attempts %.0f/s (%.0f filled, %.0f context swaps), %.0f links/s, %.0f returns before a busy-wait loop/s, %.0f blocks run past an event/s; code buffer %s, %.0f protection changes/s",
                              per(now.tlb_calls - host_mark_.tlb_calls), per(now.tlb_fills - host_mark_.tlb_fills), per(now.tlb_swaps - host_mark_.tlb_swaps),
                              per(now.links - host_mark_.links), per(now.busy - host_mark_.busy), per(now.overshoots - host_mark_.overshoots),
                              cb != nullptr && cb->dual_mapped() ? "dual-mapped (no mprotect)" : "single mapping (mprotect)",
                              per(now.protects - host_mark_.protects));
                out += b;
                const auto& jst = sys_->jit()->stats();
                std::snprintf(b, sizeof b,
                              "; fastmem %s (%llu loads moved to the translation cache, %llu deferred-RAM detours, %llu unmapped-RAM detours; "
                              "BAT aliases of RAM mapped %u of %u, %u in part)",
                              sys_->jit()->fastmem() ? "on" : "off", static_cast<unsigned long long>(jst.fastmem_patches),
                              static_cast<unsigned long long>(jst.fastmem_deferred), static_cast<unsigned long long>(jst.fastmem_transient),
                              jst.fastmem_aliases_mapped, jst.fastmem_aliases, jst.fastmem_aliases_partial);
                out += b;
                if (jst.fastmem_aliases_mapped < jst.fastmem_aliases && jst.fastmem_unmapped_ea != 0U) { // first address not mapped
                    if (jst.fastmem_unmapped_pa == 0xFFFFFFFFU)
                        std::snprintf(b, sizeof b, "; unmapped alias: EA %08X has no BAT translation (RAM at %08X)", jst.fastmem_unmapped_ea,
                                      jst.fastmem_unmapped_want);
                    else
                        std::snprintf(b, sizeof b, "; unmapped alias: EA %08X -> %08X, not %08X", jst.fastmem_unmapped_ea,
                                      jst.fastmem_unmapped_pa, jst.fastmem_unmapped_want);
                } else {
                    b[0] = '\0';
                }
            } else {
                std::snprintf(b, sizeof b, "\nCPU interpreter only (JIT off or unavailable): %.0f slices", per(now.slices - host_mark_.slices));
            }
            out += b;
            if (const auto* j = sys_->jit()) {
                // which instructions the in-block interpreter ran and where blocks were left
                auto top_ops = [&](const std::unordered_map<u32, u64>& cur, const std::unordered_map<u32, u64>& prev,
                                   const char* title) {
                    std::vector<std::pair<u64, u32>> v;
                    for (const auto& [k, n] : cur) {
                        const auto it = prev.find(k);
                        const u64 d = n - (it == prev.end() ? 0U : it->second);
                        if (d != 0U) v.emplace_back(d, k);
                    }
                    std::sort(v.begin(), v.end(), [](const auto& x, const auto& y) { return x.first > y.first; });
                    out += title;
                    for (std::size_t i = 0; i < v.size() && i < 6U; ++i) {
                        std::snprintf(b, sizeof b, " %u/%u:%.0fk", v[i].second >> 16, v[i].second & 0xFFFFU, per(v[i].first) / 1e3);
                        out += b;
                    }
                };
                top_ops(j->helper_ops(), host_mark_.helper_ops, "\nin-block interpreter op/xo per s:");
                top_ops(j->fallback_ops(), host_mark_.fallback_ops, "\nfallbacks at op/xo per s:");
            }
            // the busiest scheduler events
            std::vector<std::pair<u64, std::string>> top;
            for (const auto& [name, n] : now.by_name) {
                const auto it = host_mark_.by_name.find(name);
                const u64 d = n - (it == host_mark_.by_name.end() ? 0U : it->second);
                if (d != 0U) top.emplace_back(d, name);
            }
            std::sort(top.begin(), top.end(), [](const auto& a, const auto& c) { return a.first > c.first; });
            std::snprintf(b, sizeof b, "\nGPU sync events %.0f/s, register syncs %.0f/s, FIFO blocks %.0f/s",
                          per(now.gpu_syncs - host_mark_.gpu_syncs), per(now.reg_syncs - host_mark_.reg_syncs),
                          per(now.blocks - host_mark_.blocks));
            out += b;
            std::snprintf(b, sizeof b, "\nevents %.0f/s:", per(now.fired - host_mark_.fired));
            out += b;
            for (std::size_t i = 0; i < top.size() && i < 6U; ++i) {
                std::snprintf(b, sizeof b, " %s %.0f", top[i].second.c_str(), per(top[i].first));
                out += b;
            }
        }
        host_mark_ = std::move(now);
    }
    if (auto* k = sys_->ios()) out += "\n" + k->activity();
    if (auto* bt = sys_->bluetooth()) out += "\nWii Remote 1: " + bt->remote(0).trace();
    {   // what the core holds for GameCube controller 1 (the SI answers polls with it)
        const hw::PadState& p = pads_[0]->state;
        char pb[128];
        std::snprintf(pb, sizeof pb, "\nGC pad 1: buttons %04X (pressed since boot %04X) stick %u,%u C %u,%u L %u R %u%s", p.buttons,
                      pad_pressed_since_boot_[0], p.stick_x, p.stick_y, p.cstick_x, p.cstick_y, p.trigger_l, p.trigger_r,
                      pads_[0]->need_origin ? " (origin not read yet)" : "");
        out += pb;
        out += "\n" + sys_->si().activity();
    }
    return out;
}

// The video mode the IPL / system menu left at 0x800000CC (0 NTSC, 1 PAL, 2 MPAL,
// 5 EURGB60), which VIConfigure compares with the mode a game asks for, and the
// last write to it after boot.
std::string Emulator::video_mode_word() {
    u32 v = 0;
    char b[160];
    if (sys_->bus().read32(0xCC, v) != mem::BusStatus::Ok) return "video mode word unreadable";
    const auto& h = sys_->bus().watch_hit();
    if (h.count == 0U) {
        std::snprintf(b, sizeof b, "video mode word 800000CC=%u (as set at boot)", v);
    } else {
        std::snprintf(b, sizeof b, "video mode word 800000CC=%u, written %llu times since boot, last by %s%s%08X (%u bytes at %08X)", v,
                      static_cast<unsigned long long>(h.count), h.source == mem::AccessSource::Dma ? "DMA" : "the CPU",
                      h.source == mem::AccessSource::Dma ? " while the CPU was at " : " at ", h.pc, h.size, h.address);
    }
    return b;
}

// A loop that waits for memory to change (a branch back over a few instructions
// that read memory): name the words it reads, with their current values, and the
// callers, so the report says what the game is waiting for.
std::string Emulator::polling_loop(u32 hot) {
    const auto& st = sys_->cpu().state();
    u32 start = 0, end = 0;
    for (u32 n = 0; n < 16U && end == 0U; ++n) {
        u32 ins = 0;
        const u32 at = hot + 4U * n;
        if (!read_guest32(at, ins)) return {};
        if ((ins >> 26) == 16U && (ins & 3U) == 0U) {
            const u32 target = at + static_cast<u32>(static_cast<s32>(static_cast<s16>(ins & 0xFFFCU)));
            if (target <= hot && hot - target <= 64U) { start = target; end = at; }
        } else if ((ins >> 26) == 18U && (ins & 3U) == 0U) {
            const u32 target = at + static_cast<u32>(static_cast<s32>((ins & 0x03FFFFFCU) << 6) >> 6);
            if (target <= hot && hot - target <= 64U) { start = target; end = at; }
            else return {};
        }
    }
    if (end == 0U) return {};
    std::string out;
    char b[256];
    for (u32 at = start; at <= end; at += 4U) {
        u32 ins = 0;
        if (!read_guest32(at, ins)) return {};
        const u32 op = ins >> 26;
        unsigned size = 0;
        if (op == 32U || op == 33U) size = 4;
        else if (op == 40U || op == 41U || op == 42U || op == 43U) size = 2;
        else if (op == 34U || op == 35U) size = 1;
        if (size == 0U) continue;
        const u32 ra = (ins >> 16) & 31U;
        const u32 ea = (ra == 0U ? 0U : st.gpr[ra]) + static_cast<u32>(static_cast<s32>(static_cast<s16>(ins & 0xFFFFU)));
        u32 word = 0;
        if (!read_guest32(ea & ~3U, word)) {
            std::snprintf(b, sizeof b, " [%08X]=?", ea);
        } else {
            const u32 shift = (4U - size - (ea & 3U)) * 8U;
            const u32 v = size == 4U ? word : (word >> shift) & (size == 2U ? 0xFFFFU : 0xFFU);
            std::snprintf(b, sizeof b, " [%08X]=%0*X", ea, static_cast<int>(size * 2U), v);
        }
        out += b;
        // a small-data global (r13 / r2 relative): the code that stores to it is
        // what the game waits for (searched once per word, in the first 4 MiB)
        if (ra == 13U || ra == 2U) {
            const u32 key = ins & 0x001FFFFFU; // rA and offset
            auto it = store_sites_.find(key);
            if (it == store_sites_.end()) {
                std::string sites;
                unsigned found = 0;
                for (u32 a = 0x00003100U; a < 0x00400000U && found < 4U; a += 4U) {
                    u32 w = 0;
                    if (sys_->bus().read32(a, w) != mem::BusStatus::Ok) break;
                    const u32 o = w >> 26;
                    if ((o == 36U || o == 37U || o == 38U || o == 39U || o == 44U || o == 45U) && (w & 0x001FFFFFU) == key) {
                        std::snprintf(b, sizeof b, " %08X", 0x80000000U | a);
                        sites += b;
                        ++found;
                    }
                }
                it = store_sites_.emplace(key, sites.empty() ? std::string(" none found") : sites).first;
            }
            out += " (stored at" + it->second + ")";
        }
    }
    if (out.empty()) return {};
    std::snprintf(b, sizeof b, "\nwaits %08X-%08X on", start, end);
    out = b + out;
    std::snprintf(b, sizeof b, "; calls %08X", st.lr);
    out += b;
    u32 sp = st.gpr[1];
    for (int i = 0; i < 5; ++i) {
        u32 next = 0, lr = 0;
        if (!read_guest32(sp, next) || next <= sp || !read_guest32(next + 4U, lr) || lr == 0U) break;
        std::snprintf(b, sizeof b, " <- %08X", lr);
        out += b;
        sp = next;
    }
    return out;
}

void Emulator::set_pad(unsigned port, const hw::PadState& state) {
    if (!sys_ || port > 3U) return;
    sys_->si().connect(port, pads_[port]);
    pads_[port]->state = state;
    pad_pressed_since_boot_[port] = static_cast<u16>(pad_pressed_since_boot_[port] | state.buttons);
}

void Emulator::set_remote(unsigned index, const wiimote::InputState& state) {
    if (sys_ && sys_->bluetooth() && index < sys_->bluetooth()->remote_count()) sys_->bluetooth()->set_input(index, state);
}

bool Emulator::connect_remote(unsigned index) {
    return sys_ && sys_->bluetooth() && index < sys_->bluetooth()->remote_count() && sys_->bluetooth()->connect(index);
}

std::size_t Emulator::remote_count() const {
    return sys_ && sys_->bluetooth() ? sys_->bluetooth()->remote_count() : 0U;
}

void Emulator::press_button(bool power) {
    if (sys_) (void)sys_->press_console_button(power);
}

std::size_t Emulator::take_audio(std::span<s16> out) {
    std::lock_guard<std::mutex> lock(audio_mutex_);
    const std::size_t n = std::min(out.size(), audio_.size());
    std::copy_n(audio_.begin(), n, out.begin());
    audio_.erase(audio_.begin(), audio_.begin() + static_cast<std::ptrdiff_t>(n));
    return n;
}

} // namespace orca::frontend
