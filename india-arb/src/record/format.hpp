// The recorded event log format.
//
// One format, written by the recorder and read by the replayer. There is no
// conversion step between them, because a conversion step is somewhere for a
// bug to hide and this file is the only copy of data that cannot be recreated.
//
// Events are written as raw MarketEvent structs. That wastes space on deltas
// (which carry two unused 64-level arrays) but buys three things worth more:
// writing is a single memcpy that cannot block the feed thread, reading is a
// single read with no parsing, and a replayed file reconstructs bit-identical
// books by construction rather than by careful serialization code.
//
// If the size ever matters, compress the file at rest — do not complicate the
// format.
#pragma once

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

#include "../core/market_event.hpp"

namespace arb {

inline constexpr std::uint32_t kMagic   = 0x41524231;  // "ARB1"
inline constexpr std::uint16_t kVersion = 1;

// How the data in this file was obtained.
//
// Recorded in the header because it cannot be recovered from the events, and
// because pooling the two eras silently reintroduces a confound the project
// has already paid for. Under REST every venue was sampled on a 5 s timer, so
// a book was on average ~2.6 s stale and a quote could sit unchanged simply
// because nobody looked. Under WebSocket the two analysed venues push, so
// silence means the book did not change. Comparing a measurement from one era
// against the other turns a sampling interval into apparent edge.
//
// This occupies the header's reserved word, so the format and version are
// unchanged and every file written before 2026-08-21 still reads — it reports
// Unknown, which is honest: those files predate the distinction being tracked.
enum class FeedEra : std::uint64_t {
    Unknown   = 0,   // written before this field existed
    RestPoll  = 1,   // every venue polled on a timer
    WebSocket = 2,   // CoinDCX + WazirX pushed; Zebpay polled, monitor only
};

inline constexpr const char* name(FeedEra e) noexcept {
    switch (e) {
        case FeedEra::RestPoll:  return "rest-poll";
        case FeedEra::WebSocket: return "websocket";
        case FeedEra::Unknown:   return "unknown";
    }
    return "?";
}

struct FileHeader {
    std::uint32_t magic   = kMagic;
    std::uint16_t version = kVersion;
    std::uint16_t event_size = sizeof(MarketEvent);
    std::uint64_t started_wall_ms = 0;
    FeedEra       feed_era = FeedEra::Unknown;   // was `reserved`; same 8 bytes
};

static_assert(sizeof(FileHeader) == 24, "header layout is part of the format");

// Reader. Returns events in the order they were written, which is the order
// they were received.
class EventFileReader {
public:
    // Which era this file came from. Files written before the field existed
    // report Unknown rather than guessing.
    FeedEra era() const noexcept { return era_; }

    ~EventFileReader() { close(); }

    bool open(const std::string& path, std::string& err) {
        close();
        f_ = std::fopen(path.c_str(), "rb");
        if (!f_) { err = "cannot open " + path; return false; }

        FileHeader h{};
        if (std::fread(&h, sizeof(h), 1, f_) != 1) { err = "truncated header"; close(); return false; }
        if (h.magic != kMagic)  { err = "not an ARB1 file"; close(); return false; }
        if (h.version != kVersion) {
            err = "version " + std::to_string(h.version) + ", expected " + std::to_string(kVersion);
            close(); return false;
        }
        era_ = h.feed_era;
        if (h.event_size != sizeof(MarketEvent)) {
            // MarketEvent changed shape since this file was written. Refuse
            // rather than reinterpret bytes as the wrong struct.
            err = "event size " + std::to_string(h.event_size) + ", this build expects " +
                  std::to_string(sizeof(MarketEvent));
            close(); return false;
        }
        header_ = h;
        return true;
    }

    bool read(MarketEvent& out) {
        if (!f_) return false;
        if (std::fread(&out, sizeof(out), 1, f_) != 1) return false;
        ++count_;
        return true;
    }

    void close() {
        if (f_) { std::fclose(f_); f_ = nullptr; }
    }

    const FileHeader& header() const noexcept { return header_; }
    std::uint64_t count() const noexcept { return count_; }

private:
    std::FILE* f_ = nullptr;
    FeedEra era_ = FeedEra::Unknown;
    FileHeader header_{};
    std::uint64_t count_ = 0;


};

// Writer. Append-only. Intended to run on its own thread so a slow disk can
// never stall the feed.
class EventFileWriter {
public:
    ~EventFileWriter() { close(); }

    bool open(const std::string& path, std::uint64_t wall_ms, std::string& err,
              FeedEra era = FeedEra::Unknown) {
        close();
        f_ = std::fopen(path.c_str(), "wb");
        if (!f_) { err = "cannot create " + path; return false; }
        FileHeader h{};
        h.started_wall_ms = wall_ms;
        h.feed_era        = era;
        if (std::fwrite(&h, sizeof(h), 1, f_) != 1) { err = "header write failed"; close(); return false; }
        return true;
    }

    bool write(const MarketEvent& e) {
        if (!f_) return false;
        if (std::fwrite(&e, sizeof(e), 1, f_) != 1) return false;
        ++count_;
        return true;
    }

    void flush() { if (f_) std::fflush(f_); }

    void close() {
        if (f_) { std::fflush(f_); std::fclose(f_); f_ = nullptr; }
    }

    std::uint64_t count() const noexcept { return count_; }

private:
    std::FILE* f_ = nullptr;
    std::uint64_t count_ = 0;
};

}  // namespace arb
