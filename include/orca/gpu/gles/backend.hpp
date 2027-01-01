// Orca Core — OpenGL ES 3.2 backend for the GPU (the renderer for phones).
//
// Division of work:
//  * The reference geometry stage of sw::Renderer (vertex transform, clipping, culling,
//    perspective divide, lines/points, z slope for z freeze) runs on the CPU and hands
//    screen-space triangles to this backend through sw::TriangleSink.
//  * The GPU rasterizes them: vertices are snapped to 1/16 pixel exactly like the software
//    rasterizer and shifted so that GL's pixel-centre sample is the software sample point
//    (p + 9/16).
//  * The fragment shader (gles/shaders.cpp) is a port of the software per-pixel stage driven
//    by the BP registers in uniforms (one program for every state: no shader compilation
//    while a game runs). The EFB colour and depth are two R32UI attachments holding the same
//    24-bit values as sw::Efb, read and written in the shader through
//    EXT_shader_framebuffer_fetch, so Z, blending, logic ops, dither and the EFB formats are
//    integer-exact. On tile-based GPUs (Mali, Adreno, PowerVR) the fetch reads the tile memory.
//  * Textures are decoded on the CPU to RGBA8 (all mip levels stacked in one RGBA8UI texture
//    per map, with the level sizes the hardware uses: (size - 1) >> level + 1) and sampled
//    with texelFetch using the software renderer's integer filtering.
//  * EFB copies and clears use the reference CPU code: the EFB is downloaded before and
//    uploaded after (slow; to be moved to the GPU).
//
//  * Attributes: the GPU only rasterizes (coverage). For every triangle the CPU writes the
//    software rasterizer's slope context and the (dfdx, dfdy, f0) of z, 1/w, both colours and
//    the 8 texture coordinates to a texture buffer; the fragment shader reads them with
//    gl_PrimitiveID and evaluates them in the same order with `precise` (no fused
//    multiply-add), including the 2x2-block texture coordinates for the LOD. On llvmpipe the
//    result is bit-identical to the software reference in every test scene (tests/test_gles.cpp).
//
// Known differences from the software reference:
//  * GLSL ES allows division and exp2 with a few ULP of error: GPUs that use them can differ
//    in the last bit of a texture coordinate or fog factor;
//  * fog with a zero denominator or a NaN factor follows IEEE float instead of stopping;
//  * with several scissor ranges (scissor offsets beyond the EFB) the attribute slopes of the
//    principal range are used for all of them;
//  * pixels exactly on a triangle edge follow the GPU's fill rule (identical on llvmpipe).
// Requires OpenGL ES 3.2 with GL_EXT_shader_framebuffer_fetch; init() reports otherwise.
#pragma once
#include "orca/gpu/gpu.hpp"
#include "orca/gpu/sw/efb_copy.hpp"
#include "orca/gpu/sw/renderer.hpp"

#include <array>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace orca::gpu::gles {

// An EGL context without a window (Mesa "surfaceless" platform), for tests and tools.
// On Android the app creates the context and makes it current before Backend::init.
class HeadlessContext {
public:
    HeadlessContext() = default;
    HeadlessContext(const HeadlessContext&) = delete;
    HeadlessContext& operator=(const HeadlessContext&) = delete;
    ~HeadlessContext();
    bool create(std::string& error);
    // current on the calling thread / on none (to hand the context to another thread)
    bool make_current();
    void release();
    std::string renderer_name() const;

private:
    void* display_{nullptr};
    void* context_{nullptr};
};

class Backend final : public sw::TriangleSink {
public:
    Backend();
    ~Backend() override;
    Backend(const Backend&) = delete;
    Backend& operator=(const Backend&) = delete;

    // Creates the GL objects; a GL ES 3.2 context must be current.
    bool init(std::string& error);

    void triangle(const sw::ScreenVertex& a, const sw::ScreenVertex& b, const sw::ScreenVertex& c) override;
    bool flush(const BpMemory& bp, const XfMemory& xf, const sw::TevState& tev, const sw::TexSource& tex,
               const sw::SlopeState& zslope, std::string& error) override;

    bool attach_stats(PixelStats* stats) override;
    bool sync_stats(bool bbox, std::string& error) override;
    bool peek_pixel(u32 x, u32 y, u32& color, u32& depth, std::string& error) override;
    std::string peek_report() const;
    // Diagnostics: host ns on the GPU thread in draws, XFB copies, texture copies, clears,
    // EFB peeks, EFB pokes, presentation, EFB upload/download/statistics (in that order).
    std::array<u64, 8> gl_time_ns() const;
    std::array<u64, 8> gl_calls() const; // how many times each of those ran
    // Draws with the ubershader: configuration drawn fewer times than the threshold,
    // its specialized program still building, its build failed (since init)
    std::array<u64, 3> ubershader_draws() const;
    // "" when no specialized build failed, else how many and the first error
    std::string specialization_failures();
    // Builds the specialized program for these BP registers (256 values) now, on this
    // thread: "" when it compiles and links, else the error. For tests.
    std::string check_specialized_build(const u32* regs);
    bool poke_pixel(u32 x, u32 y, bool depth, u32 value, std::string& error) override;

