// Volundex - from-scratch MD5 (RFC 1321) and SHA-256 (FIPS 180-4).
// SPDX-License-Identifier: Apache-2.0
//
// Plain, unoptimised reference-style implementations. The point is not speed
// records - it is that a digest Volundex reports as proof of equality is
// computed by code the project owns and can read in one sitting, and that the
// vectors at the bottom prove byte-exactness against the specifications.
#include "hash.h"
#include <cstring>

namespace volundex {
namespace hashx {

// ------------------------------------------------------------------- helpers
static inline uint32_t rotr32(uint32_t v, unsigned r) { return (v >> r) | (v << (32 - r)); }
static inline uint32_t rotl32(uint32_t v, unsigned r) { return (v << r) | (v >> (32 - r)); }

static void append_hex(std::string& out, const unsigned char* d, size_t n) {
    static const char* hex = "0123456789abcdef";
    const size_t at = out.size();
    out.resize(at + n * 2);
    for (size_t i = 0; i < n; ++i) {
        out[at + i * 2] = hex[d[i] >> 4];
        out[at + i * 2 + 1] = hex[d[i] & 0xF];
    }
}

// -------------------------------------------------------------------- SHA-256
// FIPS 180-4 section 4.2.2: first 64 bits of the fractional parts of the
// square roots of the first 8 primes (initial state), and of the cube roots of
// the first 64 primes (round constants).
static const uint32_t kShaK[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u,
    0x923f82a4u, 0xab1c5ed5u, 0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
    0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u, 0xe49b69c1u, 0xefbe4786u,
    0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u,
    0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
    0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u, 0xa2bfe8a1u, 0xa81a664bu,
    0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au,
    0x5b9cca4fu, 0x682e6ff3u, 0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
};

void Sha256::reset() {
    h_[0] = 0x6a09e667u; h_[1] = 0xbb67ae85u; h_[2] = 0x3c6ef372u; h_[3] = 0xa54ff53au;
    h_[4] = 0x510e527fu; h_[5] = 0x9b05688cu; h_[6] = 0x1f83d9abu; h_[7] = 0x5be0cd19u;
    fill_ = 0;
    bits_ = 0;
}

void Sha256::compress(const unsigned char* p) {
    uint32_t w[64];
    for (int i = 0; i < 16; ++i) {
        w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 |
               (uint32_t)p[4 * i + 2] << 8 | (uint32_t)p[4 * i + 3];
    }
    for (int i = 16; i < 64; ++i) {
        const uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        const uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = h_[0], b = h_[1], c = h_[2], d = h_[3];
    uint32_t e = h_[4], f = h_[5], g = h_[6], h = h_[7];
    for (int i = 0; i < 64; ++i) {
        const uint32_t s1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
        const uint32_t ch = (e & f) ^ (~e & g);
        const uint32_t t1 = h + s1 + ch + kShaK[i] + w[i];
        const uint32_t s0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
        const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        const uint32_t t2 = s0 + maj;
        h = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }
    h_[0] += a; h_[1] += b; h_[2] += c; h_[3] += d;
    h_[4] += e; h_[5] += f; h_[6] += g; h_[7] += h;
}

void Sha256::update(const void* data, size_t len) {
    const unsigned char* p = static_cast<const unsigned char*>(data);
    bits_ += (uint64_t)len;
    if (fill_) {
        const size_t take = (64 - fill_ < len) ? 64 - fill_ : len;
        std::memcpy(buf_ + fill_, p, take);
        fill_ += take;
        p += take;
        len -= take;
        if (fill_ == 64) { compress(buf_); fill_ = 0; }
    }
    while (len >= 64) {          // fast path: compress straight out of the input
        compress(p);
        p += 64;
        len -= 64;
    }
    if (len) {
        std::memcpy(buf_, p, len);
        fill_ = len;
    }
}

void Sha256::finish(unsigned char out[kDigest]) {
    const uint64_t bits = bits_ * 8;   // the trailer carries the BIT length
    const unsigned char one = 0x80;
    update(&one, 1);
    const unsigned char zero = 0;
    while (fill_ != 56) update(&zero, 1);
    unsigned char trailer[8];
    for (int i = 0; i < 8; ++i) trailer[i] = (unsigned char)(bits >> (56 - 8 * i));
    std::memcpy(buf_ + 56, trailer, 8);   // fill_ == 56 here, room for 8 bytes
    compress(buf_);
    fill_ = 0;
    for (int i = 0; i < 8; ++i) {
        out[4 * i]     = (unsigned char)(h_[i] >> 24);
        out[4 * i + 1] = (unsigned char)(h_[i] >> 16);
        out[4 * i + 2] = (unsigned char)(h_[i] >> 8);
        out[4 * i + 3] = (unsigned char)(h_[i]);
    }
    reset();
}

std::string sha256_hex(const void* data, size_t len) {
    Sha256 h;
    h.update(data, len);
    unsigned char d[Sha256::kDigest];
    h.finish(d);
    std::string out;
    append_hex(out, d, Sha256::kDigest);
    return out;
}

// ------------------------------------------------------------------------ MD5
// RFC 1321 section 3.4: T[i] = floor(2^32 * abs(sin(i + 1))), per round.
static const uint32_t kMd5T[64] = {
    0xd76aa478u, 0xe8c7b756u, 0x242070dbu, 0xc1bdceeeu, 0xf57c0fafu, 0x4787c62au,
    0xa8304613u, 0xfd469501u, 0x698098d8u, 0x8b44f7afu, 0xffff5bb1u, 0x895cd7beu,
    0x6b901122u, 0xfd987193u, 0xa679438eu, 0x49b40821u, 0xf61e2562u, 0xc040b340u,
    0x265e5a51u, 0xe9b6c7aau, 0xd62f105du, 0x02441453u, 0xd8a1e681u, 0xe7d3fbc8u,
    0x21e1cde6u, 0xc33707d6u, 0xf4d50d87u, 0x455a14edu, 0xa9e3e905u, 0xfcefa3f8u,
    0x676f02d9u, 0x8d2a4c8au, 0xfffa3942u, 0x8771f681u, 0x6d9d6122u, 0xfde5380cu,
    0xa4beea44u, 0x4bdecfa9u, 0xf6bb4b60u, 0xbebfbc70u, 0x289b7ec6u, 0xeaa127fau,
    0xd4ef3085u, 0x04881d05u, 0xd9d4d039u, 0xe6db99e5u, 0x1fa27cf8u, 0xc4ac5665u,
    0xf4292244u, 0x432aff97u, 0xab9423a7u, 0xfc93a039u, 0x655b59c3u, 0x8f0ccc92u,
    0xffeff47du, 0x85845dd1u, 0x6fa87e4fu, 0xfe2ce6e0u, 0xa3014314u, 0x4e0811a1u,
    0xf7537e82u, 0xbd3af235u, 0x2ad7d2bbu, 0xeb86d391u,
};
static const unsigned char kMd5S[64] = {
    7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
    5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20,
    4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
    6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21,
};

void Md5::reset() {
    a_ = 0x67452301u; b_ = 0xefcdab89u; c_ = 0x98badcfeu; d_ = 0x10325476u;
    fill_ = 0;
    bits_ = 0;
}

void Md5::compress(const unsigned char* p) {
    uint32_t m[16];
    for (int i = 0; i < 16; ++i) {   // little-endian words
        m[i] = (uint32_t)p[4 * i] | (uint32_t)p[4 * i + 1] << 8 |
               (uint32_t)p[4 * i + 2] << 16 | (uint32_t)p[4 * i + 3] << 24;
    }
    uint32_t a = a_, b = b_, c = c_, d = d_;
    for (int i = 0; i < 64; ++i) {
        uint32_t f;
        unsigned g;
        if (i < 16)      { f = (b & c) | (~b & d);          g = i; }
        else if (i < 32) { f = (d & b) | (~d & c);          g = (5 * i + 1) & 15; }
        else if (i < 48) { f = b ^ c ^ d;                  g = (3 * i + 5) & 15; }
        else             { f = c ^ (b | ~d);               g = (7 * i) & 15; }
        const uint32_t tmp = d;
        d = c;
        c = b;
        b = b + rotl32(f + a + kMd5T[i] + m[g], kMd5S[i]);
        a = tmp;
    }
    a_ += a; b_ += b; c_ += c; d_ += d;
}

void Md5::update(const void* data, size_t len) {
    const unsigned char* p = static_cast<const unsigned char*>(data);
    bits_ += (uint64_t)len;
    if (fill_) {
        const size_t take = (64 - fill_ < len) ? 64 - fill_ : len;
        std::memcpy(buf_ + fill_, p, take);
        fill_ += take;
        p += take;
        len -= take;
        if (fill_ == 64) { compress(buf_); fill_ = 0; }
    }
    while (len >= 64) {
        compress(p);
        p += 64;
        len -= 64;
    }
    if (len) {
        std::memcpy(buf_, p, len);
        fill_ = len;
    }
}

void Md5::finish(unsigned char out[kDigest]) {
    const uint64_t bits = bits_ * 8;   // the trailer carries the BIT length
    const unsigned char one = 0x80;
    update(&one, 1);
    const unsigned char zero = 0;
    while (fill_ != 56) update(&zero, 1);
    unsigned char trailer[8];
    for (int i = 0; i < 8; ++i) trailer[i] = (unsigned char)(bits >> (8 * i));  // little-endian
    std::memcpy(buf_ + 56, trailer, 8);
    compress(buf_);
    fill_ = 0;
    const uint32_t st[4] = {a_, b_, c_, d_};
    for (int i = 0; i < 4; ++i) {   // little-endian words
        out[4 * i]     = (unsigned char)st[i];
        out[4 * i + 1] = (unsigned char)(st[i] >> 8);
        out[4 * i + 2] = (unsigned char)(st[i] >> 16);
        out[4 * i + 3] = (unsigned char)(st[i] >> 24);
    }
    reset();
}

std::string md5_hex(const void* data, size_t len) {
    Md5 h;
    h.update(data, len);
    unsigned char d[Md5::kDigest];
    h.finish(d);
    std::string out;
    append_hex(out, d, Md5::kDigest);
    return out;
}

// ----------------------------------------------------------------- dispatcher
const char* algo_name(HashAlgo algo) { return algo == HashAlgo::sha256 ? "sha256" : "md5"; }

size_t algo_digest_len(HashAlgo algo) {
    return algo == HashAlgo::sha256 ? Sha256::kDigest : Md5::kDigest;
}

void FullHasher::finish_hex(std::string& out) {
    out.clear();
    if (algo_ == HashAlgo::sha256) {
        unsigned char d[Sha256::kDigest];
        sha_.finish(d);
        append_hex(out, d, Sha256::kDigest);
    } else {
        unsigned char d[Md5::kDigest];
        md5_.finish(d);
        append_hex(out, d, Md5::kDigest);
    }
}

// ------------------------------------------------------------------ selftest
// The expected digests are the published values, cross-checked on this machine
// against an independent implementation (Python's hashlib) before being
// frozen here. The 1 MiB buffer is filled by a 32-bit LCG so both the C++ and
// the reference run see exactly the same bytes.
bool selftest(std::string& report) {
    bool all = true;
    auto add = [&](bool ok, const char* name, const std::string& detail) {
        report += ok ? "PASS " : "FAIL ";
        report += name;
        if (!detail.empty()) { report += ' '; report += detail; }
        report += '\n';
        if (!ok) all = false;
    };

    auto lcg_fill = [](unsigned char* p, size_t n) {
        uint32_t s = 0x12345678u;
        for (size_t i = 0; i < n; ++i) {
            s = s * 1664525u + 1013904223u;
            p[i] = (unsigned char)(s >> 24);
        }
    };

    // ---- published vectors -------------------------------------------------
    struct Vec { const char* name; const char* msg; size_t len; const char* md5; const char* sha; };
    static const Vec vecs[] = {
        // RFC 1321 A.5 / FIPS 180-4 and NIST examples. NULL msg = all-zero byte.
        {"empty", "", 0,
         "d41d8cd98f00b204e9800998ecf8427e",
         "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"},
        {"abc", "abc", 3,
         "900150983cd24fb0d6963f7d28e17f72",
         "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"},
        {"message-digest", "message digest", 14,
         "f96b697d7cb7938d525a2f31aaf161d0", nullptr},
        {"alphabet26", "abcdefghijklmnopqrstuvwxyz", 26,
         "c3fcd3d76192e4007dfb496cca67e13b", nullptr},
        // The 56-byte message spans two SHA-256 blocks (55 data + padding
        // would not): the classic multi-block vector.
        {"multi-block-56",
         "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq", 56, nullptr,
         "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"},
        {"million-a", nullptr, 1000000,
         "7707d6ae4e027c70eea2a935c2296f21",
         "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0"},
    };
    std::string big;
    for (const Vec& v : vecs) {
        const void* msg = v.msg ? v.msg : (big.assign((size_t)v.len, 'a').data());
        const std::string got_md5 = md5_hex(msg, v.len);
        const std::string got_sha = sha256_hex(msg, v.len);
        bool ok = true;
        std::string detail;
        if (v.md5) {
            ok &= got_md5 == v.md5;
            detail += "md5=" + got_md5;
        }
        if (v.sha) {
            ok &= got_sha == v.sha;
            if (!detail.empty()) detail += ' ';
            detail += "sha256=" + got_sha;
        }
        add(ok, (std::string("hash/vector/") + v.name).c_str(), detail);
    }

    // ---- streaming equals one-shot, at several chunk sizes -----------------
    // The duplicate search feeds a hasher 1 MiB file chunks; a file boundary
    // must never change the digest, whatever the chunk size.
    {
        static unsigned char buf[1 << 20];
        lcg_fill(buf, sizeof buf);
        const std::string want_md5 = "2188cbcc097cf5a64d83409bda861f83";
        const std::string want_sha = "b9a56eb486a3f0de877bfc5063efc387683db561edd38f0273fcc3078153980a";
        const size_t chunks[] = {1, 63, 4096, 65537, sizeof buf};   // incl. odd, unaligned
        bool ok_md5 = true, ok_sha = true;
        for (size_t c : chunks) {
            Md5 m;
            Sha256 s;
            for (size_t off = 0; off < sizeof buf; off += c) {
                const size_t n = (sizeof buf - off < c) ? sizeof buf - off : c;
                m.update(buf + off, n);
                s.update(buf + off, n);
            }
            unsigned char d[32];
            m.finish(d);
            std::string hex;
            append_hex(hex, d, 16);
            ok_md5 &= hex == want_md5;
            hex.clear();
            s.finish(d);
            append_hex(hex, d, 32);
            ok_sha &= hex == want_sha;
        }
        add(ok_md5, "hash/stream-equals-oneshot/md5",
            "5 chunk sizes over 1 MiB, want " + want_md5);
        add(ok_sha, "hash/stream-equals-oneshot/sha256",
            "5 chunk sizes over 1 MiB, want " + want_sha);
    }

    return all;
}

} // namespace hashx
} // namespace volundex
