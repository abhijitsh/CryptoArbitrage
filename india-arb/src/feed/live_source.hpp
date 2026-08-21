// Live market data: one thread per venue, one ring each, merged by timestamp.
//
// The threading model from the design: three producers doing I/O and parsing,
// one consumer running the strategy, no locks anywhere on the path between
// them. A slow disk or a slow strategy can never stall a socket read, because
// the producer's only interaction with the consumer is a release-store to a
// ring index.
//
// Merging by timestamp matters and is easy to get wrong. Draining ring 0 fully
// before touching ring 1 would feed the strategy CoinDCX's whole history
// before Zebpay's first event, and every cross-venue comparison in between
// would be against a stale book. So each step peeks at all three and takes the
// oldest.
#pragma once

#include <atomic>
#include <chrono>
#include <memory>
#include <thread>
#include <vector>

#include "../core/market_event.hpp"
#include "../core/spsc_ring.hpp"
#include "event_source.hpp"
#include "http_client.hpp"
#include "venues/venues.hpp"

namespace arb {

struct LiveConfig {
    // Poll interval per venue. 5 s is polite against public endpoints and
    // matches what the stopgap recorder has been using. The WebSocket
    // transport removes this concept entirely.
    std::chrono::milliseconds interval{5000};
    bool poll_btc = true;
    bool poll_eth = true;
};

struct VenueStats {
    std::atomic<std::uint64_t> polls{0};
    std::atomic<std::uint64_t> ok{0};
    std::atomic<std::uint64_t> errors{0};
    std::atomic<std::uint64_t> parse_fail{0};
    std::atomic<double>        last_rtt_ms{0.0};
};

class LiveSource final : public IEventSource {
public:
    LiveSource(LiveConfig cfg = {}) : cfg_(cfg) {
        adapters_.emplace_back(std::make_unique<CoinDcxAdapter>());
        adapters_.emplace_back(std::make_unique<ZebpayAdapter>());
        adapters_.emplace_back(std::make_unique<WazirxAdapter>());
        rings_.resize(adapters_.size());
        for (auto& r : rings_) r = std::make_unique<SpscRing<MarketEvent>>(1 << 14);
        stats_.resize(adapters_.size());
        for (auto& s : stats_) s = std::make_unique<VenueStats>();
    }

    ~LiveSource() override { stop(); }

    void start() {
        running_.store(true, std::memory_order_release);
        for (std::size_t i = 0; i < adapters_.size(); ++i) {
            threads_.emplace_back([this, i] { poll_loop(i); });
        }
    }

    void stop() {
        running_.store(false, std::memory_order_release);
        for (auto& t : threads_) if (t.joinable()) t.join();
        threads_.clear();
    }

    // Consumer side. Takes the oldest event across all rings.
    // Returns false only when stopped and every ring is drained.
    bool next(MarketEvent& out) override {
        for (;;) {
            std::size_t oldest = adapters_.size();
            Nanos best = ~Nanos{0};
            for (std::size_t i = 0; i < rings_.size(); ++i) {
                const MarketEvent* e = rings_[i]->peek();
                if (e && e->recv_ts < best) { best = e->recv_ts; oldest = i; }
            }
            if (oldest < adapters_.size()) {
                rings_[oldest]->pop(out);
                return true;
            }
            if (!running_.load(std::memory_order_acquire)) return false;
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }

    const char* describe() const override { return "live"; }

    const VenueStats& stats(std::size_t venue) const { return *stats_[venue]; }
    std::size_t venue_count() const { return adapters_.size(); }
    const char* venue_name(std::size_t i) const { return adapters_[i]->name(); }
    std::uint64_t dropped(std::size_t i) const { return rings_[i]->push_failures(); }

private:
    void poll_loop(std::size_t idx) {
        HttpClient http;
        IVenueAdapter& ad = *adapters_[idx];
        VenueStats& st = *stats_[idx];

        std::vector<Instr> instruments;
        if (cfg_.poll_btc) instruments.push_back(Instr::BTCINR);
        if (cfg_.poll_eth) instruments.push_back(Instr::ETHINR);

        while (running_.load(std::memory_order_acquire)) {
            const auto round_start = std::chrono::steady_clock::now();

            for (Instr i : instruments) {
                if (!running_.load(std::memory_order_acquire)) break;
                st.polls.fetch_add(1, std::memory_order_relaxed);

                const auto resp = http.get(ad.endpoint(i));
                st.last_rtt_ms.store(resp.rtt_ms, std::memory_order_relaxed);
                if (!resp.ok) {
                    st.errors.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }

                // T1/T2: the response landed, now decode it.
                ParseResult pr = ad.parse(i, resp.body, resp.recv_ns);
                if (!pr.ok) {
                    st.parse_fail.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
                for (const MarketEvent& e : pr.events) rings_[idx]->push(e);
                st.ok.fetch_add(1, std::memory_order_relaxed);
            }

            // Sleep the remainder of the interval, waking often enough to
            // notice a stop request promptly.
            for (;;) {
                if (!running_.load(std::memory_order_acquire)) return;
                const auto elapsed = std::chrono::steady_clock::now() - round_start;
                if (elapsed >= cfg_.interval) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
        }
    }

    LiveConfig cfg_;
    std::vector<std::unique_ptr<IVenueAdapter>> adapters_;
    std::vector<std::unique_ptr<SpscRing<MarketEvent>>> rings_;
    std::vector<std::unique_ptr<VenueStats>> stats_;
    std::vector<std::thread> threads_;
    std::atomic<bool> running_{false};
};

}  // namespace arb
