// Orca Core — Android bridge: an emulation thread that runs frontend::Emulator,
// copies each frame to the app's Surface (ANativeWindow, RGBA8888, scaled to fit
// by the system compositor through the buffer geometry), plays the audio with
// AAudio (48 kHz stereo, 16-bit), and receives controls from the Java side.
// Pacing: the emulated time follows the wall clock (the thread waits when it
// is ahead); when the phone is too slow the game runs slower instead of
// skipping work.
#include <array>
#include "orca/frontend/emulator.hpp"
#include "orca/frontend/audio_out.hpp"
#include "orca/ios/iosc.hpp"
#include "orca/wiimote/wiimote.hpp"

#ifdef ORCA_HAVE_GLES
#include "orca/gpu/gles/backend.hpp"
#include "orca/video/xfb.hpp"
#include <EGL/egl.h>
#include <GLES3/gl32.h>
#endif

#include <aaudio/AAudio.h>
#include <android/log.h>
#include <android/native_window_jni.h>
#include <dlfcn.h>
#include <cstdio>
#include <cerrno>
#include <sched.h>
#include <jni.h>
#include <sys/stat.h>
#include <signal.h>
#include <sys/time.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cxxabi.h>
#include <chrono>
#include <cstring>
#include <functional>
#include <iterator>
#include <map>
#include <vector>
#include <mutex>
#include <condition_variable>
#include <string>
#include <thread>

namespace {

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "OrcaCore", __VA_ARGS__)

// Host profiler (diagnostics only, while the full report is on): SIGPROF every
// millisecond of process CPU time; when it interrupts the emulation thread, its
// program counter goes into a ring. The report says how much of that thread's
// time is in translated code (and in which guest blocks) and in which functions
// of the libraries (symbol when exported, else the offset in the library: the
// APK keeps the symbol tables so offsets can be looked up).
constexpr unsigned kProfRing = 16384;
std::atomic<pid_t> g_prof_tid{0};
std::atomic<unsigned> g_prof_head{0};
std::uintptr_t g_prof_pc[kProfRing];

// the GPU thread's samples (its own ring)
std::atomic<pid_t> g_prof_gpu_tid{0};
std::atomic<unsigned> g_prof_gpu_head{0};
std::uintptr_t g_prof_gpu_pc[kProfRing];

void prof_handler(int, siginfo_t*, void* ctx) {
    const pid_t me = gettid();
    const auto* uc = static_cast<const ucontext_t*>(ctx);
    if (me == g_prof_gpu_tid.load(std::memory_order_relaxed) && me != 0) {
        const unsigned i = g_prof_gpu_head.fetch_add(1, std::memory_order_relaxed);
        g_prof_gpu_pc[i % kProfRing] = static_cast<std::uintptr_t>(uc->uc_mcontext.pc);
        return;
    }
    if (me != g_prof_tid.load(std::memory_order_relaxed)) return;
    const unsigned i = g_prof_head.fetch_add(1, std::memory_order_relaxed);
    g_prof_pc[i % kProfRing] = static_cast<std::uintptr_t>(uc->uc_mcontext.pc);
}

void prof_enable(bool on) {
    static bool installed = false;
    if (on && !installed) {
        struct sigaction sa{};
        sa.sa_sigaction = prof_handler;
        sa.sa_flags = SA_SIGINFO | SA_RESTART;
        sigemptyset(&sa.sa_mask);
        sigaction(SIGPROF, &sa, nullptr);
        installed = true;
    }
    itimerval t{};
    if (on) { t.it_interval.tv_usec = 1000; t.it_value.tv_usec = 1000; }
    setitimer(ITIMER_PROF, &t, nullptr);
}

struct Session {
    orca::frontend::Emulator emu;
    std::thread thread;
    std::atomic<bool> running{false};
    std::atomic<bool> paused{false};
    std::atomic<bool> show_diagnostics{false};
    std::string perf_hint{"not started"}; // the performance hint's state (emulation thread)
    std::atomic<pid_t> gpu_tid{0}; // the GPU thread (its CPU clock for the report) // full report while running (tap the status line)
    // where the emulation thread's wall time goes (ns since start; emulation thread only)
    struct AppTime {
        orca::u64 cycles{0}, wall{0}, frame{0}, present{0}, swap{0}, sleep{0}, status{0};
        orca::u64 gpu{0}, gpu_frames{0}; // Mali time between swaps (EXT_disjoint_timer_query)
        orca::u64 gthread{0}, gwait{0}, gswap{0}; // GPU thread: busy, waited for by the CPU thread, its swaps
        orca::u64 ecpu{0}, gcpu{0}; // time on a core (kernel thread CPU clock) of the emulation and GPU threads
    } app_time, app_mark;
    std::mutex window_mutex;
    ANativeWindow* window{nullptr};
    AAudioStream* audio{nullptr};
    orca::frontend::AudioOut audio_out; // used only by the AAudio callback
    std::atomic<orca::u64> audio_gaps{0};
    std::mutex input_mutex;
    orca::hw::PadState pad[4];
    bool pad_used[4]{true, false, false, false};
    orca::wiimote::InputState remote[4];
    std::atomic<unsigned> connect_mask{0}; // remotes to connect (handled on the emulation thread)
    std::atomic<int> button{0};            // 1 reset, 2 power
    std::mutex status_mutex;
    std::string status;
    std::string stop_reason;
    double speed{0};
    bool want_gles{true};
    std::string renderer{"software"};
    std::string affinity{"not set"};
    // GPU time per frame: a ring of GL_TIME_ELAPSED_EXT queries, one per presented frame
    bool gpu_timer{false};
    unsigned gpu_query_next{0};
    bool gpu_query_open{false};
    unsigned gpu_queries[4]{};  // GLuint
    bool gpu_query_pending[4]{}; // which CPU cores the emulation thread may run on
#ifdef ORCA_HAVE_GLES
    EGLDisplay egl_display{EGL_NO_DISPLAY};
    EGLContext egl_context{EGL_NO_CONTEXT};
    EGLSurface egl_surface{EGL_NO_SURFACE};
    EGLConfig egl_config{};
    EGLSurface egl_window_surface{EGL_NO_SURFACE}; // on egl_window (its own reference)
    ANativeWindow* egl_window{nullptr};
    std::unique_ptr<orca::gpu::gles::Backend> backend;
    std::string present_error;
    // the GPU on its own thread (System::start_gpu_thread): fields are presented there
    bool gpu_threaded{false};
    std::atomic<orca::u64> presents_posted{0};
    std::atomic<orca::u64> presents_done{0};
    std::mutex present_mutex;
    std::condition_variable present_cv;
    std::atomic<orca::u64> gpu_swap_ns{0}, present_wait_ns{0};
#endif
    explicit Session(orca::frontend::Settings s) : emu(std::move(s)) {}
};

