#ifndef ROBI_AUTH_H_
#define ROBI_AUTH_H_

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <string>
#include <string_view>

namespace robi {

// -----------------------------------------------------------------------------
// Security constants (bounded for ESP32-S3 SRAM)
// -----------------------------------------------------------------------------
inline constexpr size_t kPinMinLen = 4;
inline constexpr size_t kPinMaxLen = 32;
inline constexpr size_t kSaltBytes = 16;          // 128-bit per-device random salt
inline constexpr size_t kSaltHexLen = 32;         // 16 * 2 hex chars
inline constexpr size_t kHashBytes = 32;          // 256-bit PBKDF2-HMAC-SHA256 digest
inline constexpr size_t kHashHexLen = 64;         // 32 * 2 hex chars
inline constexpr uint32_t kPbkdf2Iterations = 10000;

inline constexpr size_t kSessionTokenBytes = 16;  // 128-bit random session & CSRF tokens
inline constexpr size_t kSessionTokenHexLen = 32;
inline constexpr size_t kMaxSessions = 4;         // Bounded SRAM session table
inline constexpr int64_t kSessionIdleTtlMs = 30LL * 60 * 1000;       // 30 minutes idle TTL
inline constexpr int64_t kSessionAbsoluteTtlMs = 12LL * 60 * 60 * 1000;  // 12 hours absolute TTL

inline constexpr int kMaxFailedLoginAttempts = 5;
inline constexpr int64_t kLoginLockoutMs = 60LL * 1000;  // 60-second cooldown after 5 failures

inline constexpr const char* kSessionCookieName = "robi_sid";

// -----------------------------------------------------------------------------
// Constant-time primitives & secure zeroization
// -----------------------------------------------------------------------------
inline void SecureZero(void* ptr, size_t len) {
    volatile uint8_t* p = static_cast<volatile uint8_t*>(ptr);
    while (len--) {
        *p++ = 0;
    }
}

inline bool ConstantTimeEqual(const uint8_t* a, const uint8_t* b, size_t len) {
    volatile uint8_t diff = 0;
    for (size_t i = 0; i < len; ++i) {
        diff |= static_cast<uint8_t>(a[i] ^ b[i]);
    }
    return diff == 0;
}

inline bool ConstantTimeEqual(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    return ConstantTimeEqual(reinterpret_cast<const uint8_t*>(a.data()),
                             reinterpret_cast<const uint8_t*>(b.data()), a.size());
}

// -----------------------------------------------------------------------------
// Hex encoding / decoding
// -----------------------------------------------------------------------------
inline std::string HexEncode(const uint8_t* data, size_t len) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.resize(len * 2);
    for (size_t i = 0; i < len; ++i) {
        out[i * 2] = kHex[(data[i] >> 4) & 0x0F];
        out[i * 2 + 1] = kHex[data[i] & 0x0F];
    }
    return out;
}

inline int HexNibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

inline bool HexDecode(std::string_view hex, uint8_t* out, size_t out_len) {
    if (hex.size() != out_len * 2) return false;
    for (size_t i = 0; i < out_len; ++i) {
        int hi = HexNibble(hex[i * 2]);
        int lo = HexNibble(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) return false;
        out[i] = static_cast<uint8_t>((hi << 4) | lo);
    }
    return true;
}

// -----------------------------------------------------------------------------
// Self-contained RFC 6234 SHA-256, RFC 2104 HMAC-SHA256, RFC 2898 PBKDF2-HMAC-SHA256
// Portable across ESP-IDF v6.1 (Mbed TLS 4.0) and host C++20 unit tests.
// -----------------------------------------------------------------------------
class Sha256 {
public:
    static constexpr size_t kDigestSize = 32;
    static constexpr size_t kBlockSize = 64;

    Sha256() { Reset(); }

    void Reset() {
        state_[0] = 0x6a09e667u;
        state_[1] = 0xbb67ae85u;
        state_[2] = 0x3c6ef372u;
        state_[3] = 0xa54ff53au;
        state_[4] = 0x510e527fu;
        state_[5] = 0x9b05688cu;
        state_[6] = 0x1f83d9abu;
        state_[7] = 0x5be0cd19u;
        total_bytes_ = 0;
        buf_len_ = 0;
    }

