// WebSocket venue adapters.
//
// Every shape below was read off the live wire on 2026-08-21, not off a
// documentation page. That distinction has already cost this project once:
// ZebPay's published `socket.zebapi.com` endpoint 404s on every path, and its
// own reference client points at `ws-feed.zebpay.com`, which no longer
// resolves at all. Documentation describes an exchange's intentions; only the
// socket describes its behaviour.
//
// The two venues differ in kind, not in detail, and the book has to be told
// which it is talking to:
//
//   CoinDCX  incremental deltas, numbered. `vs` increments by exactly 1, so a
//            gap is a fact rather than a suspicion. Needs a REST seed, because
//            the socket never sends a snapshot — see ws_source.hpp.
//
//   WazirX   full snapshots, unnumbered, roughly every 3 s. Nothing to gap and
//            nothing to seed; each message replaces the book outright.
#pragma once

#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "adapter.hpp"

namespace arb {

// ---------------------------------------------------------------- CoinDCX
//
// Transport: socket.io v4 at stream.coindcx.com.
// Subscribe: emit `join` with channelName "I-BTC_INR@orderbook@20".
//
// Observed event, with the payload double-encoded — `data` is a JSON *string*
// containing JSON, so it is parsed twice. That is not a quirk worth hiding:
// it is exactly the kind of thing that belongs quarantined in an adapter.
//
//   42["depth-update",{"event":"depth-update","data":"{
//        \"ts\":1787253756544, \"vs\":61415980,
//        \"asks\":{\"7164516.1\":\"0.025953\"},
//        \"bids\":{\"7126761.6\":\"0.00007\"},
//        \"E\":1787253756539, \"s\":\"BTCINR\" }"}]
//
// A quantity of "0.0" is a DELETION, not a zero-size order. The book's
// apply_delta already treats qty == 0 as removal, so this maps straight
// through with no special case.
class CoinDcxWsAdapter final : public IVenueAdapter {
public:
    Venue venue() const override { return Venue::CoinDCX; }
    FeedModel model() const override { return FeedModel::SnapshotAndDelta; }
    const char* name() const override { return "coindcx-ws"; }

    // The socket endpoint is per-connection, not per-instrument; instruments
    // are selected by channel. Returned here so the interface stays uniform.
    std::string endpoint(Instr) const override {
        return "wss://stream.coindcx.com/socket.io/?EIO=4&transport=websocket";
    }

    static std::string channel(Instr i) {
        return std::string("I-") + detail::coin(i) + "_INR@orderbook@20";
    }

    // The REST seed. The socket carries no snapshot, so the book is bootstrapped
    // from this once per connect and once per detected gap — and never otherwise.
    static std::string seed_endpoint(Instr i) {
        return std::string("https://public.coindcx.com/market_data/orderbook?pair=I-")
             + detail::coin(i) + "_INR";
    }

    // `payload` is the inner object of the socket.io event, i.e. the value of
    // the "data" key already unwrapped by the caller.
    ParseResult parse(Instr i, const std::string& payload, Nanos recv) override {
        ParseResult r;
        nlohmann::json j;
        try {
            j = nlohmann::json::parse(payload);
        } catch (const std::exception& e) {
            r.error = std::string("json: ") + e.what();
            return r;
        }

        // Guard against being handed another instrument's stream. One socket
        // carries every channel we joined, so this is a real possibility
        // rather than a defensive flourish.
        if (j.contains("s") && j["s"].is_string()) {
            const std::string sym = j["s"].get<std::string>();
            if (sym != expected_symbol(i)) { r.error = "symbol mismatch"; return r; }
        }

        std::uint64_t seq = 0;
        if (j.contains("vs") && j["vs"].is_number_unsigned()) {
            seq = j["vs"].get<std::uint64_t>();
        }
        std::uint64_t exch_ms = 0;
        if (j.contains("E") && j["E"].is_number_unsigned()) {
            exch_ms = j["E"].get<std::uint64_t>();
        } else if (j.contains("ts") && j["ts"].is_number_unsigned()) {
            exch_ms = j["ts"].get<std::uint64_t>();
        }

        // One delta event per changed level. The sequence number belongs to the
        // MESSAGE, not the level, so every level in one message carries the
        // same seq — and the book must therefore accept a repeat of the
        // current seq rather than treating it as a duplicate. See emit_side.
        emit_side(r, j, "bids", Side::Bid, i, seq, exch_ms, recv);
        emit_side(r, j, "asks", Side::Ask, i, seq, exch_ms, recv);

        if (r.events.empty()) {
            // A correctly numbered message that changed no levels. It must be
            // reported, not swallowed: dropping it silently makes the next
            // message look like seq+2, i.e. a packet loss that never happened.
            MarketEvent hb;
            hb.venue = Venue::CoinDCX; hb.instr = i;
            hb.kind = EventKind::Heartbeat;
            hb.seq = seq; hb.exch_ts_ms = exch_ms; hb.recv_ts = recv;
            r.events.push_back(hb);
            r.ok = true;
            return r;
        }
        r.ok = true;
        return r;
    }

private:
    static const char* expected_symbol(Instr i) {
        return i == Instr::BTCINR ? "BTCINR" : "ETHINR";
    }

