#pragma once
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>

using Clock = std::chrono::steady_clock;
constexpr int SampleColumns = 64;
constexpr int SampleRows = 24;
constexpr int MaxZones = SampleColumns * SampleRows;
constexpr int LedCount = 126;

struct Rgb { float r = 0, g = 0, b = 0; };
struct ZoneFrame {
    std::array<Rgb, MaxZones> colors{};
    int width = 0, height = 0;
    unsigned revision = 0;
    unsigned epoch = 0;
    Clock::time_point captured{};
};
using LedFrame = std::array<std::uint8_t, LedCount * 3>;

// Single producer, single consumer. The third slot remains privately owned
// by the reader while the other two can be exchanged by the writer.
template<class T>
class Latest {
    static constexpr unsigned Fresh = 4;
    static_assert(std::atomic<unsigned>::is_always_lock_free);
    std::array<T, 3> slots_{};
    std::atomic<unsigned> middle_{1};
    unsigned writer_ = 0, reader_ = 2;
public:
    bool publish(const T& item) {
        slots_[writer_] = item;
        const unsigned previous = middle_.exchange(writer_ | Fresh, std::memory_order_acq_rel);
        writer_ = previous & ~Fresh;
        return (previous & Fresh) != 0;
    }
    bool take(T& item) {
        if (!(middle_.load(std::memory_order_acquire) & Fresh)) return false;
        reader_ = middle_.exchange(reader_, std::memory_order_acq_rel) & ~Fresh;
        item = slots_[reader_];
        return true;
    }
};