aaudio_data_callback_result_t audio_callback(AAudioStream*, void* user, void* data, int32_t frames) {
    auto* s = static_cast<Session*>(user);
    auto* out = static_cast<int16_t*>(data);
    const std::size_t want = static_cast<std::size_t>(frames) * 2U;
    // a little slower instead of running dry, and faded gaps when it does (the
    // crackle came from silence cut in mid-wave at every short callback)
    (void)s->audio_out.render(std::span<orca::s16>(out, want),
                              [s](std::span<orca::s16> o) { return s->emu.take_audio(o); });
    s->audio_gaps.store(s->audio_out.underruns(), std::memory_order_relaxed);
    return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

void start_audio(Session& s) {
    AAudioStreamBuilder* b = nullptr;
    if (AAudio_createStreamBuilder(&b) != AAUDIO_OK) return;
    AAudioStreamBuilder_setSampleRate(b, 48000);
    AAudioStreamBuilder_setChannelCount(b, 2);
    AAudioStreamBuilder_setFormat(b, AAUDIO_FORMAT_PCM_I16);
    AAudioStreamBuilder_setPerformanceMode(b, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
    AAudioStreamBuilder_setDataCallback(b, audio_callback, &s);
    if (AAudioStreamBuilder_openStream(b, &s.audio) == AAUDIO_OK) AAudioStream_requestStart(s.audio);
    else s.audio = nullptr;
    AAudioStreamBuilder_delete(b);
}

void blit(Session& s) {
    const auto& f = s.emu.frame();
    if (f.width == 0 || f.rgba.empty()) return;
    std::lock_guard<std::mutex> lock(s.window_mutex);
    if (s.window == nullptr) return;
    ANativeWindow_setBuffersGeometry(s.window, static_cast<int32_t>(f.width), static_cast<int32_t>(f.height),
                                     AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM);
    ANativeWindow_Buffer buf{};
    if (ANativeWindow_lock(s.window, &buf, nullptr) != 0) return;
    auto* dst = static_cast<uint8_t*>(buf.bits);
    const uint32_t rows = std::min<uint32_t>(f.height, static_cast<uint32_t>(buf.height));
    const uint32_t cols = std::min<uint32_t>(f.width, static_cast<uint32_t>(buf.width));
    for (uint32_t y = 0; y < rows; ++y) {
        uint8_t* d = dst + static_cast<std::size_t>(y) * static_cast<std::size_t>(buf.stride) * 4U;
        const uint8_t* src = f.rgba.data() + static_cast<std::size_t>(y) * f.width * 4U;
        std::memcpy(d, src, cols * 4U);
        for (uint32_t x = 0; x < cols; ++x) d[x * 4U + 3U] = 0xFF; // opaque
    }
    ANativeWindow_unlockAndPost(s.window);
}

void run_loop(Session* s);

#ifdef ORCA_HAVE_GLES
// The GPU backend draws into its own framebuffers; a 1x1 pbuffer surface keeps
// its context current while there is no window. The picture reaches the window
// through an EGL window surface (present_gles), drawn from the XFB copy on the
// GPU when the field is one (as Dolphin presents its XFB texture).
void gpu_timer_init(Session& s);

bool start_gles(Session& s, std::string& error) {
    s.egl_display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (s.egl_display == EGL_NO_DISPLAY || !eglInitialize(s.egl_display, nullptr, nullptr)) { error = "no EGL display"; return false; }
    const EGLint attrs[] = {EGL_RENDERABLE_TYPE, 0x40 /* EGL_OPENGL_ES3_BIT */, EGL_SURFACE_TYPE, EGL_PBUFFER_BIT | EGL_WINDOW_BIT,
                            EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_NONE};
    EGLConfig config{};
    EGLint n = 0;
    if (!eglChooseConfig(s.egl_display, attrs, &config, 1, &n) || n < 1) { error = "no EGL configuration for OpenGL ES 3"; return false; }
    s.egl_config = config;
    const EGLint ctx_attrs[] = {0x3098 /* EGL_CONTEXT_MAJOR_VERSION */, 3, 0x30FB /* EGL_CONTEXT_MINOR_VERSION */, 2, EGL_NONE};
    s.egl_context = eglCreateContext(s.egl_display, config, EGL_NO_CONTEXT, ctx_attrs);
    if (s.egl_context == EGL_NO_CONTEXT) { error = "OpenGL ES 3.2 context not available"; return false; }
    const EGLint pb[] = {EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE};
    s.egl_surface = eglCreatePbufferSurface(s.egl_display, config, pb);
    if (s.egl_surface == EGL_NO_SURFACE || !eglMakeCurrent(s.egl_display, s.egl_surface, s.egl_surface, s.egl_context)) {
        error = "cannot make the EGL context current";
        return false;
    }
    // GPU-interpolated attributes: measured slower on the Mali-G52 than the exact
    // per-pixel evaluation (2efe048 / 5999739: RE GC 66-98 ms per frame against 63-65;
    // RE0 19-28 against 8-18), so the exact path stays
    orca::gpu::gles::Backend::set_default_fast_attributes(false);
    // geometry on the GPU (the low-end path): the vertex shader transforms, lights and
    // generates texture coordinates, the GPU clips and interpolates; the CPU only decodes
    // the vertices. Not bit-exact (colours within 1-2, edges may differ by a pixel).
    orca::gpu::gles::Backend::set_default_hw_geometry(true);
    // Texture copies stay on the GPU (Dolphin's default "EFB copies to texture only"),
    // their rows in RAM set to zeros so that a CPU write there is seen (Gpu::gpu_copy).
    // Their read-backs cost up to 1-8 s per emulated second (RE0, RE GC's hall).
    // Display copies are still read back (the VI shows RAM when no copy fits).
    orca::gpu::gles::Backend::set_default_copies_to_ram(false);
    // the Pixel Engine box/counters are counted on the GPU only once the game reads them
    // (RE GC clears them every frame: every pixel paid atomics on shared counters)
    orca::gpu::gles::Backend::set_default_lazy_stats(true);
    s.backend = std::make_unique<orca::gpu::gles::Backend>();
    if (!s.backend->init(error)) { s.backend.reset(); return false; }
    orca::gpu::gles::Backend* b = s.backend.get();
    s.emu.system()->gpu().set_backend(
        b, [b](orca::gpu::sw::Efb& f, const orca::gpu::sw::EfbRect& r, bool c, bool d) { b->download(f, r, c, d); },
        [b](const orca::gpu::sw::Efb& f, const orca::gpu::sw::EfbRect& r) { b->upload(f, r); });
    s.emu.system()->gpu().set_gpu_copies(orca::gpu::gles::gpu_copies(*b));
    s.emu.set_gpu_presenter([b](orca::u32 handle) { return b->xfb_on_gpu(handle); });
    gpu_timer_init(s);
    return true;
}

// Called with window_mutex held.
void drop_window_surface(Session& s) {
    if (s.egl_window_surface != EGL_NO_SURFACE) {
        eglMakeCurrent(s.egl_display, s.egl_surface, s.egl_surface, s.egl_context);
        eglDestroySurface(s.egl_display, s.egl_window_surface);
        s.egl_window_surface = EGL_NO_SURFACE;
    }
    if (s.egl_window != nullptr) ANativeWindow_release(s.egl_window);
    s.egl_window = nullptr;
}

// Shows frame() on the window with OpenGL ES: from the GPU copy when it is one,
// otherwise the decoded pixels. Returns false only when GLES cannot present at all.
// GPU time measurement (GL_EXT_disjoint_timer_query): the commands between two
// presentations, i.e. one emulated frame's drawing plus its presentation.
constexpr GLenum kTimeElapsedExt = 0x88BF, kGpuDisjointExt = 0x8FBB;
using GetQueryObjectui64v = void (*)(GLuint, GLenum, GLuint64*);
GetQueryObjectui64v g_get_query_u64 = nullptr;

void gpu_timer_init(Session& s) {
    GLint n = 0;
    glGetIntegerv(GL_NUM_EXTENSIONS, &n);
    bool ext = false;
    for (GLint i = 0; i < n; ++i)
        if (const auto* e = reinterpret_cast<const char*>(glGetStringi(GL_EXTENSIONS, static_cast<GLuint>(i)));
            e != nullptr && std::strcmp(e, "GL_EXT_disjoint_timer_query") == 0) ext = true;
    if (!ext) return;
    g_get_query_u64 = reinterpret_cast<GetQueryObjectui64v>(eglGetProcAddress("glGetQueryObjectui64vEXT"));
    if (g_get_query_u64 == nullptr) return;
    glGenQueries(4, reinterpret_cast<GLuint*>(s.gpu_queries));
    s.gpu_timer = true;
}

// After a swap: collect finished results, start timing the next frame.
void gpu_timer_frame(Session& s) {
    if (!s.gpu_timer) return;
    if (s.gpu_query_open) { glEndQuery(kTimeElapsedExt); s.gpu_query_open = false; }
    GLint disjoint = 0;
    glGetIntegerv(kGpuDisjointExt, &disjoint);
    for (unsigned k = 0; k < 4; ++k) {
        if (!s.gpu_query_pending[k]) continue;
        GLuint ready = 0;
        glGetQueryObjectuiv(s.gpu_queries[k], GL_QUERY_RESULT_AVAILABLE, &ready);
        if (ready == 0U) continue;
        GLuint64 ns = 0;
        g_get_query_u64(s.gpu_queries[k], GL_QUERY_RESULT, &ns);
        s.gpu_query_pending[k] = false;
        if (disjoint == 0) { s.app_time.gpu += ns; ++s.app_time.gpu_frames; }
    }
    const unsigned k = s.gpu_query_next;
    if (s.gpu_query_pending[k]) return; // the GPU is 4 frames behind: skip timing this one
    glBeginQuery(kTimeElapsedExt, s.gpu_queries[k]);
    s.gpu_query_open = true;
    s.gpu_query_pending[k] = true;
    s.gpu_query_next = (k + 1U) % 4U;
}

// Window surface handling and the swap around `draw` (the picture), for a field of
// width x height.
bool present_surface(Session& s, orca::u32 width, orca::u32 height, const std::function<bool(std::string&)>& draw);

bool present_gles(Session& s) {
    const auto& f = s.emu.frame();
    if (f.width == 0) return true;
    return present_surface(s, f.width, f.height, [&](std::string& error) {
        bool ok = false;
        if (f.gpu.valid)
            ok = s.backend->present_xfb(f.gpu.handle, f.gpu.first_line, f.gpu.line_step, f.width, f.height, 0, true, error);
        if (!ok && s.emu.frame_rgba())
            ok = s.backend->present_rgba(s.emu.frame().rgba, f.width, f.height, 0, true, error);
        return ok;
    });
}

// On the GPU thread, after the commands sent before this field: the XFB copy on the
// GPU when the field shows one (as Dolphin), otherwise the field decoded from RAM.
void present_on_gpu_thread(Session& s, const orca::hw::XfbField f) {
    orca::system::System* sys = s.emu.system();
    if (sys == nullptr || !s.backend || f.width == 0U || f.height == 0U) return;
    (void)present_surface(s, f.width, f.height, [&](std::string& error) {
        orca::gpu::Gpu& g = sys->gpu();
        std::string e;
        (void)g.flush_draws(e);
        const orca::gpu::Gpu::GpuField gf = g.gpu_field(f.address, f.width, f.height, f.stride);
        if (gf.valid && s.backend->xfb_on_gpu(gf.handle) &&
            s.backend->present_xfb(gf.handle, gf.first_line, gf.line_step, f.width, f.height, 0, true, error)) {
            s.emu.count_gpu_field();
            return true;
        }
        static thread_local std::vector<orca::u8> raw, rgba;
        raw.resize(static_cast<std::size_t>(f.stride) * f.height);
        if (sys->bus().dma_read(f.address, raw) != orca::mem::BusStatus::Ok) { error = "XFB outside RAM"; return false; }
        if (!orca::video::decode_xfb(raw, f.width, f.height, f.stride, rgba)) { error = "XFB rows do not fit the stride"; return false; }
        return s.backend->present_rgba(rgba, f.width, f.height, 0, true, error);
    });
}

bool present_surface(Session& s, orca::u32 width, orca::u32 height, const std::function<bool(std::string&)>& draw) {
    struct { orca::u32 width, height; } f{width, height};
    std::lock_guard<std::mutex> lock(s.window_mutex);
    if (s.window != s.egl_window) {
        drop_window_surface(s);
        if (s.window != nullptr) {
            ANativeWindow_acquire(s.window);
            s.egl_window = s.window;
            ANativeWindow_setBuffersGeometry(s.window, static_cast<int32_t>(f.width), static_cast<int32_t>(f.height), 0);
            s.egl_window_surface = eglCreateWindowSurface(s.egl_display, s.egl_config, s.window, nullptr);
            if (s.egl_window_surface == EGL_NO_SURFACE) {
                LOGI("cannot create the EGL window surface (0x%X)", eglGetError());
                ANativeWindow_release(s.egl_window);
                s.egl_window = nullptr;
                return false;
            }
            // no wait for the display's refresh in eglSwapBuffers (Dolphin's V-Sync is off by
            // default too): the emulation thread paces itself against the wall clock
            if (eglMakeCurrent(s.egl_display, s.egl_window_surface, s.egl_window_surface, s.egl_context))
                (void)eglSwapInterval(s.egl_display, 0);
        }
    }
    if (s.egl_window_surface == EGL_NO_SURFACE) return true; // no window: nothing to show
    if (!eglMakeCurrent(s.egl_display, s.egl_window_surface, s.egl_window_surface, s.egl_context)) {
        drop_window_surface(s);
        return true;
    }
    EGLint sw = 0, sh = 0;
    eglQuerySurface(s.egl_display, s.egl_window_surface, EGL_WIDTH, &sw);
    eglQuerySurface(s.egl_display, s.egl_window_surface, EGL_HEIGHT, &sh);
    if (static_cast<orca::u32>(sw) != f.width || static_cast<orca::u32>(sh) != f.height)
        ANativeWindow_setBuffersGeometry(s.egl_window, static_cast<int32_t>(f.width), static_cast<int32_t>(f.height), 0);
    std::string error;
    const bool ok = draw(error);
    if (!ok && error != s.present_error) {
        LOGI("presenting a frame failed: %s", error.c_str());
        s.present_error = error;
    }
    if (s.gpu_query_open) { glEndQuery(kTimeElapsedExt); s.gpu_query_open = false; }
    const auto t_swap = std::chrono::steady_clock::now();
    if (!eglSwapBuffers(s.egl_display, s.egl_window_surface)) drop_window_surface(s);
    const auto swap_ns = static_cast<orca::u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t_swap).count());
    if (s.gpu_threaded) s.gpu_swap_ns.fetch_add(swap_ns, std::memory_order_relaxed);
    else s.app_time.swap += swap_ns;
    if (s.egl_window_surface != EGL_NO_SURFACE) gpu_timer_frame(s);
    return true;
}

