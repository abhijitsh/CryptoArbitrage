// Convert the stopgap recorder's JSONL into the binary event log.
//
// The Python recorder writes JSON snapshots because it had to exist in half an
// hour and start banking data the same day. The backtester reads .arb1 binary
// because that is the format the live C++ recorder writes directly. This app
// is the bridge, and it lives in C++ specifically so that the MarketEvent
// layout is defined exactly once — writing a Python struct-packer would put a
// second definition of the format in a second language, which is precisely
// where format bugs breed.
//
// Every REST poll becomes a Snapshot event. That is honest: the poller has no
// sequence numbers and cannot know what changed between polls, so claiming
// deltas would be a fabrication.
//
// Usage:
//   ingest <out.arb1> <in1.jsonl> [in2.jsonl ...]
#include <algorithm>
#include <cstdio>
#include <fstream>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "../core/market_event.hpp"
#include "../record/format.hpp"

using namespace arb;
using json = nlohmann::json;

namespace {

// Exchange JSON carries prices as decimal numbers. Convert to paise by
// rounding, not truncating: a price of 6716040.00 read as a double can land a
// hair below the integer, and truncation would lose a paisa on every level.
Paise to_paise(double rupees) {
    return static_cast<Paise>(std::llround(rupees * 100.0));
}

Qty to_qty(double units) {
    return static_cast<Qty>(std::llround(units * static_cast<double>(kQtyScale)));
}

bool parse_venue(const std::string& s, Venue& out) {
    if (s == "coindcx") { out = Venue::CoinDCX; return true; }
    if (s == "zebpay")  { out = Venue::Zebpay;  return true; }
    if (s == "wazirx")  { out = Venue::WazirX;  return true; }
    return false;
}

bool parse_instr(const std::string& s, Instr& out) {
    if (s == "BTC_INR") { out = Instr::BTCINR; return true; }
    if (s == "ETH_INR") { out = Instr::ETHINR; return true; }
    return false;
}

struct Stats {
    std::uint64_t lines = 0, events = 0, skipped = 0, crossed = 0, truncated = 0;
};

}  // namespace

int main(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr,
            "usage: ingest <out.arb1> <in1.jsonl> [in2.jsonl ...]\n");
        return 2;
    }

    const std::string out_path = argv[1];

    // Read everything first, then sort by timestamp. Events must reach the
    // books in the order they happened, and the recorder writes one file per
    // venue-instrument, so the six streams have to be merged.
    std::vector<MarketEvent> events;
    Stats st;

    for (int i = 2; i < argc; ++i) {
        std::ifstream in(argv[i]);
        if (!in) {
            std::fprintf(stderr, "cannot open %s\n", argv[i]);
            return 2;
        }
        std::string line;
        while (std::getline(in, line)) {
            if (line.empty()) continue;
            ++st.lines;

            json j;
            try {
                j = json::parse(line);
            } catch (const std::exception&) {
                ++st.skipped;
                continue;
            }

            Venue v;
            Instr ins;
            if (!parse_venue(j.value("venue", ""), v) ||
                !parse_instr(j.value("instr", ""), ins)) {
                ++st.skipped;
                continue;
            }

            std::vector<Level> bids, asks;
            for (const auto& lv : j["bids"]) {
                if (bids.size() >= kEventLevels) { ++st.truncated; break; }
                bids.push_back(Level{to_paise(lv[0].get<double>()),
                                     to_qty(lv[1].get<double>())});
            }
            for (const auto& lv : j["asks"]) {
                if (asks.size() >= kEventLevels) { ++st.truncated; break; }
                asks.push_back(Level{to_paise(lv[0].get<double>()),
                                     to_qty(lv[1].get<double>())});
            }
            if (bids.empty() || asks.empty()) { ++st.skipped; continue; }

            // A crossed book means the venue served us something impossible.
            // Record it anyway — the Book class will mark it Crossed and the
            // strategy will refuse to trade it. Dropping it here would hide a
            // real data-quality signal.
            if (bids.front().price >= asks.front().price) ++st.crossed;

            const auto ts_ms = j.value("ts_ms", std::uint64_t{0});
            // The poller's receive time is our only clock. Nanoseconds since
            // the epoch, so replay ordering and latency arithmetic both work.
            const Nanos recv = static_cast<Nanos>(ts_ms) * 1'000'000ULL;

            events.push_back(MarketEvent::make_snapshot(
                v, ins, bids, asks, /*seq=*/0, ts_ms, recv));
            ++st.events;
        }
    }

    std::sort(events.begin(), events.end(),
              [](const MarketEvent& a, const MarketEvent& b) {
                  return a.recv_ts < b.recv_ts;
              });

    EventFileWriter w;
    std::string err;
    if (!w.open(out_path, events.empty() ? 0 : events.front().exch_ts_ms, err,
                FeedEra::RestPoll)) {
        std::fprintf(stderr, "%s\n", err.c_str());
        return 2;
    }
    for (const MarketEvent& e : events) w.write(e);
    w.close();

    std::printf("ingest\n");
    std::printf("  lines read      %llu\n", (unsigned long long)st.lines);
    std::printf("  events written  %llu\n", (unsigned long long)st.events);
    std::printf("  skipped         %llu\n", (unsigned long long)st.skipped);
    std::printf("  crossed books   %llu%s\n", (unsigned long long)st.crossed,
                st.crossed ? "   <-- venue served an impossible book" : "");
    std::printf("  truncated >%zu   %llu\n", kEventLevels,
                (unsigned long long)st.truncated);
    if (!events.empty()) {
        const double span_s =
            static_cast<double>(events.back().recv_ts - events.front().recv_ts) / 1e9;
        std::printf("  time span       %.1f s (%.2f h)\n", span_s, span_s / 3600.0);
    }
    std::printf("  -> %s\n", out_path.c_str());
    return 0;
}
