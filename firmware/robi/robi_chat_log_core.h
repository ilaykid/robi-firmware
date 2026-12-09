#ifndef ROBI_CHAT_LOG_CORE_H_
#define ROBI_CHAT_LOG_CORE_H_

#include "robi_utf8.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace robi {

class IFlashRegion {
public:
    virtual ~IFlashRegion() = default;
    virtual size_t SectorSize() const = 0;
    virtual size_t SectorCount() const = 0;
    virtual bool Read(size_t offset, void* dst, size_t len) const = 0;
    virtual bool Write(size_t offset, const void* src, size_t len) = 0;
    virtual bool EraseSector(size_t sector_idx) = 0;
};

struct ChatTurnRecord {
    uint32_t seq = 0;
    uint32_t session_id = 0;
    uint32_t timestamp = 0;
    uint8_t role = 0;  // 1 = user, 2 = assistant
    std::string scope;
    std::string text;
};

struct ChatSessionMeta {
    uint32_t session_id = 0;
    uint32_t start_ts = 0;
    uint32_t last_ts = 0;
    uint16_t turn_count = 0;
    std::string scope;
    std::string preview;
    std::vector<uint16_t> sectors;
};

struct ChatStorageStats {
    size_t used_bytes = 0;
    size_t total_bytes = 0;
    size_t used_sectors = 0;
    size_t total_sectors = 0;
    uint32_t total_sessions = 0;
    uint32_t total_turns = 0;
};

inline uint32_t ComputeCrc32(const void* data, size_t len, uint32_t seed = 0) {
    const auto* p = static_cast<const uint8_t*>(data);
    uint32_t crc = ~seed;
    for (size_t i = 0; i < len; ++i) {
        crc ^= p[i];
        for (int b = 0; b < 8; ++b) {
            const uint32_t mask = static_cast<uint32_t>(-static_cast<int32_t>(crc & 1u));
            crc = (crc >> 1) ^ (0xEDB88320u & mask);
        }
    }
    return ~crc;
}

class RobiChatLogEngine {
public:
    static constexpr uint32_t kSectorMagic = 0x52434C31u;  // "RCL1"
    static constexpr uint32_t kRecordMagic = 0x5254524Eu;  // "RTRN"
    static constexpr uint16_t kFormatVersion = 1;
    static constexpr size_t kSectorHeaderSize = 16;
    static constexpr size_t kRecordHeaderSize = 24;
    static constexpr size_t kMaxScopeBytes = 48;
    static constexpr size_t kMaxTextBytes = 1500;
    static constexpr size_t kMaxPreviewBytes = 96;
    static constexpr size_t kMaxPayloadBytes = 4 + kMaxScopeBytes + kMaxTextBytes;  // 1552

    static constexpr uint8_t kRoleUser = 1;
    static constexpr uint8_t kRoleAssistant = 2;
    static constexpr uint8_t kRoleTombstone = 0xFE;