void stop_gles(Session& s) {
    s.emu.set_gpu_presenter(nullptr);
    if (s.gpu_threaded && s.emu.system() != nullptr && s.emu.system()->gpu_thread() != nullptr) {
        // the context, the backend and the window surface belong to the GPU thread
        orca::system::System* sys = s.emu.system();
        sys->gpu_thread()->call([&] {
            {
                std::lock_guard<std::mutex> lock(s.window_mutex);
                drop_window_surface(s);
            }
            sys->gpu().set_backend(nullptr, nullptr, nullptr);
            s.backend.reset();
        });
        sys->stop_gpu_thread(); // releases the context there
        s.gpu_threaded = false;
        s.emu.set_deferred_present(false);
        if (s.egl_display != EGL_NO_DISPLAY) eglMakeCurrent(s.egl_display, s.egl_surface, s.egl_surface, s.egl_context);
    }
    if (s.egl_display != EGL_NO_DISPLAY) {
        std::lock_guard<std::mutex> lock(s.window_mutex);
        drop_window_surface(s);
    }
    if (s.emu.system() != nullptr && s.backend) s.emu.system()->gpu().set_backend(nullptr, nullptr, nullptr);
    s.backend.reset();
    if (s.egl_display != EGL_NO_DISPLAY) {
        eglMakeCurrent(s.egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (s.egl_surface != EGL_NO_SURFACE) eglDestroySurface(s.egl_display, s.egl_surface);
        if (s.egl_context != EGL_NO_CONTEXT) eglDestroyContext(s.egl_display, s.egl_context);
        eglTerminate(s.egl_display);
    }
    s.egl_display = EGL_NO_DISPLAY;
}
#endif

// A readable name for Jit::op_key (the common instructions; others as op/xo).
std::string op_name(orca::u32 key) {
    using orca::ppc::Jit;
    if (key == Jit::kSampleEntry) return "block-entry";
    if (key == Jit::kSampleCold) return "slow-paths";
    if (key == Jit::kSampleUnknown) return "other";
    if ((key & Jit::kSampleColdFlag) != 0U && key < Jit::kSampleEntry) return "slow:" + op_name(key & ~Jit::kSampleColdFlag);
    static const std::map<orca::u32, const char*> names = {
        {7U << 16, "mulli"}, {8U << 16, "subfic"}, {10U << 16, "cmpli"}, {11U << 16, "cmpi"}, {12U << 16, "addic"},
        {13U << 16, "addic."}, {14U << 16, "addi"}, {15U << 16, "addis"}, {16U << 16, "bc"}, {18U << 16, "b"},
        {(19U << 16) | 16U, "bclr"}, {(19U << 16) | 528U, "bcctr"}, {(19U << 16) | 150U, "isync"}, {(19U << 16) | 50U, "rfi"},
        {20U << 16, "rlwimi"}, {21U << 16, "rlwinm"}, {23U << 16, "rlwnm"}, {24U << 16, "ori"}, {25U << 16, "oris"},
        {26U << 16, "xori"}, {28U << 16, "andi."}, {32U << 16, "lwz"}, {33U << 16, "lwzu"}, {34U << 16, "lbz"},
        {35U << 16, "lbzu"}, {36U << 16, "stw"}, {37U << 16, "stwu"}, {38U << 16, "stb"}, {40U << 16, "lhz"},
        {42U << 16, "lha"}, {44U << 16, "sth"}, {46U << 16, "lmw"}, {47U << 16, "stmw"}, {48U << 16, "lfs"},
        {49U << 16, "lfsu"}, {50U << 16, "lfd"}, {52U << 16, "stfs"}, {53U << 16, "stfsu"}, {54U << 16, "stfd"},
        {56U << 16, "psq_l"}, {57U << 16, "psq_lu"}, {60U << 16, "psq_st"}, {61U << 16, "psq_stu"},
        {(31U << 16) | 0U, "cmp"}, {(31U << 16) | 32U, "cmpl"}, {(31U << 16) | 266U, "add"}, {(31U << 16) | 40U, "subf"},
        {(31U << 16) | 444U, "or"}, {(31U << 16) | 28U, "and"}, {(31U << 16) | 316U, "xor"}, {(31U << 16) | 235U, "mullw"},
        {(31U << 16) | 23U, "lwzx"}, {(31U << 16) | 151U, "stwx"}, {(31U << 16) | 87U, "lbzx"}, {(31U << 16) | 279U, "lhzx"},
        {(31U << 16) | 339U, "mfspr"}, {(31U << 16) | 467U, "mtspr"}, {(31U << 16) | 24U, "slw"}, {(31U << 16) | 536U, "srw"},
        {(31U << 16) | 824U, "srawi"}, {(31U << 16) | 954U, "extsb"}, {(31U << 16) | 922U, "extsh"}, {(31U << 16) | 26U, "cntlzw"},
        {(31U << 16) | 19U, "mfcr"}, {(31U << 16) | 144U, "mtcrf"}, {(31U << 16) | 83U, "mfmsr"}, {(31U << 16) | 146U, "mtmsr"},
        {(31U << 16) | 86U, "dcbf"}, {(31U << 16) | 1014U, "dcbz"}, {(31U << 16) | 371U, "mftb"}, {(31U << 16) | 104U, "neg"},
        {(31U << 16) | 491U, "divw"}, {(31U << 16) | 459U, "divwu"}, {(31U << 16) | 75U, "mulhw"}, {(31U << 16) | 11U, "mulhwu"},
        {(59U << 16) | 18U, "fdivs"}, {(59U << 16) | 20U, "fsubs"}, {(59U << 16) | 21U, "fadds"}, {(59U << 16) | 25U, "fmuls"},
        {(59U << 16) | 28U, "fmsubs"}, {(59U << 16) | 29U, "fmadds"}, {(59U << 16) | 30U, "fnmsubs"}, {(59U << 16) | 24U, "fres"},
        {(63U << 16) | 18U, "fdiv"}, {(63U << 16) | 20U, "fsub"}, {(63U << 16) | 21U, "fadd"}, {(63U << 16) | 25U, "fmul"},
        {(63U << 16) | 29U, "fmadd"}, {(63U << 16) | 72U, "fmr"}, {(63U << 16) | 0U, "fcmpu"}, {(63U << 16) | 12U, "frsp"},
        {(63U << 16) | 15U, "fctiwz"}, {(63U << 16) | 40U, "fneg"}, {(63U << 16) | 26U, "frsqrte"}, {(63U << 16) | 23U, "fsel"},
        {(4U << 16) | 21U, "ps_add"}, {(4U << 16) | 20U, "ps_sub"}, {(4U << 16) | 25U, "ps_mul"}, {(4U << 16) | 29U, "ps_madd"},
        {(4U << 16) | 10U, "ps_sum0"}, {(4U << 16) | 11U, "ps_sum1"}, {(4U << 16) | 12U, "ps_muls0"}, {(4U << 16) | 13U, "ps_muls1"},
        {(4U << 16) | 14U, "ps_madds0"}, {(4U << 16) | 15U, "ps_madds1"}, {(4U << 16) | 16U, "ps_merge"}, {(4U << 16) | 8U, "ps_mr/neg"},
    };
    if (const auto it = names.find(key); it != names.end()) return it->second;
    char b[24];
    std::snprintf(b, sizeof b, "%u/%u", key >> 16, key & 0xFFFFU);
    return b;
}

// "function" or "lib:function" or "lib+offset" for a host program counter
std::string host_symbol(std::uintptr_t pc) {
    const void* p = reinterpret_cast<const void*>(pc);
    Dl_info info{};
    char b[96];
    if (dladdr(p, &info) != 0 && info.dli_fname != nullptr) {
        const char* lib = std::strrchr(info.dli_fname, '/');
        lib = lib != nullptr ? lib + 1 : info.dli_fname;
        const bool ours = std::strstr(lib, "orca") != nullptr;
        if (info.dli_sname != nullptr) {
            int st = 0;
            char* dm = abi::__cxa_demangle(info.dli_sname, nullptr, nullptr, &st);
            std::string name = st == 0 && dm != nullptr ? dm : info.dli_sname;
            std::free(dm);
            if (const auto paren = name.find('('); paren != std::string::npos) name.resize(paren);
            if (name.size() > 48U) name = name.substr(name.size() - 48U);
            std::snprintf(b, sizeof b, "%s%s", ours ? "" : (std::string(lib) + ":").c_str(), name.c_str());
        } else {
            std::snprintf(b, sizeof b, "%s+%lx", ours ? "orca" : lib,
                          static_cast<unsigned long>(pc - reinterpret_cast<std::uintptr_t>(info.dli_fbase)));
        }
        return b;
    }
    return "unknown";
}

// Where the GPU thread's time goes (cumulative over the session: few samples a report)
std::string gpu_profile_report() {
    static unsigned tail = 0, total = 0;
    static std::map<std::string, unsigned> where;
    const unsigned head = g_prof_gpu_head.load(std::memory_order_relaxed);
    unsigned n = head - tail;
    if (n > kProfRing) { tail = head - kProfRing; n = kProfRing; }
    for (unsigned k = 0; k < n; ++k) ++where[host_symbol(g_prof_gpu_pc[(tail + k) % kProfRing])];
    tail = head;
    total += n;
    if (total == 0U) return "";
    std::vector<std::pair<unsigned, std::string>> tw;
    for (const auto& [name, c] : where) tw.emplace_back(c, name);
    std::sort(tw.rbegin(), tw.rend());
    char b[160];
    std::snprintf(b, sizeof b, "\nGPU thread host functions (%u samples so far):", total);
    std::string out = b;
    for (std::size_t k = 0; k < tw.size() && k < 14U; ++k) {
        std::snprintf(b, sizeof b, " %s %.1f%%", tw[k].second.c_str(), 100.0 * tw[k].first / total);
        out += b;
    }
    return out;
}

std::string profile_report(Session& s) {
    static unsigned tail = 0;
    const unsigned head = g_prof_head.load(std::memory_order_relaxed);
    unsigned n = head - tail;
    if (n > kProfRing) { tail = head - kProfRing; n = kProfRing; }
    std::map<std::string, unsigned> where;
    std::map<orca::u32, unsigned> blocks;
    std::vector<const void*> jit_pcs;
    unsigned jit = 0;
    const orca::ppc::Jit* j = s.emu.system() != nullptr ? s.emu.system()->jit() : nullptr;
    // one sorted copy of the block starts for all samples (a search per sample)
    std::vector<std::pair<const void*, orca::u32>> starts;
    if (j != nullptr && n != 0U) starts = j->block_starts();
    for (unsigned k = 0; k < n; ++k) {
        const std::uintptr_t pc = g_prof_pc[(tail + k) % kProfRing];
        const void* p = reinterpret_cast<const void*>(pc);
        if (j != nullptr && j->in_code(p)) {
            ++jit;
            auto it = std::upper_bound(starts.begin(), starts.end(), p,
                                       [](const void* a, const std::pair<const void*, orca::u32>& e) { return std::less<const void*>()(a, e.first); });
            ++blocks[it == starts.begin() ? 0U : std::prev(it)->second];
            jit_pcs.push_back(p);
            continue;
        }
        ++where[host_symbol(pc)];
    }
    tail = head;
    if (n == 0U) return "\nhost profile: no samples yet";
    char b[160];
    std::string out;
    std::snprintf(b, sizeof b, "\nhost profile (%u samples of the emulation thread): translated code %.0f%%", n, 100.0 * jit / n);
    out += b;
    std::vector<std::pair<unsigned, orca::u32>> tb;
    for (const auto& [ea, c] : blocks) tb.emplace_back(c, ea);
    std::sort(tb.rbegin(), tb.rend());
    for (std::size_t k = 0; k < tb.size() && k < 5U; ++k) {
        std::snprintf(b, sizeof b, " %08X:%.0f%%", tb[k].second, 100.0 * tb[k].first / n);
        out += b;
    }
    // translated code by the guest instruction it runs (Jit::classify_samples)
    if (j != nullptr && !jit_pcs.empty()) {
        std::vector<orca::u32> keys;
        j->classify_samples(jit_pcs, keys);
        // cumulative over the session (a report has only ~100 samples)
        static std::map<std::string, unsigned> by_op;
        static unsigned total = 0;
        for (orca::u32 k : keys) ++by_op[op_name(k)];
        total += static_cast<unsigned>(keys.size());
        std::vector<std::pair<unsigned, std::string>> ops;
        for (const auto& [name, c] : by_op) ops.emplace_back(c, name);
        std::sort(ops.rbegin(), ops.rend());
        std::snprintf(b, sizeof b, "\ntranslated code by guest instruction (%u samples so far):", total);
        out += b;
        for (std::size_t k = 0; k < ops.size() && k < 20U; ++k) {
            std::snprintf(b, sizeof b, " %s %.1f%%", ops[k].second.c_str(), 100.0 * ops[k].first / total);
            out += b;
        }
    }
    std::vector<std::pair<unsigned, std::string>> tw;
    for (const auto& [name, c] : where) tw.emplace_back(c, name);
    std::sort(tw.rbegin(), tw.rend());
    out += "\nhost functions:";
    for (std::size_t k = 0; k < tw.size() && k < 10U; ++k) {
        std::snprintf(b, sizeof b, " %s %.1f%%", tw[k].second.c_str(), 100.0 * tw[k].first / n);
        out += b;
    }
    return out;
}

// The emulation thread is single-threaded work (CPU, GPU commands, DSP in turn): on a
// big.LITTLE phone (Redmi 15C: 2 x Cortex-A75 + 6 x Cortex-A55) it should not land
// on a little core. Restrict it to the cores with the highest maximum frequency.
std::string pin_to_fastest_cores() {
    const long n = sysconf(_SC_NPROCESSORS_CONF);
    if (n <= 1) return "one core";
    std::vector<long> mhz(static_cast<std::size_t>(n), 0);
    long best = 0;
    for (long c = 0; c < n && c < CPU_SETSIZE; ++c) {
        char path[96];
        std::snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%ld/cpufreq/cpuinfo_max_freq", c);
        if (FILE* f = std::fopen(path, "r")) {
            long khz = 0;
            if (std::fscanf(f, "%ld", &khz) == 1) mhz[static_cast<std::size_t>(c)] = khz / 1000;
            std::fclose(f);
        }
        best = std::max(best, mhz[static_cast<std::size_t>(c)]);
    }
    if (best == 0) return "core frequencies unreadable, not pinned";
    cpu_set_t set;
    CPU_ZERO(&set);
    std::string list;
    long count = 0;
    for (long c = 0; c < n && c < CPU_SETSIZE; ++c)
        if (mhz[static_cast<std::size_t>(c)] == best) {
            CPU_SET(c, &set);
            list += (list.empty() ? "" : ",") + std::to_string(c);
            ++count;
        }
    if (count == n) return "all " + std::to_string(n) + " cores alike (" + std::to_string(best) + " MHz), not pinned";
    if (sched_setaffinity(0, sizeof set, &set) != 0)
        return std::string("pinning to cores ") + list + " refused (errno " + std::to_string(errno) + ")";
    return "pinned to cores " + list + " of " + std::to_string(n) + " (" + std::to_string(best) + " MHz)";
}

// Cores below the highest maximum frequency (the little cores of a big.LITTLE phone).
std::vector<int> slower_cores() {
    const long n = sysconf(_SC_NPROCESSORS_CONF);
    std::vector<long> mhz;
    long best = 0;
    for (long c = 0; c < n && c < CPU_SETSIZE; ++c) {
        char path[96];
        std::snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%ld/cpufreq/cpuinfo_max_freq", c);
        long khz = 0;
        if (FILE* f = std::fopen(path, "r")) {
            if (std::fscanf(f, "%ld", &khz) != 1) khz = 0;
            std::fclose(f);
        }
        mhz.push_back(khz / 1000);
        best = std::max(best, khz / 1000);
    }
    std::vector<int> out;
    for (std::size_t c = 0; c < mhz.size(); ++c)
        if (mhz[c] != 0 && mhz[c] < best) out.push_back(static_cast<int>(c));
    return out;
}

// CPU time of a thread of this process (Linux: the clock id of a thread's
// scheduler clock is ((~tid) << 3) | 6); 0 when it cannot be read.
orca::u64 thread_cpu_ns(pid_t tid) {
    if (tid <= 0) return 0;
    const clockid_t id = static_cast<clockid_t>((~static_cast<unsigned>(tid)) << 3U | 6U);
    timespec t{};
    if (clock_gettime(id, &t) != 0) return 0;
    return static_cast<orca::u64>(t.tv_sec) * 1000000000ULL + static_cast<orca::u64>(t.tv_nsec);
}

// current clock of each of the fastest cores ("6:2000 7:1800" MHz)
std::string fast_core_clocks() {
    const long n = sysconf(_SC_NPROCESSORS_CONF);
    std::vector<std::pair<long, long>> c; // (max, cur) kHz
    long best = 0;
    for (long k = 0; k < n && k < CPU_SETSIZE; ++k) {
        long mx = 0, cur = 0;
        char path[96];
        std::snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%ld/cpufreq/cpuinfo_max_freq", k);
        if (FILE* f = std::fopen(path, "r")) { if (std::fscanf(f, "%ld", &mx) != 1) mx = 0; std::fclose(f); }
        std::snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%ld/cpufreq/scaling_cur_freq", k);
        if (FILE* f = std::fopen(path, "r")) { if (std::fscanf(f, "%ld", &cur) != 1) cur = 0; std::fclose(f); }
        c.emplace_back(mx, cur);
        best = std::max(best, mx);
    }
    std::string out;
    for (std::size_t k = 0; k < c.size(); ++k)
        if (best != 0 && c[k].first == best)
            out += (out.empty() ? "" : " ") + std::to_string(k) + ":" + (c[k].second != 0 ? std::to_string(c[k].second / 1000) : std::string("?"));
    return out.empty() ? std::string("unreadable") : out + " MHz";
}

void run(Session* s) {
    g_prof_tid.store(gettid());
    s->affinity = pin_to_fastest_cores();
#ifdef ORCA_HAVE_GLES
    // shader compiles (the driver's compiler is CPU work) on up to 5 threads on the
    // little cores, away from the two emulation threads on the big ones
    if (const std::vector<int> little = slower_cores(); little.size() >= 2U)
        // all little cores but one (left to the audio and the system): RE0 still had 15
        // programs waiting after 3 minutes with 3 threads (~4 s each on a Cortex-A55)
        orca::gpu::gles::Backend::set_default_compile_threads(static_cast<unsigned>(std::min<std::size_t>(5U, little.size() - 1U)), little);
#endif
    LOGI("emulation thread: %s", s->affinity.c_str());
#ifdef ORCA_HAVE_GLES
    if (s->want_gles) {
        std::string error;
        if (start_gles(*s, error)) {
            s->renderer = "GLES";
            if (s->emu.settings().gpu_thread && s->emu.system() != nullptr) {
                // dual core: the GPU (and the context) on a second thread, on the same fast cores
                eglMakeCurrent(s->egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
                s->gpu_threaded = true;
                s->emu.set_deferred_present(true);
                s->emu.system()->start_gpu_thread(
                    [s] {
                        (void)pin_to_fastest_cores();
                        s->gpu_tid.store(gettid());
                        g_prof_gpu_tid.store(gettid());
                        eglMakeCurrent(s->egl_display, s->egl_surface, s->egl_surface, s->egl_context);
                    },
                    [s] { eglMakeCurrent(s->egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT); });
                s->renderer = "GLES, GPU thread";
            }
        } else {
            LOGI("GLES backend unavailable, using the software renderer: %s", error.c_str());
            stop_gles(*s);
            s->renderer = "software (" + error + ")";
        }
    }
#endif
    run_loop(s);
#ifdef ORCA_HAVE_GLES
    stop_gles(*s);
#endif
}

// Android's performance hint (ADPF, API 33+, loaded at run time: minSdk is 26): the
// emulation and GPU threads with a target of one field (1/60 s) and the real work time
// of each field reported, so the CPU governor raises the big cores' clock while the
// emulation is behind (the Redmi 15C's fast cores were seen at 850-1621 MHz of 2000).
struct PerfHint {
    void* session{nullptr};
    int (*report)(void*, int64_t){nullptr};
    bool tried{false};
    orca::u64 reports{0};
    std::string state{"not started"};
    void start(pid_t a, pid_t b) {
        tried = true;
        void* lib = dlopen("libandroid.so", RTLD_NOW);
        if (lib == nullptr) { state = "libandroid.so not found"; return; }
        using GetManager = void* (*)();
        using Create = void* (*)(void*, const int32_t*, size_t, int64_t);
        auto get = reinterpret_cast<GetManager>(dlsym(lib, "APerformanceHint_getManager"));
        auto create = reinterpret_cast<Create>(dlsym(lib, "APerformanceHint_createSession"));
        report = reinterpret_cast<int (*)(void*, int64_t)>(dlsym(lib, "APerformanceHint_reportActualWorkDuration"));
        if (get == nullptr || create == nullptr || report == nullptr) { state = "unavailable (Android 13+ only)"; return; }
        void* manager = get();
        if (manager == nullptr) { state = "no manager"; return; }
        int32_t tids[2] = {static_cast<int32_t>(a), static_cast<int32_t>(b)};
        session = create(manager, tids, b != 0 ? 2U : 1U, 1000000000LL / 60);
        state = session != nullptr ? "on" : "refused by the system";
    }
};

void run_loop(Session* s) {
    using clock = std::chrono::steady_clock;
    const double hz = static_cast<double>(s->emu.cpu_hz());
    auto wall_start = clock::now();
    orca::u64 cycles_start = s->emu.emulated_cycles();
    auto speed_t = clock::now();
    orca::u64 speed_c = cycles_start;
    PerfHint hint;
    const pid_t emu_tid = gettid();
    while (s->running) {
        if (s->paused) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            wall_start = clock::now();
            cycles_start = s->emu.emulated_cycles();
            continue;
        }
        {
            std::lock_guard<std::mutex> lock(s->input_mutex);
            for (unsigned p = 0; p < 4; ++p)
                if (s->pad_used[p]) s->emu.set_pad(p, s->pad[p]);
            for (unsigned r = 0; r < 4; ++r) s->emu.set_remote(r, s->remote[r]);
        }
        const unsigned connect = s->connect_mask.exchange(0);
        for (unsigned r = 0; r < 4; ++r)
            if ((connect & (1U << r)) != 0U) (void)s->emu.connect_remote(r);
        if (const int b = s->button.exchange(0); b != 0) s->emu.press_button(b == 2);
        const auto t_frame = clock::now();
        const bool ran = s->emu.run_frame();
        const auto t_present = clock::now();
        if (!ran) {
            std::lock_guard<std::mutex> lock(s->status_mutex);
            s->stop_reason = s->emu.error();
            LOGI("emulation stopped: %s", s->stop_reason.c_str());
            s->running = false;
            break;
        }
#ifdef ORCA_HAVE_GLES
        if (s->gpu_threaded && s->emu.system() != nullptr && s->emu.system()->gpu_thread() != nullptr) {
            // the field goes to the GPU thread after this frame's commands; the CPU runs
            // at most one frame ahead of what the GPU thread has shown
            const orca::hw::XfbField field = s->emu.frame_field();
            const orca::u64 n = ++s->presents_posted;
            s->emu.system()->gpu_thread()->post([s, field, n] {
                present_on_gpu_thread(*s, field);
                {
                    std::lock_guard<std::mutex> lock(s->present_mutex);
                    s->presents_done.store(n);
                }
                s->present_cv.notify_all();
            });
            const auto t_wait = clock::now();
            std::unique_lock<std::mutex> lock(s->present_mutex);
            s->present_cv.wait(lock, [&] { return s->presents_done.load() + 1U >= n || !s->running; });
            s->present_wait_ns.fetch_add(static_cast<orca::u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(clock::now() - t_wait).count()),
                                         std::memory_order_relaxed);
        } else if (!s->backend || !present_gles(*s)) {
            (void)s->emu.frame_rgba();
            blit(*s);
        }
#else
        blit(*s);
#endif
        const auto t_sleep = clock::now();
        // the field's work (emulation + waiting for the GPU thread) to the performance hint
        if (!hint.tried && (!s->gpu_threaded || s->gpu_tid.load() != 0)) hint.start(emu_tid, s->gpu_tid.load());
        if (hint.session != nullptr &&
            hint.report(hint.session, static_cast<int64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(t_sleep - t_frame).count())) == 0)
            ++hint.reports;
        s->perf_hint = hint.state + " (" + std::to_string(hint.reports) + " reports)";
        // follow the wall clock
        const double emulated = static_cast<double>(s->emu.emulated_cycles() - cycles_start) / hz;
        const double wall = std::chrono::duration<double>(clock::now() - wall_start).count();
        if (emulated > wall) std::this_thread::sleep_for(std::chrono::duration<double>(emulated - wall));
        else if (wall - emulated > 0.25) { wall_start = clock::now(); cycles_start = s->emu.emulated_cycles(); }
        const auto t_end = clock::now();
        {
            const auto ns = [](clock::duration d) { return static_cast<orca::u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(d).count()); };
            s->app_time.frame += ns(t_present - t_frame);
            s->app_time.present += ns(t_sleep - t_present);
            s->app_time.sleep += ns(t_end - t_sleep);
            s->app_time.wall += ns(t_end - t_frame);
            s->app_time.cycles = s->emu.emulated_cycles();
#ifdef ORCA_HAVE_GLES
            if (s->gpu_threaded && s->emu.system() != nullptr && s->emu.system()->gpu_thread() != nullptr) {
                s->app_time.gthread = s->emu.system()->gpu_thread()->busy_ns();
                s->app_time.gwait = s->present_wait_ns.load(std::memory_order_relaxed);
                s->app_time.gswap = s->gpu_swap_ns.load(std::memory_order_relaxed);
            }
#endif
        }
        const double since = std::chrono::duration<double>(clock::now() - speed_t).count();
        const auto t_status = clock::now();
        struct StatusTimer {
            Session* s; clock::time_point t;
            ~StatusTimer() { s->app_time.status += static_cast<orca::u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(clock::now() - t).count()); }
        } status_timer{s, t_status};
        if (since >= 1.0) {
            const double speed = static_cast<double>(s->emu.emulated_cycles() - speed_c) / hz / since;
            speed_t = clock::now();
            speed_c = s->emu.emulated_cycles();
            std::lock_guard<std::mutex> lock(s->status_mutex);
            s->speed = speed;
            char b[96];
            std::snprintf(b, sizeof b, "%s %.0f%% frame %llu ", s->emu.game_id().c_str(), speed * 100.0,
                          static_cast<unsigned long long>(s->emu.frame().number));
            s->status = b + s->renderer;
#ifdef ORCA_HAVE_GLES
            if (s->backend) {
                char g[720];
                char how[240];
                if (s->backend->specialization_thread())
                    std::snprintf(how, sizeof how, ", %llu done on %u threads in %.0f ms, %zu waiting (%llu from the shader cache, %llu written to it)",
                                  static_cast<unsigned long long>(s->backend->specialization_compiled()),
                                  s->backend->compiler_threads(),
                                  static_cast<double>(s->backend->specialization_compile_ns()) / 1e6,
                                  s->backend->compiles_waiting(),
                                  static_cast<unsigned long long>(s->backend->shader_cache_hits()),
                                  static_cast<unsigned long long>(s->backend->shader_cache_writes()));
                else
                    std::snprintf(how, sizeof how, " compiled on the emulation thread");
                auto* sys = s->emu.system();
                const unsigned long long prims = sys != nullptr ? sys->gpu().batched_primitives() : 0ULL;
                char attrs[64];
                if (s->backend->hw_geometry())
                    std::snprintf(attrs, sizeof attrs, "geometry on the GPU in %llu draws,", static_cast<unsigned long long>(s->backend->hw_draws()));
                else
                    std::snprintf(attrs, sizeof attrs, "%s", s->backend->fast_attributes() ? "GPU-interpolated" : "exact");
                std::snprintf(g, sizeof g, " (%s attributes, %llu specialized shaders%s, %llu of %llu draws for %llu primitives; %llu textures from GPU copies; %llu fields from the GPU)",
                              attrs,
                              static_cast<unsigned long long>(s->backend->specialized_builds()),
                              how,
                              static_cast<unsigned long long>(s->backend->specialized_draws()),
                              static_cast<unsigned long long>(s->backend->draws()), prims,
                              static_cast<unsigned long long>(s->backend->textures_from_copies()),
                              static_cast<unsigned long long>(s->emu.gpu_frames()));
                s->status += g;
                if (s->show_diagnostics.load()) { // texture cache since boot (decoding / uploading is host CPU time)
                    char t[200];
                    std::snprintf(t, sizeof t,
                                  "\ntextures since boot: %llu decoded+uploaded (%.1f MB, %.0f ms), %llu found in the cache, %llu hashed (%.0f ms)",
                                  static_cast<unsigned long long>(s->backend->texture_uploads()),
                                  static_cast<double>(s->backend->texture_upload_bytes()) / 1048576.0,
                                  static_cast<double>(s->backend->texture_upload_ns()) / 1e6,
                                  static_cast<unsigned long long>(s->backend->texture_cache_hits()),
                                  static_cast<unsigned long long>(s->backend->texture_hashes()),
                                  static_cast<double>(s->backend->texture_hash_ns()) / 1e6);
                    s->status += t;
                    // why copies were not used from the GPU (they go through RAM then)
                    if (const std::string why = s->backend->copy_texture_misses(); !why.empty()) s->status += "\n" + why;
                    if (sys != nullptr) {
                        if (const std::string why = sys->gpu().field_misses(); !why.empty()) s->status += "\n" + why;
                        // the CPU thread waiting for the GPU thread to run something there (EFB
                        // reads/writes by the CPU, statistics): per emulated second since the last report
                        static orca::u64 last_calls = 0, last_ns = 0, last_cycles = 0;
                        const orca::u64 calls = sys->gpu().sync_calls(), ns = sys->gpu().sync_wait_ns(), cyc = s->emu.emulated_cycles();
                        const double es = cyc > last_cycles ? static_cast<double>(cyc - last_cycles) / static_cast<double>(s->emu.cpu_hz()) : 0.0;
                        if (es > 0.0) {
                            char w[240];
                            std::snprintf(w, sizeof w, "\n%s; the CPU waited for the GPU thread in %.0f calls per emulated s, %.0f ms",
                                          s->backend->peek_report().c_str(), static_cast<double>(calls - last_calls) / es,
                                          static_cast<double>(ns - last_ns) / 1e6 / es);
                            s->status += w;
                        }
                        // where the GPU thread's time goes (host wall ms per emulated s, with the
                        // number of calls): blocking GL calls show here even when off a core
                        static std::array<orca::u64, 8> last_gl{}, last_gn{};
                        const auto gl = s->backend->gl_time_ns(), gn = s->backend->gl_calls();
                        if (es > 0.0) {
                            static const char* const kinds[8] = {"draws", "XFB copies", "texture copies", "clears", "EFB reads", "EFB writes", "presentation", "EFB upload/download/stats"};
                            std::string line = "\nGPU thread ms per emulated s by kind:";
                            for (unsigned k = 0; k < 8; ++k) {
                                char b[96];
                                std::snprintf(b, sizeof b, "%s %s %.0f (%.0f calls)", k == 0 ? "" : ",", kinds[k],
                                              static_cast<double>(gl[k] - last_gl[k]) / 1e6 / es, static_cast<double>(gn[k] - last_gn[k]) / es);
                                line += b;
                            }
                            s->status += line;
                        }
                        last_gl = gl; last_gn = gn;
                        // the ubershader is slow on a Mali: which draws still use it, and why
                        static std::array<orca::u64, 3> last_uw{};
                        const auto uw = s->backend->ubershader_draws();
                        if (es > 0.0) {
                            char b[200];
                            std::snprintf(b, sizeof b, "\nubershader draws per emulated s: %.0f not drawn enough yet, %.0f program building, %.0f build failed",
                                          static_cast<double>(uw[0] - last_uw[0]) / es, static_cast<double>(uw[1] - last_uw[1]) / es,
                                          static_cast<double>(uw[2] - last_uw[2]) / es);
                            s->status += b;
                            if (const std::string f = s->backend->specialization_failures(); !f.empty()) s->status += "; specialized builds: " + f;
                        }
                        last_uw = uw;
                        // exceptions and interrupts per emulated second (each one a real-mode
                        // handler and an rfi: RE0 returned from ~23k per second)
                        {
                            static std::array<orca::u64, 16> last_ex{};
                            static std::array<orca::u64, 15> last_pi{};
                            const auto ex = sys->cpu().exceptions_taken();
                            std::array<orca::u64, 15> pi{};
                            for (unsigned i = 0; i < 15; ++i) pi[i] = sys->pi().raised(i);
                            if (es > 0.0) {
                                static const char* const kEx[16] = {"", "reset", "machine check", "DSI", "ISI", "external", "alignment", "program",
                                                                    "FP unavailable", "decrementer", "", "", "syscall", "trace", "", "perf monitor"};
                                static const char* const kPi[15] = {"ERR", "RSW", "DI", "SI", "EXI", "AI", "DSP", "MEM", "VI", "PE token", "PE finish", "CP", "DEBUG", "HSP", "IPC"};
                                std::string line = "\nexceptions per emulated s:";
                                for (unsigned i = 0; i < 16; ++i)
                                    if (ex[i] != last_ex[i]) line += " " + std::string(kEx[i]) + " " + std::to_string(static_cast<long long>(static_cast<double>(ex[i] - last_ex[i]) / es));
                                line += "; interrupts raised per emulated s:";
                                for (unsigned i = 0; i < 15; ++i)
                                    if (pi[i] != last_pi[i]) line += " " + std::string(kPi[i]) + " " + std::to_string(static_cast<long long>(static_cast<double>(pi[i] - last_pi[i]) / es));
                                s->status += line;
                            }
                            last_ex = ex;
                            last_pi = pi;
                        }
                        {
                            const orca::gpu::PixelStats& st = sys->pixel_engine().stats();
                            char b[220];
                            std::snprintf(b, sizeof b, "\nPixel Engine statistics on the GPU: box %s, counters %s; %llu CPU reads before counting began (the values as armed)",
                                          st.counting_bbox() ? "counted" : (st.bbox_armed ? "armed, not read yet: not counted" : "off"),
                                          st.counting_quads() ? "counted" : (st.quads_armed ? "armed, not read yet: not counted" : "off"),
                                          static_cast<unsigned long long>(st.reads_before_counting));
                            s->status += b;
                        }
                        last_calls = calls; last_ns = ns; last_cycles = cyc;
                    }
                }
            }
#endif
            // nothing shown yet: say where the game waits (for a screenshot)
            // (or whenever the user asked for it by tapping the status line)
            if (s->emu.frame().number == 0U) {
                s->status += "\n" + s->emu.diagnostics();
            } else if (s->show_diagnostics.load()) {
                // once the game shows pictures, without the IOS and Wii Remote lines (four
                // lines on a Wii game that pushed the CPU profile off the screen)
                const std::string d = s->emu.diagnostics();
                std::size_t at = 0;
                std::string kept;
                bool skipping = false;
                while (at < d.size()) {
                    std::size_t end = d.find('\n', at);
                    if (end == std::string::npos) end = d.size();
                    const std::string line = d.substr(at, end - at);
                    // (also the device lines that matter for a game that does not boot:
                    // they pushed the GPU thread's profile off the screen)
                    static const char* const kSkip[] = {"IOS ", "Wii Remote", "VI beam", "irq ", "DSP CSR", "video mode word",
                                                        "GC pad", "SI: ", "events ", "GPU sync events"};
                    bool skip_line = false;
                    for (const char* k : kSkip) skip_line = skip_line || line.rfind(k, 0) == 0;
                    if (skip_line) skipping = true;
                    else if (!line.empty() && line[0] != ' ' && line[0] != '0' && line[0] != '[') skipping = false;
                    if (!skipping) { kept += line; kept += '\n'; }
                    at = end + 1;
                }
                if (!kept.empty()) kept.pop_back();
                s->status += "\n" + kept;
            }
            if (s->show_diagnostics.load()) {
                // thread CPU clocks, read here on the emulation thread
                s->app_time.ecpu = thread_cpu_ns(gettid());
                s->app_time.gcpu = thread_cpu_ns(s->gpu_tid.load());
                const Session::AppTime& n = s->app_time;
                Session::AppTime& m = s->app_mark;
                if (m.cycles != 0U && n.cycles > m.cycles) {
                    // time on a core per emulated second, before the profile so it stays on
                    // the screen: below the wall time, the thread waited or was not
                    // scheduled (another thread on its core); with the core clocks, it says
                    // whether a slow run is the code or the phone (heat, a busy core)
                    const double es = static_cast<double>(n.cycles - m.cycles) / hz;
                    const auto ms = [es](orca::u64 a, orca::u64 b) { return static_cast<double>(a - b) / 1e6 / es; };
                    char w[320];
                    std::snprintf(w, sizeof w,
                                  "\nms per emulated s: emulation thread wall %.0f, on a core %.0f, waiting for the GPU thread %.0f; GPU thread busy %.0f, on a core %.0f; Mali %.0f; fast cores now %s; audio gaps %llu",
                                  ms(n.wall, m.wall), ms(n.ecpu, m.ecpu), ms(n.gwait, m.gwait), ms(n.gthread, m.gthread), ms(n.gcpu, m.gcpu), ms(n.gpu, m.gpu),
                                  fast_core_clocks().c_str(), static_cast<unsigned long long>(s->audio_gaps.load()));
                    s->status += w;
                    s->status += "; performance hint " + s->perf_hint;
                }
                // the emulation thread's profile first: on a Wii game the screen ended
                // before it (RE0, where the CPU is what is slow)
                s->status += profile_report(*s);
                s->status += gpu_profile_report();
                if (m.cycles != 0U && n.cycles > m.cycles) {
                    const double es = static_cast<double>(n.cycles - m.cycles) / hz;
                    const auto ms = [es](orca::u64 a, orca::u64 b) { return static_cast<double>(a - b) / 1e6 / es; };
                    char w[240];
                    std::snprintf(w, sizeof w,
                                  "\nemulation thread wall ms per emulated s: %.0f = emulation %.0f + presentation %.0f (of it eglSwapBuffers %.0f) + pacing sleep %.0f; status report %.0f",
                                  ms(n.wall, m.wall), ms(n.frame, m.frame), ms(n.present, m.present), ms(n.swap, m.swap),
                                  ms(n.sleep, m.sleep), ms(n.status, m.status));
                    s->status += w;
#ifdef ORCA_HAVE_GLES
                    if (s->gpu_threaded) {
                        std::snprintf(w, sizeof w,
                                      "\nGPU thread ms per emulated s: busy %.0f (of it eglSwapBuffers %.0f); the CPU thread waited for it %.0f",
                                      ms(n.gthread, m.gthread), ms(n.gswap, m.gswap), ms(n.gwait, m.gwait));
                        s->status += w;
                    }
#endif
                    if (!s->gpu_timer) std::snprintf(w, sizeof w, "\nGPU (Mali) time: no GL_EXT_disjoint_timer_query");
                    else std::snprintf(w, sizeof w, "\nGPU (Mali) time per emulated s: %.0f ms (%.1f ms per presented frame, %llu frames timed)",
                                       ms(n.gpu, m.gpu),
                                       n.gpu_frames > m.gpu_frames ? static_cast<double>(n.gpu - m.gpu) / 1e6 / static_cast<double>(n.gpu_frames - m.gpu_frames) : 0.0,
                                       static_cast<unsigned long long>(n.gpu_frames - m.gpu_frames));
                    s->status += w;
                    std::snprintf(w, sizeof w, "\nemulation thread: %s; now on core %d", s->affinity.c_str(), sched_getcpu());
                    s->status += w;
                }
                m = n;
            }
        }
    }
}

