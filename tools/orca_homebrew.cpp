// orca_homebrew: runs a homebrew program (DOL/ELF) headless for a number of emulated
// seconds in the configurations that matter and checks what it showed:
//   sw   the software renderer (the reference picture)
//   gles the GLES backend with GPU copies and texture copies kept on the GPU only
//        (as the APK), same thread: same CPU timing as sw, so the fields shown at
//        the same emulated times must be the same pictures
//   apk  the GLES backend on a GPU thread, fields shown from the GPU copy as the APK
//        presents them, each compared with the same field decoded from RAM
// The CPU is the JIT where it can run (ARM64), else the interpreter.
// A debug port at physical 0x0E000000 (uncached 0xCE000000) takes the program's
// output: +0 a word (printed), +4 exit (stops the run), +8 one character.
//
// Usage: orca_homebrew [--wii] [--seconds=S] [--modes=sw,gles,apk] [--out=DIR] [--mirror=DIR] [--interpreter] [--precise] [--dsp-lle] file
// --precise: the JIT without the APK's speed options (exact FPSCR flags; hardware tests), and
// GLES texture copies read back to RAM (the APK keeps them on the GPU only, as Dolphin's
// "store EFB copies to texture only": a program reading a copy with the CPU sees old RAM).
// The DSP is high-level (HLE) as in the APK unless --dsp-lle.
// Prints one report; exit code 0 = ran and matched, 1 = a check failed, 2 = usage/load.
#include "orca/gpu/gles/backend.hpp"
#include "orca/gpu/gpu.hpp"
#include "orca/gpu/gpu_thread.hpp"
#include "orca/memory/bus.hpp"
#include "orca/jit/code_buffer.hpp"
#include "orca/ppc/jit.hpp"
#include "orca/hw/command_processor.hpp"
#include "orca/hw/pixel_engine.hpp"
#include "orca/hw/processor_interface.hpp"
#include "orca/system/system.hpp"
#include "orca/ios/kernel.hpp"
#include "orca/ios/nand_setup.hpp"
#include "orca/video/xfb.hpp"

#include <map>

#include <GLES3/gl32.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <mutex>
#include <set>
#include <string>
#include <vector>

using namespace orca;

