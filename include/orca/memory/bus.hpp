// Orca Core — physical memory bus.
//
// The bus models the *physical* address space seen after PowerPC address
// translation. It owns RAM regions, routes MMIO accesses to devices, offers
// side-effect-free mapping probes, DMA block transfers, write observers and
// code-page tracking used to invalidate translated (JIT) code.
//
// All multi-byte accessors use big-endian byte order, matching the
// GameCube/Wii memory system.
#pragma once
#include "orca/core/bits.hpp"

#include <cstddef>
#include <functional>
#include <thread>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace orca::mem {

enum class BusStatus : u8 {
    Ok,
    Unmapped,      // no region covers (part of) the access
    DeviceError,   // an MMIO device rejected the access
    CrossesRegion, // MMIO accesses must stay inside one device region
};

enum class AccessSource : u8 { Cpu, Dma };

// Interface for memory-mapped devices. Offsets are relative to the start of
// the device's mapped window. `size` is 1, 2, 4 or 8 bytes. Values are passed
// as host integers already assembled in big-endian significance order.
class MmioDevice {
public:
    virtual ~MmioDevice() = default;
    virtual bool mmio_read(u32 offset, unsigned size, u64& value) = 0;
    virtual bool mmio_write(u32 offset, unsigned size, u64 value) = 0;
    virtual const char* mmio_name() const noexcept = 0;
    // Optional explanation of the last rejected access (shown in CPU stop reasons).
    virtual std::string mmio_error() const { return {}; }
};

struct WriteEvent {
    u32 address;
    u32 size;
    AccessSource source;
};

// Frees a RAM block: munmap for a shared memory mapping, delete[] otherwise.
struct RamFree {
    std::size_t size{0};
    bool mapped{false};
    void operator()(u8* p) const noexcept;
};

class Bus {
public:
    static constexpr u32 kPageShift = 12U; // 4 KiB tracking granularity
    static constexpr u32 kPageSize = 1U << kPageShift;
    static constexpr u32 kPageCount = 1U << (32U - kPageShift);

    Bus();
    ~Bus();
    Bus(const Bus&) = delete;
    Bus& operator=(const Bus&) = delete;

    // Maps zero-initialised RAM. Base and size must be page aligned, size > 0,
    // and the window must not overlap an existing mapping. Returns false on error.
    bool map_ram(std::string name, u32 base, u32 size);
    // Maps an MMIO device (not owned). Same alignment/overlap rules as RAM.
    bool map_mmio(std::string name, u32 base, u32 size, MmioDevice& device);

    // Single accesses (size 1, 2, 4 or 8). Unaligned and region-crossing RAM
    // accesses are supported. Writes are validated *before* any byte is
    // modified, without performing device reads.
    BusStatus read(u32 address, unsigned size, u64& value, AccessSource src = AccessSource::Cpu);
    BusStatus write(u32 address, unsigned size, u64 value, AccessSource src = AccessSource::Cpu);

    BusStatus read8(u32 a, u8& v);
    BusStatus read16(u32 a, u16& v);
    BusStatus read32(u32 a, u32& v);
    BusStatus read64(u32 a, u64& v);
    BusStatus write8(u32 a, u8 v);
    BusStatus write16(u32 a, u16 v);
    BusStatus write32(u32 a, u32 v);
    BusStatus write64(u32 a, u64 v);

    // Returns true when every byte in [address, address+size) is mapped, with
    // no side effects. `size` may be any value up to 4 GiB - address.
    bool is_mapped(u32 address, u32 size) const noexcept;
    bool is_ram(u32 address, u32 size) const noexcept;

    // Block transfers between RAM and a host buffer, as used by DMA engines.
    // Only RAM is a valid DMA target. Fails without modifying anything if any
    // byte is not RAM.
    BusStatus dma_read(u32 address, std::span<u8> out);
    BusStatus dma_write(u32 address, std::span<const u8> in);

    // Direct host pointer to RAM, or nullptr if [address, address+size) is not
    // fully inside one RAM region. Intended for fast paths (JIT, GPU uploads).
    // Writes through this pointer bypass observers: callers must call
    // notify_external_write() afterwards.
    u8* ram_pointer(u32 address, u32 size) noexcept;
    void notify_external_write(u32 address, u32 size, AccessSource src);