std::string str(JNIEnv* env, jstring s) {
    if (s == nullptr) return {};
    const char* c = env->GetStringUTFChars(s, nullptr);
    std::string out(c);
    env->ReleaseStringUTFChars(s, c);
    return out;
}

Session* session(jlong h) { return reinterpret_cast<Session*>(h); }

} // namespace

extern "C" {

JNIEXPORT jlong JNICALL Java_org_orca_emu_NativeLib_create(JNIEnv* env, jclass, jstring nand_dir, jstring key_file,
                                                           jboolean jit, jint region, jboolean gles,
                                                           jstring dsp_rom, jstring dsp_coef) {
    orca::frontend::Settings s;
    s.jit = jit != JNI_FALSE;
    s.dsp_hle = true;
    s.nand_dir = str(env, nand_dir);
    s.wii_key_file = str(env, key_file);
    // the app's files directory (the NAND's parent) is one of OrcaIOSC's automatic key places
    if (const auto slash = s.nand_dir.find_last_of('/'); slash != std::string::npos) {
        s.key_dirs.push_back(s.nand_dir.substr(0, slash));
        s.memcard_dir = s.nand_dir.substr(0, slash) + "/GC"; // Dolphin's GC user folder
#ifdef ORCA_HAVE_GLES
        // linked specialized programs kept between sessions (the second time a game
        // runs, its shaders are ready in milliseconds instead of ~1.7 s each)
        const std::string cache = s.nand_dir.substr(0, slash) + "/ShaderCache";
        ::mkdir(cache.c_str(), 0700);
        orca::gpu::gles::Backend::set_default_shader_cache(cache);
#endif
    }
    s.dsp_irom_file = str(env, dsp_rom);
    s.dsp_coef_file = str(env, dsp_coef);
    switch (region) {
    case 1: s.new_nand.region = orca::ios::WiiRegion::Europe; s.new_nand.country = 110; break;
    case 2: s.new_nand.region = orca::ios::WiiRegion::Japan; s.new_nand.language = 0; s.new_nand.country = 1; break;
    case 3: s.new_nand.region = orca::ios::WiiRegion::Korea; s.new_nand.language = 9; s.new_nand.country = 136; break;
    default: break;
    }
    auto* session = new Session(std::move(s));
    session->want_gles = gles != JNI_FALSE;
    return reinterpret_cast<jlong>(session);
}

// OrcaIOSC key provision: imports the key file behind `fd` (the user's own
// console: 16-byte key, BootMii keys.bin or text key file) into `dir`/wii_keys.txt,
// where the emulator finds it by itself from then on. Returns "OK: <keys held>" or
// "ERROR: <reason>". The descriptor is closed.
JNIEXPORT jstring JNICALL Java_org_orca_emu_NativeLib_importKeys(JNIEnv* env, jclass, jstring dir, jint fd) {
    std::vector<orca::u8> data;
    if (fd >= 0) {
        orca::u8 buf[4096];
        for (;;) {
            const ssize_t n = ::read(fd, buf, sizeof buf);
            if (n <= 0) break;
            data.insert(data.end(), buf, buf + n);
            if (data.size() > (1U << 20)) break; // no key file is that large
        }
        ::close(fd);
    }
    std::string summary, error;
    const bool ok = data.size() <= (1U << 20) && orca::ios::import_key_provision(str(env, dir), data, 0, summary, error);
    orca::crypto::secure_zero(data.data(), data.size());
    if (!ok && error.empty()) error = "the file is too large to be a key file";
    return env->NewStringUTF((ok ? "OK: " + summary : "ERROR: " + error).c_str());
}

// The keys OrcaIOSC finds in `dir` ("common, Korean" or "none"; "ERROR: ..." if a file there is invalid).
JNIEXPORT jstring JNICALL Java_org_orca_emu_NativeLib_keyStatus(JNIEnv* env, jclass, jstring dir) {
    orca::disc::WiiKeys keys;
    std::string report, error;
    const std::string built_in = orca::ios::default_values_status();
    if (!orca::ios::load_default_key_provision({str(env, dir)}, keys, report, error)) return env->NewStringUTF(("ERROR: " + error).c_str());
    return env->NewStringUTF(("built-in " + built_in + ", imported " + orca::ios::describe_keys(keys)).c_str());
}

// Loads the disc behind `fd` (ownership passes to the core). Returns null or an error message.
JNIEXPORT jstring JNICALL Java_org_orca_emu_NativeLib_loadDisc(JNIEnv* env, jclass, jlong h, jint fd) {
    std::string error;
    auto disc = orca::disc::FdDisc::open(fd, error);
    if (!disc || !session(h)->emu.load_disc(std::move(disc), error)) return env->NewStringUTF(error.c_str());
    return nullptr;
}

JNIEXPORT jboolean JNICALL Java_org_orca_emu_NativeLib_isWii(JNIEnv*, jclass, jlong h) {
    return session(h)->emu.wii() ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT void JNICALL Java_org_orca_emu_NativeLib_setSurface(JNIEnv* env, jclass, jlong h, jobject surface) {
    Session* s = session(h);
    std::lock_guard<std::mutex> lock(s->window_mutex);
    if (s->window != nullptr) ANativeWindow_release(s->window);
    s->window = surface != nullptr ? ANativeWindow_fromSurface(env, surface) : nullptr;
}

JNIEXPORT void JNICALL Java_org_orca_emu_NativeLib_start(JNIEnv*, jclass, jlong h) {
    Session* s = session(h);
    if (s->running || !s->emu.loaded()) return;
    s->running = true;
    start_audio(*s);
    s->thread = std::thread(run, s);
}

JNIEXPORT void JNICALL Java_org_orca_emu_NativeLib_setPaused(JNIEnv*, jclass, jlong h, jboolean p) {
    session(h)->paused = p != JNI_FALSE;
}

JNIEXPORT void JNICALL Java_org_orca_emu_NativeLib_destroy(JNIEnv*, jclass, jlong h) {
    Session* s = session(h);
    s->running = false;
    if (s->thread.joinable()) s->thread.join();
    if (s->audio != nullptr) { AAudioStream_requestStop(s->audio); AAudioStream_close(s->audio); }
    {
        std::lock_guard<std::mutex> lock(s->window_mutex);
        if (s->window != nullptr) ANativeWindow_release(s->window);
        s->window = nullptr;
    }
    delete s;
}

JNIEXPORT void JNICALL Java_org_orca_emu_NativeLib_setPad(JNIEnv*, jclass, jlong h, jint port, jint buttons, jint sx,
                                                          jint sy, jint cx, jint cy, jint l, jint r) {
    Session* s = session(h);
    if (port < 0 || port > 3) return;
    std::lock_guard<std::mutex> lock(s->input_mutex);
    auto& p = s->pad[port];
    p.buttons = static_cast<orca::u16>(buttons);
    p.stick_x = static_cast<orca::u8>(sx);
    p.stick_y = static_cast<orca::u8>(sy);
    p.cstick_x = static_cast<orca::u8>(cx);
    p.cstick_y = static_cast<orca::u8>(cy);
    p.trigger_l = static_cast<orca::u8>(l);
    p.trigger_r = static_cast<orca::u8>(r);
    s->pad_used[port] = true;
}

// Wii Remote: core buttons (wiimote::button bits), pointer (-1..1, NaN = off screen),
// tilt as 10-bit accelerometer values, and an optional Nunchuk.
JNIEXPORT void JNICALL Java_org_orca_emu_NativeLib_setRemote(JNIEnv*, jclass, jlong h, jint index, jint buttons,
                                                             jfloat px, jfloat py, jint ax, jint ay, jint az,
                                                             jboolean nunchuk, jint nsx, jint nsy, jboolean c,
                                                             jboolean z) {
    Session* s = session(h);
    if (index < 0 || index > 3) return;
    std::lock_guard<std::mutex> lock(s->input_mutex);
    auto& r = s->remote[index];
    r.buttons = static_cast<orca::u16>(buttons);
    r.accel_x = static_cast<orca::u16>(ax);
    r.accel_y = static_cast<orca::u16>(ay);
    r.accel_z = static_cast<orca::u16>(az);
    r.points = (px == px && py == py) ? orca::wiimote::pointer_points(px, py) : std::array<orca::wiimote::CameraPoint, 4>{};
    if (nunchuk != JNI_FALSE) {
        orca::wiimote::NunchukState n;
        n.stick_x = static_cast<orca::u8>(nsx);
        n.stick_y = static_cast<orca::u8>(nsy);
        n.c = c != JNI_FALSE;
        n.z = z != JNI_FALSE;
        r.nunchuk = n;
    } else {
        r.nunchuk.reset();
    }
}

// Like pressing a button on a sleeping remote: it asks the console to connect.
JNIEXPORT void JNICALL Java_org_orca_emu_NativeLib_connectRemote(JNIEnv*, jclass, jlong h, jint index) {
    if (index >= 0 && index < 4) session(h)->connect_mask |= 1U << index;
}

JNIEXPORT void JNICALL Java_org_orca_emu_NativeLib_pressButton(JNIEnv*, jclass, jlong h, jboolean power) {
    session(h)->button = power != JNI_FALSE ? 2 : 1;
}

JNIEXPORT void JNICALL Java_org_orca_emu_NativeLib_setDiagnostics(JNIEnv*, jclass, jlong h, jboolean on) {
    session(h)->show_diagnostics.store(on == JNI_TRUE);
    prof_enable(on == JNI_TRUE);
}

JNIEXPORT jstring JNICALL Java_org_orca_emu_NativeLib_status(JNIEnv* env, jclass, jlong h) {
    Session* s = session(h);
    std::lock_guard<std::mutex> lock(s->status_mutex);
    return env->NewStringUTF(s->status.c_str());
}

JNIEXPORT jstring JNICALL Java_org_orca_emu_NativeLib_stopReason(JNIEnv* env, jclass, jlong h) {
    Session* s = session(h);
    std::lock_guard<std::mutex> lock(s->status_mutex);
    if (s->stop_reason.empty()) return nullptr;
    return env->NewStringUTF(s->stop_reason.c_str());
}

} // extern "C"
