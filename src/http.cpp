// Volundex - hand-rolled HTTP/1.1 server (Winsock, keep-alive, no dependencies)
//
// A dependency-free server is the whole reason Volundex ships as one ~2 MB exe:
// no ASIO, no OpenSSL, no runtime. It is bound to loopback by default and does
// not implement chunked request bodies, TLS or HTTP/2 - none of which a local
// single-page UI needs.
//
// SPDX-License-Identifier: Apache-2.0
#include "http.h"
#include "assets.h"
#include <atomic>
#include <chrono>
#include <winsock2.h>
#include <ws2tcpip.h>
#include <algorithm>
#include <cctype>
#include <condition_variable>
#include <cstring>
#include <cstdlib>
#include <mutex>
#include <queue>
#include <thread>
#include <vector>


namespace volundex {

namespace {
constexpr size_t kMaxHeader = 64 * 1024;
constexpr size_t kMaxBody   = 64ull * 1024 * 1024;
// Fixed worker pool (audit M1): at most this many threads ever serve requests,
// so idle sockets can no longer grow the process one thread at a time.
constexpr int kMaxWorkers = 64;
// Connections waiting for a worker. Beyond this the accept loop closes the
// socket immediately with 503 - an unauthenticated client cannot park more
// than kMaxConns file descriptors on us.
constexpr size_t kMaxConns = 128;
// Wall-clock budget for one request body. Applied with select() between recv()
// calls, so a slowloris cannot hold a worker indefinitely the way a per-call
// SO_RCVTIMEO could.
constexpr int kRequestDeadlineMs = 30000;
// Header budget (pentest P-02): the request line plus headers must arrive
// within a few seconds, not the body's 30. A trickling socket therefore holds
// a worker for at most this long instead of parking it for a full wave, and
// eight idle connections can no longer stall the service for 30 s at a time.
// Reading a 60 MB body legitimately takes longer than 5 s, so the body keeps
// the full kRequestDeadlineMs.
constexpr int kHeaderDeadlineMs = 5000;
// recv() is asked for at most this many bytes at a time. A header block that
// arrives together with its terminator can therefore overshoot kMaxHeader by
// at most one read - the cap is ±1-recv tolerant, and nothing beyond that is
// ever parsed (see recv_until; pentest P-05 header-cap item).
constexpr size_t kMaxRecv = 16384;
// /healthz fast lane: two workers serve nothing but connections whose peeked
// request line is "GET /healthz". Even if every main worker is parked on idle
// sockets, the unauthenticated health endpoint stays answerable.
constexpr int kHealthzWorkers = 2;
// Keep-alive (P2-10): an HTTP/1.1 connection stays open between requests until
// the client says Connection: close, the idle wait between requests elapses,
// or the per-connection request cap is reached. The idle wait is sliced in
// wait_readable() polls so stop() does not wait a full idle period.
constexpr int kKeepAliveIdleMs = 5000;
constexpr int kMaxRequestsPerConn = 100;

std::string lower(std::string s) {
    for (auto& c : s) c = (char)tolower((unsigned char)c);
    return s;
}
std::string trim(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return {};
    size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

struct Conn {
    SOCKET s;
    std::string in;
};

int elapsed_ms(std::chrono::steady_clock::time_point start) {
    return (int)std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now() - start).count();
}

// Waits until the socket is readable or `ms` elapses. select() is what makes
// the deadline real: SO_RCVTIMEO alone resets on every partial delivery, so a
// client trickling one byte could hold a thread forever.
bool wait_readable(SOCKET s, int ms) {
    if (ms <= 0) return false;
    fd_set r;
    FD_ZERO(&r);
    FD_SET(s, &r);
    timeval tv{ms / 1000, (ms % 1000) * 1000};
    return ::select(0, &r, nullptr, nullptr, &tv) > 0;
}

bool recv_until(Conn& c, const char* delim, std::string& out, size_t cap, int deadline_ms) {
    const auto start = std::chrono::steady_clock::now();
    for (;;) {
        auto pos = c.in.find(delim);
        if (pos != std::string::npos) {
            size_t off = pos + strlen(delim);
            out = c.in.substr(0, off);
            c.in.erase(0, off);
            // The cap is only enforceable at read granularity: a single recv
            // can deliver the terminator together with the bytes that push the
            // block past `cap`. That ±1-read overshoot is accepted (pentest
            // P-05 header-cap item) and anything larger is not.
            if (out.size() > cap + kMaxRecv) return false;
            return true;
        }
        if (c.in.size() > cap) return false;
        int remaining = deadline_ms - elapsed_ms(start);
        if (remaining <= 0) return false;
        if (!wait_readable(c.s, remaining)) return false;
        char buf[kMaxRecv];
        int n = ::recv(c.s, buf, (int)sizeof buf, 0);
        if (n <= 0) return false;
        c.in.append(buf, (size_t)n);
    }
}

bool recv_exact(Conn& c, size_t n, std::string& out, int deadline_ms) {
    const auto start = std::chrono::steady_clock::now();
    while (c.in.size() < n) {
        int remaining = deadline_ms - elapsed_ms(start);
        if (remaining <= 0) return false;
        if (!wait_readable(c.s, remaining)) return false;
        char buf[kMaxRecv];
        int got = ::recv(c.s, buf, (int)std::min<size_t>(sizeof buf, n - c.in.size()), 0);
        if (got <= 0) return false;
        c.in.append(buf, (size_t)got);
    }
    out = c.in.substr(0, n);
    c.in.erase(0, n);
    return true;
}

void url_decode(std::string& s) {
    std::string o;
    o.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size() && isxdigit((unsigned char)s[i + 1]) && isxdigit((unsigned char)s[i + 2])) {
            int v = (int)strtol(s.substr(i + 1, 2).c_str(), nullptr, 16);
            o.push_back((char)v);
            i += 2;
        } else if (s[i] == '+') {
            o.push_back(' ');
        } else {
            o.push_back(s[i]);
        }
    }
    s = std::move(o);
}

