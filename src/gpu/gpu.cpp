// Orca Core — GPU command execution. See gpu.hpp.
#include <cstring>
#include <array>
#include "orca/gpu/gpu.hpp"
#include "orca/core/host_timer.hpp"
#include "orca/gpu/gpu_thread.hpp"

#include <algorithm>
#include <cstdio>
#include <memory>
#include <vector>

namespace orca::gpu {

void Gpu::run_on_gpu(const std::function<void()>& fn) {
    ++sync_calls_;
    if (thread_ != nullptr) {
        const core::HostTimer t(sync_wait_ns_); // the CPU thread waits for the GPU thread here
        thread_->call(fn);
    } else {
        fn();
    }
}

void Gpu::post_on_gpu(std::function<void()> fn) {
    if (thread_ != nullptr) thread_->post(std::move(fn));
    else fn();
}

void Gpu::restamp(u32 handle, u64 epoch) {
    for (auto& r : gpu_xfbs_)
        if (r.handle == handle) { r.epoch = epoch; r.landing = false; }
    if (gpu_copies_.placed) gpu_copies_.placed(handle, epoch);
}

// A hash of the RAM rows of a copy (whatever they hold).
u64 Gpu::rows_hash(u32 dest, u32 stride, u32 row, u32 lines) {
    u64 h = 0x9E3779B97F4A7C15ULL;
    for (u32 y = 0; y < lines; ++y) {
        const u8* p = bus_.ram_pointer((dest + y * stride) & phys_mask_, row);
        if (p == nullptr) return ~0ULL - y;
        u32 i = 0;
        for (; i + 8U <= row; i += 8U) {
            u64 v;
            std::memcpy(&v, p + i, 8);
            h = (h ^ v) * 0x100000001B3ULL;
            h ^= h >> 29;
        }
        for (; i < row; ++i) h = (h ^ p[i]) * 0x100000001B3ULL;
    }
    return h;
}

void Gpu::poll_readbacks(bool all) {
    // more than a few frames of copies behind: wait for the oldest (bounded memory)
    while (!pending_rows_.empty()) {
        PendingRows& r = pending_rows_.front();
        if (!all && pending_rows_.size() <= 32U && gpu_copies_.ready_xfb && !gpu_copies_.ready_xfb(r.handle)) break;
        auto f = std::move(r.complete);
        pending_rows_.pop_front();
        f();
    }
}

// Before the GPU tells the CPU it got this far (draw done, token): the copies sent
// before it are in RAM, as on the console (one wait per signal, ~once per frame,
// instead of one per copy).
void Gpu::land_readbacks_before_signal() {
    // no waiting: the read-backs that are done land now, the others later and only into
    // RAM that was not written since their copy (see defer_rows)
    if (pending_rows_.empty()) return;
    ++readbacks_landed_at_signal_;
    poll_readbacks(false);
}

bool Gpu::feed(std::span<const u8> bytes) {
    if (failed()) return false;
    if (!pending_rows_.empty()) poll_readbacks(false);
    pending_.insert(pending_.end(), bytes.begin(), bytes.end());
    batch_start_ = cycles_;
    const ParseResult r = parse_commands(pending_, *this, false);
    pending_.erase(pending_.begin(), pending_.begin() + static_cast<std::ptrdiff_t>(r.consumed));
    if (r.error) {
        error_ = "GPU: " + r.message;
        failed_.store(true, std::memory_order_release);
        return false;
    }
    return true;
}

void Gpu::set_gpu_copies(GpuCopies copies) {
    // ranges encoded by the previous ones are read back while those still exist
    poll_readbacks(true);
    bus_.materialize_all();
    *gpu_copies_alive_ = false;
    gpu_copies_alive_ = std::make_shared<bool>(true);
    gpu_copies_ = std::move(copies);
    gpu_xfbs_ = {};
}

namespace {
// Owns one encoded XFB until it is read back; dropped unread (a newer copy
// replaced the range) it releases the GPU buffer.
struct PendingXfb {
    std::function<void(u32, u8*)> read;
    std::function<void(u32)> drop;
    std::shared_ptr<bool> alive;
    u32 handle{0};
    bool done{false};
    PendingXfb() = default;
    PendingXfb(const PendingXfb&) = delete;
    PendingXfb& operator=(const PendingXfb&) = delete;
    ~PendingXfb() {
        if (!done) drop(handle); // drop checks `alive` where the backend lives
    }
};
} // namespace

// The rows of a copy encoded on the GPU (`handle`) become a deferred range of
// the bus, read back from the GPU when something touches them.
bool Gpu::defer_rows(u32 handle, u32 dest, u32 stride, u32 row, u32 lines, std::string& error) {
    auto p = std::make_shared<PendingXfb>();
    p->read = gpu_copies_.read_xfb;
    p->alive = gpu_copies_alive_;
    p->handle = handle;
    const u64 span = static_cast<u64>(lines - 1U) * stride + row;
    const bool dense = stride == row;
    if (thread_ != nullptr) {
        // With a GPU thread the rows go to RAM once their read-back (started by the
        // backend into a pixel pack buffer) is done: poll_readbacks checks at each FIFO
        // block, in order. Reading at once made the GPU thread wait for the GPU at every
        // copy (RE0: 150 copies/s, 6-8 s of waiting per emulated second); keeping them on
        // the GPU until the CPU touched them made the CPU thread wait instead.
        p->drop = [alive = gpu_copies_alive_, drop = gpu_copies_.drop_xfb](u32 h) { if (*alive) drop(h); };
        GpuThread* gt = thread_;
        const u64 before = rows_hash(dest, stride, row, lines); // RAM under the copy as it was
        auto complete = [this, gt, p, handle, dest, stride, row, lines, span, before] {
            std::vector<u8> bytes(static_cast<std::size_t>(span));
            if (p->done || !*p->alive) return;
            // Written only into RAM nobody wrote since the copy: the game may reuse the
            // buffer after "draw done" (RE GC loaded event/eg00.emg there), and a late
            // read-back then broke its heap. That used to be avoided by waiting for every
            // read-back before draw done, which made the GPU thread wait for the whole frame
            // on the Mali each time (RE GC's hall 2-2.7 s per emulated second, RE0's title
            // 11.7 s). The fields are shown from the copy on the GPU anyway.
            // (by content: the page stamps also move with the previous read-back's own
            // writes, which land after the CPU has sent the next copy)
            if (rows_hash(dest, stride, row, lines) != before) {
                ++readbacks_skipped_;
                p->done = true;
                if (p->drop) p->drop(p->handle);
                return;
            }
            p->done = true;
            {
                const core::HostTimer t(copy_ns_.readback);
                p->read(p->handle, bytes.data());
            }
            for (u32 y = 0; y < lines; ++y) {
                const u32 addr = (dest + y * stride) & phys_mask_;
                (void)bus_.dma_write(addr, std::span<const u8>(bytes).subspan(static_cast<std::size_t>(y) * stride, row));
            }
            // the CPU thread stamps these writes (posted by the bus); then the copy's
            // records take that epoch, so that the copy is still recognised on the GPU.
            // Until then the record is "landing": a field shown in between is still
            // this copy (before, about half the fields of a 60 fps game fell back to
            // decoding RAM on the CPU here)
            for (auto& r : gpu_xfbs_)
                if (r.handle == handle) r.landing = true;
            gt->to_cpu([this, gt, handle] {
                const u64 e = bus_.take_write_epoch(); // on the CPU thread
                gt->post([this, handle, e] { restamp(handle, e); });
            });
        };
        pending_rows_.push_back(PendingRows{handle, std::move(complete)});
        if (!gpu_copies_.ready_xfb) poll_readbacks(true); // no way to ask: as before
        return true;
    }
    p->drop = [alive = gpu_copies_alive_, drop = gpu_copies_.drop_xfb](u32 h) { if (*alive) drop(h); };
    auto fill = [p, this](u8* dst) {
        if (p->done || !*p->alive) return;
        p->done = true;
        const core::HostTimer t(copy_ns_.readback);
        p->read(p->handle, dst);
    };
    if (bus_.set_lazy(dest, static_cast<u32>(span), fill, dense)) return true;
    // not inside one RAM region: the rows go through the bus now
    std::vector<u8> bytes(static_cast<std::size_t>(span));
    fill(bytes.data());
    for (u32 y = 0; y < lines; ++y) {
        const u32 addr = (dest + y * stride) & phys_mask_;
        const auto rowspan = std::span<const u8>(bytes).subspan(static_cast<std::size_t>(y) * stride, row);
        if (bus_.dma_write(addr, rowspan) != mem::BusStatus::Ok) {
            char b[96];
            std::snprintf(b, sizeof b, "EFB copy writes %u bytes at %08X outside RAM", row, addr);
            error = b;
            return false;
        }
    }
    return true;
}

// The copy on the GPU backend, when it can do all of it: `done` false means the
// CPU path must run (nothing was changed). Display copies, and texture copies
// when GpuCopies has an encoder for them.
bool Gpu::gpu_copy(u32 trigger, std::string& error, bool& done) {
    done = false;
    sw::CopyArea area;
    if (!sw::copy_area(bp_, area, error)) return false;
    if (area.ignored) { // outside the EFB: no copy and no clear (sw::efb_copy does nothing either)
        ++paths_.ignored;
        last_copy_ = sw::CopyResult{};
        last_copy_.ignored = true;
        done = true;
        return true;
    }
    if ((trigger & 0x4000U) == 0U && !gpu_copies_.encode_texture) { ++paths_.no_encoder; return true; }
    const bool clears = (trigger & 0x800U) != 0U;
    const sw::ClearPlan cp = clears ? sw::clear_plan(bp_, area) : sw::ClearPlan{};
    auto fallback = [&](std::string why) {
        ++cpu_fallback_copies_;
        last_fallback_ = std::move(why);
        return true;
    };
    sw::CopyResult res;
    const bool xfb = (trigger & 0x4000U) != 0U;
    if ((bp_.reg(bp::EFB_STRIDE) << 5) != 0U) {
        sw::XfbPlan xp;
        sw::TexCopyPlan tp;
        u32 dest = 0, stride = 0, row = 0, lines = 0;
        if (xfb) {
            if (!sw::xfb_plan(trigger, bp_, area, phys_mask_, xp, error)) return false;
            dest = xp.dest; stride = xp.stride; row = xp.width * 2U; lines = xp.lines;
        } else {
            if (!sw::texture_copy_plan(trigger, bp_, area, phys_mask_, tp, error)) return false;
            dest = tp.dest; stride = tp.stride; row = tp.row_bytes(); lines = tp.blocks_y;
        }
        if (lines == 0U || row == 0U) return fallback("empty copy");
        const u64 span = static_cast<u64>(lines - 1U) * stride + row;
        if (stride < row || static_cast<u64>(dest) + span > static_cast<u64>(phys_mask_) + 1U)
            return fallback("copy rows that overlap or wrap around RAM");
        u32 handle = 0;
        std::string why;
        {
            const core::HostTimer t(copy_ns_.encode);
            const bool ok = xfb ? gpu_copies_.encode_xfb(xp, handle, why) : gpu_copies_.encode_texture(tp, handle, why);
            if (!ok) return fallback(why);
        }
        // display copies always reach RAM (the VI shows RAM when no copy fits: green with
        // nothing there); texture copies only with to_ram (their read-backs, waited for
        // before draw done, held up the whole frame on the Mali)
        if ((xfb || gpu_copies_.to_ram) && !defer_rows(handle, dest, stride, row, lines, error)) return false;
        if (!xfb && !gpu_copies_.to_ram) {
            // Dolphin's "EFB copies to texture only" (TextureCacheBase::UninitializeEFBMemory):
            // the copy's rows in RAM become zeros, so a later look at them tells whether the
            // CPU wrote there (then RAM holds the texture) or not (the copy on the GPU is it)
            static const std::array<u8, 4096> zeros{};
            for (u32 y = 0; y < lines; ++y) {
                for (u32 x = 0; x < row; x += static_cast<u32>(zeros.size())) {
                    const u32 n = std::min<u32>(row - x, static_cast<u32>(zeros.size()));
                    (void)bus_.dma_write(dest + y * stride + x, std::span<const u8>(zeros.data(), n));
                }
            }
        }
        ++(xfb ? paths_.gpu_display : paths_.gpu_texture);
        // the bus's epoch belongs to the CPU thread: with a GPU thread, the epoch the CPU
        // handed this FIFO block over at (its writes before it are before this copy), so
        // the copy is usable on the GPU at once -- a texture drawn right after its copy
        // (RE0: ~120 copies/s, none used from the GPU, each read back, hashed, decoded
        // and uploaded again); restamp moves it past the read-back's own writes
        const u64 epoch_now = thread_ != nullptr ? thread_->fifo_epoch() : bus_.take_write_epoch();
        if (gpu_copies_.placed) gpu_copies_.placed(handle, epoch_now);
        res.copied = true;
        res.xfb = xfb;
        res.address = dest;
        res.stride = stride;
        if (xfb) {
            gpu_xfbs_[gpu_xfb_next_] = GpuXfbRecord{dest, stride, xp.width, lines, handle, epoch_now};
            gpu_xfb_next_ = (gpu_xfb_next_ + 1U) % gpu_xfbs_.size();
            res.width = xp.width;
            res.height = lines;
            ++gpu_xfb_copies_;
        } else {
            res.width = tp.blocks_x << tp.block_w_log;
            res.height = tp.blocks_y << tp.block_h_log;
            ++gpu_texture_copies_;
        }
        res.bytes = row * lines;
    }
    if (clears) {
        std::string why;
        if (!gpu_copies_.clear(area, cp, why)) {
            error = "GPU EFB clear after a copy failed: " + why;
            return false;
        }
        res.cleared = true;
    }
    if ((bp_.reg(bp::EFB_STRIDE) << 5) == 0U) ++paths_.no_destination;
    last_copy_ = res;
    done = true;
    return true;
}

Gpu::GpuField Gpu::gpu_field(u32 address, u32 width, u32 height, u32 stride) const {
    GpuField f;
    if (width == 0U || height == 0U || !gpu_copies_.encode_xfb) return f;
    // newest first; why = the furthest test a record got to (for the report)
    int why = 0;
    const auto miss = [&](int reason) { if (why < reason) why = reason; };
    for (std::size_t k = 0; k < gpu_xfbs_.size(); ++k) {
        const GpuXfbRecord& r = gpu_xfbs_[(gpu_xfb_next_ + gpu_xfbs_.size() - 1U - k) % gpu_xfbs_.size()];
        if (r.handle == 0U || r.stride == 0U || address < r.dest) continue;
        if (k == 0U) field_miss_last_ = {address, width, height, stride, r.dest, r.width, r.stride, r.lines};
        if (width > r.width) { miss(1); continue; }
        const u32 off = address - r.dest;
        if (off % r.stride != 0U || stride % r.stride != 0U || stride == 0U) { miss(2); continue; }
        const u32 first = off / r.stride, step = stride / r.stride;
        if (first + static_cast<u64>(step) * (height - 1U) >= r.lines) { miss(3); continue; }
        const u64 span = static_cast<u64>(r.lines - 1U) * r.stride + r.width * 2U;
        // The pages wholly inside the copy: a page it only shares at either end can
        // hold other data the game writes every frame (libogc puts the XFB next to
        // its other allocations; devkitPro's neheGX lessons 6-11 then showed half of
        // their fields from RAM). A game that draws into its XFB with the CPU (a movie)
        // writes the pages in between too.
        u32 lo = r.dest, len = static_cast<u32>(span);
        const u32 inner_lo = (r.dest + 0xFFFU) & ~0xFFFU, inner_hi = static_cast<u32>((r.dest + span) & ~0xFFFULL);
        if (inner_hi > inner_lo) { lo = inner_lo; len = inner_hi - inner_lo; }
        if (!r.landing && !bus_.unchanged_since(lo, len, r.epoch)) { miss(4); continue; }
        f.valid = true;
        f.handle = r.handle;
        f.first_line = first;
        f.line_step = step;
        return f;
    }
    ++field_miss_[static_cast<std::size_t>(why)];
    return f;
}

std::string Gpu::field_misses() const {
    const auto& m = field_miss_;
    if (m[0] + m[1] + m[2] + m[3] + m[4] == 0U) return "";
    const auto& l = field_miss_last_;
    char b[260];
    std::snprintf(b, sizeof b,
                  "fields from RAM: %llu no copy there, %llu wider, %llu rows apart, %llu taller, %llu changed (last: VI %08X %ux%u stride %u; copy %08X width %u stride %u lines %u)",
                  static_cast<unsigned long long>(m[0]), static_cast<unsigned long long>(m[1]), static_cast<unsigned long long>(m[2]),
                  static_cast<unsigned long long>(m[3]), static_cast<unsigned long long>(m[4]), l[0], l[1], l[2], l[3], l[4], l[5], l[6], l[7]);
    return b;
}

bool Gpu::on_cp(u8 reg, u32 value, std::string& error) {
    cycles_ += 12;
    return cp_.load(reg, value, error);
}

bool Gpu::on_xf(u16 address, std::span<const u8> words_be, std::string& error) {
    cycles_ += 18U + 6U * (words_be.size() / 4U);
    // a batch reads the viewport when it is drawn (the rest of XF is applied per vertex);
    // a hardware-geometry batch reads all of XF then
    if (renderer_.pending() && (hw_pending_ || (address < xf::VIEWPORT + 6U && address + words_be.size() / 4U > xf::VIEWPORT)) &&
        !flush_draws(error))
        return false;
    return xf_.load(address, words_be, error);
}

bool Gpu::on_indexed_xf(u8 array, u16 index, u16 address, u8 size, std::string& error) {
    cycles_ += 6;
    std::vector<u8> words(static_cast<std::size_t>(size) * 4U);
    const u32 src = (cp_.array_base[array] + cp_.array_stride[array] * index) & phys_mask_;
    if (bus_.dma_read(src, words) != mem::BusStatus::Ok) {
        char b[96];
        std::snprintf(b, sizeof b, "indexed XF load reads %u bytes at %08X outside RAM", size * 4U, src);
        error = b;
        return false;
    }
    if (renderer_.pending() && (hw_pending_ || (address < xf::VIEWPORT + 6U && address + size > xf::VIEWPORT)) && !flush_draws(error))
        return false;
    return xf_.load(address, words, error);
}

bool Gpu::on_bp(u8 reg, u32 value, std::string& error) {
    cycles_ += 12;
    if (renderer_.pending()) {
        // the pending batch is drawn with the state it was sent with: before a register
        // changes, or before a write that does something (copy, token, TMEM load, ...)
        const u32 mask = bp_.reg(bp::BP_MASK);
        const u32 next = ((bp_.reg(reg) & ~mask) | (value & mask)) & 0xFFFFFFU;
        bool action = false;
        switch (reg) {
        case bp::SET_DRAW_DONE: case bp::CLEAR_BBOX1: case bp::CLEAR_BBOX2: case bp::CLEAR_PIXEL_PERF:
        case bp::PE_TOKEN: case bp::PE_TOKEN_INT: case bp::TRIGGER_EFB_COPY: case bp::LOAD_TLUT1: case bp::PRELOAD_MODE:
        case bp::TEX_INVALIDATE: // the game changed texture memory
            action = true;
            break;
        default: break;
        }
        if (reg != bp::BP_MASK && (action || next != bp_.reg(reg)) && !flush_draws(error)) return false;
    }
    const u32 v = bp_.load(reg, value);
    const u64 into = cycles_ - batch_start_;
    char b[96];
    switch (reg) {
    case bp::SET_DRAW_DONE:
        // Dolphin: only 0x02 in the low byte signals finish; other values are ignored (warning)
        if ((v & 0xFFU) != 0x02U) { ++ignored_draw_done_; return true; }
        // the game takes "draw done" as "the copies before it are in RAM": it may then
        // reuse their buffers (or read a file into them); a read-back landing after
        // that overwrote newer data (RE GC stopped with a broken heap in event/eg00.emg)
        if (thread_ != nullptr) { land_readbacks_before_signal(); thread_->to_cpu([this] { pe_.set_finish(0); }); }
        else pe_.set_finish(into);
        return true;
    case bp::CLEAR_BBOX1: case bp::CLEAR_BBOX2: {
        if (!sync_stats_before_cpu_write(true, error)) return false;
        PixelStats& s = pe_.stats();
        s.set_bbox_bp(reg == bp::CLEAR_BBOX2, v);
        s.bbox_armed = true;
        ++s.epoch;
        return true;
    }
    case bp::CLEAR_PIXEL_PERF: {
        if (!sync_stats_before_cpu_write(false, error)) return false;
        PixelStats& s = pe_.stats();
        s.quads = {};
        s.quads_armed = true;
        ++s.epoch;
        return true;
    }
    case bp::PE_TOKEN: case bp::PE_TOKEN_INT: {
        const u16 token = static_cast<u16>(v & 0xFFFFU);
        const bool irq = reg == bp::PE_TOKEN_INT;
        if (thread_ != nullptr) { land_readbacks_before_signal(); thread_->to_cpu([this, token, irq] { pe_.set_token(token, irq, 0); }); }
        else pe_.set_token(token, irq, into);
        return true;
    }
    case bp::TRIGGER_EFB_COPY: {
        if (renderer_.sink() == nullptr) ++paths_.software;
        else if (!gpu_copies_.encode_xfb) ++paths_.no_gpu_copies;
        if (gpu_copies_.encode_xfb && renderer_.sink() != nullptr) {
            bool done = false;
            if (!gpu_copy(v, error, done)) return false;
            if (done) {
                ++copies_;
                return true;
            }
            ++paths_.cpu_with_gpu;
        }
        sw::CopyResult res;
        const sw::EfbRect area = sw::copy_source_area(bp_);
        if (renderer_.sink() != nullptr && download_) {
            // only the plane the copy reads, unless it also clears: the cleared
            // area goes back to the backend whole (colour and depth)
            const bool clears = (v & 0x800U) != 0U;
            const u32 fmt = bp_.reg(bp::ZCOMPARE) & 7U;
            const bool depth_copy = fmt == 3U;
            const bool all = clears || (fmt != 0U && fmt != 3U && fmt != 1U);
            const core::HostTimer t(copy_ns_.readback);
            download_(renderer_.efb(), area, all || !depth_copy, all || depth_copy);
        }
        {
            const core::HostTimer t(copy_ns_.encode);
            if (!sw::efb_copy(v, bp_, renderer_.efb(), bus_, phys_mask_, res, error)) return false;
        }
        if (res.cleared && renderer_.sink() != nullptr && upload_) {
            const core::HostTimer t(copy_ns_.upload);
            upload_(renderer_.efb(), area);
        }
        last_copy_ = res;
        ++copies_;
        return true;
    }
    case bp::LOAD_TLUT1: {
        const u32 dst = (v & 0x3FFU) << 9, len = ((v >> 10) & 0x7FFU) * 32U;
        u32 src = bp_.reg(bp::LOAD_TLUT0) << 5;
        if (phys_mask_ == 0x03FFFFFFU) src &= 0x01FFFFFFU;
        if (bus_.dma_read(src, std::span<u8>(tmem_).subspan(dst, len)) != mem::BusStatus::Ok) {
            std::snprintf(b, sizeof b, "TLUT load of %u bytes from %08X is outside RAM", len, src);
            error = b;
            return false;
        }
        return true;
    }
    case bp::PRELOAD_MODE: {
        if (v == 0U) return true; // GX_TexModeSync
        constexpr u32 kLine = 32U, kTmem = 1U << 20;
        const u32 src = (bp_.reg(bp::PRELOAD_ADDR) << 5) & phys_mask_;
        u32 even = bp_.reg(bp::PRELOAD_TMEM_EVEN) * kLine;
        const u32 count = v & 0x7FFFU, type = (v >> 15) & 3U;
        auto fail = [&](u32 at, u32 len) {
            std::snprintf(b, sizeof b, "TMEM preload reads %u bytes at %08X outside RAM", len, at);
            error = b;
            return false;
        };
        if (type != 3U) {
            if (even >= kTmem) return true;
            const u32 len = std::min(count * kLine, kTmem - even);
            if (bus_.dma_read(src, std::span<u8>(tmem_).subspan(even, len)) != mem::BusStatus::Ok) return fail(src, len);
            return true;
        }
        // RGBA8: AR lines to the even bank, GB lines to the odd bank, alternating in RAM
        u32 odd = bp_.reg(bp::PRELOAD_TMEM_ODD) * kLine, read = 0;
        for (u32 i = 0; i < count; ++i) {
            if (even + kLine > kTmem || odd + kLine > kTmem) break;
            if (bus_.dma_read(src + read, std::span<u8>(tmem_).subspan(even, kLine)) != mem::BusStatus::Ok) return fail(src + read, kLine);
            if (bus_.dma_read(src + read + kLine, std::span<u8>(tmem_).subspan(odd, kLine)) != mem::BusStatus::Ok) return fail(src + read + kLine, kLine);
            even += kLine;
            odd += kLine;
            read += 2U * kLine;
        }
        return true;
    }
    case 0xE0: case 0xE2: case 0xE4: case 0xE6: case 0xE1: case 0xE3: case 0xE5: case 0xE7: {
        const unsigned num = (reg >> 1) & 3U;
        auto& dst = ((v >> 23) & 1U) != 0U ? tev_.konst[num] : tev_.reg[num];
        auto s11 = [](u32 x) { return static_cast<s16>(static_cast<s32>((x & 0x7FFU) ^ 0x400U) - 0x400); };
        if ((reg & 1U) == 0U) { dst[0] = s11(v); dst[3] = s11(v >> 12); }       // RA: red bits 0-10, alpha 12-22
        else { dst[2] = s11(v); dst[1] = s11(v >> 12); }                          // BG: blue bits 0-10, green 12-22
        return true;
    }
    default: return true;
    }
}

bool Gpu::on_primitive(Primitive prim, u8 vat, u16 count, u32 vertex_size, std::span<const u8> data,
                       std::string& error) {
    cycles_ += static_cast<u64>(count) * 12U + 6U;
    sw::TriangleSink* sink = renderer_.sink();
    const bool tri = prim == Primitive::Quads || prim == Primitive::Quads2 || prim == Primitive::Triangles ||
                     prim == Primitive::TriangleStrip || prim == Primitive::TriangleFan;
    // z freeze needs the z slope of the last unfrozen triangle, which only the software
    // geometry stage computes: once a game freezes z, its triangles stay on that path
    // (the first frozen draw may use a stale slope)
    if (tri && ((bp_.reg(bp::GENMODE) >> 19) & 1U) != 0U) zfreeze_seen_ = true;
    const bool hw = sink != nullptr && tri && !zfreeze_seen_ && sink->hw_geometry();
    // a batch is all hardware primitives or all software-transformed ones
    if (renderer_.pending() && hw != hw_pending_ && !flush_draws(error)) return false;
    hw_pending_ = hw;
    if (hw) {
        std::vector<sw::InputVertex>& in = prim_inputs_;
        in.clear();
        in.reserve(count);
        for (u32 i = 0; i < count; ++i) {
            sw::InputVertex v;
            if (!decoder_.decode(cp_, xf_, bus_, phys_mask_, vat, data.subspan(static_cast<std::size_t>(i) * vertex_size, vertex_size), v, error))
                return false;
            if (!v.skip) in.push_back(v);
        }
        sink->hw_primitive(prim, in);
        renderer_.mark_pending(bp_, xf_, tev_, sw::TexSource{&bus_, phys_mask_, tmem_, thread_ != nullptr ? thread_->fifo_epoch() : bus_.take_write_epoch()});
        return true;
    }
    sw::TexScale scale{};
    for (unsigned i = 0; i < 8; ++i)
        scale[i] = {static_cast<float>((bp_.reg(static_cast<u8>(bp::SU_SSIZE + 2U * i)) & 0xFFFFU) + 1U),
                    static_cast<float>((bp_.reg(static_cast<u8>(bp::SU_TSIZE + 2U * i)) & 0xFFFFU) + 1U)};
    std::vector<sw::OutputVertex>& out = prim_vertices_; // kept between primitives: no allocation per draw
    out.clear();
    out.reserve(count);
    for (u32 i = 0; i < count; ++i) {
        sw::InputVertex in;
        if (!decoder_.decode(cp_, xf_, bus_, phys_mask_, vat, data.subspan(static_cast<std::size_t>(i) * vertex_size, vertex_size), in, error))
            return false;
        // an indexed position of 0xFF / 0xFFFF drops the vertex: the primitive is assembled from
        // the remaining ones (VertexLoader.cpp SkipVertex / RunVertices)
        if (in.skip) continue;
        out.emplace_back();
        sw::transform_vertex(xf_, in, scale, out.back());
    }
    const sw::TexSource src{&bus_, phys_mask_, tmem_, thread_ != nullptr ? thread_->fifo_epoch() : bus_.take_write_epoch()};
    return renderer_.draw(prim, out, bp_, xf_, tev_, src, error);
}

bool Gpu::on_display_list(u32 address, u32 size, std::string& error) {
    cycles_ += 6;
    std::vector<u8> list(size);
    if (bus_.dma_read(address & phys_mask_, list) != mem::BusStatus::Ok) {
        char b[96];
        std::snprintf(b, sizeof b, "display list of %u bytes at %08X is outside RAM", size, address);
        error = b;
        return false;
    }
    const ParseResult r = parse_commands(list, *this, true);
    if (r.error) { error = r.message; return false; }
    if (r.consumed != size) {
        char b[96];
        std::snprintf(b, sizeof b, "display list at %08X ends inside a command (%u of %u bytes used)", address,
                      r.consumed, size);
        error = b;
        return false;
    }
    return true;
}

} // namespace orca::gpu