    void Update(const uint8_t* data, size_t len) {
        total_bytes_ += len;
        size_t offset = 0;
        if (buf_len_ > 0) {
            size_t take = std::min(kBlockSize - buf_len_, len);
            std::memcpy(buf_ + buf_len_, data, take);
            buf_len_ += take;
            offset += take;
            if (buf_len_ == kBlockSize) {
                Compress(buf_);
                buf_len_ = 0;
            }
        }
        while (offset + kBlockSize <= len) {
            Compress(data + offset);
            offset += kBlockSize;
        }
        if (offset < len) {
            buf_len_ = len - offset;
            std::memcpy(buf_, data + offset, buf_len_);
        }
    }

    void Final(uint8_t out[kDigestSize]) {
        uint64_t total_bits = total_bytes_ * 8ULL;
        buf_[buf_len_++] = 0x80;
        if (buf_len_ > 56) {
            std::memset(buf_ + buf_len_, 0, kBlockSize - buf_len_);
            Compress(buf_);
            buf_len_ = 0;
        }
        std::memset(buf_ + buf_len_, 0, 56 - buf_len_);
        for (int i = 0; i < 8; ++i) {
            buf_[56 + i] = static_cast<uint8_t>((total_bits >> (56 - i * 8)) & 0xFFu);
        }
        Compress(buf_);
        for (int i = 0; i < 8; ++i) {
            out[i * 4 + 0] = static_cast<uint8_t>((state_[i] >> 24) & 0xFFu);
            out[i * 4 + 1] = static_cast<uint8_t>((state_[i] >> 16) & 0xFFu);
            out[i * 4 + 2] = static_cast<uint8_t>((state_[i] >> 8) & 0xFFu);
            out[i * 4 + 3] = static_cast<uint8_t>(state_[i] & 0xFFu);
        }
        SecureZero(buf_, sizeof(buf_));
    }

    static void Hash(const uint8_t* data, size_t len, uint8_t out[kDigestSize]) {
        Sha256 ctx;
        ctx.Update(data, len);
        ctx.Final(out);
    }

private:
    static inline uint32_t Rotr(uint32_t x, uint32_t n) { return (x >> n) | (x << (32u - n)); }

    void Compress(const uint8_t block[kBlockSize]) {
        static constexpr uint32_t kK[64] = {
            0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
            0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
            0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
            0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
            0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
            0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
            0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
            0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
            0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
            0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
            0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
            0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
            0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
            0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
            0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
            0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
        };
        uint32_t w[64];
        for (int i = 0; i < 16; ++i) {
            w[i] = (static_cast<uint32_t>(block[i * 4 + 0]) << 24) |
                   (static_cast<uint32_t>(block[i * 4 + 1]) << 16) |
                   (static_cast<uint32_t>(block[i * 4 + 2]) << 8) |
                   static_cast<uint32_t>(block[i * 4 + 3]);
        }
        for (int i = 16; i < 64; ++i) {
            uint32_t s0 = Rotr(w[i - 15], 7) ^ Rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            uint32_t s1 = Rotr(w[i - 2], 17) ^ Rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }

        uint32_t a = state_[0], b = state_[1], c = state_[2], d = state_[3];
        uint32_t e = state_[4], f = state_[5], g = state_[6], h = state_[7];
        for (int i = 0; i < 64; ++i) {
            uint32_t S1 = Rotr(e, 6) ^ Rotr(e, 11) ^ Rotr(e, 25);
            uint32_t ch = (e & f) ^ ((~e) & g);
            uint32_t temp1 = h + S1 + ch + kK[i] + w[i];
            uint32_t S0 = Rotr(a, 2) ^ Rotr(a, 13) ^ Rotr(a, 22);
            uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            uint32_t temp2 = S0 + maj;
            h = g;
            g = f;
            f = e;
            e = d + temp1;
            d = c;
            c = b;
            b = a;
            a = temp1 + temp2;
        }
        state_[0] += a;
        state_[1] += b;
        state_[2] += c;
        state_[3] += d;
        state_[4] += e;
        state_[5] += f;
        state_[6] += g;
        state_[7] += h;
    }

    uint32_t state_[8] = {};
    uint64_t total_bytes_ = 0;
    uint8_t buf_[kBlockSize] = {};
    size_t buf_len_ = 0;
};