// ------------------------------------------------------------ security headers
//
// The UI is self-contained: every byte comes from this loopback origin, there
// is no CDN, no webfont and no remote image. The policy below says exactly
// that, so an injected script cannot run and a smuggled remote origin cannot
// load. SHA-256 below is used for static asset ETags.
struct Sha256 {
    uint32_t h[8] = {0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
                     0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u};
    unsigned char buf[64]{};
    size_t fill = 0;
    uint64_t total = 0;

    static uint32_t rotr(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }

    void block(const unsigned char* p) {
        static constexpr uint32_t k[64] = {
            0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
            0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
            0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
            0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
            0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
            0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
            0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
            0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u};
        uint32_t w[64];
        for (int i = 0; i < 16; ++i)
            w[i] = ((uint32_t)p[i * 4] << 24) | ((uint32_t)p[i * 4 + 1] << 16) |
                   ((uint32_t)p[i * 4 + 2] << 8) | (uint32_t)p[i * 4 + 3];
        for (int i = 16; i < 64; ++i) {
            const uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            const uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
        for (int i = 0; i < 64; ++i) {
            const uint32_t s1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
            const uint32_t ch = (e & f) ^ (~e & g);
            const uint32_t t1 = hh + s1 + ch + k[i] + w[i];
            const uint32_t s0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
            const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            const uint32_t t2 = s0 + maj;
            hh = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d;
        h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
    }

    void update(const void* data, size_t len) {
        const unsigned char* p = static_cast<const unsigned char*>(data);
        total += len;
        while (len) {
            const size_t take = std::min(len, sizeof buf - fill);
            memcpy(buf + fill, p, take);
            fill += take;
            p += take;
            len -= take;
            if (fill == sizeof buf) { block(buf); fill = 0; }
        }
    }

    void final(unsigned char out[32]) {
        const uint64_t bits = total * 8;
        const unsigned char one = 0x80, zero = 0;
        update(&one, 1);
        while (fill != 56) update(&zero, 1);
        unsigned char len[8];
        for (int i = 0; i < 8; ++i) len[i] = (unsigned char)(bits >> (56 - i * 8));
        update(len, 8);
        for (int i = 0; i < 8; ++i) {
            out[i * 4] = (unsigned char)(h[i] >> 24);
            out[i * 4 + 1] = (unsigned char)(h[i] >> 16);
            out[i * 4 + 2] = (unsigned char)(h[i] >> 8);
            out[i * 4 + 3] = (unsigned char)h[i];
        }
    }
};

const std::string& content_security_policy() {
    static const std::string policy =
        "default-src 'none'; script-src 'self'; style-src 'self'; img-src 'self' data:; "
        "font-src 'none'; connect-src 'self'; base-uri 'none'; form-action 'none'; "
        "frame-ancestors 'none'; object-src 'none'";
    return policy;
}

// ------------------------------------------------------- static asset caching
//
// The embedded web assets (index.html, app.js, styles.css) are immutable for
// the lifetime of the process, so a reload only needs to revalidate them
// instead of re-downloading them. API JSON stays Cache-Control: no-store, and
// errors/redirects never enter this path.
//
// ETags are strong validators derived from the exact bytes being served:
// "sha256-" plus the first 16 hex digits of the body's SHA-256. Recomputing it
// per request costs a few ms for the largest asset and cannot go stale.
bool header_present_ci(const std::map<std::string, std::string>& headers, const char* name) {
    for (const auto& h : headers) {
        if (lower(h.first) == name) return true;
    }
    return false;
}

std::string asset_etag(const std::string& body, const char* suffix = "") {
    Sha256 sha;
    sha.update(body.data(), body.size());
    unsigned char digest[32];
    sha.final(digest);
    static const char* kHex = "0123456789abcdef";
    std::string out = "\"sha256-";
    for (int i = 0; i < 8; ++i) {
        out += kHex[digest[i] >> 4];
        out += kHex[digest[i] & 0x0f];
    }
    out += suffix;
    out += "\"";
    return out;
}

// If-None-Match uses weak comparison (RFC 9110 §13.1.2): `W/"x"` matches `"x"`,
// a comma-separated list matches if any member does, and `*` matches any
// current representation.
bool if_none_match_matches(const std::string& header, const std::string& etag) {
    size_t i = 0;
    while (i <= header.size()) {
        const size_t comma = header.find(',', i);
        std::string tag = trim(header.substr(i, comma == std::string::npos ? std::string::npos : comma - i));
        if (tag == "*") return true;
        if (tag.size() > 2 && (tag[0] == 'W' || tag[0] == 'w') && tag[1] == '/') tag = tag.substr(2);
        if (tag == etag) return true;
        if (comma == std::string::npos) break;
        i = comma + 1;
    }
    return false;
}

// Only textual embedded assets are cacheable. The path check keeps any future
// API or diagnostics route (even one returning text/html by accident) out of
// the static policy; the content-type check keeps JSON, plain-text metrics and
// error bodies on no-store.
bool is_static_asset_response(const Request& req, const Response& res) {
    if (res.status != 200) return false;
    if (req.method != "GET" && req.method != "HEAD") return false;
    if (req.path.rfind("/api/", 0) == 0) return false;
    if (req.path == "/healthz" || req.path == "/metrics") return false;
    std::string ct = lower(res.content_type);
    const size_t semi = ct.find(';');
    if (semi != std::string::npos) ct = ct.substr(0, semi);
    ct = trim(ct);
    return ct == "text/html" || ct == "text/javascript" || ct == "text/css" ||
           ct == "image/svg+xml";
}

// ------------------------------------------------------ gzip content-coding
// The build links no zlib, so static assets use a small deterministic RFC 1952
// encoder: a 10-byte gzip header, one RFC 1951 fixed-Huffman block with LZ77
// hash-chain matches (32 KiB window, <=258 bytes, greedy), then the CRC-32 and
// ISIZE trailer. The selftest decodes the output with zip_inflate_raw and
// compares it byte for byte with the embedded asset.
struct GzBits {
    std::string bytes;
    uint32_t acc = 0;
    int nbits = 0;

    void put(uint32_t v, int n) {   // low n bits, LSB-first
        for (int i = 0; i < n; ++i) {
            acc |= ((v >> i) & 1u) << nbits;
            if (++nbits == 8) { bytes.push_back((char)acc); acc = 0; nbits = 0; }
        }
    }
    void code(uint32_t c, int n) {  // Huffman code, MSB-first
        for (int i = n - 1; i >= 0; --i) put((c >> i) & 1u, 1);
    }
    void flush() {
        if (nbits) { bytes.push_back((char)acc); acc = 0; nbits = 0; }
    }
};

void gz_literal(GzBits& w, uint8_t b) {
    if (b <= 143) w.code(0x30u + b, 8);
    else w.code(0x190u + (uint32_t)(b - 144), 9);
}

void gz_match(GzBits& w, int len, int dist) {
    static const uint16_t kLenBase[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27,
                                          31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
    static const uint8_t kLenExtra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2,
                                          2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
    static const uint16_t kDistBase[30] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129,
                                           193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097,
                                           6145, 8193, 12289, 16385, 24577};
    static const uint8_t kDistExtra[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6,
                                           6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
    int li = 28;
    while (li > 0 && len < kLenBase[li]) --li;
    const int lsym = 257 + li;
    if (lsym <= 279) w.code((uint32_t)(lsym - 256), 7);
    else w.code(0xC0u + (uint32_t)(lsym - 280), 8);
    if (kLenExtra[li]) w.put((uint32_t)(len - kLenBase[li]), kLenExtra[li]);
    int di = 29;
    while (di > 0 && dist < kDistBase[di]) --di;
    w.code((uint32_t)di, 5);        // fixed distance codes are their symbol value
    if (kDistExtra[di]) w.put((uint32_t)(dist - kDistBase[di]), kDistExtra[di]);
}

struct GzCrcTable {
    uint32_t t[256];
    GzCrcTable() {
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            t[i] = c;
        }
    }
};

uint32_t crc32_bytes(const char* data, size_t n) {
    static const GzCrcTable tab;
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; ++i)
        c = tab.t[(c ^ (uint8_t)data[i]) & 0xFFu] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

std::string deflate_fixed_lz77(const std::string& raw) {
    const uint8_t* p = (const uint8_t*)raw.data();
    const size_t n = raw.size();
    GzBits w;
    w.put(1, 1);   // BFINAL
    w.put(1, 2);   // BTYPE = fixed Huffman
    constexpr size_t kWindow = 32768;
    constexpr int kHashBits = 15;
    constexpr uint32_t kHashMask = (1u << kHashBits) - 1u;
    constexpr int kMaxChain = 128;
    std::vector<int> head((size_t)1u << kHashBits, -1);
    std::vector<int> prev(n, -1);
    auto hash_at = [&](size_t i) -> uint32_t {
        const uint32_t v = ((uint32_t)p[i] << 16) | ((uint32_t)p[i + 1] << 8) | p[i + 2];
        return ((v * 2654435761u) >> (32 - kHashBits)) & kHashMask;
    };
    auto insert = [&](size_t i) {
        if (i + 2 >= n) return;
        const uint32_t h = hash_at(i);
        prev[i] = head[h];
        head[h] = (int)i;
    };
    size_t i = 0;
    while (i < n) {
        int best_len = 0, best_dist = 0;
        if (i + 2 < n) {
            const uint32_t h = hash_at(i);
            const size_t max_len = std::min<size_t>(258, n - i);
            int chain = 0;
            for (int c = head[h]; c >= 0 && chain < kMaxChain; c = prev[(size_t)c], ++chain) {
                const size_t dist = i - (size_t)c;
                if (dist > kWindow) break;
                if (best_len == 0 || p[(size_t)c + (size_t)best_len] == p[i + (size_t)best_len]) {
                    size_t len = 0;
                    while (len < max_len && p[(size_t)c + len] == p[i + len]) ++len;
                    if ((int)len > best_len) {
                        best_len = (int)len;
                        best_dist = (int)dist;
                        if (len == max_len) break;
                    }
                }
            }
            prev[i] = head[h];
            head[h] = (int)i;
        }
        if (best_len >= 3) {
            gz_match(w, best_len, best_dist);
            // Positions inside the match must still enter the hash chains so
            // later matches can point at them.
            for (int k = 1; k < best_len; ++k) insert(i + (size_t)k);
            i += (size_t)best_len;
        } else {
            gz_literal(w, p[i]);
            ++i;
        }
    }
    w.code(0, 7);   // end of block (symbol 256)
    w.flush();
    return std::move(w.bytes);
}

std::string gzip_encode_bytes(const std::string& raw) {
    static const unsigned char kHead[10] = {0x1f, 0x8b, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xff};
    std::string out;
    out.reserve(raw.size() / 2 + 64);
    out.append((const char*)kHead, sizeof kHead);
    out += deflate_fixed_lz77(raw);
    const uint32_t crc = crc32_bytes(raw.data(), raw.size());
    const uint32_t isize = (uint32_t)(raw.size() & 0xFFFFFFFFu);
    for (int shift = 0; shift < 32; shift += 8) out.push_back((char)((crc >> shift) & 0xFF));
    for (int shift = 0; shift < 32; shift += 8) out.push_back((char)((isize >> shift) & 0xFF));
    return out;
}

struct AssetRepresentations {
    std::string identity_etag;
    std::string gzip_body;
    std::string gzip_etag;
};

// Compressed bytes are produced at most once per embedded asset, on its first
// gzip request. Entries are immutable after insertion and std::map keeps
// element addresses stable, so the returned reference outlives the lock.
const AssetRepresentations& asset_representations(const assets::Entry& e) {
    static std::mutex mu;
    static std::map<const assets::Entry*, AssetRepresentations> cache;
    std::lock_guard<std::mutex> lock(mu);
    auto it = cache.find(&e);
    if (it != cache.end()) return it->second;
    AssetRepresentations r;
    const std::string raw(e.data, e.size);
    r.identity_etag = asset_etag(raw);
    r.gzip_body = gzip_encode_bytes(raw);
    r.gzip_etag = asset_etag(r.gzip_body, "-gz");
    return cache.emplace(&e, std::move(r)).first->second;
}

// True when Accept-Encoding lists gzip (or x-gzip, or * without an explicit
// gzip entry) with a non-zero q-value. Absent header means identity only.
bool accepts_gzip(const Request& req) {
    auto it = req.headers.find("accept-encoding");
    if (it == req.headers.end()) return false;
    const std::string& v = it->second;
    double gzip_q = -1.0, star_q = -1.0;
    size_t i = 0;
    while (i <= v.size()) {
        const size_t comma = v.find(',', i);
        const std::string item = v.substr(i, comma == std::string::npos ? std::string::npos : comma - i);
        const size_t semi = item.find(';');
        const std::string coding = lower(trim(item.substr(0, semi == std::string::npos ? item.size() : semi)));
        double q = 1.0;
        if (semi != std::string::npos) {
            size_t p = semi;
            while (p != std::string::npos) {
                const size_t next = item.find(';', p + 1);
                const std::string param =
                    trim(item.substr(p + 1, next == std::string::npos ? std::string::npos : next - p - 1));
                const size_t eq = param.find('=');
                if (eq != std::string::npos && lower(trim(param.substr(0, eq))) == "q") {
                    const std::string num = trim(param.substr(eq + 1));
                    char* endp = nullptr;
                    const double parsed = ::strtod(num.c_str(), &endp);
                    q = (endp && endp != num.c_str() && *endp == '\0' && parsed >= 0.0 && parsed <= 1.0)
                            ? parsed
                            : 0.0;
                }
                p = next;
            }
        }
        if (coding == "gzip" || coding == "x-gzip") {
            if (q > gzip_q) gzip_q = q;
        } else if (coding == "*") {
            if (q > star_q) star_q = q;
        }
        if (comma == std::string::npos) break;
        i = comma + 1;
    }
    if (gzip_q >= 0.0) return gzip_q > 0.0;
    return star_q > 0.0;
}

// Only the three embedded UI files take part in content negotiation; anything
// else keeps the plain identity path from before.
const assets::Entry* embedded_static_entry(const Request& req, const Response& res) {
    const char* asset = nullptr;
    if (req.path == "/" || req.path == "/index.html") asset = "/index.html";
    else if (req.path == "/app.js") asset = "/app.js";
    else if (req.path == "/styles.css") asset = "/styles.css";
    if (!asset) return nullptr;
    const assets::Entry* e = assets::find(asset);
    if (!e || !e->data || e->size != res.body.size() ||
        (e->size && memcmp(e->data, res.body.data(), e->size) != 0))
        return nullptr;
    return e;
}

// Connection header token test (RFC 9110 §7.6.1): comma-separated,
// case-insensitive, surrounding whitespace ignored.
bool has_header_token(const std::map<std::string, std::string>& headers, const char* name, const char* token) {
    auto it = headers.find(name);
    if (it == headers.end()) return false;
    const std::string& v = it->second;
    size_t i = 0;
    while (i <= v.size()) {
        const size_t comma = v.find(',', i);
        const std::string t = lower(trim(v.substr(i, comma == std::string::npos ? std::string::npos : comma - i)));
        if (t == token) return true;
        if (comma == std::string::npos) break;
        i = comma + 1;
    }
    return false;
}

// HTTP/1.1 is persistent unless the client says `Connection: close`; HTTP/1.0
// is the opposite (persistent only on an explicit `Connection: keep-alive`).
// Unknown or missing versions close, matching the old one-request behaviour.
bool client_wants_keep_alive(const Request& req) {
    if (has_header_token(req.headers, "connection", "close")) return false;
    if (req.version == "HTTP/1.1") return true;
    if (req.version == "HTTP/1.0") return has_header_token(req.headers, "connection", "keep-alive");
    return false;
}

// Adds Cache-Control + ETag, serves the gzip representation of an embedded
// asset when the client accepts it, and turns a matching conditional GET/HEAD
// into a 304 with an empty body. A handler that set its own Cache-Control opts
// out. Identity bytes are untouched and keep the original ETag shape.
void apply_static_delivery(const Request& req, Response& res) {
    if (!is_static_asset_response(req, res)) return;
    if (header_present_ci(res.headers, "cache-control")) return;
    std::string etag;
    const assets::Entry* e = embedded_static_entry(req, res);
    if (e) {
        const AssetRepresentations& rep = asset_representations(*e);
        res.headers["Vary"] = "Accept-Encoding";
        if (accepts_gzip(req)) {
            res.body = rep.gzip_body;
            res.headers["Content-Encoding"] = "gzip";
            etag = rep.gzip_etag;
        } else {
            etag = rep.identity_etag;
        }
    } else {
        etag = asset_etag(res.body);
    }
    res.headers["Cache-Control"] = "private, max-age=0, must-revalidate";
    res.headers["ETag"] = etag;
    const auto inm = req.headers.find("if-none-match");
    if (inm != req.headers.end() && if_none_match_matches(inm->second, etag)) {
        res.status = 304;
        res.body.clear();
    }
}

} // namespace

std::string gzip_encode(const std::string& raw) {
    return gzip_encode_bytes(raw);
}

HttpServer::HttpServer() {
    // Pentest P-02: eight workers meant eight trickling sockets could park the
    // whole pool. More headroom, plus the /healthz fast lane below, keeps the
    // service answerable while idle sockets time out.
    workers_ = 16;
}

HttpServer::~HttpServer() { stop(); }

void HttpServer::route(const std::string& method, const std::string& path, Handler h) {
    routes_.push_back(Route{method, path, std::move(h)});
}

bool HttpServer::start(const std::string& bind_addr, int port, std::string& err) {
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) { err = "WSAStartup failed"; return false; }

