// The venue adapter interface.
//
// Every exchange-specific quirk lives behind this and nowhere else. Adding a
// fourth venue should create one new file and touch nothing above it.
//
// The transport is deliberately separate from the parsing. CoinDCX publishes
// snapshot-plus-delta over a socket.io WebSocket; Zebpay and WazirX publish
// full snapshots over plain REST. Those are different transports feeding the
// same MarketEvent, so the parser does not know or care how bytes arrived.
#pragma once

#include <span>
#include <string>
#include <vector>

#include "../../core/market_event.hpp"

namespace arb {

// Result of parsing one payload from a venue.
struct ParseResult {
    bool ok = false;
    std::string error;
    std::vector<MarketEvent> events;
};

class IVenueAdapter {
public:
    virtual ~IVenueAdapter() = default;

    virtual Venue venue() const = 0;
    virtual FeedModel model() const = 0;

    // URL to poll (REST) or subscribe to (WebSocket) for one instrument.
    virtual std::string endpoint(Instr i) const = 0;

    // Turn one raw payload into zero or more events.
    // recv is our own receive timestamp — the only clock we trust for latency.
    virtual ParseResult parse(Instr i, const std::string& payload, Nanos recv) = 0;

    virtual const char* name() const = 0;
};

// ---- shared parsing helpers ------------------------------------------------

// Decimal string to Paise, digit by digit.
//
// Deliberately NOT strtod-then-multiply: "6716040.00" through a double and
// back can land a hair below the integer, and truncation then silently loses a
// paisa on every level of every book. Prices are the one thing that must be
// exact, so they never touch a float.
inline bool parse_paise(const char* s, std::size_t n, Paise& out) {
    Paise whole = 0;
    int frac = 0, frac_digits = 0;
    bool seen_dot = false, any = false;
    std::size_t i = 0;

    while (i < n && (s[i] == ' ' || s[i] == '"')) ++i;
    for (; i < n; ++i) {
        const char c = s[i];
        if (c == '.') {
            if (seen_dot) return false;
            seen_dot = true;
            continue;
        }
        if (c < '0' || c > '9') break;
        any = true;
        if (!seen_dot) {
            whole = whole * 10 + (c - '0');
        } else if (frac_digits < 2) {
            frac = frac * 10 + (c - '0');
            ++frac_digits;
        }
        // Digits beyond two decimal places are dropped: a paisa is the
        // smallest unit that exists, and venues sometimes quote more.
    }
    if (!any) return false;
    while (frac_digits < 2) { frac *= 10; ++frac_digits; }
    out = whole * 100 + frac;
    return true;
}

// Decimal string to Qty at 1e8 scale, same digit-wise approach.
inline bool parse_qty(const char* s, std::size_t n, Qty& out) {
    Qty whole = 0, frac = 0;
    int frac_digits = 0;
    bool seen_dot = false, any = false;
    std::size_t i = 0;

    while (i < n && (s[i] == ' ' || s[i] == '"')) ++i;
    for (; i < n; ++i) {
        const char c = s[i];
        if (c == '.') {
            if (seen_dot) return false;
            seen_dot = true;
            continue;
        }
        if (c < '0' || c > '9') break;
        any = true;
        if (!seen_dot) {
            whole = whole * 10 + (c - '0');
        } else if (frac_digits < 8) {
            frac = frac * 10 + (c - '0');
            ++frac_digits;
        }
    }
    if (!any) return false;
    while (frac_digits < 8) { frac *= 10; ++frac_digits; }
    out = whole * kQtyScale + frac;
    return true;
}

}  // namespace arb