    bool Mount(IFlashRegion* backend) {
        backend_ = backend;
        sessions_.clear();
        sector_gens_.clear();
        sector_used_bytes_.clear();
        has_active_sector_ = false;
        write_sector_ = 0;
        write_offset_ = kSectorHeaderSize;
        max_gen_ = 0;
        next_seq_ = 1;
        next_session_id_ = 1;

        if (backend_ == nullptr || backend_->SectorSize() < (kSectorHeaderSize + kRecordHeaderSize + 64) ||
            backend_->SectorCount() == 0) {
            return false;
        }

        const size_t sec_sz = backend_->SectorSize();
        const size_t sec_cnt = backend_->SectorCount();
        sector_gens_.assign(sec_cnt, 0);
        sector_used_bytes_.assign(sec_cnt, 0);

        struct ValidSec {
            uint16_t idx;
            uint32_t gen;
        };
        std::vector<ValidSec> valid;
        valid.reserve(sec_cnt);

        for (size_t s = 0; s < sec_cnt; ++s) {
            SectorHeader sh = {};
            if (!backend_->Read(s * sec_sz, &sh, sizeof(sh))) continue;
            if (!IsValidSectorHeader(sh)) continue;
            sector_gens_[s] = sh.sector_gen;
            valid.push_back({static_cast<uint16_t>(s), sh.sector_gen});
        }

        if (valid.empty()) {
            return true;
        }

        std::sort(valid.begin(), valid.end(), [](const ValidSec& a, const ValidSec& b) {
            return a.gen < b.gen;
        });

        max_gen_ = valid.back().gen;
        write_sector_ = valid.back().idx;
        has_active_sector_ = true;

        std::unordered_set<uint32_t> tombstones;
        std::vector<uint8_t> sec_buf(sec_sz);

        for (const auto& vs : valid) {
            const size_t base = static_cast<size_t>(vs.idx) * sec_sz;
            if (!backend_->Read(base, sec_buf.data(), sec_sz)) continue;

            size_t off = kSectorHeaderSize;
            bool corrupt_tail = false;
            while (off + kRecordHeaderSize <= sec_sz) {
                RecordHeader rh = {};
                std::memcpy(&rh, sec_buf.data() + off, sizeof(rh));
                if (IsAllErased(&rh, sizeof(rh))) {
                    break;
                }
                if (rh.magic != kRecordMagic || rh.payload_len > kMaxPayloadBytes) {
                    corrupt_tail = true;
                    break;
                }
                const size_t aligned_payload = Align4(rh.payload_len);
                if (off + kRecordHeaderSize + aligned_payload > sec_sz) {
                    corrupt_tail = true;
                    break;
                }
                const uint32_t crc = ComputeRecordCrc(rh, sec_buf.data() + off + kRecordHeaderSize);
                if (crc != rh.payload_crc) {
                    corrupt_tail = true;
                    break;
                }

                if (rh.seq >= next_seq_) next_seq_ = rh.seq + 1;
                if (rh.session_id >= next_session_id_) next_session_id_ = rh.session_id + 1;

                if (rh.role == kRoleTombstone) {
                    tombstones.insert(rh.session_id);
                    EraseSessionFromIndex(rh.session_id);
                } else if ((rh.role == kRoleUser || rh.role == kRoleAssistant) &&
                           tombstones.find(rh.session_id) == tombstones.end()) {
                    std::string scope;
                    std::string text;
                    if (DecodePayload(sec_buf.data() + off + kRecordHeaderSize, rh.payload_len, scope, text)) {
                        IndexTurn(vs.idx, rh.session_id, rh.timestamp, rh.role, scope, text);
                    }
                }

                off += kRecordHeaderSize + aligned_payload;
            }

            sector_used_bytes_[vs.idx] = static_cast<uint16_t>(corrupt_tail ? sec_sz : off);
            if (vs.idx == write_sector_) {
                write_offset_ = corrupt_tail ? sec_sz : off;
            }
        }

        return true;
    }

    uint32_t AllocateSessionId() {
        uint32_t id = next_session_id_++;
        if (id == 0) id = next_session_id_++;
        return id;
    }

