// Volundex - from-scratch MD5 (RFC 1321) and SHA-256 (FIPS 180-4) hashers.
// SPDX-License-Identifier: Apache-2.0
//
// The duplicate search needs a real cryptographic digest to confirm the
// candidates its quick fingerprint picks out, and Volundex ships as one
// statically linked executable with no runtime dependencies, so the two
// algorithms are implemented here from their specifications. Both are pinned
// against the published test vectors (RFC 1321 appendix A.5, FIPS 180-4
// examples and the NIST "abc"/multi-block set) by hashx::selftest(), and the
// streaming API is proven equivalent to one-shot hashing at several chunk
// sizes, including a 1 MiB buffer fed in odd-sized chunks.
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>

namespace volundex {

// Which algorithm the full-content confirmation pass runs. sha256 is the
// default; md5 exists for comparing with the classic duplicate finders.
enum class HashAlgo { sha256, md5 };

namespace hashx {

class Sha256 {
public:
    static constexpr size_t kDigest = 32;
    Sha256() { reset(); }
    void reset();
    void update(const void* data, size_t len);
    // Writes 32 bytes (big-endian words) and returns the object to the
    // initial state, so it can be reused.
    void finish(unsigned char out[kDigest]);
private:
    void compress(const unsigned char* block);
    uint32_t h_[8];
    unsigned char buf_[64];
    size_t fill_ = 0;
    uint64_t bits_ = 0;   // message bytes seen before padding
};

class Md5 {
public:
    static constexpr size_t kDigest = 16;
    Md5() { reset(); }
    void reset();
    void update(const void* data, size_t len);
    // Writes 16 bytes (little-endian words, per RFC 1321) and returns the
    // object to the initial state.
    void finish(unsigned char out[kDigest]);
private:
    void compress(const unsigned char* block);
    uint32_t a_, b_, c_, d_;
    unsigned char buf_[64];
    size_t fill_ = 0;
    uint64_t bits_ = 0;
};

// One-shot over memory, lowercase hex (64 / 32 characters).
std::string sha256_hex(const void* data, size_t len);
std::string md5_hex(const void* data, size_t len);

// "sha256" / "md5" - used to name the proof behind a duplicate group.
const char* algo_name(HashAlgo algo);
size_t algo_digest_len(HashAlgo algo);

// The dispatcher the duplicate search streams a file through: chosen at
// construction, fed in chunks, finished once into lowercase hex.
class FullHasher {
public:
    explicit FullHasher(HashAlgo algo) : algo_(algo) {}
    void update(const void* data, size_t len) {
        if (algo_ == HashAlgo::sha256) sha_.update(data, len);
        else md5_.update(data, len);
    }
    void finish_hex(std::string& out);
private:
    HashAlgo algo_;
    Sha256 sha_;
    Md5 md5_;
};

// RFC 1321 / FIPS 180-4 vectors, streaming-equals-one-shot and chunk-size
// invariance. Appends "PASS name detail" lines to the report in the same
// format as the other suites; returns false when anything failed.
bool selftest(std::string& report);

} // namespace hashx
} // namespace volundex