    SOCKET s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) { err = "socket() failed"; return false; }
    // SO_EXCLUSIVEADDRUSE (not SO_REUSEADDR): on Windows the latter lets a
    // second process silently bind the same port and steal connections, which
    // makes "which build am I talking to?" undebuggable.
    BOOL yes = TRUE;
    setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char*)&yes, sizeof yes);

    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons((u_short)port);
    if (bind_addr == "0.0.0.0") a.sin_addr.s_addr = INADDR_ANY;
    else if (inet_pton(AF_INET, bind_addr.c_str(), &a.sin_addr) != 1) a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    if (bind(s, (sockaddr*)&a, sizeof a) != 0) {
        err = "bind() failed on " + bind_addr + ":" + std::to_string(port) + " (already in use?)";
        closesocket(s);
        return false;
    }
    if (listen(s, 128) != 0) { err = "listen() failed"; closesocket(s); return false; }
    listen_ = (uintptr_t)s;
    // Report the port actually bound: with --port 0 the OS chooses, and the
    // Origin/Host checks below must compare against the real one.
    sockaddr_in bound{};
    int blen = sizeof bound;
    if (getsockname(s, (sockaddr*)&bound, &blen) == 0) port_ = ntohs(bound.sin_port);
    else port_ = port;
    running_ = true;

    // Workers start before the accept loop so a connection can never arrive
    // with nobody ready to drain the queue.
    workers_ = std::clamp(workers_, 1, kMaxWorkers);
    for (int i = 0; i < workers_; ++i) pool_.emplace_back([this] { worker_loop(); });
    for (int i = 0; i < kHealthzWorkers; ++i)
        fast_pool_.emplace_back([this] { fast_worker_loop(); });
    accept_ = std::thread([this] { accept_loop(); });
    return true;
}