    bool AppendTurn(uint32_t session_id, uint32_t timestamp, uint8_t role,
                    std::string_view scope, std::string_view text) {
        if (backend_ == nullptr || session_id == 0) return false;
        if (role != kRoleUser && role != kRoleAssistant) return false;

        std::string clean_scope = Utf8SafeTruncate(scope, kMaxScopeBytes);
        std::string clean_text = Utf8SafeTruncate(text, kMaxTextBytes);
        if (clean_text.empty()) return false;
        if (clean_scope.empty()) clean_scope = "assistant";

        const uint16_t scope_len = static_cast<uint16_t>(clean_scope.size());
        const uint16_t text_len = static_cast<uint16_t>(clean_text.size());
        const uint16_t payload_len = static_cast<uint16_t>(4 + scope_len + text_len);
        const size_t aligned_payload = Align4(payload_len);
        const size_t total_len = kRecordHeaderSize + aligned_payload;

        if (!EnsureSpaceFor(total_len)) return false;

        if (session_id >= next_session_id_) {
            next_session_id_ = session_id + 1;
        }

        std::vector<uint8_t> rec(total_len, 0xFFu);
        RecordHeader rh = {};
        rh.magic = kRecordMagic;
        rh.seq = next_seq_++;
        rh.session_id = session_id;
        rh.timestamp = timestamp;
        rh.payload_len = payload_len;
        rh.role = role;
        rh.flags = 0;

        uint8_t* pay = rec.data() + kRecordHeaderSize;
        WriteLe16(pay, scope_len);
        WriteLe16(pay + 2, text_len);
        std::memcpy(pay + 4, clean_scope.data(), scope_len);
        std::memcpy(pay + 4 + scope_len, clean_text.data(), text_len);
        rh.payload_crc = ComputeRecordCrc(rh, pay);
        std::memcpy(rec.data(), &rh, sizeof(rh));

        const size_t abs_off = write_sector_ * backend_->SectorSize() + write_offset_;
        if (!backend_->Write(abs_off, rec.data(), rec.size())) {
            // Sector write failed (e.g. hardware issue) -> force advancing to a fresh sector on next call
            write_offset_ = backend_->SectorSize();
            return false;
        }

        write_offset_ += total_len;
        sector_used_bytes_[write_sector_] = static_cast<uint16_t>(write_offset_);
        IndexTurn(static_cast<uint16_t>(write_sector_), session_id, timestamp, role, clean_scope, clean_text);
        return true;
    }

    bool DeleteSession(uint32_t session_id) {
        if (backend_ == nullptr || session_id == 0) return false;
        bool existed = false;
        for (const auto& s : sessions_) {
            if (s.session_id == session_id) {
                existed = true;
                break;
            }
        }
        if (!existed) return false;

        if (!EnsureSpaceFor(kRecordHeaderSize)) return false;

        RecordHeader rh = {};
        rh.magic = kRecordMagic;
        rh.seq = next_seq_++;
        rh.session_id = session_id;
        rh.timestamp = 0;
        rh.payload_len = 0;
        rh.role = kRoleTombstone;
        rh.flags = 0;
        rh.payload_crc = ComputeRecordCrc(rh, nullptr);

        const size_t abs_off = write_sector_ * backend_->SectorSize() + write_offset_;
        if (!backend_->Write(abs_off, &rh, sizeof(rh))) {
            write_offset_ = backend_->SectorSize();
            return false;
        }
        write_offset_ += kRecordHeaderSize;
        sector_used_bytes_[write_sector_] = static_cast<uint16_t>(write_offset_);
        EraseSessionFromIndex(session_id);
        return true;
    }

    bool ClearAll() {
        if (backend_ == nullptr) return false;
        const size_t sec_cnt = backend_->SectorCount();
        for (size_t s = 0; s < sec_cnt; ++s) {
            if (s < sector_gens_.size() && sector_gens_[s] != 0) {
                if (!backend_->EraseSector(s)) {
                    return false;
                }
            }
        }
        sessions_.clear();
        sector_gens_.assign(sec_cnt, 0);
        sector_used_bytes_.assign(sec_cnt, 0);
        has_active_sector_ = false;
        write_sector_ = 0;
        write_offset_ = kSectorHeaderSize;
        return true;
    }

    std::vector<ChatSessionMeta> ListSessions(std::string_view scope_filter = "",
                                              size_t max_items = 150) const {
        std::vector<ChatSessionMeta> out;
        out.reserve(sessions_.size());
        for (const auto& s : sessions_) {
            if (!scope_filter.empty() && s.scope != scope_filter) continue;
            out.push_back(s);
        }
        std::sort(out.begin(), out.end(), [](const ChatSessionMeta& a, const ChatSessionMeta& b) {
            return a.session_id > b.session_id;
        });
        if (out.size() > max_items) {
            out.resize(max_items);
        }
        return out;
    }