    // Write epochs for caches of memory contents (e.g. decoded textures): a write stamps
    // the 4 KiB pages it touches with epoch + 1, and a snapshot takes the epoch with
    // take_write_epoch, which moves it past every stamp made so far. A range is
    // unchanged since snapshot E when none of its pages was stamped after E. Writes do
    // not store the epoch (JIT stores: no chain through memory from one store to the
    // next), so the JIT and the interpreter stamp alike. Only the first kEpochPages
    // pages (physical 0 - 0x13FFFFFF: MEM1 and Wii MEM2) are tracked; ranges beyond
    // always count as changed.
    static constexpr u32 kEpochPages = 0x14000000U >> kPageShift;
    u64 write_epoch() const noexcept { return write_epoch_; }
    // The epoch for a snapshot of memory contents (checked later with unchanged_since):
    // moves it past every stamp made so far. JIT stores stamp epoch + 1 without storing
    // the epoch (no chain through memory between stores), so a plain write_epoch() can
    // see its own moment's stores as later ones (a spurious "changed", never a missed one).
    u64 take_write_epoch() noexcept { return ++write_epoch_; }
    // Writes through the bus so far (the interpreter's, DMA; not JIT stores): a loop
    // that wrote nothing keeps it (System::try_idle_skip)
    u64 writes() const noexcept { return writes_; }
    // Accesses that reached an MMIO device (reads and writes, any source).
    u64 mmio_accesses() const noexcept { return mmio_accesses_; }
    bool unchanged_since(u32 address, u32 size, u64 epoch) const noexcept;

    // Write observers are called after every successful write (CPU and DMA).
    using WriteObserver = std::function<void(const WriteEvent&)>;
    // `cpu_writes`: the observer also wants writes from the CPU (AccessSource::Cpu).
    // The JIT writes RAM directly only while no observer wants them.
    std::size_t add_write_observer(WriteObserver observer, bool cpu_writes = true);
    bool observes_cpu_writes() const noexcept { return cpu_observers_ != 0U; }
    // Direct access to the write stamps (JIT stores to RAM): the global counter and
    // the stamp of a physical page (nullptr outside the tracked range).
    u64* write_epoch_pointer() noexcept { return &write_epoch_; }
    // a CPU store that went to the locked cache (not the bus) still counts as a write
    // for the stamp, so the JIT (which stamps every store it makes) stays in step
    void count_cache_write() noexcept { ++writes_; }
    u64* page_epoch_pointer(u32 address) noexcept {
        return (address >> kPageShift) < kEpochPages ? &page_epoch_[address >> kPageShift] : nullptr;
    }
    void remove_write_observer(std::size_t id);

    // Deferred RAM contents (a GPU result still on the GPU, as Dolphin defers EFB
    // copies to RAM): [address, address + size) counts as written now, with
    // contents that `fill` produces when anything reads or writes the range
    // through the bus (CPU, DMA, ram_pointer). `fill` gets the host pointer of
    // the range and must not use the bus. A range that a newer one covers is
    // dropped when the newer one is `dense` (writes every byte of its range; an
    // XFB with gaps between rows is not); otherwise, and when they overlap in
    // part, the older one is filled first. Returns false (and
    // registers nothing) when the range is not inside one RAM region.
    using LazyFill = std::function<void(u8* dst)>;
    bool set_lazy(u32 address, u32 size, LazyFill fill, bool dense = true);
    void materialize_all();
    std::size_t lazy_ranges() const noexcept { return lazy_.size(); }
    u64 lazy_fills() const noexcept { return lazy_fills_; }
    // Called whenever a range is added: holders of host pointers into RAM (the
    // JIT's translation cache) drop them, so that their next access comes here.
    std::size_t add_lazy_listener(std::function<void()> listener) {
        lazy_listeners_.emplace_back(++lazy_listener_id_, std::move(listener));
        return lazy_listener_id_;
    }
    void remove_lazy_listener(std::size_t id) {
        std::erase_if(lazy_listeners_, [id](const auto& l) { return l.first == id; });
    }

    // Diagnostics: one watched physical range. Every write that touches it is
    // recorded (source, the guest PC from `pc_source` and the word afterwards);
    // the JIT leaves the page to the bus so that its stores are seen too.
    struct WatchHit {
        u64 count{0};
        AccessSource source{AccessSource::Cpu};
        u32 address{0}, size{0}, pc{0}, value{0};
    };
    void set_watch(u32 address, u32 size, std::function<u32()> pc_source);
    const WatchHit& watch_hit() const noexcept { return watch_hit_; }
    bool watching() const noexcept { return watch_size_ != 0U; }
    u32 watch_address() const noexcept { return watch_address_; }
    bool is_watched_page(u32 address) const noexcept {
        return watch_size_ != 0U && (address >> kPageShift) == (watch_address_ >> kPageShift);
    }

