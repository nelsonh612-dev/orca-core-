// Orca Core — the GPU on its own host thread (Dolphin's dual-core mode).
//
// The CPU thread keeps the Command Processor registers and copies each 32-byte FIFO
// block into this thread's queue; the GPU thread runs Gpu::feed (decoding, vertex
// transformation, the GPU backend and its OpenGL ES context) and anything posted
// to it (presentation), in queue order. What the GPU does to the CPU's side goes
// back through a mailbox that the CPU thread empties between its time slices, in
// order: PE tokens and draw-done interrupts, and the bookkeeping of RAM written by
// EFB copies (Bus write stamps, JIT code invalidation). Accesses that need the GPU
// to have caught up (EFB peeks and pokes, PE statistics) wait for it: call() runs a
// function on the GPU thread after everything queued before it.
// As in Dolphin's dual-core mode, the GPU may run behind the CPU by the commands in
// the queue; the frontend bounds that to about one emulated frame.
#pragma once
#include "orca/core/bits.hpp"

#include <array>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <span>
#include <thread>
#include <vector>

namespace orca::gpu {

class GpuThread {
public:
    // `fifo`: runs one FIFO block on the GPU thread. `on_start` / `on_stop` run on the
    // GPU thread first and last (an OpenGL ES context made current there, released).
    GpuThread(std::function<void(std::span<const u8>)> fifo, std::function<void()> on_start, std::function<void()> on_stop);
    ~GpuThread();
    GpuThread(const GpuThread&) = delete;
    GpuThread& operator=(const GpuThread&) = delete;

    // CPU thread: FIFO blocks (32 bytes each), in order. `cpu_epoch`: the bus write
    // epoch when the CPU handed them over (writes after it are after these commands).
    void push_fifo(std::span<const u8> blocks, u64 cpu_epoch = 0);
    // GPU thread: the cpu_epoch of the FIFO block running now.
    u64 fifo_epoch() const noexcept { return fifo_epoch_; }
    // Runs `fn` on the GPU thread after what is queued (no wait).
    void post(std::function<void()> fn);
    // Runs `fn` on the GPU thread after what is queued and waits for it (on the GPU
    // thread itself: runs it now).
    void call(const std::function<void()>& fn);
    bool on_gpu_thread() const noexcept { return std::this_thread::get_id() == thread_.get_id(); }
    // Waits until the queue is empty and nothing runs.
    void wait_idle();

    // GPU thread -> CPU thread, in order; the CPU thread runs them in drain_to_cpu().
    void to_cpu(std::function<void()> fn);
    bool cpu_pending() const noexcept { return cpu_pending_.load(std::memory_order_acquire); }
    void drain_to_cpu();

    // Diagnostics: host time the GPU thread spent working (ns), FIFO blocks run.
    u64 busy_ns() const noexcept { return busy_ns_.load(std::memory_order_relaxed); }
    u64 blocks() const noexcept { return blocks_.load(std::memory_order_relaxed); }
    std::size_t queued() const;

private:
    struct Item {
        std::array<u8, 32> block{};
        u64 epoch{0};
        std::function<void()> fn; // empty: a FIFO block
    };
    u64 fifo_epoch_{0}; // GPU thread only
    void loop();
    std::function<void(std::span<const u8>)> fifo_;
    std::function<void()> on_start_, on_stop_;
    mutable std::mutex mutex_;
    std::condition_variable work_cv_, done_cv_;
    std::deque<Item> queue_;
    bool busy_{false}, quit_{false};
    std::mutex cpu_mutex_;
    std::vector<std::function<void()>> to_cpu_;
    std::atomic<bool> cpu_pending_{false};
    std::atomic<u64> busy_ns_{0}, blocks_{0};
    std::thread thread_;
};

} // namespace orca::gpu
