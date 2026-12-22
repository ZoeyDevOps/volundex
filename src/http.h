// Volundex - HTTP server interface
// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <map>
#include <mutex>
#include <queue>
#include <string>
#include <thread>
#include <vector>

namespace volundex {

struct Request {
    std::string method;
    std::string path;
    std::string version;   // "HTTP/1.1" / "HTTP/1.0" from the request line
    std::map<std::string, std::string> query;
    std::map<std::string, std::string> headers;
    std::string body;
    // Peer address as "ip:port" (set by the server before the gate runs).
    // Used only by the audit trail; handlers never trust it for access checks.
    std::string remote;

    // Set by parse() when the header block is malformed: two Content-Length
    // fields with different values. serve_one() answers 400 before the body is
    // read (RFC 9112 section 6.3) and closes the connection.
    bool bad_framing = false;

    std::string q(const std::string& k, const std::string& def = {}) const {
        auto it = query.find(k);
        return it == query.end() ? def : it->second;
    }
    long long qi(const std::string& k, long long def = 0) const {
        auto it = query.find(k);
        if (it == query.end() || it->second.empty()) return def;
        // strtoll returns 0 for "abc", which every route then clamped to 1.
        // Only a complete base-10 integer counts; anything else uses
        // the caller's default. Valid negatives keep their value so existing
        // callers clamp them exactly as before.
        const char* s = it->second.c_str();
        char* end = nullptr;
        errno = 0;
        const long long v = ::strtoll(s, &end, 10);
        if (end == s || end != s + it->second.size() || errno == ERANGE) return def;
        return v;
    }
};

struct Response {
    int status = 200;
    std::string content_type = "application/json; charset=utf-8";
    std::string body;
    std::map<std::string, std::string> headers;
};

// RFC 1952 gzip member (RFC 1951 fixed-Huffman deflate + LZ77): deterministic
// and dependency-free, used to serve embedded static assets compressed. The
// selftest decodes it with zip_inflate_raw and compares to the source bytes.
std::string gzip_encode(const std::string& raw);

class HttpServer {
public:
    using Handler = std::function<void(const Request&, Response&)>;
    // Runs on the request line + headers alone, before a single byte of the
    // body is read (audit M1). Return false and fill `res` to reject the
    // request without ever buffering its body.
    using Gate = std::function<bool(const Request&, Response&)>;
    // Observes every finished response (including gate rejections and the
    // built-in 404/413) exactly once, before it is written to the socket.
    // The API uses it for the audit trail and failed-request event logging.
    using Observer = std::function<void(const Request&, const Response&)>;

    HttpServer();
    ~HttpServer();
    void route(const std::string& method, const std::string& path, Handler h);
    void set_gate(Gate g) { gate_ = std::move(g); }
    void set_observer(Observer o) { observer_ = std::move(o); }
    bool start(const std::string& bind_addr, int port, std::string& err);
    void stop();
    bool running() const { return running_; }
    void set_workers(int n) { workers_ = n; }
    // The port actually bound (may differ from the requested one when port 0
    // was passed); valid after start() returns true.
    int port() const { return port_.load(); }
    // The request line and headers (`head`, without the blank line) and the body
    // as a Request. Touches no socket.
    static Request parse(std::string head, std::string body);

private:
    struct Route { std::string method, path; Handler handler; };
    void accept_loop();
    void worker_loop();
    void fast_worker_loop();                 // unauthenticated /healthz lane only
    void serve_one(uintptr_t sock);
    Response dispatch(const Request& req);
    void send_response(uintptr_t sock, const Response& res, bool head_only, bool keep_alive);

    std::vector<Route> routes_;
    std::thread accept_;
    std::vector<std::thread> pool_;
    // Fast lane: /healthz connections recognised on the socket
    // itself are served from their own tiny pool, so parked unauthenticated
    // sockets can never take every worker and stall the health endpoint.
    std::vector<std::thread> fast_pool_;
    std::mutex qmu_;
    std::condition_variable qcv_;
    std::queue<uintptr_t> conns_;
    std::queue<uintptr_t> fast_;
    Gate gate_;
    Observer observer_;
    std::atomic<bool> running_{false};
    std::atomic<uintptr_t> listen_{0};
    std::atomic<int> port_{0};
    int workers_ = 8;
};

} // namespace volundex