    // Code-page tracking: when a write touches a page marked as containing
    // translated code, the invalidation handler receives the written range.
    // The page stays marked until unmark_code_page() is called (normally by
    // the handler after discarding its translations).
    using CodeInvalidationHandler = std::function<void(u32 address, u32 size)>;
    void set_code_invalidation_handler(CodeInvalidationHandler handler);
    void mark_code_page(u32 address) noexcept;
    void unmark_code_page(u32 address) noexcept;
    bool is_code_page(u32 address) const noexcept;

    struct RegionInfo {
        std::string name;
        u32 base;
        u32 size;
        bool is_ram;
    };
    std::vector<RegionInfo> regions() const;
    // MMIO device mapped at `address`, or nullptr (RAM or unmapped).
    MmioDevice* mmio_device_at(u32 address) noexcept;

    // RAM blocks backed by a shared memory object, for the JIT's fastmem views (the
    // same pages mapped again at guest addresses). fd -1: plain heap memory.
    struct RamBlock {
        u32 base, size;
        int fd;
    };
    std::vector<RamBlock> ram_blocks() const;
    // Deferred ranges added (true) or gone (false: filled, or dropped under a newer
    // dense one), for views of RAM that must not show their bytes until then.
    using LazyRangeListener = std::function<void(u32 address, u32 size, bool added)>;
    std::size_t add_lazy_range_listener(LazyRangeListener l) {
        lazy_range_listeners_.emplace_back(++lazy_listener_id_, std::move(l));
        return lazy_listener_id_;
    }
    void remove_lazy_range_listener(std::size_t id) {
        std::erase_if(lazy_range_listeners_, [id](const auto& l) { return l.first == id; });
    }
    // true when a deferred range still covers some byte of [address, address + size)
    bool lazy_covers(u32 address, u32 size) const noexcept;

    // A second host thread (the GPU thread, gpu_thread.hpp) that reads and writes RAM
    // through dma_read / dma_write / ram_pointer. Its writes copy the bytes and post the
    // rest of the write (stamps, code invalidation, observers) to the owner thread
    // through `post`; its accesses do not fill deferred ranges (none are made while a
    // GPU thread runs). Unset: every access is the owner's.
    void set_foreign_thread(std::thread::id foreign, std::function<void(std::function<void()>)> post) {
        foreign_ = foreign;
        foreign_post_ = std::move(post);
    }
    bool foreign() const noexcept { return foreign_post_ && std::this_thread::get_id() == foreign_; }

private:
    std::vector<std::pair<std::size_t, LazyRangeListener>> lazy_range_listeners_;
    std::thread::id foreign_{};
    std::function<void(std::function<void()>)> foreign_post_;
    void lazy_range_event(u32 address, u32 size, bool added) {
        for (const auto& [id, f] : lazy_range_listeners_) f(address, size, added);
    }
    struct Lazy {
        u32 address{0}, size{0};
        LazyFill fill;
    };
    std::vector<Lazy> lazy_;
    std::vector<std::pair<std::size_t, std::function<void()>>> lazy_listeners_;
    std::size_t lazy_listener_id_{0};
    u64 lazy_fills_{0};
    void lazy_touch(u32 address, u32 size);
    void lazy_fill_at(std::size_t index);
    struct Region {
        std::string name;
        u32 base;
        u32 size;
        std::unique_ptr<u8[], RamFree> ram; // non-null for RAM
        MmioDevice* device;                 // non-null for MMIO
        int fd{-1};                         // shared memory object of the RAM (memfd), or -1
    };

    bool add_region(Region region);
    const Region* region_for(u32 address) const noexcept;
    Region* region_for(u32 address) noexcept;
    void after_write(u32 address, u32 size, AccessSource src);
    u32 watch_address_{0}, watch_size_{0};
    std::function<u32()> watch_pc_;
    WatchHit watch_hit_;

    std::vector<Region> regions_;          // index 0 unused (means unmapped)
    std::unique_ptr<u16[]> page_region_;   // kPageCount entries
    std::unique_ptr<u64[]> code_pages_;    // bitmap, kPageCount bits
    std::unique_ptr<u64[]> page_epoch_;    // kEpochPages write stamps
    u64 write_epoch_{0};
    u64 writes_{0};
    u64 mmio_accesses_{0};
    std::vector<std::pair<std::size_t, WriteObserver>> observers_;
    std::vector<std::size_t> cpu_observer_ids_;
    std::size_t cpu_observers_{0};
    std::size_t next_observer_id_{1};
    CodeInvalidationHandler code_handler_;
};

} // namespace orca::mem
