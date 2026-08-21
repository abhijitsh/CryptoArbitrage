// Single-producer single-consumer ring buffer.
//
// One per venue thread. The feed thread writes, the strategy thread reads,
// neither ever takes a lock. With exactly one producer and one consumer the
// only synchronization needed is a pair of atomics with acquire/release
// ordering — no compare-exchange, no contention.
//
// The head and tail indices sit on separate cache lines. Without that padding
// they share a line, and every write by the producer invalidates the line the
// consumer is reading, so the two threads ping-pong a cache line back and
// forth at enormous cost while appearing to touch different variables. That is
// false sharing, and it is the item v2 Section 9 asks to be measured. It is a
// two-line change with a large effect; bench_ring.cpp quantifies it.
#pragma once

#include <atomic>
#include <cstddef>
#include <new>
#include <vector>

namespace arb {

// Pinned to 64 rather than std::hardware_destructive_interference_size, which
// GCC warns can vary with -mtune and between compiler versions. A padding
// constant that changes when you change optimization flags is worse than one
// that is merely approximate: the benchmark would stop being comparable across
// builds. Every x86-64 part we care about uses 64-byte lines.
inline constexpr std::size_t kCacheLine = 64;

template <class T>
class SpscRing {
public:
    // Capacity is rounded up to a power of two so the modulo is a mask.
    explicit SpscRing(std::size_t capacity = 1 << 16) {
        std::size_t cap = 1;
        while (cap < capacity) cap <<= 1;
        mask_ = cap - 1;
        buf_.resize(cap);
    }

    // Producer side. Returns false if the ring is full — the caller must
    // decide what to drop. Never blocks, because blocking here would stall a
    // socket read.
    bool push(const T& v) {
        const std::size_t head = head_.load(std::memory_order_relaxed);
        const std::size_t next = (head + 1) & mask_;
        if (next == tail_.load(std::memory_order_acquire)) {
            ++push_failures_;
            return false;
        }
        buf_[head] = v;
        head_.store(next, std::memory_order_release);
        return true;
    }

    // Consumer side.
    bool pop(T& out) {
        const std::size_t tail = tail_.load(std::memory_order_relaxed);
        if (tail == head_.load(std::memory_order_acquire)) return false;
        out = buf_[tail];
        tail_.store((tail + 1) & mask_, std::memory_order_release);
        return true;
    }

    // Read the next item without consuming it. Used to merge several rings in
    // timestamp order: peek at each, take the oldest.
    const T* peek() const {
        const std::size_t tail = tail_.load(std::memory_order_relaxed);
        if (tail == head_.load(std::memory_order_acquire)) return nullptr;
        return &buf_[tail];
    }

    void discard() {
        const std::size_t tail = tail_.load(std::memory_order_relaxed);
        if (tail == head_.load(std::memory_order_acquire)) return;
        tail_.store((tail + 1) & mask_, std::memory_order_release);
    }

    bool empty() const {
        return tail_.load(std::memory_order_acquire) ==
               head_.load(std::memory_order_acquire);
    }

    std::size_t size() const {
        const std::size_t h = head_.load(std::memory_order_acquire);
        const std::size_t t = tail_.load(std::memory_order_acquire);
        return (h - t) & mask_;
    }

    std::size_t capacity() const noexcept { return mask_; }

    // Count of push() calls that found the ring full.
    //
    // Named for what it actually measures. Whether a failure means DATA LOSS
    // depends on the caller: a producer that retries loses nothing and merely
    // experienced backpressure, while one that moves on has silently lost a
    // market event and left the book wrong. LiveSource is the latter — it must
    // not block a socket read — so for the recorder a non-zero count here is a
    // correctness event, not a performance note.
    std::uint64_t push_failures() const noexcept { return push_failures_; }

private:
    std::vector<T> buf_;
    std::size_t mask_ = 0;

    alignas(kCacheLine) std::atomic<std::size_t> head_{0};
    alignas(kCacheLine) std::atomic<std::size_t> tail_{0};
    alignas(kCacheLine) std::uint64_t push_failures_ = 0;
};

}  // namespace arb
