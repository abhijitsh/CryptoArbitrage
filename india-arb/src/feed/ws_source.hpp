// Live market data over WebSocket. Replaces the REST poller.
//
// Same threading model as before — one producer thread per venue, one SPSC
// ring each, one consumer merging by timestamp — because that part was never
// the problem. What changes is what the producer does: instead of asking every
// 5 s, it is told.
//
// The measured difference is not subtle. Polling ran a 5,000 ms interval on a
// 76 ms round trip, so the book a strategy saw was on average ~2.6 s old and
// at worst ~5.1 s. A pushed delta arrives one network leg after the event.
//
// ---------------------------------------------------------------------------
// The synchronization problem, and why one REST call survives
//
// CoinDCX's socket carries deltas and nothing else — there is no snapshot
// channel; four spellings were probed and only `depth-update` ever fires. A
// book cannot be built from deltas alone, because a level that does not change
// while you are connected is a level you never hear about. So the book is
// seeded exactly once per connect, and again after any gap:
//
//   1. connect, and start BUFFERING deltas immediately
//   2. request the REST snapshot
//   3. on arrival, establish the boundary
//   4. discard buffered deltas at or before it, apply the rest
//   5. mark the book Live and stream directly from then on
//
// Step 3 is the part that needed measuring rather than assuming. CoinDCX's
// REST snapshot carries NO sequence number — only `timestamp` — so the
// boundary cannot be an ID comparison. What it can be is a time comparison on
// a single clock: the snapshot's `timestamp` and each delta's `ts` are both
// stamped by CoinDCX, so comparing them is legitimate in a way that comparing
// either against our own clock is not. Deltas with ts <= snapshot.timestamp
// are already reflected in it and are dropped.
//
// After seeding, `vs` takes over: it increments by exactly one per message, so
// a gap is a fact. That is the machinery the order book was built around and
// which the poller could never exercise, because a poller has nothing to gap.
#pragma once

#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "../core/market_event.hpp"
#include "../core/spsc_ring.hpp"
#include "event_source.hpp"
#include "http_client.hpp"
#include "socketio.hpp"
#include "venues/venues.hpp"
#include "venues/venues_ws.hpp"
#include "ws_client.hpp"

namespace arb {

struct WsConfigAll {
    bool btc = true;
    bool eth = true;
    // How long to wait for a seed before giving up and retrying it.
    std::chrono::seconds seed_timeout{15};
    // Zebpay's poll interval. Polite against a public endpoint, and it does
    // not need to be fast: this venue is monitored, never traded.
    std::chrono::milliseconds zebpay_interval{5000};
};

struct WsVenueStats {
    std::atomic<std::uint64_t> frames{0};
    std::atomic<std::uint64_t> events{0};
    std::atomic<std::uint64_t> parse_fail{0};
    std::atomic<std::uint64_t> reconnects{0};
    std::atomic<std::uint64_t> seeds{0};
    std::atomic<std::uint64_t> gaps{0};
    std::atomic<std::uint64_t> buffered_dropped{0};
};

class WsSource final : public IEventSource {
public:
    explicit WsSource(WsConfigAll cfg = {}) : cfg_(cfg) {
        for (int i = 0; i < kVenues; ++i) {
            rings_[i]  = std::make_unique<SpscRing<MarketEvent>>(1 << 15);
            stats_[i]  = std::make_unique<WsVenueStats>();
        }
    }

    ~WsSource() override { stop(); }

    void start() {
        WsClient::quiet();
        HttpClient::global_init();
        running_.store(true, std::memory_order_release);
        threads_.emplace_back([this] { coindcx_loop(); });
        threads_.emplace_back([this] { wazirx_loop(); });
        threads_.emplace_back([this] { zebpay_loop(); });
    }

    void stop() {
        running_.store(false, std::memory_order_release);
        for (auto& t : threads_) if (t.joinable()) t.join();
        threads_.clear();
    }

