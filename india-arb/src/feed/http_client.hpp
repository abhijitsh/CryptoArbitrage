// HTTPS transport, one connection reused per venue thread.
//
// This is the REST transport. It is honest about what it is: a poller, with no
// sequence numbers and a floor on latency set by the round trip (60-120 ms
// measured against these endpoints). CoinDCX also offers snapshot-plus-delta
// over a socket.io WebSocket, which is strictly better and is the next
// transport to write — but it slots in behind IVenueAdapter without any change
// above this layer, which is the point of separating transport from parsing.
//
// Reusing the handle matters: libcurl keeps the TLS session alive, so after
// the first request each poll skips the handshake entirely.
#pragma once

#include <chrono>
#include <string>

#include <curl/curl.h>

#include "../core/clock.hpp"

namespace arb {

class HttpClient {
public:
    HttpClient() {
        curl_ = curl_easy_init();
        if (curl_) {
            curl_easy_setopt(curl_, CURLOPT_WRITEFUNCTION, &HttpClient::sink);
            curl_easy_setopt(curl_, CURLOPT_WRITEDATA, this);
            curl_easy_setopt(curl_, CURLOPT_TIMEOUT_MS, 15'000L);
            curl_easy_setopt(curl_, CURLOPT_CONNECTTIMEOUT_MS, 8'000L);
            curl_easy_setopt(curl_, CURLOPT_USERAGENT, "india-arb/0.1");
            curl_easy_setopt(curl_, CURLOPT_ACCEPT_ENCODING, "");   // gzip
            curl_easy_setopt(curl_, CURLOPT_FOLLOWLOCATION, 1L);
            curl_easy_setopt(curl_, CURLOPT_TCP_NODELAY, 1L);
        }
    }

    ~HttpClient() { if (curl_) curl_easy_cleanup(curl_); }

    HttpClient(const HttpClient&) = delete;
    HttpClient& operator=(const HttpClient&) = delete;

    struct Response {
        bool ok = false;
        long status = 0;
        std::string body;
        Nanos sent_ns = 0;
        Nanos recv_ns = 0;
        double rtt_ms = 0.0;
        std::string error;
    };

    Response get(const std::string& url) {
        Response r;
        if (!curl_) { r.error = "curl init failed"; return r; }

        body_.clear();
        curl_easy_setopt(curl_, CURLOPT_URL, url.c_str());

        r.sent_ns = now_ns();
        const CURLcode rc = curl_easy_perform(curl_);
        r.recv_ns = now_ns();
        r.rtt_ms = static_cast<double>(r.recv_ns - r.sent_ns) / 1e6;

        if (rc != CURLE_OK) {
            r.error = curl_easy_strerror(rc);
            return r;
        }
        curl_easy_getinfo(curl_, CURLINFO_RESPONSE_CODE, &r.status);
        r.body = std::move(body_);
        r.ok = (r.status == 200);
        if (!r.ok) r.error = "HTTP " + std::to_string(r.status);
        return r;
    }

    static void global_init()    { curl_global_init(CURL_GLOBAL_DEFAULT); }
    static void global_cleanup() { curl_global_cleanup(); }

private:
    static std::size_t sink(char* ptr, std::size_t sz, std::size_t nm, void* self) {
        auto* c = static_cast<HttpClient*>(self);
        c->body_.append(ptr, sz * nm);
        return sz * nm;
    }

    CURL* curl_ = nullptr;
    std::string body_;
};

}  // namespace arb
