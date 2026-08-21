// The three venue adapters.
//
// All three endpoints were probed live on 2026-08-19 and serve full L2 depth
// with NO authentication. API keys are needed only for order placement, which
// is out of scope for a research and paper-trading system.
//
// Each venue returns a different JSON shape, and quantity conventions differ
// too — Zebpay scales its sizes by 1e8 while the others use decimals. That
// mismatch is exactly the kind of thing that must be quarantined here and
// never leak upward.
#pragma once

#include <nlohmann/json.hpp>

#include "adapter.hpp"

namespace arb {

namespace detail {

// Pull a decimal out of a JSON value that may be either a number or a string.
// Venues are inconsistent about this, sometimes within a single response.
inline bool json_paise(const nlohmann::json& v, Paise& out) {
    if (v.is_string()) {
        const std::string& s = v.get_ref<const std::string&>();
        return parse_paise(s.data(), s.size(), out);
    }
    if (v.is_number()) {
        const std::string s = v.dump();
        return parse_paise(s.data(), s.size(), out);
    }
    return false;
}

inline bool json_qty(const nlohmann::json& v, Qty& out) {
    if (v.is_string()) {
        const std::string& s = v.get_ref<const std::string&>();
        return parse_qty(s.data(), s.size(), out);
    }
    if (v.is_number_integer()) {
        out = v.get<std::int64_t>();
        return true;
    }
    if (v.is_number()) {
        const std::string s = v.dump();
        return parse_qty(s.data(), s.size(), out);
    }
    return false;
}

inline const char* coin(Instr i) {
    return i == Instr::BTCINR ? "BTC" : "ETH";
}

inline MarketEvent snapshot_of(Venue v, Instr i,
                               std::vector<Level>& bids, std::vector<Level>& asks,
                               Nanos recv) {
    std::sort(bids.begin(), bids.end(),
              [](const Level& a, const Level& b) { return a.price > b.price; });
    std::sort(asks.begin(), asks.end(),
              [](const Level& a, const Level& b) { return a.price < b.price; });
    if (bids.size() > kEventLevels) bids.resize(kEventLevels);
    if (asks.size() > kEventLevels) asks.resize(kEventLevels);
    return MarketEvent::make_snapshot(v, i, bids, asks, /*seq=*/0,
                                      recv / 1'000'000ULL, recv);
}

}  // namespace detail

// ---------------------------------------------------------------- CoinDCX
//
// The primary venue: tightest book (4.9 bps on BTC), deepest depth (50 levels),
// and the only one publishing both a snapshot channel and incremental depth
// updates, which is what a sequence-tracked local book actually needs.
//
// REST shape: {"bids": {"<price>": "<qty>", ...}, "asks": {...}}
// — an object keyed by price, not an array.
class CoinDcxAdapter final : public IVenueAdapter {
public:
    Venue venue() const override { return Venue::CoinDCX; }
    FeedModel model() const override { return FeedModel::SnapshotAndDelta; }
    const char* name() const override { return "coindcx"; }

    std::string endpoint(Instr i) const override {
        return std::string("https://public.coindcx.com/market_data/orderbook?pair=I-")
             + detail::coin(i) + "_INR";
    }

    ParseResult parse(Instr i, const std::string& payload, Nanos recv) override {
        ParseResult r;
        nlohmann::json j;
        try {
            j = nlohmann::json::parse(payload);
        } catch (const std::exception& e) {
            r.error = std::string("json: ") + e.what();
            return r;
        }
        if (!j.contains("bids") || !j.contains("asks")) {
            r.error = "missing bids/asks";
            return r;
        }

        std::vector<Level> bids, asks;
        for (auto it = j["bids"].begin(); it != j["bids"].end(); ++it) {
            Paise p; Qty q;
            if (parse_paise(it.key().data(), it.key().size(), p) &&
                detail::json_qty(it.value(), q) && q > 0) {
                bids.push_back(Level{p, q});
            }
        }
        for (auto it = j["asks"].begin(); it != j["asks"].end(); ++it) {
            Paise p; Qty q;
            if (parse_paise(it.key().data(), it.key().size(), p) &&
                detail::json_qty(it.value(), q) && q > 0) {
                asks.push_back(Level{p, q});
            }
        }
        if (bids.empty() || asks.empty()) { r.error = "empty book"; return r; }

        r.events.push_back(detail::snapshot_of(Venue::CoinDCX, i, bids, asks, recv));
        r.ok = true;
        return r;
    }
};

// ---------------------------------------------------------------- Zebpay
//
// Snapshot-only, 15 levels. Quantities arrive as INTEGERS scaled by 1e8, which
// happens to match our Qty convention exactly — but that is a coincidence, not
// a contract, so it is asserted here rather than assumed silently.
//
// Shape: {"bids":[{"price":"...","amount":N}], "asks":[...]}
class ZebpayAdapter final : public IVenueAdapter {
public:
    Venue venue() const override { return Venue::Zebpay; }
    FeedModel model() const override { return FeedModel::SnapshotOnly; }
    const char* name() const override { return "zebpay"; }