void HttpServer::accept_loop() {
    while (running_) {
        SOCKET c = ::accept((SOCKET)listen_, nullptr, nullptr);
        if (c == INVALID_SOCKET) {
            if (!running_) break;
            continue;
        }
        DWORD tv = 30000;
        setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, (const char*)&tv, sizeof tv);
        setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, (const char*)&tv, sizeof tv);
        // Pentest P-02: recognise a /healthz connection on the socket itself,
        // before any byte is consumed. MSG_PEEK leaves the request in place for
        // serve_one(); a socket that has not spoken within 20 ms (a parked
        // trickler) is handled by the main pool and bounded there by the
        // 5 s header deadline. The wait is short on purpose: a connection
        // flood must keep draining the accept backlog at ~50 sockets/s.
        bool healthz = false;
        if (wait_readable(c, 20)) {
            char peek[32];
            const int pn = ::recv(c, peek, (int)sizeof peek, MSG_PEEK);
            if (pn >= 12 && memcmp(peek, "GET /healthz", 12) == 0) healthz = true;
        }
        bool full = false;
        {
            std::lock_guard<std::mutex> g(qmu_);
            // One cap over both lanes: parked unauthenticated sockets still
            // cannot exceed kMaxConns in total, and overflow keeps the 503.
            if (conns_.size() + fast_.size() >= kMaxConns) full = true;
            else (healthz ? fast_ : conns_).push((uintptr_t)c);
        }
        if (full) {
            // Connection cap: reject rather than queue - the point of the cap
            // is that an unauthenticated peer cannot park unbounded state.
            Response r;
            r.status = 503;
            r.body = "{\"error\":\"server busy\"}";
            send_response((uintptr_t)c, r, false, false);
            ::shutdown(c, SD_SEND);
            closesocket(c);
            continue;
        }
        // One wake for both queues: a notify_one may wake the wrong lane's
        // waiter, whose predicate is false, and the connection would sit
        // unclaimed in the other queue.
        qcv_.notify_all();
    }
}

