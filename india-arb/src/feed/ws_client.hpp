// TLS WebSocket transport: connect, heartbeat, reconnect.
//
// This replaces the REST poller. The difference is not a speed tweak, it is a
// change of kind: a poller asks "what does the book look like now?" every N
// seconds and gets an answer that is on average N/2 old, while a socket is told
// what changed at the moment it changed. Measured against these venues the
// poller ran a 5,000 ms interval on top of a 76 ms round trip, so mean book
// staleness was ~2.6 s. A pushed delta arrives one network leg after the event.
//
// It also buys the thing the whole order book was designed around and could
// never previously exercise: CoinDCX numbers its depth updates, so sequence
// gaps become detectable facts rather than an untested code path.
//
// One lws_context for the process, one connection per venue, each owned by the
// thread that drains it. libwebsockets is callback-driven and NOT thread safe
// per context, so the rule here is strict: a connection is touched only by its
// own thread, and the only thing crossing a thread boundary is the SPSC ring
// that the parsed events go into.
#pragma once

#include <atomic>
#include <chrono>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include <libwebsockets.h>

#include "../core/clock.hpp"

namespace arb {

// What the transport hands upward. Text frames only — none of these venues
// send binary, and a binary frame here means we misread the protocol.
using WsOnText    = std::function<void(const std::string&, Nanos recv)>;
using WsOnConnect = std::function<void()>;
using WsOnClose   = std::function<void(const std::string& why)>;

struct WsConfig {
    std::string host;          // "stream.coindcx.com"
    std::string path;          // "/socket.io/?EIO=4&transport=websocket"
    int         port = 443;
    bool        tls  = true;

    // Reconnect backoff. Exponential, capped, because a venue that is down
    // stays down for minutes and hammering it is both rude and pointless.
    std::chrono::milliseconds backoff_initial{1000};
    std::chrono::milliseconds backoff_max{60000};

    // Protocol-level ping if the venue has no application heartbeat of its
    // own. CoinDCX drives its own engine.io ping; WazirX does not.
    std::chrono::seconds ping_interval{20};
    std::chrono::seconds idle_timeout{90};
};

class WsClient {
public:
    WsClient(WsConfig cfg, WsOnText on_text,
             WsOnConnect on_connect = {}, WsOnClose on_close = {})
        : cfg_(std::move(cfg)),
          on_text_(std::move(on_text)),
          on_connect_(std::move(on_connect)),
          on_close_(std::move(on_close)),
          backoff_(cfg_.backoff_initial) {}

    ~WsClient() { stop(); }   // stop() tears the context down, exactly once

    WsClient(const WsClient&)            = delete;
    WsClient& operator=(const WsClient&) = delete;

    // Global libwebsockets log control. Off by default: lws is chatty at
    // NOTICE and this program's stdout is a data channel, not a log.
    static void quiet() { lws_set_log_level(LLL_ERR | LLL_WARN, nullptr); }

    bool connected() const noexcept { return wsi_ != nullptr && established_; }

    // Queue a text frame. libwebsockets requires LWS_PRE bytes of scratch in
    // front of every payload, which is the single most common way to corrupt
    // an lws send, so the padding is allocated here and never by callers.
    void send_text(const std::string& s) {
        std::vector<unsigned char> buf(LWS_PRE + s.size());
        std::memcpy(buf.data() + LWS_PRE, s.data(), s.size());
        out_.push_back(std::move(buf));
        if (wsi_) lws_callback_on_writable(wsi_);
    }

    // Drive the connection for up to `budget`. Call in a loop from the owning
    // thread. Handles the connect, the reconnect, and the service pump.
    void poll(std::chrono::milliseconds budget) {
        if (stop_.load(std::memory_order_acquire)) return;
        if (!ctx_ && !create_context()) return;

        if (!wsi_ && !connecting_) {
            const auto now = std::chrono::steady_clock::now();
            if (now >= next_attempt_) attempt_connect();
        }
        lws_service(ctx_, static_cast<int>(budget.count()));

        // A venue can hold a socket open and say nothing at all, which looks
        // identical to a healthy quiet market from inside lws. Treat silence
        // past the idle timeout as a dead connection and force a reconnect.
        if (established_ && last_rx_ != Nanos{0}) {
            const auto quiet_ns = now_ns() - last_rx_;
            const Nanos limit = static_cast<Nanos>(cfg_.idle_timeout.count()) * 1'000'000'000ULL;
            if (quiet_ns > limit) {
                note_close("idle timeout");
                if (wsi_) lws_set_timeout(wsi_, PENDING_TIMEOUT_USER_OK, LWS_TO_KILL_ASYNC);
            }
        }
    }

    // Shut down with a BOUNDED drain.
    //
    // lws_context_destroy() expects its connections to have been closed and
    // serviced; calling it with a live wsi could block indefinitely, which is
    // exactly what happened — the recorder wrote its data correctly and then
    // hung forever on exit, and every capture had to be killed. Asking for the
    // close is not enough on its own, because the close only completes while
    // the event loop is being serviced. So: request the close, then pump the
    // loop a bounded number of times to let it land, then destroy once.
    //
    // Bounded rather than "until closed": a venue that never acknowledges must
    // not be able to hold the process open. Roughly 1 s of grace, then go.
    void stop() {
        if (stopped_) return;
        stopped_ = true;
        stop_.store(true, std::memory_order_release);

        if (ctx_) {
            if (wsi_) {
                lws_set_timeout(wsi_, PENDING_TIMEOUT_USER_OK, LWS_TO_KILL_ASYNC);
                lws_callback_on_writable(wsi_);
            }
            for (int i = 0; i < 50 && wsi_ != nullptr; ++i) {
                lws_service(ctx_, 20);
            }
        }
        destroy_context();
    }