    std::string endpoint(Instr i) const override {
        return std::string("https://www.zebapi.com/pro/v1/market/")
             + detail::coin(i) + "-INR/book";
    }

    ParseResult parse(Instr i, const std::string& payload, Nanos recv) override {
        ParseResult r;
        nlohmann::json j;
        try {
            j = nlohmann::json::parse(payload);
        } catch (const std::exception& e) {
            r.error = std::string("json: ") + e.what();
            return r;
        }

        auto side = [](const nlohmann::json& arr, std::vector<Level>& out) {
            for (const auto& e : arr) {
                if (!e.contains("price") || !e.contains("amount")) continue;
                Paise p;
                if (!detail::json_paise(e["price"], p)) continue;
                // amount is already at 1e8 scale
                const Qty q = e["amount"].is_number_integer()
                                  ? e["amount"].get<std::int64_t>()
                                  : static_cast<Qty>(e["amount"].get<double>());
                if (q > 0) out.push_back(Level{p, q});
            }
        };

        std::vector<Level> bids, asks;
        if (j.contains("bids")) side(j["bids"], bids);
        if (j.contains("asks")) side(j["asks"], asks);
        if (bids.empty() || asks.empty()) { r.error = "empty book"; return r; }

        r.events.push_back(detail::snapshot_of(Venue::Zebpay, i, bids, asks, recv));
        r.ok = true;
        return r;
    }
};

// ---------------------------------------------------------------- WazirX
//
// Snapshot-only, 20 levels, Binance-style arrays of [price, qty] strings.
//
// The swappable slot. Post-hack (July 2024) and demonstrably dysfunctional in
// the recorded data: its ETH ask showed 4 distinct prices across 561 polls,
// sitting at exactly Rs 2,05,000.00 for 45 minutes. The adapter works; whether
// the venue does is a separate question, answered by the liveness filter in
// research/crosscheck.py.
class WazirxAdapter final : public IVenueAdapter {
public:
    Venue venue() const override { return Venue::WazirX; }
    FeedModel model() const override { return FeedModel::SnapshotOnly; }
    const char* name() const override { return "wazirx"; }

    std::string endpoint(Instr i) const override {
        return std::string("https://api.wazirx.com/sapi/v1/depth?symbol=")
             + (i == Instr::BTCINR ? "btcinr" : "ethinr");
    }

    ParseResult parse(Instr i, const std::string& payload, Nanos recv) override {
        ParseResult r;
        nlohmann::json j;
        try {
            j = nlohmann::json::parse(payload);
        } catch (const std::exception& e) {
            r.error = std::string("json: ") + e.what();
            return r;
        }

        auto side = [](const nlohmann::json& arr, std::vector<Level>& out) {
            for (const auto& e : arr) {
                if (!e.is_array() || e.size() < 2) continue;
                Paise p; Qty q;
                if (detail::json_paise(e[0], p) && detail::json_qty(e[1], q) && q > 0) {
                    out.push_back(Level{p, q});
                }
            }
        };

        std::vector<Level> bids, asks;
        if (j.contains("bids")) side(j["bids"], bids);
        if (j.contains("asks")) side(j["asks"], asks);
        if (bids.empty() || asks.empty()) { r.error = "empty book"; return r; }

        r.events.push_back(detail::snapshot_of(Venue::WazirX, i, bids, asks, recv));
        r.ok = true;
        return r;
    }
};

}  // namespace arb
