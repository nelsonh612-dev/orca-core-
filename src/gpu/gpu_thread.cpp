// Orca Core — the GPU on its own host thread. See gpu_thread.hpp.
#include "orca/gpu/gpu_thread.hpp"

#include <chrono>
#include <cstring>

namespace orca::gpu {

GpuThread::GpuThread(std::function<void(std::span<const u8>)> fifo, std::function<void()> on_start, std::function<void()> on_stop)
    : fifo_(std::move(fifo)), on_start_(std::move(on_start)), on_stop_(std::move(on_stop)) {
    thread_ = std::thread([this] { loop(); });
}

GpuThread::~GpuThread() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        quit_ = true;
    }
    work_cv_.notify_all();
    if (thread_.joinable()) thread_.join();
}

void GpuThread::push_fifo(std::span<const u8> blocks, u64 cpu_epoch) {
    if (blocks.empty()) return;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (std::size_t at = 0; at + 32U <= blocks.size(); at += 32U) {
            Item it;
            std::memcpy(it.block.data(), blocks.data() + at, 32U);
            it.epoch = cpu_epoch;
            queue_.push_back(std::move(it));
        }
    }
    work_cv_.notify_one();
}

void GpuThread::post(std::function<void()> fn) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        Item it;
        it.fn = std::move(fn);
        queue_.push_back(std::move(it));
    }
    work_cv_.notify_one();
}

void GpuThread::call(const std::function<void()>& fn) {
    if (on_gpu_thread()) { fn(); return; }
    std::mutex m;
    std::condition_variable cv;
    bool done = false;
    post([&] {
        fn();
        std::lock_guard<std::mutex> lock(m);
        done = true;
        cv.notify_one();
    });
    std::unique_lock<std::mutex> lock(m);
    cv.wait(lock, [&] { return done; });
}

void GpuThread::wait_idle() {
    if (on_gpu_thread()) return;
    std::unique_lock<std::mutex> lock(mutex_);
    done_cv_.wait(lock, [&] { return queue_.empty() && !busy_; });
}

std::size_t GpuThread::queued() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return queue_.size();
}

void GpuThread::to_cpu(std::function<void()> fn) {
    std::lock_guard<std::mutex> lock(cpu_mutex_);
    to_cpu_.push_back(std::move(fn));
    cpu_pending_.store(true, std::memory_order_release);
}

void GpuThread::drain_to_cpu() {
    std::vector<std::function<void()>> fns;
    {
        std::lock_guard<std::mutex> lock(cpu_mutex_);
        fns.swap(to_cpu_);
        cpu_pending_.store(false, std::memory_order_release);
    }
    for (auto& f : fns) f();
}

void GpuThread::loop() {
    if (on_start_) on_start_();
    std::deque<Item> batch;
    for (;;) {
        {
            std::unique_lock<std::mutex> lock(mutex_);
            busy_ = false;
            if (queue_.empty()) done_cv_.notify_all();
            work_cv_.wait(lock, [&] { return quit_ || !queue_.empty(); });
            if (queue_.empty() && quit_) break;
            batch.swap(queue_);
            busy_ = true;
        }
        const auto t0 = std::chrono::steady_clock::now();
        u64 n = 0;
        for (Item& it : batch) {
            if (it.fn) it.fn();
            else { fifo_epoch_ = it.epoch; fifo_(it.block); ++n; }
        }
        batch.clear();
        blocks_.fetch_add(n, std::memory_order_relaxed);
        busy_ns_.fetch_add(static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count()),
                           std::memory_order_relaxed);
    }
    if (on_stop_) on_stop_();
    std::lock_guard<std::mutex> lock(mutex_);
    busy_ = false;
    done_cv_.notify_all();
}

} // namespace orca::gpu