    bool ReadSessionTurns(uint32_t session_id, std::vector<ChatTurnRecord>& out) const {
        out.clear();
        if (backend_ == nullptr || session_id == 0) return false;

        const ChatSessionMeta* meta = nullptr;
        for (const auto& s : sessions_) {
            if (s.session_id == session_id) {
                meta = &s;
                break;
            }
        }
        if (meta == nullptr) return false;

        const size_t sec_sz = backend_->SectorSize();
        std::vector<uint8_t> sec_buf(sec_sz);

        for (uint16_t sec_idx : meta->sectors) {
            if (sec_idx >= backend_->SectorCount()) continue;
            if (!backend_->Read(static_cast<size_t>(sec_idx) * sec_sz, sec_buf.data(), sec_sz)) continue;

            SectorHeader sh = {};
            std::memcpy(&sh, sec_buf.data(), sizeof(sh));
            if (!IsValidSectorHeader(sh)) continue;

            size_t off = kSectorHeaderSize;
            while (off + kRecordHeaderSize <= sec_sz) {
                RecordHeader rh = {};
                std::memcpy(&rh, sec_buf.data() + off, sizeof(rh));
                if (IsAllErased(&rh, sizeof(rh))) break;
                if (rh.magic != kRecordMagic || rh.payload_len > kMaxPayloadBytes) break;
                const size_t aligned_payload = Align4(rh.payload_len);
                if (off + kRecordHeaderSize + aligned_payload > sec_sz) break;
                if (ComputeRecordCrc(rh, sec_buf.data() + off + kRecordHeaderSize) != rh.payload_crc) break;

                if (rh.session_id == session_id && (rh.role == kRoleUser || rh.role == kRoleAssistant)) {
                    ChatTurnRecord tr;
                    if (DecodePayload(sec_buf.data() + off + kRecordHeaderSize, rh.payload_len,
                                      tr.scope, tr.text)) {
                        tr.seq = rh.seq;
                        tr.session_id = rh.session_id;
                        tr.timestamp = rh.timestamp;
                        tr.role = rh.role;
                        out.push_back(std::move(tr));
                    }
                }
                off += kRecordHeaderSize + aligned_payload;
            }
        }

        std::sort(out.begin(), out.end(), [](const ChatTurnRecord& a, const ChatTurnRecord& b) {
            return a.seq < b.seq;
        });
        return !out.empty();
    }

    void ForEachSessionExport(
        const std::function<bool(const ChatSessionMeta&, const std::vector<ChatTurnRecord>&)>& cb) const {
        auto list = ListSessions("", sessions_.size() + 1);
        std::vector<ChatTurnRecord> turns;
        for (const auto& meta : list) {
            turns.clear();
            if (ReadSessionTurns(meta.session_id, turns)) {
                if (!cb(meta, turns)) break;
            }
        }
    }

    ChatStorageStats GetStats() const {
        ChatStorageStats st;
        if (backend_ == nullptr) return st;
        st.total_sectors = backend_->SectorCount();
        st.total_bytes = backend_->SectorCount() * backend_->SectorSize();
        for (size_t s = 0; s < sector_gens_.size(); ++s) {
            if (sector_gens_[s] != 0) {
                ++st.used_sectors;
                st.used_bytes += sector_used_bytes_[s];
            }
        }
        st.total_sessions = static_cast<uint32_t>(sessions_.size());
        for (const auto& s : sessions_) {
            st.total_turns += s.turn_count;
        }
        return st;
    }

private:
    struct SectorHeader {
        uint32_t magic;
        uint32_t sector_gen;
        uint16_t format_ver;
        uint16_t reserved;
        uint32_t header_crc;
    };
    static_assert(sizeof(SectorHeader) == 16, "SectorHeader must be 16 bytes");