    static void emit_side(ParseResult& r, const nlohmann::json& j, const char* key,
                          Side side, Instr i, std::uint64_t seq,
                          std::uint64_t exch_ms, Nanos recv) {
        if (!j.contains(key) || !j[key].is_object()) return;
        for (auto it = j[key].begin(); it != j[key].end(); ++it) {
            Paise p;
            if (!parse_paise(it.key().data(), it.key().size(), p)) continue;
            Qty q;
            if (!detail::json_qty(it.value(), q)) continue;
            r.events.push_back(
                MarketEvent::make_delta(Venue::CoinDCX, i, side, p, q, seq, exch_ms, recv));
        }
    }
};

// ---------------------------------------------------------------- WazirX
//
// Transport: raw WebSocket at stream.wazirx.com/stream. No socket.io.
// Subscribe: {"event":"subscribe","streams":["btcinr@depth","ethinr@depth"]}
//
// On connect it volunteers {"data":{"timeout_duration":1800},"event":"connected"},
// which is a 30-minute idle cap — the connection is dropped without ceremony
// if we go quiet, so the transport's ping keeps it alive.
//
// Observed depth message:
//   {"data":{"E":1787253835000,"a":[["7134103.0","0.00021"],...],
//            "b":[["7065547.0","0.001"],...],"s":"btcinr"},"stream":"btcinr@depth"}
//
// 17 levels per side, full replacement each time, no sequence number. So every
// message is a Snapshot event with seq 0, and the "does this venue number its
// messages" question is answered honestly rather than by inventing a counter.
class WazirxWsAdapter final : public IVenueAdapter {
public:
    Venue venue() const override { return Venue::WazirX; }
    FeedModel model() const override { return FeedModel::SnapshotOnly; }
    const char* name() const override { return "wazirx-ws"; }

    std::string endpoint(Instr) const override {
        return "wss://stream.wazirx.com/stream";
    }

    static std::string stream(Instr i) {
        return std::string(i == Instr::BTCINR ? "btcinr" : "ethinr") + "@depth";
    }

    // Subscribe for both instruments in one frame.
    static std::string subscribe_all() {
        return R"({"event":"subscribe","streams":["btcinr@depth","ethinr@depth"]})";
    }

    // Which instrument a frame belongs to, or false if it is not a depth frame
    // at all (the "connected" and "subscribed" acknowledgements land here too).
    static bool route(const std::string& frame, Instr& out) {
        nlohmann::json j;
        try {
            j = nlohmann::json::parse(frame);
        } catch (const std::exception&) {
            return false;
        }
        if (!j.contains("data") || !j["data"].is_object()) return false;
        const auto& d = j["data"];
        if (!d.contains("s") || !d["s"].is_string()) return false;
        const std::string s = d["s"].get<std::string>();
        if (s == "btcinr") { out = Instr::BTCINR; return true; }
        if (s == "ethinr") { out = Instr::ETHINR; return true; }
        return false;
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
        if (!j.contains("data") || !j["data"].is_object()) {
            r.error = "no data object";
            return r;
        }
        const auto& d = j["data"];

        std::uint64_t exch_ms = 0;
        if (d.contains("E") && d["E"].is_number_unsigned()) {
            exch_ms = d["E"].get<std::uint64_t>();
        }

        std::vector<Level> bids, asks;
        if (!levels(d, "b", bids) || !levels(d, "a", asks)) {
            r.error = "bad levels";
            return r;
        }
        if (bids.empty() || asks.empty()) { r.error = "empty book"; return r; }

        auto e = detail::snapshot_of(Venue::WazirX, i, bids, asks, recv);
        e.exch_ts_ms = exch_ms ? exch_ms : e.exch_ts_ms;
        r.events.push_back(e);
        r.ok = true;
        return r;
    }

private:
    // WazirX uses arrays of [price, qty] pairs, unlike CoinDCX's price-keyed
    // object. Same information, different shape, quarantined here.
    static bool levels(const nlohmann::json& d, const char* key,
                       std::vector<Level>& out) {
        if (!d.contains(key)) return true;          // a side may legitimately be absent
        if (!d[key].is_array()) return false;
        for (const auto& lv : d[key]) {
            if (!lv.is_array() || lv.size() < 2) continue;
            Paise p; Qty q;
            if (!detail::json_paise(lv[0], p)) continue;
            if (!detail::json_qty(lv[1], q)) continue;
            if (q > 0) out.push_back(Level{p, q});
        }
        return true;
    }
};

}  // namespace arb