void HttpServer::worker_loop() {
    for (;;) {
        uintptr_t job = 0;
        {
            std::unique_lock<std::mutex> lk(qmu_);
            qcv_.wait(lk, [this] { return !running_ || !conns_.empty(); });
            if (!running_ && conns_.empty()) return;
            job = conns_.front();
            conns_.pop();
        }
        serve_one(job);
    }
}

void HttpServer::fast_worker_loop() {
    for (;;) {
        uintptr_t job = 0;
        {
            std::unique_lock<std::mutex> lk(qmu_);
            qcv_.wait(lk, [this] { return !running_ || !fast_.empty(); });
            if (!running_ && fast_.empty()) return;
            job = fast_.front();
            fast_.pop();
        }
        serve_one(job);
    }
}

void HttpServer::stop() {
    if (!running_.exchange(false)) return;
    SOCKET s = (SOCKET)listen_.exchange(INVALID_SOCKET);
    if (s != INVALID_SOCKET) { ::shutdown(s, SD_BOTH); closesocket(s); }
    if (accept_.joinable()) accept_.join();
    qcv_.notify_all();
    for (auto& t : pool_) {
        if (t.joinable()) t.join();
    }
    pool_.clear();
    for (auto& t : fast_pool_) {
        if (t.joinable()) t.join();
    }
    fast_pool_.clear();
    std::lock_guard<std::mutex> g(qmu_);
    while (!conns_.empty()) {                    // safety net: workers drain
        closesocket((SOCKET)conns_.front());     // the queue before exiting,
        conns_.pop();                            // but never trust shutdown order
    }
    while (!fast_.empty()) {
        closesocket((SOCKET)fast_.front());
        fast_.pop();
    }
    WSACleanup();
}