inline void HmacSha256(const uint8_t* key, size_t key_len, const uint8_t* msg, size_t msg_len,
                       uint8_t out[Sha256::kDigestSize]) {
    uint8_t k_block[Sha256::kBlockSize] = {};
    if (key_len > Sha256::kBlockSize) {
        Sha256::Hash(key, key_len, k_block);
    } else {
        std::memcpy(k_block, key, key_len);
    }
    uint8_t ipad[Sha256::kBlockSize];
    uint8_t opad[Sha256::kBlockSize];
    for (size_t i = 0; i < Sha256::kBlockSize; ++i) {
        ipad[i] = static_cast<uint8_t>(k_block[i] ^ 0x36u);
        opad[i] = static_cast<uint8_t>(k_block[i] ^ 0x5cu);
    }

    uint8_t inner_hash[Sha256::kDigestSize];
    Sha256 inner;
    inner.Update(ipad, sizeof(ipad));
    inner.Update(msg, msg_len);
    inner.Final(inner_hash);

    Sha256 outer;
    outer.Update(opad, sizeof(opad));
    outer.Update(inner_hash, sizeof(inner_hash));
    outer.Final(out);

    SecureZero(k_block, sizeof(k_block));
    SecureZero(ipad, sizeof(ipad));
    SecureZero(opad, sizeof(opad));
    SecureZero(inner_hash, sizeof(inner_hash));
}

inline void Pbkdf2HmacSha256(const uint8_t* password, size_t password_len, const uint8_t* salt,
                             size_t salt_len, uint32_t iterations, uint8_t* dk, size_t dk_len) {
    uint32_t block_index = 1;
    size_t generated = 0;
    uint8_t u[Sha256::kDigestSize];
    uint8_t t[Sha256::kDigestSize];

    // Pre-build salt || INT_32_BE(block_index)
    std::string salt_blk;
    salt_blk.resize(salt_len + 4);
    if (salt_len > 0) {
        std::memcpy(salt_blk.data(), salt, salt_len);
    }

    while (generated < dk_len) {
        salt_blk[salt_len + 0] = static_cast<uint8_t>((block_index >> 24) & 0xFFu);
        salt_blk[salt_len + 1] = static_cast<uint8_t>((block_index >> 16) & 0xFFu);
        salt_blk[salt_len + 2] = static_cast<uint8_t>((block_index >> 8) & 0xFFu);
        salt_blk[salt_len + 3] = static_cast<uint8_t>(block_index & 0xFFu);

        HmacSha256(password, password_len, reinterpret_cast<const uint8_t*>(salt_blk.data()),
                   salt_blk.size(), u);
        std::memcpy(t, u, sizeof(t));

        for (uint32_t iter = 1; iter < iterations; ++iter) {
            HmacSha256(password, password_len, u, sizeof(u), u);
            for (size_t j = 0; j < sizeof(t); ++j) {
                t[j] ^= u[j];
            }
        }

        size_t take = std::min(sizeof(t), dk_len - generated);
        std::memcpy(dk + generated, t, take);
        generated += take;
        ++block_index;
    }

    SecureZero(u, sizeof(u));
    SecureZero(t, sizeof(t));
    if (!salt_blk.empty()) {
        SecureZero(salt_blk.data(), salt_blk.size());
    }
}

// -----------------------------------------------------------------------------
// Parent PIN validation, hashing & constant-time verification
// -----------------------------------------------------------------------------
inline bool IsValidParentPin(std::string_view pin) {
    if (pin.size() < kPinMinLen || pin.size() > kPinMaxLen) return false;
    bool has_non_space = false;
    for (unsigned char ch : pin) {
        if (ch < 0x20 || ch == 0x7F) return false;
        if (ch != ' ') has_non_space = true;
    }
    return has_non_space;
}

inline bool HashParentPinHex(std::string_view pin, std::string_view salt_hex, std::string& hash_hex_out,
                             uint32_t iterations = kPbkdf2Iterations) {
    if (!IsValidParentPin(pin) || salt_hex.size() != kSaltHexLen) {
        return false;
    }
    uint8_t salt[kSaltBytes];
    if (!HexDecode(salt_hex, salt, sizeof(salt))) {
        return false;
    }
    uint8_t digest[kHashBytes];
    Pbkdf2HmacSha256(reinterpret_cast<const uint8_t*>(pin.data()), pin.size(), salt, sizeof(salt),
                     iterations, digest, sizeof(digest));
    hash_hex_out = HexEncode(digest, sizeof(digest));
    SecureZero(salt, sizeof(salt));
    SecureZero(digest, sizeof(digest));
    return true;
}