    // EFB transfer (24-bit colour and depth values, same layout as sw::Efb), of
    // the whole EFB or of one area.
    // `color` / `depth`: which planes to read back (an EFB copy needs one of them,
    // a copy that also clears needs both, since the clear is written back whole).
    void download(sw::Efb& efb, const sw::EfbRect& area = {0, 0, sw::kEfbWidth, sw::kEfbHeight}, bool color = true,
                  bool depth = true);
    // True once download() reads through the packed RGBA8 target (false: not
    // tried yet, or the implementation could not set it up: integer reads).
    bool packed_readback() const noexcept;
    void upload(const sw::Efb& efb, const sw::EfbRect& area = {0, 0, sw::kEfbWidth, sw::kEfbHeight});

    // Display (XFB) copy on the GPU: the same YUYV bytes sw::efb_copy writes
    // (integer shader, exact), read back asynchronously into a pixel pack buffer
    // instead of stalling on the EFB. read_xfb() waits for them and writes the
    // rows at dst + y * plan.stride; drop_xfb() discards them.
    bool encode_xfb(const sw::XfbPlan& plan, u32& handle, std::string& error);
    void read_xfb(u32 handle, u8* dst);
    bool xfb_ready(u32 handle); // read-back finished (read_xfb would not wait); unknown handle: true
    void drop_xfb(u32 handle);
    // Whole-value clear of the EFB area on the GPU (sw::clear_plan).
    bool clear_efb(const sw::CopyArea& area, const sw::ClearPlan& clear, std::string& error);
    u64 xfb_encodes() const noexcept { return xfb_encodes_; }
    // Texture copy on the GPU: the RAM bytes of sw::efb_copy (every format,
    // half scale, filter, gamma, YUV, depth), read back asynchronously like an
    // XFB copy: read_xfb() / drop_xfb() take its handle too.
    bool encode_texture_copy(const sw::TexCopyPlan& plan, u32& handle, std::string& error);
    u64 texture_copy_encodes() const noexcept { return texture_copy_encodes_; }
    // The rows of copy `handle` were registered in RAM when the bus write epoch
    // was `epoch`. A texture map whose texels lie inside such a texture copy,
    // with that RAM unchanged since, is decoded on the GPU from the copy
    // (Dolphin's texture cache uses EFB copies the same way) instead of reading
    // the copy back.
    void copy_placed(u32 handle, u64 epoch) noexcept;
    u64 textures_from_copies() const noexcept { return tex_from_copies_; }
    // why textures over a GPU copy came from RAM instead ("" when none did)
    std::string copy_texture_misses() const;

    // Specialized pixel shaders (Dolphin's specialized shaders next to its
    // ubershaders): after `threshold` draws with the same pipeline
    // configuration, a program with that configuration as constants is built
    // (in the background where KHR_parallel_shader_compile exists) and used
    // once ready; until then, and for -1, the ubershader draws. Default 8.
    void set_specialization(int threshold) noexcept;
    // The threshold of backends initialized from now on; `background` false
    // builds each program at once (its first use draws with it).
    static void set_default_specialization(int threshold, bool background = true) noexcept;
    // With `background`: build the programs on a thread of their own, in an EGL context
    // that shares objects with the current one (on by default; off = the driver's
    // KHR_parallel_shader_compile where it exists). True once such a thread runs.
    static void set_default_specialization_thread(bool on) noexcept;
    // Directory where linked specialized programs are kept (glGetProgramBinary), so a
    // configuration seen in an earlier session is ready in milliseconds instead of the
    // driver's compile (~1.7 s each on a Mali-G52). Empty: no cache. Files are keyed by
    // the program's source and the driver (GL_RENDERER, GL_VERSION).
    static void set_default_shader_cache(std::string dir) noexcept;
    // Compiler threads (one EGL context each, default 1) and the CPUs they may run on
    // (empty: any). Applies to backends initialized from now on.
    static void set_default_compile_threads(unsigned n, std::vector<int> cpus = {}) noexcept;
    u64 shader_cache_hits() const noexcept;
    u64 shader_cache_writes() const noexcept;
    bool specialization_thread() const noexcept;
    u64 specialization_compile_ns() const noexcept; // time the thread spent compiling
    u64 specialization_compiled() const noexcept;   // programs the thread finished
    unsigned compiler_threads() const noexcept; // compiler threads running
    std::size_t compiles_waiting();             // programs queued for them, not started yet
    // Attributes interpolated by the GPU (Dolphin's approach) instead of evaluated per
    // pixel from per-triangle slopes in the software rasterizer's operation order:
    // far less work per pixel, values can differ in the last bits (not bit-exact).
    // Applies to backends initialized from now on; off by default.
    static void set_default_fast_attributes(bool on) noexcept;
    // Hardware geometry (the low-end path): triangle primitives go to the GPU as the
    // game's decoded vertices; a vertex shader transforms and lights them, the GPU
    // clips, culls and interpolates (TriangleSink::hw_primitive). Not bit-exact; implies
    // fast attributes. Backends initialized from now on; off by default.
    static void set_default_hw_geometry(bool on) noexcept;
    // Texture copies also read back into RAM (default on). Off: they stay on the GPU
    // only, as Dolphin's default "store EFB copies to texture only" -- no read-back
    // stalls; the CPU and textures that do not match a copy see the old RAM. Display
    // copies are read back either way. Backends made after the call.
    static void set_default_copies_to_ram(bool on) noexcept;
    // Pixel Engine bounding box and counters counted on the GPU only after the CPU read
    // them once since they were armed (PixelStats::lazy). Off by default (exact).
    static void set_default_lazy_stats(bool on) noexcept;
    bool copies_to_ram() const noexcept;
    bool hw_geometry() const override;
    void hw_primitive(Primitive prim, std::span<const sw::InputVertex> v) override;
    bool fast_attributes() const noexcept;
    u64 specialized_draws() const noexcept;
    u64 specialized_builds() const noexcept;

