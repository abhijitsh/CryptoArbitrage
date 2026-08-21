// engine.io v4 / socket.io v4 framing, just enough of it.
//
// CoinDCX does not speak raw WebSocket. It speaks socket.io, which is a
// protocol on top of a protocol: engine.io frames the transport, socket.io
// frames the events inside it. Both are prefix-digit encodings with no length
// fields, so the whole thing is string surgery — which is why it lives here
// and not smeared through the adapter.
//
// Observed on the wire, 2026-08-21:
//
//   S: 0{"sid":"...","upgrades":[],"pingInterval":25000,"pingTimeout":20000}
//   C: 40                                    open the default namespace
//   S: 40{"sid":"..."}                       namespace confirmed
//   C: 42["join",{"channelName":"I-BTC_INR@orderbook@20"}]
//   S: 42["depth-update",{"event":...,"data":"{...}"}]
//   S: 2      <- engine.io PING
//   C: 3      <- we MUST answer PONG or the server drops us at pingTimeout
//
// The ping is the part that bites. pingInterval is 25 s and pingTimeout 20 s,
// so a client that ignores "2" looks alive to itself and is silently killed
// 45 seconds in, which reads exactly like a flaky venue and is not one.
#pragma once

#include <string>
#include <string_view>

namespace arb {
namespace sio {

// engine.io packet types, as the leading ASCII digit.
enum class Packet {
    Open    = '0',
    Close   = '1',
    Ping    = '2',
    Pong    = '3',
    Message = '4',   // a socket.io packet is nested inside this
    Other   = 0,
};

inline Packet packet_of(std::string_view f) noexcept {
    if (f.empty()) return Packet::Other;
    switch (f[0]) {
        case '0': return Packet::Open;
        case '1': return Packet::Close;
        case '2': return Packet::Ping;
        case '3': return Packet::Pong;
        case '4': return Packet::Message;
        default:  return Packet::Other;
    }
}

// socket.io sub-types, the second digit of a "4x" frame.
inline constexpr std::string_view kConnect = "40";   // open namespace
inline constexpr std::string_view kEvent   = "42";   // ["name", payload]
inline constexpr std::string_view kPong    = "3";

inline bool is_event(std::string_view f) noexcept {
    return f.size() > 2 && f.compare(0, 2, kEvent) == 0;
}
inline bool is_connect_ack(std::string_view f) noexcept {
    return f.size() >= 2 && f.compare(0, 2, kConnect) == 0;
}

// Build   42["<event>",<json>]
inline std::string emit(std::string_view event, std::string_view json_payload) {
    std::string s;
    s.reserve(event.size() + json_payload.size() + 8);
    s += "42[\"";
    s += event;
    s += "\",";
    s += json_payload;
    s += "]";
    return s;
}

// CoinDCX subscribes by emitting `join` with a channel name.
inline std::string join(std::string_view channel) {
    std::string p;
    p.reserve(channel.size() + 24);
    p += "{\"channelName\":\"";
    p += channel;
    p += "\"}";
    return emit("join", p);
}

// Split  42["name",{...}]  into name and the raw JSON payload.
//
// Deliberately not a JSON parse of the outer array: the payload is handed on
// as a string slice so the adapter parses it exactly once. Returns false on
// anything that does not match the shape, because a malformed frame must be
// dropped rather than guessed at.
inline bool split_event(std::string_view frame,
                        std::string_view& name,
                        std::string_view& payload) noexcept {
    if (!is_event(frame)) return false;
    std::size_t i = 2;
    if (i >= frame.size() || frame[i] != '[') return false;
    ++i;
    if (i >= frame.size() || frame[i] != '"') return false;
    const std::size_t name_begin = ++i;
    while (i < frame.size() && frame[i] != '"') {
        if (frame[i] == '\\') ++i;               // event names are plain, but be safe
        ++i;
    }
    if (i >= frame.size()) return false;
    name = frame.substr(name_begin, i - name_begin);
    ++i;                                          // closing quote
    if (i >= frame.size() || frame[i] != ',') return false;
    ++i;
    if (frame.back() != ']') return false;
    payload = frame.substr(i, frame.size() - i - 1);
    return !payload.empty();
}

}  // namespace sio
}  // namespace arb