inline bool VerifyParentPinHex(std::string_view pin, std::string_view salt_hex,
                               std::string_view expected_hash_hex,
                               uint32_t iterations = kPbkdf2Iterations) {
    if (!IsValidParentPin(pin) || salt_hex.size() != kSaltHexLen ||
        expected_hash_hex.size() != kHashHexLen) {
        return false;
    }
    uint8_t expected_bytes[kHashBytes];
    if (!HexDecode(expected_hash_hex, expected_bytes, sizeof(expected_bytes))) {
        return false;
    }
    uint8_t salt[kSaltBytes];
    if (!HexDecode(salt_hex, salt, sizeof(salt))) {
        SecureZero(expected_bytes, sizeof(expected_bytes));
        return false;
    }
    uint8_t computed[kHashBytes];
    Pbkdf2HmacSha256(reinterpret_cast<const uint8_t*>(pin.data()), pin.size(), salt, sizeof(salt),
                     iterations, computed, sizeof(computed));
    bool match = ConstantTimeEqual(computed, expected_bytes, sizeof(computed));
    SecureZero(salt, sizeof(salt));
    SecureZero(expected_bytes, sizeof(expected_bytes));
    SecureZero(computed, sizeof(computed));
    return match;
}

// -----------------------------------------------------------------------------
// HTTP Cookie & LAN Origin helpers
// -----------------------------------------------------------------------------
inline std::string ExtractCookieValue(std::string_view cookie_header, std::string_view name) {
    size_t pos = 0;
    while (pos < cookie_header.size()) {
        size_t semi = cookie_header.find(';', pos);
        std::string_view part =
            (semi == std::string_view::npos) ? cookie_header.substr(pos)
                                             : cookie_header.substr(pos, semi - pos);
        // Trim leading whitespace
        while (!part.empty() && (part.front() == ' ' || part.front() == '\t')) {
            part.remove_prefix(1);
        }
        // Trim trailing whitespace
        while (!part.empty() && (part.back() == ' ' || part.back() == '\t')) {
            part.remove_suffix(1);
        }
        size_t eq = part.find('=');
        if (eq != std::string_view::npos) {
            std::string_view k = part.substr(0, eq);
            while (!k.empty() && (k.back() == ' ' || k.back() == '\t')) {
                k.remove_suffix(1);
            }
            if (k == name) {
                std::string_view v = part.substr(eq + 1);
                while (!v.empty() && (v.front() == ' ' || v.front() == '\t')) {
                    v.remove_prefix(1);
                }
                return std::string(v);
            }
        }
        if (semi == std::string_view::npos) break;
        pos = semi + 1;
    }
    return {};
}

inline bool IsDigitsOnly(std::string_view s) {
    if (s.empty()) return false;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
    }
    return true;
}

inline bool IsAllowedLanOrigin(std::string_view origin) {
    if (origin.empty()) return true;  // Same-origin / non-browser curl requests omit Origin
    if (origin.rfind("http://", 0) != 0) return false;
    std::string_view host_port = origin.substr(7);
    if (host_port.empty() || host_port.find('/') != std::string_view::npos) return false;

    std::string_view host = host_port;
    size_t colon = host_port.find(':');
    if (colon != std::string_view::npos) {
        std::string_view port = host_port.substr(colon + 1);
        if (!IsDigitsOnly(port) || port.size() > 5) return false;
        host = host_port.substr(0, colon);
    }

    if (host == "robi" || host == "robi.local") return true;

    // Strict IPv4 RFC1918 check: 192.168.x.x, 10.x.x.x, 172.16-31.x.x
    int octets[4] = {};
    int idx = 0;
    size_t start = 0;
    while (idx < 4 && start <= host.size()) {
        size_t dot = host.find('.', start);
        std::string_view seg =
            (dot == std::string_view::npos) ? host.substr(start) : host.substr(start, dot - start);
        if (!IsDigitsOnly(seg) || seg.size() > 3) return false;
        int val = 0;
        for (char c : seg) val = val * 10 + (c - '0');
        if (val > 255) return false;
        octets[idx++] = val;
        if (dot == std::string_view::npos) {
            start = host.size() + 1;
            break;
        }
        start = dot + 1;
    }
    if (idx != 4 || start != host.size() + 1) return false;
    if (octets[0] == 10) return true;
    if (octets[0] == 192 && octets[1] == 168) return true;
    if (octets[0] == 172 && octets[1] >= 16 && octets[1] <= 31) return true;
    return false;
}

