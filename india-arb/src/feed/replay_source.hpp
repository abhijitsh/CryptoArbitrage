// Replay a recorded event log.
//
// This is the backtester's event source. It is deliberately trivial: read the
// next struct, hand it over. All the intelligence about what an event means
// lives in event_source.hpp's apply(), shared with the live path.
//
// Note what this does NOT do: it does not delay, reorder, or interpolate. The
// latency model belongs in the execution simulator, applied at the decision,
// not smeared into the feed. Keeping replay honest and dumb is what makes
// "same input, byte-identical output" hold.
#pragma once

#include <string>

#include "../record/format.hpp"
#include "event_source.hpp"

namespace arb {

class ReplaySource final : public IEventSource {
public:
    bool open(const std::string& path, std::string& err) {
        desc_ = "replay:" + path;
        return reader_.open(path, err);
    }

    bool next(MarketEvent& out) override { return reader_.read(out); }

    const char* describe() const override { return desc_.c_str(); }

    std::uint64_t count() const noexcept { return reader_.count(); }

    // Which feed era produced this file. Surfaced so a caller can refuse
    // to pool a REST-polled recording with a pushed one.
    FeedEra era() const noexcept { return reader_.era(); }

private:
    EventFileReader reader_;
    std::string desc_ = "replay";
};

}  // namespace arb
