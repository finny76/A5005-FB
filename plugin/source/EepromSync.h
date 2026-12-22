// Lock-free single-writer handoff and serialized non-RT flusher for the 4 KB settings EEPROM.
// The thread running the machine (boot, audio, keeper, or stop_engine — mutually exclusive)
// publishes snapshots with zero locks and zero heap allocations; background and host-save threads
// serialize disk writes through flush() without touching the engine lock.
#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>

namespace aseries {

class EepromSync {
public:
    static constexpr size_t kMaxBytes = 4096;
    static constexpr int64_t kDefaultDelayMs = 2000;

    enum class FlushResult { Clean, Deferred, Written, Failed };

    static_assert(std::atomic<uint8_t>::is_always_lock_free, "EepromSync requires lock-free uint8_t atomics");
    static_assert(sizeof(void*) < 8 || std::atomic<uint64_t>::is_always_lock_free,
                  "EepromSync requires lock-free uint64_t atomics on 64-bit targets");

    // Wait-free, allocation-free capture (single-writer only). Returns true when published.
    bool capture(const uint8_t* data, size_t size, bool a5000, int64_t now) noexcept
    {
        if (!data || size == 0 || size > kMaxBytes) return false;
        const uint64_t seq = ++write_seq_;
        Slot& s = slots_[writer_idx_];
        std::memcpy(s.bytes.data(), data, size);
        s.size = size;
        s.a5000 = a5000;
        s.seq = seq;
        s.write_ms = now;
        pending_seq_.store(seq, std::memory_order_release);
        const uint8_t prev = middle_.exchange(uint8_t(writer_idx_ | kFresh), std::memory_order_acq_rel);
        writer_idx_ = uint8_t(prev & kIndexMask);
        return true;
    }

    bool has_pending() const noexcept
    {
        return (middle_.load(std::memory_order_acquire) & kFresh) != 0
            || pending_seq_.load(std::memory_order_acquire) > flushed_seq_.load(std::memory_order_acquire);
    }

    // Serialize disk writes on non-audio threads.
    // write_fn signature: bool(bool a5000, const uint8_t* data, size_t size).
    template <class WriteFn>
    FlushResult flush(bool force, int64_t now, int64_t delay_ms, WriteFn&& write_fn)
    {
        if (!force && !has_pending()) return FlushResult::Clean;
        std::lock_guard<std::mutex> io(io_m_);
        FlushResult overall = FlushResult::Clean;
        // On forced flush, catch a newer snapshot that arrived while the previous write was in flight.
        const int max_passes = force ? 4 : 1;
        for (int pass = 0; pass < max_passes; ++pass) {
            if (middle_.load(std::memory_order_acquire) & kFresh) {
                const uint8_t prev = middle_.exchange(reader_idx_, std::memory_order_acq_rel);
                reader_idx_ = uint8_t(prev & kIndexMask);
            }
            const Slot& s = slots_[reader_idx_];
            const uint64_t flushed = flushed_seq_.load(std::memory_order_relaxed);
            if (s.seq <= flushed || s.size == 0) return overall;
            if (!force) {
                if (now - s.write_ms < delay_ms) return FlushResult::Deferred;
                if (s.seq == failed_seq_ && now < retry_after_ms_) return FlushResult::Deferred;
            }
            if (!write_fn(s.a5000, s.bytes.data(), s.size)) {
                failed_seq_ = s.seq;
                retry_after_ms_ = now + delay_ms;
                return FlushResult::Failed;
            }
            flushed_seq_.store(s.seq, std::memory_order_release);
            failed_seq_ = 0;
            retry_after_ms_ = 0;
            overall = FlushResult::Written;
            if (!force || !(middle_.load(std::memory_order_acquire) & kFresh)) break;
        }
        return overall;
    }

private:
    static constexpr uint8_t kIndexMask = 0x03;
    static constexpr uint8_t kFresh = 0x04;

    struct Slot {
        std::array<uint8_t, kMaxBytes> bytes{};
        size_t size = 0;
        bool a5000 = false;
        uint64_t seq = 0;
        int64_t write_ms = 0;
    };

    Slot slots_[3]{};
    // Single-writer state (accessed only by capture()).
    uint8_t writer_idx_ = 0;
    uint64_t write_seq_ = 0;
    // Shared lock-free handoff atomics.
    std::atomic<uint8_t> middle_{1};
    std::atomic<uint64_t> pending_seq_{0};
    std::atomic<uint64_t> flushed_seq_{0};
    // Reader/flusher state (guarded by io_m_, never touched by the audio thread).
    std::mutex io_m_;
    uint8_t reader_idx_ = 2;
    uint64_t failed_seq_ = 0;
    int64_t retry_after_ms_ = 0;
};

}  // namespace aseries