Request HttpServer::parse(std::string head, std::string body) {
    Request r;
    size_t eol = head.find("\r\n");
    std::string line = head.substr(0, eol == std::string::npos ? head.size() : eol);
    size_t sp1 = line.find(' ');
    size_t sp2 = sp1 == std::string::npos ? std::string::npos : line.find(' ', sp1 + 1);
    if (sp1 != std::string::npos) {
        r.method = line.substr(0, sp1);
        std::string target = (sp2 == std::string::npos) ? line.substr(sp1 + 1)
                                                        : line.substr(sp1 + 1, sp2 - sp1 - 1);
        if (sp2 != std::string::npos) {
            const size_t sp3 = line.find(' ', sp2 + 1);
            r.version = line.substr(sp2 + 1, sp3 == std::string::npos ? std::string::npos : sp3 - sp2 - 1);
        }
        auto q = target.find('?');
        r.path = (q == std::string::npos) ? target : target.substr(0, q);
        if (q != std::string::npos) {
            std::string qs = target.substr(q + 1);
            size_t i = 0;
            while (i < qs.size()) {
                size_t amp = qs.find('&', i);
                std::string kv = qs.substr(i, amp == std::string::npos ? std::string::npos : amp - i);
                size_t eq = kv.find('=');
                std::string k = eq == std::string::npos ? kv : kv.substr(0, eq);
                std::string v = eq == std::string::npos ? "" : kv.substr(eq + 1);
                url_decode(k);
                url_decode(v);
                if (!k.empty()) r.query[k] = v;
                if (amp == std::string::npos) break;
                i = amp + 1;
            }
        }
    }
    // headers
    size_t pos = (eol == std::string::npos) ? head.size() : eol + 2;
    while (pos < head.size()) {
        size_t next = head.find("\r\n", pos);
        if (next == std::string::npos || next == pos) break;
        std::string h = head.substr(pos, next - pos);
        size_t colon = h.find(':');
        if (colon != std::string::npos) {
            const std::string key = lower(trim(h.substr(0, colon)));
            const std::string val = trim(h.substr(colon + 1));
            // Two Content-Length fields with different values: the request is
            // malformed and must be refused with 400 (RFC 9112 section 6.3).
            // Keeping the last value silently let a front end and the server
            // disagree about the body length.
            if (key == "content-length") {
                auto prev = r.headers.find("content-length");
                if (prev != r.headers.end() && prev->second != val) r.bad_framing = true;
            }
            r.headers[key] = val;
        }
        pos = next + 2;
    }
    r.body = std::move(body);
    return r;
}

