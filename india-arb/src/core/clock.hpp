// Monotonic nanosecond timestamps.
//
// Every market event carries stage stamps T1..T7 so latency can be attributed
// to a stage rather than measured only end to end. We use steady_clock, never
// system_clock: the wall clock can step backwards (NTP correction) and a
// negative duration in a latency histogram is worse than a wrong one.
#pragma once

#include <chrono>
#include <cstdint>

namespace arb {

using Nanos = std::uint64_t;

inline Nanos now_ns() noexcept {
    return static_cast<Nanos>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
}

// Wall-clock milliseconds since the Unix epoch. Used only for correlating with
// exchange-supplied timestamps and for naming recorded files — never for
// measuring durations.
inline std::uint64_t wall_ms() noexcept {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count());
}

// Stage timestamps carried alongside every event. Zero means "not reached".
//
//   t1  packet received off the socket
//   t2  message decoded into a MarketEvent
//   t3  local order book updated
//   t4  arbitrage signal produced
//   t5  order constructed (size and cost resolved)
//   t6  order submitted
//   t7  exchange acknowledgement
struct Stamps {
    Nanos t1_recv   = 0;
    Nanos t2_decode = 0;
    Nanos t3_book   = 0;
    Nanos t4_signal = 0;
    Nanos t5_sized  = 0;
    Nanos t6_sent   = 0;
    Nanos t7_ack    = 0;

    constexpr Nanos decode_ns()    const noexcept { return sub(t2_decode, t1_recv); }
    constexpr Nanos book_ns()      const noexcept { return sub(t3_book,   t2_decode); }
    constexpr Nanos signal_ns()    const noexcept { return sub(t4_signal, t3_book); }
    constexpr Nanos size_ns()      const noexcept { return sub(t5_sized,  t4_signal); }
    constexpr Nanos tick_to_sig()  const noexcept { return sub(t4_signal, t1_recv); }
    constexpr Nanos end_to_end()   const noexcept { return sub(t7_ack,    t1_recv); }

private:
    static constexpr Nanos sub(Nanos a, Nanos b) noexcept {
        return (a == 0 || b == 0 || a < b) ? 0 : a - b;
    }
};

}  // namespace arb