    // Oldest event across all rings, by our own receive clock.
    bool next(MarketEvent& out) override {
        for (;;) {
            if (pop_oldest(out)) return true;
            if (!running_.load(std::memory_order_acquire)) return false;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }

    // next(), but with a deadline. Returns false on timeout as well as on
    // shutdown; running() tells the two apart.
    //
    // next() cannot return without an event, so a caller that also has work to
    // do on a clock — rotate the file, print a report, notice the feed has
    // gone silent — is blind for exactly as long as the venues say nothing.
    // That is not hypothetical. On 2026-08-30 every run recorded normally for
    // 60 minutes, went quiet, and then sat alive and mute for another 60,
    // because the rotation deadline was only ever checked after an event
    // arrived. Half of that day's wall-clock recording produced no data and
    // nothing in the log said so. Handing the clock back to the caller on
    // timeout is what makes a stall observable at all.
    bool poll_next(MarketEvent& out, std::chrono::milliseconds wait) {
        const auto deadline = std::chrono::steady_clock::now() + wait;
        for (;;) {
            if (pop_oldest(out)) return true;
            if (!running_.load(std::memory_order_acquire)) return false;
            if (std::chrono::steady_clock::now() >= deadline) return false;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }

    bool running() const noexcept { return running_.load(std::memory_order_acquire); }

    const char* describe() const override { return "live-websocket"; }

    const WsVenueStats& stats(int v) const { return *stats_[v]; }
    static const char* venue_name(int v) {
        switch (v) {
            case kCoinDcx: return "coindcx";
            case kWazirX:  return "wazirx";
            case kZebpay:  return "zebpay*";   // * = monitored, not analysed
            default:       return "?";
        }
    }
    static constexpr int venue_count() { return kVenues; }

private:
    // Three producers: two sockets and one poller. Zebpay has no reachable
    // WebSocket, so it is polled — and because it is polled it is MONITORED
    // rather than analysed. See VenueRole in core/ids.hpp: its book is built
    // and recorded, but scan() will not pair it.
    static constexpr int kVenues = 3;
    static constexpr int kCoinDcx = 0, kWazirX = 1, kZebpay = 2;

    std::vector<Instr> instruments() const {
        std::vector<Instr> v;
        if (cfg_.btc) v.push_back(Instr::BTCINR);
        if (cfg_.eth) v.push_back(Instr::ETHINR);
        return v;
    }

    // ---- CoinDCX: socket.io, deltas, REST-seeded --------------------------

    struct SeedState {
        bool          seeded      = false;
        bool          seed_needed = true;
        std::uint64_t boundary_ms = 0;      // snapshot's own exchange timestamp
        std::vector<MarketEvent> pending;   // deltas buffered during the seed
        std::chrono::steady_clock::time_point requested{};
    };

    void coindcx_loop() {
        CoinDcxWsAdapter ad;
        HttpClient http;                    // seeding only; never in steady state
        auto instrs = instruments();
        SeedState seed[2];                  // indexed by Instr

        WsConfig wc;
        wc.host = "stream.coindcx.com";
        wc.path = "/socket.io/?EIO=4&transport=websocket";

        bool namespace_open = false;

        WsClient ws(wc,
            // ---- on text frame
            [&](const std::string& frame, Nanos recv) {
                stats_[kCoinDcx]->frames.fetch_add(1, std::memory_order_relaxed);

                switch (sio::packet_of(frame)) {
                    case sio::Packet::Ping:
                        // Answer or be dropped at pingTimeout. See socketio.hpp.
                        ws.send_text(std::string(sio::kPong));
                        return;
                    case sio::Packet::Open:
                        ws.send_text(std::string(sio::kConnect));
                        return;
                    default:
                        break;
                }
                if (sio::is_connect_ack(frame) && !sio::is_event(frame)) {
                    namespace_open = true;
                    for (Instr i : instrs) ws.send_text(sio::join(ad.channel(i)));
                    return;
                }

                std::string_view name, payload;
                if (!sio::split_event(frame, name, payload)) return;
                if (name != "depth-update") return;

                // The payload's "data" is itself a JSON string. Unwrap once.
                std::string inner;
                try {
                    auto j = nlohmann::json::parse(payload);
                    if (!j.contains("data")) return;
                    inner = j["data"].is_string() ? j["data"].get<std::string>()
                                                  : j["data"].dump();
                } catch (const std::exception&) {
                    stats_[kCoinDcx]->parse_fail.fetch_add(1, std::memory_order_relaxed);
                    return;
                }

                Instr which;
                if (!symbol_of(inner, which)) return;
                if (!wanted(instrs, which)) return;

                ParseResult pr = ad.parse(which, inner, recv);
                if (!pr.ok) {
                    stats_[kCoinDcx]->parse_fail.fetch_add(1, std::memory_order_relaxed);
                    return;
                }

                SeedState& st = seed[static_cast<int>(which)];
                if (!st.seeded) {
                    // Step 1: buffer. Bounded, because an unbounded buffer
                    // behind a failing seed is just a slow memory leak.
                    if (st.pending.size() < 20000) {
                        for (const auto& e : pr.events) st.pending.push_back(e);
                    } else {
                        stats_[kCoinDcx]->buffered_dropped.fetch_add(1,
                            std::memory_order_relaxed);
                    }
                    return;
                }
                // Steady state. A forward jump means a message was genuinely
                // lost, and a lost message means the book is wrong in a way no
                // later delta repairs. Re-seed rather than carry on.
                const int slot = static_cast<int>(which);
                const std::uint64_t incoming = pr.events.front().seq;
                if (incoming != 0 && last_seq_[slot] != 0 &&
                    incoming > last_seq_[slot] + 1) {
                    stats_[kCoinDcx]->gaps.fetch_add(1, std::memory_order_relaxed);
                    st.seeded = false;
                    st.seed_needed = true;
                    st.pending.clear();
                    for (const auto& e : pr.events) st.pending.push_back(e);
                    return;
                }
                if (incoming != 0) last_seq_[slot] = incoming;
                for (const auto& e : pr.events) {
                    rings_[kCoinDcx]->push(e);
                    stats_[kCoinDcx]->events.fetch_add(1, std::memory_order_relaxed);
                }
            },
            // ---- on connect
            [&] { namespace_open = false; },
            // ---- on close: everything must be re-seeded, and the consumer
            // must be told, or it will keep trading a book frozen at the last
            // delta before the drop.
            [&](const std::string&) {
                namespace_open = false;
                stats_[kCoinDcx]->reconnects.fetch_add(1, std::memory_order_relaxed);
                for (Instr i : instrs) {
                    SeedState& st = seed[static_cast<int>(i)];
                    st = SeedState{};
                    rings_[kCoinDcx]->push(
                        MarketEvent::make_disconnect(Venue::CoinDCX, i, now_ns()));
                }
            });

        while (running_.load(std::memory_order_acquire)) {
            ws.poll(std::chrono::milliseconds(50));
            if (!namespace_open) continue;

            for (Instr i : instrs) {
                SeedState& st = seed[static_cast<int>(i)];
                if (st.seeded) continue;

                const auto now = std::chrono::steady_clock::now();
                const bool stale = st.requested != std::chrono::steady_clock::time_point{}
                                && now - st.requested > cfg_.seed_timeout;
                if (!st.seed_needed && !stale) continue;

                st.seed_needed = false;
                st.requested   = now;
                seed_book(http, i, st);
            }
        }
        ws.stop();
    }

    // Steps 2-5. The one place REST is still used, and only here.
    void seed_book(HttpClient& http, Instr i, SeedState& st) {
        const auto resp = http.get(CoinDcxWsAdapter::seed_endpoint(i));
        if (!resp.ok) { st.seed_needed = true; return; }

        CoinDcxAdapter rest;                       // parses the REST shape
        ParseResult pr = rest.parse(i, resp.body, resp.recv_ns);
        if (!pr.ok || pr.events.empty()) { st.seed_needed = true; return; }

        // The boundary: the snapshot's own timestamp, on CoinDCX's clock.
        std::uint64_t boundary = 0;
        try {
            auto j = nlohmann::json::parse(resp.body);
            if (j.contains("timestamp") && j["timestamp"].is_number_unsigned()) {
                boundary = j["timestamp"].get<std::uint64_t>();
            }
        } catch (const std::exception&) {}

        MarketEvent snap = pr.events.front();

        // Decide what to replay FIRST, then give the snapshot whatever sequence
        // makes the seam continuous. Doing it the other way round — picking the
        // snapshot's seq from the buffer and then filtering — leaves a one-
        // message hole whenever the boundary falls between two updates, and a
        // 60 s live capture showed exactly that: a single step of 2 at the
        // seam, which invalidated the book permanently on the very first delta.
        std::vector<MarketEvent> keep;
        keep.reserve(st.pending.size());
        for (const auto& e : st.pending) {
            if (boundary != 0 && e.exch_ts_ms <= boundary) continue;
            keep.push_back(e);
        }

        // The snapshot sits immediately before the first delta we will apply,
        // so continuity holds by construction rather than by luck.
        snap.seq = keep.empty() ? 0 : (keep.front().seq - 1);
        rings_[kCoinDcx]->push(snap);
        stats_[kCoinDcx]->seeds.fetch_add(1, std::memory_order_relaxed);
        last_seq_[static_cast<int>(i)] = snap.seq;

        std::size_t applied = 0;
        for (const auto& e : keep) {
            rings_[kCoinDcx]->push(e);
            last_seq_[static_cast<int>(i)] = e.seq;
            ++applied;
        }
        stats_[kCoinDcx]->events.fetch_add(applied + 1, std::memory_order_relaxed);

        st.pending.clear();
        st.pending.shrink_to_fit();
        st.seeded = true;
    }

    // ---- WazirX: raw WebSocket, full snapshots ----------------------------

    void wazirx_loop() {
        WazirxWsAdapter ad;
        auto instrs = instruments();

        WsConfig wc;
        wc.host = "stream.wazirx.com";
        wc.path = "/stream";
        // The venue announces timeout_duration 1800 on connect; keep the
        // socket warm well inside that.
        wc.ping_interval = std::chrono::seconds(20);

        WsClient ws(wc,
            [&](const std::string& frame, Nanos recv) {
                stats_[kWazirX]->frames.fetch_add(1, std::memory_order_relaxed);
                Instr which;
                if (!WazirxWsAdapter::route(frame, which)) return;   // ack frames
                if (!wanted(instrs, which)) return;

                ParseResult pr = ad.parse(which, frame, recv);
                if (!pr.ok) {
                    stats_[kWazirX]->parse_fail.fetch_add(1, std::memory_order_relaxed);
                    return;
                }
                for (const auto& e : pr.events) {
                    rings_[kWazirX]->push(e);
                    stats_[kWazirX]->events.fetch_add(1, std::memory_order_relaxed);
                }
            },
            [&] { ws.send_text(WazirxWsAdapter::subscribe_all()); },
            [&](const std::string&) {
                stats_[kWazirX]->reconnects.fetch_add(1, std::memory_order_relaxed);
                for (Instr i : instrs) {
                    rings_[kWazirX]->push(
                        MarketEvent::make_disconnect(Venue::WazirX, i, now_ns()));
                }
            });

        while (running_.load(std::memory_order_acquire)) {
            ws.poll(std::chrono::milliseconds(50));
        }
        ws.stop();
    }

    // ---- Zebpay: REST poll, monitoring only -------------------------------
    //
    // The odd one out, and deliberately quarantined. Zebpay's documented
    // WebSocket at socket.zebapi.com accepts a connection and then rejects
    // every subscribe grammar tried with {"response":"Invalid Request"}, and
    // its own published reference client points at ws-feed.zebpay.com, which
    // no longer resolves. So it is polled.
    //
    // Because it is polled it never enters an arbitrage pair. A poller's
    // silence means nobody looked, while a pushed feed's silence means nothing
    // changed, and treating those as the same thing turns the 5 s sampling
    // interval into apparent edge. The data is still worth having: it accrues
    // at wall-clock speed, it cannot be recreated later, and the moment the
    // subscribe grammar is known this venue can be promoted by changing
    // role_of() in core/ids.hpp and nothing else.
    void zebpay_loop() {
        ZebpayAdapter ad;
        HttpClient http;
        auto instrs = instruments();

        while (running_.load(std::memory_order_acquire)) {
            const auto round = std::chrono::steady_clock::now();

            for (Instr i : instrs) {
                if (!running_.load(std::memory_order_acquire)) break;
                const auto resp = http.get(ad.endpoint(i));
                stats_[kZebpay]->frames.fetch_add(1, std::memory_order_relaxed);
                if (!resp.ok) continue;

                ParseResult pr = ad.parse(i, resp.body, resp.recv_ns);
                if (!pr.ok) {
                    stats_[kZebpay]->parse_fail.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
                for (const auto& e : pr.events) {
                    rings_[kZebpay]->push(e);
                    stats_[kZebpay]->events.fetch_add(1, std::memory_order_relaxed);
                }
            }

            while (running_.load(std::memory_order_acquire) &&
                   std::chrono::steady_clock::now() - round < cfg_.zebpay_interval) {
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
        }
    }

    // ---- helpers ----------------------------------------------------------

    static bool wanted(const std::vector<Instr>& v, Instr i) {
        for (Instr x : v) if (x == i) return true;
        return false;
    }

    static bool symbol_of(const std::string& inner, Instr& out) {
        // Cheap scan rather than a full parse: this runs on every frame, and
        // the frame gets parsed properly a moment later anyway.
        const auto pos = inner.find("\"s\":\"");
        if (pos == std::string::npos) return false;
        const auto b = pos + 5;
        const auto e = inner.find('"', b);
        if (e == std::string::npos) return false;
        const std::string sym = inner.substr(b, e - b);
        if (sym == "BTCINR") { out = Instr::BTCINR; return true; }
        if (sym == "ETHINR") { out = Instr::ETHINR; return true; }
        return false;
    }

    // Non-blocking: pop the oldest queued event across venues, or report that
    // every ring is empty. The one place ring ordering is decided.
    bool pop_oldest(MarketEvent& out) {
        int oldest = -1;
        Nanos best = ~Nanos{0};
        for (int i = 0; i < kVenues; ++i) {
            const MarketEvent* e = rings_[i]->peek();
            if (e && e->recv_ts < best) { best = e->recv_ts; oldest = i; }
        }
        if (oldest < 0) return false;
        rings_[oldest]->pop(out);
        return true;
    }

    std::uint64_t last_seq_[2]{0, 0};   // CoinDCX, per instrument

    WsConfigAll cfg_;
    std::unique_ptr<SpscRing<MarketEvent>> rings_[kVenues];
    std::unique_ptr<WsVenueStats>          stats_[kVenues];
    std::vector<std::thread> threads_;
    std::atomic<bool> running_{false};
};

}  // namespace arb