    struct RecordHeader {
        uint32_t magic;
        uint32_t seq;
        uint32_t session_id;
        uint32_t timestamp;
        uint16_t payload_len;
        uint8_t role;
        uint8_t flags;
        uint32_t payload_crc;
    };
    static_assert(sizeof(RecordHeader) == 24, "RecordHeader must be 24 bytes");

    static constexpr size_t Align4(size_t n) { return (n + 3u) & ~size_t(3u); }

    static uint16_t ReadLe16(const uint8_t* p) {
        return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
    }

    static void WriteLe16(uint8_t* p, uint16_t v) {
        p[0] = static_cast<uint8_t>(v & 0xFFu);
        p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    }

    static bool IsAllErased(const void* buf, size_t len) {
        const auto* p = static_cast<const uint8_t*>(buf);
        for (size_t i = 0; i < len; ++i) {
            if (p[i] != 0xFFu) return false;
        }
        return true;
    }

    static bool IsValidSectorHeader(const SectorHeader& sh) {
        if (sh.magic != kSectorMagic || sh.format_ver != kFormatVersion) return false;
        if (sh.sector_gen == 0 || sh.sector_gen == 0xFFFFFFFFu) return false;
        const uint32_t crc = ComputeCrc32(&sh, 12);
        return crc == sh.header_crc;
    }

    static uint32_t ComputeRecordCrc(const RecordHeader& rh, const uint8_t* payload) {
        // CRC covers fields seq..flags (bytes 4..19) plus payload_len bytes
        const auto* raw = reinterpret_cast<const uint8_t*>(&rh);
        uint32_t crc = ComputeCrc32(raw + 4, 16);
        if (rh.payload_len > 0 && payload != nullptr) {
            crc = ComputeCrc32(payload, rh.payload_len, crc);
        }
        return crc;
    }

    static bool DecodePayload(const uint8_t* pay, uint16_t payload_len,
                              std::string& scope_out, std::string& text_out) {
        if (payload_len < 4) return false;
        const uint16_t scope_len = ReadLe16(pay);
        const uint16_t text_len = ReadLe16(pay + 2);
        if (4u + scope_len + text_len != payload_len) return false;
        if (scope_len > kMaxScopeBytes || text_len == 0 || text_len > kMaxTextBytes) return false;
        scope_out = Utf8Sanitize(std::string_view(reinterpret_cast<const char*>(pay + 4), scope_len));
        text_out = Utf8Sanitize(std::string_view(reinterpret_cast<const char*>(pay + 4 + scope_len), text_len));
        if (scope_out.empty()) scope_out = "assistant";
        return !text_out.empty();
    }

    bool EnsureSpaceFor(size_t rec_bytes) {
        const size_t sec_sz = backend_->SectorSize();
        if (rec_bytes > sec_sz - kSectorHeaderSize) return false;
        if (!has_active_sector_ || (write_offset_ + rec_bytes > sec_sz)) {
            return AdvanceToNextSector();
        }
        return true;
    }

    bool AdvanceToNextSector() {
        const size_t sec_cnt = backend_->SectorCount();
        if (sec_cnt == 0) return false;
        const size_t next_sec = has_active_sector_ ? ((write_sector_ + 1) % sec_cnt) : 0;

        if (!backend_->EraseSector(next_sec)) {
            return false;
        }

        uint32_t new_gen = ++max_gen_;
        if (new_gen == 0 || new_gen == 0xFFFFFFFFu) {
            new_gen = 1;
            max_gen_ = 1;
        }

        SectorHeader sh = {};
        sh.magic = kSectorMagic;
        sh.sector_gen = new_gen;
        sh.format_ver = kFormatVersion;
        sh.reserved = 0;
        sh.header_crc = ComputeCrc32(&sh, 12);

        const size_t sec_sz = backend_->SectorSize();
        if (!backend_->Write(next_sec * sec_sz, &sh, sizeof(sh))) {
            return false;
        }

        EvictSectorFromIndex(static_cast<uint16_t>(next_sec));

        sector_gens_[next_sec] = new_gen;
        sector_used_bytes_[next_sec] = kSectorHeaderSize;
        write_sector_ = next_sec;
        write_offset_ = kSectorHeaderSize;
        has_active_sector_ = true;
        return true;
    }