// -----------------------------------------------------------------------------
// Bounded in-memory session table (max 4 sessions in SRAM)
// -----------------------------------------------------------------------------
struct SessionTokens {
    std::string sid;
    std::string csrf_token;
};

class SessionManager {
public:
    using RandomFillFn = std::function<void(uint8_t*, size_t)>;

    SessionManager() = default;

    SessionTokens CreateSession(int64_t now_ms, const RandomFillFn& fill_random) {
        PurgeExpired(now_ms);

        // Pick first inactive slot, or LRU slot if full
        size_t slot = kMaxSessions;
        size_t lru_slot = 0;
        int64_t oldest_seen = slots_[0].last_seen_ms;
        for (size_t i = 0; i < kMaxSessions; ++i) {
            if (!slots_[i].active) {
                slot = i;
                break;
            }
            if (slots_[i].last_seen_ms < oldest_seen) {
                oldest_seen = slots_[i].last_seen_ms;
                lru_slot = i;
            }
        }
        if (slot == kMaxSessions) {
            slot = lru_slot;
        }

        uint8_t sid_raw[kSessionTokenBytes];
        uint8_t csrf_raw[kSessionTokenBytes];
        fill_random(sid_raw, sizeof(sid_raw));
        fill_random(csrf_raw, sizeof(csrf_raw));

        std::string sid_hex = HexEncode(sid_raw, sizeof(sid_raw));
        std::string csrf_hex = HexEncode(csrf_raw, sizeof(csrf_raw));
        SecureZero(sid_raw, sizeof(sid_raw));
        SecureZero(csrf_raw, sizeof(csrf_raw));

        auto& e = slots_[slot];
        std::memcpy(e.sid, sid_hex.data(), kSessionTokenHexLen);
        e.sid[kSessionTokenHexLen] = '\0';
        std::memcpy(e.csrf, csrf_hex.data(), kSessionTokenHexLen);
        e.csrf[kSessionTokenHexLen] = '\0';
        e.created_ms = now_ms;
        e.last_seen_ms = now_ms;
        e.active = true;

        return {std::move(sid_hex), std::move(csrf_hex)};
    }

    bool ValidateSession(std::string_view sid, int64_t now_ms, std::string* csrf_out = nullptr) {
        if (sid.size() != kSessionTokenHexLen) return false;

        int matched_idx = -1;
        for (size_t i = 0; i < kMaxSessions; ++i) {
            if (!slots_[i].active) continue;
            if (ConstantTimeEqual(std::string_view(slots_[i].sid, kSessionTokenHexLen), sid)) {
                matched_idx = static_cast<int>(i);
            }
        }
        if (matched_idx < 0) return false;

        auto& e = slots_[static_cast<size_t>(matched_idx)];
        if (IsExpired(e, now_ms)) {
            ClearSlot(e);
            return false;
        }
        e.last_seen_ms = now_ms;
        if (csrf_out != nullptr) {
            csrf_out->assign(e.csrf, kSessionTokenHexLen);
        }
        return true;
    }

    void RevokeSession(std::string_view sid) {
        if (sid.size() != kSessionTokenHexLen) return;
        for (auto& e : slots_) {
            if (e.active &&
                ConstantTimeEqual(std::string_view(e.sid, kSessionTokenHexLen), sid)) {
                ClearSlot(e);
            }
        }
    }

    void RevokeOtherSessions(std::string_view keep_sid) {
        for (auto& e : slots_) {
            if (!e.active) continue;
            if (keep_sid.size() != kSessionTokenHexLen ||
                !ConstantTimeEqual(std::string_view(e.sid, kSessionTokenHexLen), keep_sid)) {
                ClearSlot(e);
            }
        }
    }

    void RevokeAllSessions() {
        for (auto& e : slots_) {
            ClearSlot(e);
        }
    }

    size_t ActiveCount(int64_t now_ms) {
        PurgeExpired(now_ms);
        size_t n = 0;
        for (const auto& e : slots_) {
            if (e.active) ++n;
        }
        return n;
    }

private:
    struct Entry {
        bool active = false;
        char sid[kSessionTokenHexLen + 1] = {};
        char csrf[kSessionTokenHexLen + 1] = {};
        int64_t created_ms = 0;
        int64_t last_seen_ms = 0;
    };

