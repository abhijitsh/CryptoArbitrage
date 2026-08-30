// The C++ recorder. Connects, subscribes, and records forever.
//
// Market data arrives over WebSocket, not REST. CoinDCX pushes sequenced
// incremental deltas over socket.io; WazirX pushes full snapshots over a raw
// socket. The one remaining HTTP call is the CoinDCX book seed, which is
// unavoidable: its socket carries no snapshot and a book cannot be built from
// deltas alone. See ws_source.hpp.
//
// Replaces the Python stopgap. It writes the binary .arb1 format directly — so there is no ingest step between
// what is recorded and what the backtester reads, and therefore nowhere for a
// conversion bug to live.
//
// Usage:
//   record <out.arb1> [seconds]      omit seconds to run until Ctrl-C
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <string>
#include <thread>

#include "../book/book.hpp"
#include "../feed/event_source.hpp"
#include "../feed/ws_source.hpp"
#include "../record/format.hpp"

using namespace arb;

namespace {
std::atomic<bool> g_stop{false};
void on_signal(int) { g_stop.store(true, std::memory_order_release); }
}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: record <out.arb1> [seconds]\n");
        return 2;
    }
    const std::string out_path = argv[1];
    const long limit_s = (argc > 2) ? std::atol(argv[2]) : 0;

    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);

    HttpClient::global_init();

    EventFileWriter writer;
    std::string err;
    if (!writer.open(out_path, wall_ms(), err, FeedEra::WebSocket)) {
        std::fprintf(stderr, "%s\n", err.c_str());
        return 2;
    }

    WsSource live;
    live.start();

    // Keep books alongside the recorder so data quality is visible while
    // recording rather than discovered weeks later at analysis time.
    std::array<Book, kBooks> books;
    for (std::size_t b = 0; b < kBooks; ++b) books[b].bind(venue_of(b), instr_of(b));

    std::printf("recording to %s\n", out_path.c_str());
    if (limit_s) std::printf("stopping after %ld s\n", limit_s);
    std::printf("Ctrl-C to stop\n\n");

    const auto started = std::chrono::steady_clock::now();
    std::uint64_t written = 0, rejected = 0;
    auto last_report = started;
    auto last_event  = started;

    // A recorder that is alive but receiving nothing is worse than one that
    // crashed, because the supervisor restarts a crash and cannot see a
    // freeze. Zebpay alone polls every 5 s, so silence from every venue at
    // once is never a quiet market - it is a dead process holding a rotation
    // slot. Exit and let the supervisor bring up fresh connections.
    constexpr auto kStallLimit = std::chrono::seconds(180);

    MarketEvent e;
    while (!g_stop.load(std::memory_order_acquire)) {
        // Bounded wait, not a blocking one. Everything below this line is on a
        // clock, and a clock that only advances when data arrives cannot
        // measure the absence of data.
        const bool got = live.poll_next(e, std::chrono::milliseconds(200));
        if (!got && !live.running()) break;

        const auto now = std::chrono::steady_clock::now();

        if (got) {
            writer.write(e);
            ++written;
            if (!apply_event(books, e)) ++rejected;
            last_event = now;
        }

        if (limit_s &&
            std::chrono::duration_cast<std::chrono::seconds>(now - started).count() >= limit_s) {
            break;
        }

        const auto quiet_s =
            std::chrono::duration_cast<std::chrono::seconds>(now - last_event).count();
        if (quiet_s >= kStallLimit.count()) {
            std::printf("\nSTALL: no events from any venue for %lld s - exiting for restart\n",
                        (long long)quiet_s);
            std::fflush(stdout);
            break;
        }

        if (std::chrono::duration_cast<std::chrono::seconds>(now - last_report).count() >= 30) {
            last_report = now;
            writer.flush();
            const auto mins =
                std::chrono::duration_cast<std::chrono::seconds>(now - started).count() / 60.0;
            std::printf("[%.1f min] %llu events", mins, (unsigned long long)written);
            for (int v = 0; v < live.venue_count(); ++v) {
                const auto& s = live.stats(v);
                std::printf("  %s frames %llu ev %llu", WsSource::venue_name(v),
                            (unsigned long long)s.frames.load(),
                            (unsigned long long)s.events.load());
            }
            std::printf("\n");

            // Surface book health continuously. A book that is never Ok is a
            // venue that is not usable, and it is much cheaper to learn that
            // now than after six weeks of recording.
            std::printf("        books:");
            for (std::size_t b = 0; b < kBooks; ++b) {
                std::printf(" %s/%s=%s", name(venue_of(b)), name(instr_of(b)),
                            name(books[b].state()));
            }
            std::printf("\n");
            std::fflush(stdout);
        }
    }

    live.stop();
    writer.close();

    const auto total_s = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::steady_clock::now() - started).count();

    std::printf("\nstopped after %lld s\n", (long long)total_s);
    std::printf("  events written  %llu\n", (unsigned long long)written);
    std::printf("  rejected        %llu  (gaps, disconnects, crossed books)\n",
                (unsigned long long)rejected);
    for (int v = 0; v < live.venue_count(); ++v) {
        const auto& s = live.stats(v);
        std::printf("  %-9s frames %llu  events %llu  parse-fail %llu  "
                    "reconnects %llu  seeds %llu  gaps %llu\n",
                    WsSource::venue_name(v),
                    (unsigned long long)s.frames.load(),
                    (unsigned long long)s.events.load(),
                    (unsigned long long)s.parse_fail.load(),
                    (unsigned long long)s.reconnects.load(),
                    (unsigned long long)s.seeds.load(),
                    (unsigned long long)s.gaps.load());
    }
    std::printf("  -> %s\n", out_path.c_str());

    HttpClient::global_cleanup();
    return 0;
}