void HttpServer::serve_one(uintptr_t sock) {
    SOCKET s = (SOCKET)sock;
    // Everything below - recv_exact/parse included - lives inside the try:
    // an escaping bad_alloc from a 64 MiB body used to reach std::terminate
    // and kill every in-flight scan with the process (audit M1).
    try {
        Conn c{s, {}};
        std::string remote;
        {
            sockaddr_in peer{};
            int plen = (int)sizeof peer;
            if (getpeername(s, (sockaddr*)&peer, &plen) == 0) {
                char ip[64] = {0};
                if (inet_ntop(AF_INET, &peer.sin_addr, ip, sizeof ip))
                    remote = std::string(ip) + ":" + std::to_string((int)ntohs(peer.sin_port));
            }
        }
        auto respond = [&](const Request& rq, const Response& rs, bool keep_alive) {
            if (observer_) observer_(rq, rs);
            send_response(sock, rs, rq.method == "HEAD", keep_alive);
        };
        // P2-10: serve requests on one connection until the client closes,
        // asks for Connection: close, goes idle, or hits the request cap.
        for (int served = 0;; ++served) {
            std::string head;
            bool have_head = false;
            if (served == 0) {
                // Header phase (pentest P-02): a trickling socket must lose
                // its worker within seconds, not after the full body deadline.
                have_head = recv_until(c, "\r\n\r\n", head, kMaxHeader, kHeaderDeadlineMs);
            } else {
                // Idle wait between requests, sliced so stop() does not sit on
                // one idle keep-alive connection for the whole idle budget.
                // Pipelined bytes already in the buffer skip the wait.
                if (c.in.empty()) {
                    int waited = 0;
                    while (running_ && waited < kKeepAliveIdleMs) {
                        if (wait_readable(s, 100)) break;
                        waited += 100;
                    }
                    if (!running_ || waited >= kKeepAliveIdleMs) break;
                }
                have_head = recv_until(c, "\r\n\r\n", head, kMaxHeader, kHeaderDeadlineMs);
            }
            if (!have_head) break;

            Request probe = parse(head, {});
            probe.remote = remote;
            if (probe.bad_framing) {
                Response bad;
                bad.status = 400;
                bad.body = "{\"error\":\"bad request\"}";
                respond(probe, bad, false);
                break;
            }
            // Authenticate on the request line + headers before a byte of the
            // body is read: an unauthenticated 60 MB POST must get its 401
            // without us ever buffering the payload.
            bool proceed = true;
            Response rejected;
            if (gate_) proceed = gate_(probe, rejected);
            if (!proceed) {
                // The body was never consumed, so the connection cannot be
                // reused without desynchronising the next request line.
                respond(probe, rejected, false);
                break;
            }

            // Reuse the socket only when the framing leaves no unread bytes
            // behind: chunked bodies are unsupported and a malformed
            // Content-Length is not trusted enough to frame the next request.
            bool framing_ok = !header_present_ci(probe.headers, "transfer-encoding");
            size_t len = 0;
            bool too_large = false;
            auto it = probe.headers.find("content-length");
            if (it != probe.headers.end()) {
                const std::string& v = it->second;
                if (v.empty() || v.find_first_not_of("0123456789") != std::string::npos) framing_ok = false;
                const unsigned long long parsed = ::strtoull(v.c_str(), nullptr, 10);
                if (parsed > kMaxBody) too_large = true;
                else len = (size_t)parsed;
            }
            if (too_large) {
                Response r;
                r.status = 413;
                r.body = "{\"error\":\"payload too large\"}";
                respond(probe, r, false);
                break;
            }
            std::string body;
            if (len && !recv_exact(c, len, body, kRequestDeadlineMs)) break;
            Request req = parse(head, std::move(body));
            req.remote = remote;
            Response res;
            // A handler throw must not take the process down.
            try {
                res = dispatch(req);
            } catch (const std::exception& e) {
                res = Response{};
                res.status = 500;
                res.body = std::string("{\"error\":\"internal error\"}");
                (void)e;
            } catch (...) {
                res = Response{};
                res.status = 500;
                res.body = std::string("{\"error\":\"internal error\"}");
            }
            apply_static_delivery(req, res);
            const bool keep_alive =
                framing_ok && client_wants_keep_alive(req) && served + 1 < kMaxRequestsPerConn;
            respond(req, res, keep_alive);
            if (!keep_alive) break;
        }
        ::shutdown(s, SD_SEND);
    } catch (...) {
        // Contained: close the socket and return to the pool.
    }
    closesocket(s);
}