    // ---- counters, reported by the recorder rather than logged from here
    std::uint64_t frames()      const noexcept { return frames_; }
    std::uint64_t reconnects()  const noexcept { return reconnects_; }
    Nanos         last_rx()     const noexcept { return last_rx_; }

private:
    // ---- lws plumbing ------------------------------------------------------

    static int callback(struct lws* wsi, enum lws_callback_reasons reason,
                        void* user, void* in, std::size_t len) {
        auto* self = static_cast<WsClient*>(lws_wsi_user(wsi));
        if (!self) self = static_cast<WsClient*>(user);
        if (!self) return 0;
        return self->on_callback(wsi, reason, in, len);
    }

    int on_callback(struct lws* wsi, enum lws_callback_reasons reason,
                    void* in, std::size_t len) {
        switch (reason) {
            case LWS_CALLBACK_CLIENT_ESTABLISHED:
                wsi_          = wsi;
                established_  = true;
                connecting_   = false;
                backoff_      = cfg_.backoff_initial;   // reset only on success
                last_rx_      = now_ns();
                if (on_connect_) on_connect_();
                return 0;

            case LWS_CALLBACK_CLIENT_RECEIVE: {
                last_rx_ = now_ns();
                const char* p = static_cast<const char*>(in);
                rx_.append(p, len);
                // A frame can arrive in fragments. Only a complete final
                // fragment is a message; appending blindly would hand the
                // parser half a JSON object.
                if (lws_is_final_fragment(wsi) && lws_remaining_packet_payload(wsi) == 0) {
                    ++frames_;
                    if (on_text_) on_text_(rx_, last_rx_);
                    rx_.clear();
                }
                return 0;
            }

            case LWS_CALLBACK_CLIENT_WRITEABLE: {
                if (out_.empty()) return 0;
                auto& b = out_.front();
                const int n = lws_write(wsi, b.data() + LWS_PRE,
                                        b.size() - LWS_PRE, LWS_WRITE_TEXT);
                if (n < 0) return -1;
                out_.erase(out_.begin());
                if (!out_.empty()) lws_callback_on_writable(wsi);
                return 0;
            }

            case LWS_CALLBACK_CLIENT_CONNECTION_ERROR:
                note_close(in ? std::string(static_cast<const char*>(in), len)
                              : std::string("connection error"));
                return 0;

            case LWS_CALLBACK_CLIENT_CLOSED:
                note_close("closed by peer");
                return 0;

            default:
                return 0;
        }
    }

    void note_close(const std::string& why) {
        const bool was = established_ || connecting_;
        wsi_         = nullptr;
        established_ = false;
        connecting_  = false;
        rx_.clear();
        out_.clear();
        if (was) {
            ++reconnects_;
            if (on_close_) on_close_(why);
        }
        next_attempt_ = std::chrono::steady_clock::now() + backoff_;
        backoff_ = std::min(cfg_.backoff_max, backoff_ * 2);
    }

    bool create_context() {
        lws_context_creation_info info{};
        info.port      = CONTEXT_PORT_NO_LISTEN;
        info.protocols = protocols_;
        info.options   = LWS_SERVER_OPTION_DO_SSL_GLOBAL_INIT;
        info.gid       = static_cast<gid_t>(-1);
        info.uid       = static_cast<uid_t>(-1);
        // Keepalive. lws 4.x replaced ws_ping_pong_interval with a retry and
        // idle policy: send a PING after this many seconds of silence, and
        // hang up if the PONG does not come back. Without it a dead TCP
        // connection looks exactly like a quiet market.
        idle_.secs_since_valid_ping   = static_cast<uint16_t>(cfg_.ping_interval.count());
        idle_.secs_since_valid_hangup = static_cast<uint16_t>(cfg_.idle_timeout.count());
        info.retry_and_idle_policy    = &idle_;
        ctx_ = lws_create_context(&info);
        return ctx_ != nullptr;
    }

    void destroy_context() {
        if (ctx_) { lws_context_destroy(ctx_); ctx_ = nullptr; }
    }

    void attempt_connect() {
        lws_client_connect_info ci{};
        ci.context        = ctx_;
        ci.address        = cfg_.host.c_str();
        ci.port           = cfg_.port;
        ci.path           = cfg_.path.c_str();
        ci.host           = cfg_.host.c_str();
        ci.origin         = cfg_.host.c_str();
        ci.protocol       = nullptr;              // no subprotocol negotiation
        ci.ssl_connection = cfg_.tls ? LCCSCF_USE_SSL : 0;
        ci.userdata       = this;
        connecting_       = true;
        if (!lws_client_connect_via_info(&ci)) note_close("connect failed");
    }

    WsConfig    cfg_;
    WsOnText    on_text_;
    WsOnConnect on_connect_;
    WsOnClose   on_close_;

    lws_context* ctx_ = nullptr;
    struct lws*  wsi_ = nullptr;
    bool established_ = false;
    bool connecting_  = false;
    bool stopped_     = false;

    std::string rx_;
    std::vector<std::vector<unsigned char>> out_;

    std::chrono::milliseconds backoff_;
    std::chrono::steady_clock::time_point next_attempt_{};
    std::atomic<bool> stop_{false};

    lws_retry_bo_t idle_{};

    std::uint64_t frames_ = 0, reconnects_ = 0;
    Nanos last_rx_ = 0;

    static const lws_protocols protocols_[];
};

inline const lws_protocols WsClient::protocols_[] = {
    {"arb-ws", &WsClient::callback, 0, 1 << 16, 0, nullptr, 0},
    LWS_PROTOCOL_LIST_TERM
};

}  // namespace arb