namespace {

struct DebugPort final : mem::MmioDevice {
    static constexpr u32 kPhysical = 0x0E000000U;
    std::string text;
    std::vector<u32> words;
    bool exited = false;
    u32 exit_code = 0;
    ppc::Cpu* cpu = nullptr;
    bool mmio_read(u32, unsigned, u64&) override { return false; }
    bool mmio_write(u32 off, unsigned size, u64 v) override {
        if (size != 4) return false;
        if (off == 0) { words.push_back(static_cast<u32>(v)); return true; }
        if (off == 4) { exited = true; exit_code = static_cast<u32>(v); cpu->state().halted = true; return true; }
        if (off == 8) { text.push_back(static_cast<char>(v & 0xFFU)); return true; }
        return false;
    }
    const char* mmio_name() const noexcept override { return "OrcaDebugPort"; }
};

// --mirror=DIR: the different pictures each mode showed, DIR/NAME.MODE.FIELD.ppm (at most
// kMirrorMax per mode), for tests/mirror/compare.py against Dolphin's frame dumps
std::string g_mirror_dir;
constexpr std::size_t kMirrorMax = 24;

// one field shown: RGBA, or empty when the VI showed nothing
using Picture = std::vector<u8>;

bool decode_ram(system::System& sys, const hw::XfbField& f, Picture& out) {
    out.clear();
    if (f.width == 0U || f.height == 0U || f.stride == 0U) return false;
    std::vector<u8> raw(static_cast<std::size_t>(f.height - 1U) * f.stride + f.width * 2U);
    if (sys.bus().dma_read(f.address & 0x1FFFFFFFU, raw) != mem::BusStatus::Ok) return false;
    return video::decode_xfb(raw, f.width, f.height, f.stride, out);
}

// pixels whose colour differs by more than `tol` in a channel, per thousand
unsigned diff_permille(const Picture& a, const Picture& b, int tol = 16) {
    if (a.size() != b.size()) return 1000;
    if (a.empty()) return 0;
    std::size_t bad = 0;
    for (std::size_t i = 0; i < a.size(); i += 4) {
        bool d = false;
        for (std::size_t c = 0; c < 3; ++c) d = d || std::abs(int{a[i + c]} - int{b[i + c]}) > tol;
        bad += d ? 1U : 0U;
    }
    return static_cast<unsigned>(bad * 1000U / (a.size() / 4U));
}

u64 hash_picture(const Picture& p) {
    u64 h = 1469598103934665603ULL;
    for (u8 v : p) h = (h ^ v) * 1099511628211ULL;
    return h;
}

bool all_black(const Picture& p) {
    for (std::size_t i = 0; i < p.size(); i += 4)
        if (p[i] > 16 || p[i + 1] > 16 || p[i + 2] > 16) return false;
    return true;
}

void write_ppm(const std::string& path, const Picture& p, u32 w, u32 h) {
    if (p.size() != static_cast<std::size_t>(w) * h * 4U) return;
    std::ofstream out(path, std::ios::binary);
    out << "P6\n" << w << ' ' << h << "\n255\n";
    for (std::size_t i = 0; i < p.size(); i += 4) out.write(reinterpret_cast<const char*>(&p[i]), 3);
}

struct RunOut {
    std::vector<Picture> pics;    // one per sample (sw, gles); for apk the shown ones
    std::vector<unsigned> apk_vs_ram; // apk: per sample, shown vs decoded from RAM (per mille)
    unsigned from_gpu = 0, from_ram = 0;
    u32 width = 0, height = 0;
    double emulated_s = 0, host_ms = 0;
    std::string stop;
    bool crashed = false;
    std::string text;
    std::vector<u32> words;
    bool exited = false;
    u32 exit_code = 0;
    u64 audio_frames = 0, dma_underruns = 0, stream_underruns = 0;
    std::vector<std::string> warnings;
    std::string jit;
    std::string copies;
    std::string where;          // the CPU at the end and where it spent its time
};

gpu::gles::HeadlessContext* g_ctx = nullptr;
bool g_dsp_hle = true;
bool g_precise = false; // the JIT without the APK's speed options (fast FP, overshoot, fastmem)
std::string g_nand; // Wii: a NAND as a new console's (created once per run of the tool)

bool run_mode(const std::vector<u8>& file, bool wii, bool use_jit, double seconds, const std::string& mode, RunOut& o, std::string& error) {
    system::SystemConfig cfg;
    cfg.console = wii ? system::Console::Wii : system::Console::GameCube;
    cfg.use_jit = use_jit;
    cfg.jit_overshoot = cfg.jit_fast_fp = cfg.jit_fastmem = use_jit && !g_precise; // as the APK, unless --precise
    cfg.dsp_hle = g_dsp_hle;
    if (wii) cfg.nand_root = g_nand;                                          // as the APK (no DSP ROM dumps here)
    system::System sys(cfg);
    DebugPort port;
    port.cpu = &sys.cpu();
    sys.bus().map_mmio("debug-port", DebugPort::kPhysical, 0x1000, port);
    if (wii) {
        if (!sys.boot_wii_homebrew(file, error)) return false;
    } else if (!sys.load_executable(file, error)) {
        return false;
    }
    sys.mixer().set_sink([&o](std::span<const s16> f) { o.audio_frames += f.size() / 2U; });

    gpu::gles::Backend be;
    const bool gles = mode != "sw";
    if (gles) {
        if (!g_ctx->make_current()) { error = "EGL context"; return false; }
        gpu::gles::Backend::set_default_copies_to_ram(g_precise); // GPU only as the APK, unless --precise
        std::string e;
        const bool ok = be.init(e);
        gpu::gles::Backend::set_default_copies_to_ram(true);
        if (!ok) { error = "GLES: " + e; return false; }
        sys.gpu().set_backend(&be, [&be](gpu::sw::Efb& f, const gpu::sw::EfbRect& r, bool c, bool d) { be.download(f, r, c, d); },
                              [&be](const gpu::sw::Efb& f, const gpu::sw::EfbRect& r) { be.upload(f, r); });
        sys.gpu().set_gpu_copies(gpu::gles::gpu_copies(be));
    }
    // apk: presentation on the GPU thread, at most one field ahead (as the APK)
    std::mutex m;
    std::condition_variable cv;
    u64 posted = 0, done = 0;
    GLuint fbo = 0, fbo_tex = 0;
    u32 fbo_w = 0, fbo_h = 0;
    auto present = [&](const hw::XfbField f) {
        gpu::Gpu& g = sys.gpu();
        std::string e;
        (void)g.flush_draws(e);
        Picture ram, shown;
        (void)decode_ram(sys, f, ram);
        const gpu::Gpu::GpuField gf = g.gpu_field(f.address, f.width, f.height, f.stride);
        bool gpu_ok = false;
        if (gf.valid && be.xfb_on_gpu(gf.handle) && f.width != 0U && f.height != 0U) {
            if (fbo == 0U || fbo_w != f.width || fbo_h != f.height) {
                if (fbo != 0U) { glDeleteFramebuffers(1, &fbo); glDeleteTextures(1, &fbo_tex); }
                glGenTextures(1, &fbo_tex);
                glBindTexture(GL_TEXTURE_2D, fbo_tex);
                glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, static_cast<GLsizei>(f.width), static_cast<GLsizei>(f.height));
                glGenFramebuffers(1, &fbo);
                glBindFramebuffer(GL_FRAMEBUFFER, fbo);
                glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, fbo_tex, 0);
                glBindFramebuffer(GL_FRAMEBUFFER, 0);
                fbo_w = f.width;
                fbo_h = f.height;
            }
            if (be.present_xfb(gf.handle, gf.first_line, gf.line_step, f.width, f.height, fbo, false, e)) {
                shown.resize(static_cast<std::size_t>(f.width) * f.height * 4U);
                glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo);
                glPixelStorei(GL_PACK_ALIGNMENT, 4);
                glReadPixels(0, 0, static_cast<GLsizei>(f.width), static_cast<GLsizei>(f.height), GL_RGBA, GL_UNSIGNED_BYTE, shown.data());
                glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
                gpu_ok = true;
            }
        }
        std::lock_guard<std::mutex> lock(m);
        if (gpu_ok) {
            ++o.from_gpu;
            o.apk_vs_ram.push_back(diff_permille(shown, ram));
            o.pics.push_back(std::move(shown));
        } else {
            ++o.from_ram;
            o.apk_vs_ram.push_back(0);
            o.pics.push_back(std::move(ram));
        }
        ++done;
        cv.notify_all();
    };
    if (mode == "apk") {
        g_ctx->release();
        sys.start_gpu_thread([] { (void)g_ctx->make_current(); }, [] { g_ctx->release(); });
    }

    const u64 hz = system::clocks_for(cfg.console).cpu_hz;
    const u64 slice = hz / 60U;
    const u64 total = static_cast<u64>(seconds * static_cast<double>(hz));
    const auto t0 = std::chrono::steady_clock::now();
    u64 cycles = 0;
    ppc::StepResult stop = ppc::StepResult::Executed;
    std::map<u32, unsigned> pcs; // where each slice ended (16-byte lines)
    while (cycles < total) {
        const auto r = sys.run(slice);
        cycles += r.cycles;
        stop = r.stop;
        const hw::XfbField f = sys.vi().xfb_field(false);
        if (f.width != 0U) { o.width = f.width; o.height = f.height; }
        if (mode == "apk") {
            const u64 n = ++posted;
            sys.gpu_thread()->post([&present, f] { present(f); });
            std::unique_lock<std::mutex> lock(m);
            cv.wait(lock, [&] { return done + 1U >= n; });
        } else {
            if (gles) { std::string e; (void)sys.gpu().flush_draws(e); }
            Picture p;
            (void)decode_ram(sys, f, p);
            o.pics.push_back(std::move(p));
        }
        ++pcs[sys.cpu().state().pc & ~0xFU];
        if (r.device_stop) { o.stop = "device stop: " + r.device_error; o.crashed = true; break; }
        if (stop != ppc::StepResult::Executed) break;
        if (r.cycles == 0U) break;
    }
    if (mode == "apk") {
        sys.gpu_thread()->wait_idle();
        sys.gpu_thread()->call([&] { if (fbo != 0U) { glDeleteFramebuffers(1, &fbo); glDeleteTextures(1, &fbo_tex); } });
        sys.stop_gpu_thread();
        (void)g_ctx->make_current();
    }
    const auto t1 = std::chrono::steady_clock::now();
    o.host_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    o.emulated_s = static_cast<double>(cycles) / static_cast<double>(hz);
    if (o.stop.empty()) {
        o.stop = ppc::to_string(stop);
        if (stop != ppc::StepResult::Executed && stop != ppc::StepResult::Halted) {
            const auto& ls = sys.cpu().last_stop();
            char b[200];
            std::snprintf(b, sizeof b, " (%s, pc=%08X ins=%08X addr=%08X)", ls.reason.c_str(), ls.pc, ls.instruction, ls.address);
            o.stop += b;
            o.crashed = true;
        }
    }
    {
        const auto& st = sys.cpu().state();
        std::vector<std::pair<unsigned, u32>> top;
        for (const auto& [pc, n] : pcs) top.emplace_back(n, pc);
        std::sort(top.rbegin(), top.rend());
        char b[520];
        int len = std::snprintf(b, sizeof b, "CPU at the end: pc=%08X lr=%08X msr=%08X; last exception %03X: srr0=%08X srr1=%08X dar=%08X dsisr=%08X; slices ended near:",
                                st.pc, st.lr, st.msr, static_cast<unsigned>(sys.cpu().last_exception()), st.srr0, st.srr1, st.dar, st.dsisr);
        for (std::size_t k = 0; k < top.size() && k < 4 && len < 440; ++k)
            len += std::snprintf(b + len, sizeof b - static_cast<std::size_t>(len), " %08X (%u)", top[k].second, top[k].first);
        o.where = b;
        {
            // the FIFO at the end (a program waiting for the GPU: what the CP had left)
            const hw::CommandProcessor& cp = sys.command_processor();
            const hw::ProcessorInterface& pi = sys.pi();
            char f[320];
            std::snprintf(f, sizeof f,
                          "\n        FIFO at the end: CP base=%08X end=%08X wp=%08X rp=%08X distance=%u ctrl=%04X, %llu blocks run%s%s; "
                          "PI base=%08X end=%08X wp=%08X causes=%08X mask=%08X; PE token %04X",
                          cp.base(), cp.end(), cp.write_pointer(), cp.read_pointer(), cp.distance(), cp.ctrl(),
                          static_cast<unsigned long long>(cp.blocks_run()), cp.stopped() ? ", stopped: " : "",
                          cp.stopped() ? cp.stop_reason().c_str() : "", pi.fifo_base(), pi.fifo_end(), pi.fifo_write_pointer(),
                          pi.causes(), pi.mask(), sys.pixel_engine().token());
            o.where += f;
        }
        if (ios::Kernel* k = sys.ios()) {
            o.where += "\n        IOS: " + std::to_string(k->requests_executed()) + " requests; " + k->activity();
            const std::string h = k->history();
            if (!h.empty()) o.where += "\n        IOS last requests: " + h;
            if (k->stopped()) o.where += "\n        IOS stopped: " + k->stop_reason();
        }
    }
    o.text = port.text;
    o.words = port.words;
    o.exited = port.exited;
    o.exit_code = port.exit_code;
    o.dma_underruns = sys.mixer().dma_underruns();
    o.stream_underruns = sys.mixer().stream_underruns();
    for (const auto& w : sys.mi().warnings()) o.warnings.push_back(w);
    if (const ppc::Jit* j = sys.jit()) {
        const auto& st = j->stats();
        const double steps = static_cast<double>(st.block_steps + st.interpreter_steps);
        char b[300];
        std::snprintf(b, sizeof b, "JIT: %llu blocks, %.1f %% in blocks, %.1f %% interpreted, %llu fallback exits, %llu invalidations, %llu event exits",
                      static_cast<unsigned long long>(st.blocks_compiled), steps > 0 ? 100.0 * static_cast<double>(st.block_steps) / steps : 0.0,
                      steps > 0 ? 100.0 * static_cast<double>(st.interpreter_steps) / steps : 0.0,
                      static_cast<unsigned long long>(st.fallback_exits), static_cast<unsigned long long>(st.invalidations),
                      static_cast<unsigned long long>(st.event_exits));
        o.jit = b;
    }
    if (gles) {
        const gpu::Gpu::CopyPaths& cp = sys.gpu().copy_paths();
        char b[600];
        std::snprintf(b, sizeof b, "copies on the GPU: %llu display, %llu texture, CPU path %llu; %s; field misses: %s",
                      static_cast<unsigned long long>(cp.gpu_display), static_cast<unsigned long long>(cp.gpu_texture),
                      static_cast<unsigned long long>(cp.cpu_with_gpu), be.copy_texture_misses().empty() ? "no copy texture misses" : be.copy_texture_misses().c_str(),
                      sys.gpu().field_misses().empty() ? "none" : sys.gpu().field_misses().c_str());
        o.copies = b;
        sys.gpu().set_backend(nullptr, nullptr, nullptr);
    }
    return true;
}

} // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IOLBF, 0); // a run stopped by a time limit keeps what it printed
    bool wii = false, interpreter = false;
    double seconds = 5.0;
    std::string modes = "sw,gles,apk", out_dir, path;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--wii") == 0) wii = true;
        else if (std::strcmp(argv[i], "--interpreter") == 0) interpreter = true;
        else if (std::strcmp(argv[i], "--dsp-lle") == 0) g_dsp_hle = false;
        else if (std::strcmp(argv[i], "--precise") == 0) g_precise = true;
        else if (std::strncmp(argv[i], "--seconds=", 10) == 0) seconds = std::atof(argv[i] + 10);
        else if (std::strncmp(argv[i], "--modes=", 8) == 0) modes = argv[i] + 8;
        else if (std::strncmp(argv[i], "--out=", 6) == 0) out_dir = argv[i] + 6;
        else if (std::strncmp(argv[i], "--mirror=", 9) == 0) g_mirror_dir = argv[i] + 9;
        else path = argv[i];
    }
    if (path.empty()) {
        std::fprintf(stderr, "usage: %s [--wii] [--seconds=S] [--modes=sw,gles,apk] [--out=DIR] [--interpreter] file.(dol|elf)\n", argv[0]);
        return 2;
    }
    std::ifstream in(path, std::ios::binary);
    const std::vector<u8> file((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (file.empty()) { std::fprintf(stderr, "cannot read %s\n", path.c_str()); return 2; }
    const bool use_jit = !interpreter && jit::host_can_execute();
    if (wii) {
        // a NAND as a new console leaves it (system menu settings, SYSCONF), as Wii
        // homebrew finds on a console; created fresh in a temporary folder
        char tmpl[] = "/tmp/orca_homebrew_nand_XXXXXX";
        const char* d = mkdtemp(tmpl);
        if (d == nullptr) { std::fprintf(stderr, "cannot create a temporary NAND folder\n"); return 2; }
        g_nand = d;
        ios::NandFs nand(g_nand);
        std::string nerr;
        if (!nand.load(nerr) || !ios::create_nand(nand, ios::NandSetup{}, nerr)) {
            std::fprintf(stderr, "NAND setup failed: %s\n", nerr.c_str());
            return 2;
        }
    }
    std::string name = path.substr(path.find_last_of('/') + 1);
    std::printf("== %s (%s, %s, %.1f emulated s)\n", name.c_str(), wii ? "Wii" : "GameCube", use_jit ? (g_precise ? "JIT, precise, copies to RAM" : "JIT as the APK") : "interpreter", seconds);

    gpu::gles::HeadlessContext ctx;
    std::string e;
    const bool have_gles = modes.find("gles") != std::string::npos || modes.find("apk") != std::string::npos;
    if (have_gles) {
        if (!ctx.create(e)) { std::printf("   GLES unavailable: %s\n", e.c_str()); return 2; }
        g_ctx = &ctx;
    }
    bool failed = false;
    RunOut sw, gl;
    bool have_sw = false, have_gl = false;
    for (const char* mode : {"sw", "gles", "apk"}) {
        if (modes.find(mode) == std::string::npos) continue;
        RunOut o;
        std::string err;
        if (!run_mode(file, wii, use_jit, seconds, mode, o, err)) {
            std::printf("   %-4s could not start: %s\n", mode, err.c_str());
            failed = true;
            continue;
        }
        std::set<u64> distinct;
        unsigned black = 0, blank = 0;
        for (const auto& p : o.pics) {
            if (p.empty()) { ++blank; continue; }
            distinct.insert(hash_picture(p));
            black += all_black(p) ? 1U : 0U;
        }
        std::printf("   %-4s %.2f emulated s in %.0f ms (%.0f ms per emulated s); stop: %s%s\n", mode, o.emulated_s, o.host_ms,
                    o.emulated_s > 0 ? o.host_ms / o.emulated_s : 0.0, o.stop.c_str(), o.exited ? " (program exited)" : "");
        std::printf("        %zu fields sampled %ux%u: %zu different pictures, %u black, %u with no XFB\n", o.pics.size(), o.width, o.height,
                    distinct.size(), black, blank);
        std::printf("        audio: %llu frames at 48 kHz (%.2f s), DMA underruns %llu, streaming underruns %llu\n",
                    static_cast<unsigned long long>(o.audio_frames), static_cast<double>(o.audio_frames) / 48000.0,
                    static_cast<unsigned long long>(o.dma_underruns), static_cast<unsigned long long>(o.stream_underruns));
        if (!o.jit.empty()) std::printf("        %s\n", o.jit.c_str());
        if (std::string(mode) == "sw" || modes.find("sw") == std::string::npos) std::printf("        %s\n", o.where.c_str());
        if (!o.copies.empty()) std::printf("        %s\n", o.copies.c_str());
        for (std::size_t k = 0; k < o.warnings.size() && k < 5; ++k) std::printf("        warning: %s\n", o.warnings[k].c_str());
        if (o.crashed) failed = true;
        if (!g_mirror_dir.empty()) {
            std::set<u64> seen;
            for (std::size_t k = 0; k < o.pics.size() && seen.size() < kMirrorMax; ++k) {
                const Picture& p = o.pics[k];
                if (p.empty() || all_black(p) || !seen.insert(hash_picture(p)).second) continue;
                char f[64];
                std::snprintf(f, sizeof f, ".%s.%05zu.ppm", mode, k);
                write_ppm(g_mirror_dir + "/" + name + f, p, o.width, o.height);
            }
        }
        if (std::string(mode) == "apk") {
            unsigned worst = 0, bad = 0;
            std::size_t worst_k = 0;
            for (std::size_t k = 0; k < o.apk_vs_ram.size(); ++k) {
                if (o.apk_vs_ram[k] > worst) { worst = o.apk_vs_ram[k]; worst_k = k; }
                bad += o.apk_vs_ram[k] > 10U ? 1U : 0U;
            }
            std::printf("        shown from the GPU %u, from RAM %u; shown vs RAM: %u fields differ by > 1 %% of pixels, worst %.1f %% (field %zu)\n",
                        o.from_gpu, o.from_ram, bad, worst / 10.0, worst_k);
            if (bad != 0U) failed = true;
            if (!out_dir.empty() && !o.pics.empty()) write_ppm(out_dir + "/" + name + ".apk.ppm", o.pics.back(), o.width, o.height);
        }
        if (std::string(mode) == "sw") { sw = std::move(o); have_sw = true; }
        else if (std::string(mode) == "gles") { gl = std::move(o); have_gl = true; }
    }
    if (have_sw && have_gl) {
        const std::size_t n = std::min(sw.pics.size(), gl.pics.size());
        unsigned bad = 0, worst = 0;
        std::size_t worst_k = 0;
        for (std::size_t k = 0; k < n; ++k) {
            const unsigned d = diff_permille(sw.pics[k], gl.pics[k]);
            if (d > worst) { worst = d; worst_k = k; }
            bad += d > 10U ? 1U : 0U;
        }
        std::printf("   gles vs sw: %zu fields, %u differ by > 1 %% of pixels, worst %.1f %% (field %zu)%s\n", n, bad, worst / 10.0, worst_k,
                    sw.pics.size() != gl.pics.size() ? " — the runs ended at different times" : "");
        if (bad != 0U) failed = true;
        if (!out_dir.empty() && n != 0U) {
            write_ppm(out_dir + "/" + name + ".sw.ppm", sw.pics[worst_k], sw.width, sw.height);
            write_ppm(out_dir + "/" + name + ".gles.ppm", gl.pics[worst_k], gl.width, gl.height);
        }
    }
    const auto print_text = [](const char* title, const std::string& text) {
        std::printf("   %s:\n", title);
        std::size_t start = 0;
        while (start < text.size()) {
            std::size_t end = text.find('\n', start);
            if (end == std::string::npos) end = text.size();
            std::printf("     | %s\n", text.substr(start, end - start).c_str());
            start = end + 1;
        }
    };
    const RunOut& t = have_sw ? sw : gl;
    if (!t.text.empty()) print_text(have_sw ? "program output (software renderer)" : "program output (GLES)", t.text);
    // a program that reads its pictures back (Dolphin's GX tests) can see a difference
    if (have_sw && have_gl && gl.text != sw.text) print_text("program output with GLES (differs)", gl.text);
    std::printf("   result: %s\n", failed ? "FAILED" : "ok");
    return failed ? 1 : 0;
}