Response HttpServer::dispatch(const Request& req) {
    for (auto& r : routes_) {
        if (r.method != req.method) continue;
        if (r.path == req.path) {
            Response res;
            r.handler(req, res);
            return res;
        }
        // prefix routes end with '/' - but "/" itself is the exact index route
        if (r.path.size() > 1 && r.path.back() == '/' && req.path.compare(0, r.path.size(), r.path) == 0) {
            Response res;
            r.handler(req, res);
            return res;
        }
    }
    // HEAD on a GET route (pentest P-05): same handler, same headers, and
    // send_response() already suppresses the body when the method is HEAD.
    if (req.method == "HEAD") {
        for (auto& r : routes_) {
            if (r.method != "GET") continue;
            if (r.path == req.path) {
                Response res;
                r.handler(req, res);
                return res;
            }
            if (r.path.size() > 1 && r.path.back() == '/' && req.path.compare(0, r.path.size(), r.path) == 0) {
                Response res;
                r.handler(req, res);
                return res;
            }
        }
    }
    Response res;
    res.status = 404;
    res.content_type = "application/json";
    res.body = "{\"error\":\"not found\"}";
    return res;
}

void HttpServer::send_response(uintptr_t sock, const Response& res, bool head_only, bool keep_alive) {
    const char* reason = "OK";
    switch (res.status) {
        case 200: reason = "OK"; break;
        case 201: reason = "Created"; break;
        case 204: reason = "No Content"; break;
        case 303: reason = "See Other"; break;
        case 304: reason = "Not Modified"; break;
        case 400: reason = "Bad Request"; break;
        case 401: reason = "Unauthorized"; break;
        case 403: reason = "Forbidden"; break;
        case 404: reason = "Not Found"; break;
        case 409: reason = "Conflict"; break;
        case 413: reason = "Payload Too Large"; break;
        case 415: reason = "Unsupported Media Type"; break;
        case 421: reason = "Misdirected Request"; break;
        case 429: reason = "Too Many Requests"; break;
        case 500: reason = "Internal Server Error"; break;
        case 503: reason = "Service Unavailable"; break;
        default:  reason = "OK"; break;
    }
    std::string out;
    out.reserve(res.body.size() + 768);
    out += "HTTP/1.1 " + std::to_string(res.status) + " " + reason + "\r\n";
    // No Server banner: any product token is a fingerprint for a local process,
    // and a version in it would point straight at known builds. Nothing on the
    // wire needs it.
    out += "Content-Type: " + (res.content_type.empty() ? std::string("text/plain; charset=utf-8") : res.content_type) + "\r\n";
    // A 304 carries no body and no Content-Length (the latter, if present, would
    // have to be the length of the 200 representation, RFC 9110 §15.4.5).
    if (res.status != 304)
        out += "Content-Length: " + std::to_string(res.body.size()) + "\r\n";
    // API JSON and everything else default to no-store; static assets already
    // supplied their own Cache-Control through res.headers.
    if (!header_present_ci(res.headers, "cache-control"))
        out += "Cache-Control: no-store\r\n";
    out += "X-Content-Type-Options: nosniff\r\n";
    out += "Referrer-Policy: no-referrer\r\n";
    // Every response, including errors and static assets, carries the policy:
    // scripts and styles must come from the embedded assets and no
    // remote origin can be fetched at all (see content_security_policy()).
    out += "Content-Security-Policy: " + content_security_policy() + "\r\n";
    if (keep_alive) out += "Connection: keep-alive\r\n";
    else out += "Connection: close\r\n";
    for (auto& h : res.headers) out += h.first + ": " + h.second + "\r\n";
    out += "\r\n";
    if (!head_only && res.status != 304) out += res.body;
    size_t sent = 0;
    while (sent < out.size()) {
        int n = ::send((SOCKET)sock, out.data() + sent, (int)std::min<size_t>(out.size() - sent, 1u << 20), 0);
        if (n <= 0) break;
        sent += (size_t)n;
    }
}

} // namespace volundex