    static bool IsExpired(const Entry& e, int64_t now_ms) {
        if (now_ms < e.created_ms || now_ms < e.last_seen_ms) return true;
        if (now_ms - e.created_ms >= kSessionAbsoluteTtlMs) return true;
        if (now_ms - e.last_seen_ms >= kSessionIdleTtlMs) return true;
        return false;
    }

    static void ClearSlot(Entry& e) {
        SecureZero(e.sid, sizeof(e.sid));
        SecureZero(e.csrf, sizeof(e.csrf));
        e.created_ms = 0;
        e.last_seen_ms = 0;
        e.active = false;
    }

    void PurgeExpired(int64_t now_ms) {
        for (auto& e : slots_) {
            if (e.active && IsExpired(e, now_ms)) {
                ClearSlot(e);
            }
        }
    }

    std::array<Entry, kMaxSessions> slots_{};
};

// -----------------------------------------------------------------------------
// Failed-login rate limiter & cooldown lockout
// -----------------------------------------------------------------------------
class LoginRateLimiter {
public:
    bool CheckAllowed(int64_t now_ms, int* retry_after_sec_out = nullptr) {
        if (lockout_until_ms_ > 0) {
            if (now_ms < lockout_until_ms_) {
                if (retry_after_sec_out != nullptr) {
                    int64_t rem_ms = lockout_until_ms_ - now_ms;
                    *retry_after_sec_out = static_cast<int>(std::max<int64_t>(1, (rem_ms + 999) / 1000));
                }
                return false;
            }
            lockout_until_ms_ = 0;
            failed_attempts_ = 0;
        }
        if (retry_after_sec_out != nullptr) *retry_after_sec_out = 0;
        return true;
    }

    // Returns true if this failure triggered a lockout.
    bool RecordFailure(int64_t now_ms, int* retry_after_sec_out = nullptr,
                       int* remaining_attempts_out = nullptr) {
        ++failed_attempts_;
        if (failed_attempts_ >= kMaxFailedLoginAttempts) {
            lockout_until_ms_ = now_ms + kLoginLockoutMs;
            if (retry_after_sec_out != nullptr) {
                *retry_after_sec_out = static_cast<int>(kLoginLockoutMs / 1000);
            }
            if (remaining_attempts_out != nullptr) {
                *remaining_attempts_out = 0;
            }
            return true;
        }
        if (retry_after_sec_out != nullptr) *retry_after_sec_out = 0;
        if (remaining_attempts_out != nullptr) {
            *remaining_attempts_out = kMaxFailedLoginAttempts - failed_attempts_;
        }
        return false;
    }

    void RecordSuccess() {
        failed_attempts_ = 0;
        lockout_until_ms_ = 0;
    }

    int failed_attempts() const { return failed_attempts_; }

private:
    int failed_attempts_ = 0;
    int64_t lockout_until_ms_ = 0;
};

// -----------------------------------------------------------------------------
// Pure request-auth evaluator (used by RobiHttpPortal & host unit tests)
// -----------------------------------------------------------------------------
struct RequestAuthResult {
    int http_status = 200;  // 200 OK, 401 Unauthorized, 403 Forbidden
    std::string sid;
    std::string csrf_token;
};

inline RequestAuthResult EvaluateRequestAuth(SessionManager& sessions,
                                             std::string_view cookie_header,
                                             bool require_csrf,
                                             std::string_view csrf_header,
                                             std::string_view origin_header,
                                             int64_t now_ms) {
    RequestAuthResult res;
    std::string sid = ExtractCookieValue(cookie_header, kSessionCookieName);
    std::string expected_csrf;
    if (sid.empty() || !sessions.ValidateSession(sid, now_ms, &expected_csrf)) {
        res.http_status = 401;
        return res;
    }
    if (require_csrf) {
        if (expected_csrf.empty() || !ConstantTimeEqual(csrf_header, expected_csrf)) {
            res.http_status = 403;
            return res;
        }
        if (!IsAllowedLanOrigin(origin_header)) {
            res.http_status = 403;
            return res;
        }
    }
    res.http_status = 200;
    res.sid = std::move(sid);
    res.csrf_token = std::move(expected_csrf);
    return res;
}

}  // namespace robi

#endif  // ROBI_AUTH_H_