    void EraseSessionFromIndex(uint32_t session_id) {
        for (size_t i = 0; i < sessions_.size();) {
            if (sessions_[i].session_id == session_id) {
                sessions_.erase(sessions_.begin() + static_cast<ptrdiff_t>(i));
            } else {
                ++i;
            }
        }
    }

    void EvictSectorFromIndex(uint16_t evicted_sec) {
        std::vector<uint32_t> affected_sessions;
        for (size_t i = 0; i < sessions_.size();) {
            auto& secs = sessions_[i].sectors;
            auto it = std::find(secs.begin(), secs.end(), evicted_sec);
            if (it != secs.end()) {
                secs.erase(it);
                if (secs.empty()) {
                    sessions_.erase(sessions_.begin() + static_cast<ptrdiff_t>(i));
                    continue;
                }
                affected_sessions.push_back(sessions_[i].session_id);
            }
            ++i;
        }
        // Recompute metadata cleanly for any session that spanned the evicted sector
        for (uint32_t sid : affected_sessions) {
            std::vector<ChatTurnRecord> rem;
            if (!ReadSessionTurns(sid, rem) || rem.empty()) {
                EraseSessionFromIndex(sid);
                continue;
            }
            for (auto& s : sessions_) {
                if (s.session_id == sid) {
                    s.turn_count = static_cast<uint16_t>(rem.size());
                    s.scope = rem.front().scope;
                    s.start_ts = 0;
                    s.last_ts = 0;
                    for (const auto& t : rem) {
                        if (t.timestamp > 0) {
                            if (s.start_ts == 0) s.start_ts = t.timestamp;
                            s.last_ts = t.timestamp;
                        }
                    }
                    s.preview = Utf8SafeTruncate(rem.front().text, kMaxPreviewBytes);
                    break;
                }
            }
        }
    }

    void IndexTurn(uint16_t sector_idx, uint32_t session_id, uint32_t timestamp,
                   uint8_t role, const std::string& scope, const std::string& text) {
        (void)role;
        ChatSessionMeta* target = nullptr;
        for (auto& s : sessions_) {
            if (s.session_id == session_id) {
                target = &s;
                break;
            }
        }
        if (target == nullptr) {
            sessions_.push_back({});
            target = &sessions_.back();
            target->session_id = session_id;
            target->scope = scope;
            target->start_ts = timestamp;
            target->last_ts = timestamp;
            target->preview = Utf8SafeTruncate(text, kMaxPreviewBytes);
        } else {
            if (target->start_ts == 0 && timestamp > 0) target->start_ts = timestamp;
            if (timestamp > 0) target->last_ts = timestamp;
            if (target->preview.empty()) target->preview = Utf8SafeTruncate(text, kMaxPreviewBytes);
        }
        ++target->turn_count;
        if (target->sectors.empty() || target->sectors.back() != sector_idx) {
            if (std::find(target->sectors.begin(), target->sectors.end(), sector_idx) == target->sectors.end()) {
                target->sectors.push_back(sector_idx);
            }
        }
    }

    IFlashRegion* backend_ = nullptr;
    std::vector<ChatSessionMeta> sessions_;
    std::vector<uint32_t> sector_gens_;
    std::vector<uint16_t> sector_used_bytes_;
    bool has_active_sector_ = false;
    size_t write_sector_ = 0;
    size_t write_offset_ = kSectorHeaderSize;
    uint32_t max_gen_ = 0;
    uint32_t next_seq_ = 1;
    uint32_t next_session_id_ = 1;
};

}  // namespace robi

#endif  // ROBI_CHAT_LOG_CORE_H_