    // Presentation from the GPU (Dolphin's Present shows the XFB texture): the
    // last encoded copies stay as YUYV textures. present_xfb() draws the field
    // whose rows are copy lines first_line + k * line_step (k < height) as RGBA
    // (the integer conversion of video::decode_xfb) into framebuffer `target`
    // (0 = the current window surface) at width x height; `flip` puts the
    // first row at the top (a window). xfb_on_gpu(): that copy is still there.
    // present_rgba() shows a frame decoded on the CPU the same way.
    bool xfb_on_gpu(u32 handle) const noexcept;
    bool present_xfb(u32 handle, u32 first_line, u32 line_step, u32 width, u32 height, u32 target, bool flip,
                     std::string& error);
    bool present_rgba(std::span<const u8> rgba, u32 width, u32 height, u32 target, bool flip, std::string& error);
    u64 presented() const noexcept { return presented_; }

    u64 draws() const noexcept { return draws_; }
    u64 hw_draws() const noexcept { return hw_draws_; } // draws whose geometry the GPU transformed
    u64 texture_uploads() const noexcept { return tex_uploads_; }
    // Texture binds that had to hash the texel bytes (their RAM pages were written since
    // the last check, or the texture is in TMEM).
    u64 texture_hashes() const noexcept { return tex_hashes_; }
    // Texture cache diagnostics: textures found by content instead of decoded again,
    // host time hashing texels / decoding + uploading, bytes uploaded.
    u64 texture_cache_hits() const noexcept { return tex_cache_hits_; }
    u64 texture_hash_ns() const noexcept { return tex_hash_ns_; }
    u64 texture_upload_ns() const noexcept { return tex_upload_ns_; }
    u64 texture_upload_bytes() const noexcept { return tex_upload_bytes_; }

private:
    static int default_spec_threshold_;
    static bool default_spec_background_;
    static bool default_spec_thread_;
    static std::string default_shader_cache_;
    static unsigned default_compile_threads_;
    static std::vector<int> default_compile_cpus_;
    static bool default_fast_attributes_;
    static bool default_hw_geometry_;
    static bool default_copies_to_ram_;
    static bool default_lazy_stats_;
    static constexpr std::size_t kHwWords = 33; // words per hardware-geometry vertex
    std::vector<u32> hw_verts_;
    u64 hw_count_{0};                           // vertices in hw_verts_
    void clear_batch();
    u64 xfb_encodes_{0}, presented_{0}, texture_copy_encodes_{0}, tex_from_copies_{0};
    struct Impl;
    std::unique_ptr<Impl> impl_;
    std::vector<std::array<sw::ScreenVertex, 3>> tris_;
    std::vector<float> verts_;
    std::vector<float> slopes_;
    u64 draws_{0};
    u64 hw_draws_{0};
    u64 tex_uploads_{0};
    u64 tex_hashes_{0};
    u64 tex_cache_hits_{0}, tex_hash_ns_{0}, tex_upload_ns_{0}, tex_upload_bytes_{0};
};

// The Gpu::GpuCopies that run on `backend` (which must outlive their use:
// Gpu::set_backend(nullptr, ...) reads pending copies back first).
inline Gpu::GpuCopies gpu_copies(Backend& backend) {
    Backend* b = &backend;
    return Gpu::GpuCopies{
        [b](const sw::XfbPlan& p, u32& h, std::string& e) { return b->encode_xfb(p, h, e); },
        [b](u32 h, u8* dst) { b->read_xfb(h, dst); },
        [b](u32 h) { b->drop_xfb(h); },
        [b](const sw::CopyArea& a, const sw::ClearPlan& c, std::string& e) { return b->clear_efb(a, c, e); },
        [b](const sw::TexCopyPlan& p, u32& h, std::string& e) { return b->encode_texture_copy(p, h, e); },
        [b](u32 h, u64 epoch) { b->copy_placed(h, epoch); },
        [b](u32 h) { return b->xfb_ready(h); },
        backend.copies_to_ram()};
}

} // namespace orca::gpu::gles
