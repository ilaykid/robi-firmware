#include "robi_chat_log.h"
#include "robi_utf8.h"

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_ota_ops.h>
#include <esp_partition.h>
#include <sys/time.h>

#include <algorithm>
#include <cstring>
#include <ctime>

#define TAG "RobiChatLog"

namespace {

constexpr size_t kFlashSectorSize = 4096;
constexpr int64_t kMinValidUnixSec = 1700000000LL;
constexpr int64_t kMaxValidUnixSec = 4102444800LL;
constexpr size_t kMaxPendingTurns = 64;

class EspPartitionRegion final : public robi::IFlashRegion {
public:
    EspPartitionRegion(const esp_partition_t* part, size_t base_offset, size_t region_size)
        : part_(part),
          base_offset_(base_offset),
          sector_count_(region_size / kFlashSectorSize) {}

    size_t SectorSize() const override { return kFlashSectorSize; }
    size_t SectorCount() const override { return sector_count_; }

    bool Read(size_t offset, void* dst, size_t len) const override {
        if (part_ == nullptr || dst == nullptr || offset + len > sector_count_ * kFlashSectorSize) {
            return false;
        }
        return esp_partition_read(part_, base_offset_ + offset, dst, len) == ESP_OK;
    }

    bool Write(size_t offset, const void* src, size_t len) override {
        if (part_ == nullptr || src == nullptr || offset + len > sector_count_ * kFlashSectorSize) {
            return false;
        }
        return esp_partition_write(part_, base_offset_ + offset, src, len) == ESP_OK;
    }

    bool EraseSector(size_t sector_idx) override {
        if (part_ == nullptr || sector_idx >= sector_count_) {
            return false;
        }
        return esp_partition_erase_range(part_, base_offset_ + sector_idx * kFlashSectorSize,
                                         kFlashSectorSize) == ESP_OK;
    }

private:
    const esp_partition_t* part_ = nullptr;
    size_t base_offset_ = 0;
    size_t sector_count_ = 0;
};

class RamFallbackRegion final : public robi::IFlashRegion {
public:
    explicit RamFallbackRegion(size_t sector_count)
        : sector_count_(sector_count) {
        const size_t total = sector_count_ * kFlashSectorSize;
        buf_ = static_cast<uint8_t*>(
            heap_caps_malloc(total, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (buf_ == nullptr) {
            buf_ = static_cast<uint8_t*>(malloc(total));
        }
        if (buf_ != nullptr) {
            std::memset(buf_, 0xFF, total);
        } else {
            sector_count_ = 0;
        }
    }

    ~RamFallbackRegion() override {
        if (buf_ != nullptr) {
            free(buf_);
            buf_ = nullptr;
        }
    }

    size_t SectorSize() const override { return kFlashSectorSize; }
    size_t SectorCount() const override { return sector_count_; }

    bool Read(size_t offset, void* dst, size_t len) const override {
        if (buf_ == nullptr || dst == nullptr || offset + len > sector_count_ * kFlashSectorSize) {
            return false;
        }
        std::memcpy(dst, buf_ + offset, len);
        return true;
    }

    bool Write(size_t offset, const void* src, size_t len) override {
        if (buf_ == nullptr || src == nullptr || offset + len > sector_count_ * kFlashSectorSize) {
            return false;
        }
        const auto* s = static_cast<const uint8_t*>(src);
        for (size_t i = 0; i < len; ++i) {
            buf_[offset + i] &= s[i];
        }
        return true;
    }

    bool EraseSector(size_t sector_idx) override {
        if (buf_ == nullptr || sector_idx >= sector_count_) {
            return false;
        }
        std::memset(buf_ + sector_idx * kFlashSectorSize, 0xFF, kFlashSectorSize);
        return true;
    }

private:
    uint8_t* buf_ = nullptr;
    size_t sector_count_ = 0;
};

std::string TrimWhitespace(std::string_view in) {
    size_t b = 0;
    while (b < in.size() && (in[b] == ' ' || in[b] == '\t' || in[b] == '\r' || in[b] == '\n')) {
        ++b;
    }
    size_t e = in.size();
    while (e > b && (in[e - 1] == ' ' || in[e - 1] == '\t' || in[e - 1] == '\r' || in[e - 1] == '\n')) {
        --e;
    }
    return std::string(in.substr(b, e - b));
}

bool IsInternalBracketPrompt(std::string_view s) {
    return s.size() >= 2 && s.front() == '[' && s.back() == ']';
}

}  // namespace

RobiChatLog& RobiChatLog::GetInstance() {
    static RobiChatLog instance;
    return instance;
}

void RobiChatLog::EnsureInitialized() {
    std::lock_guard<std::mutex> lock(mutex_);
    EnsureInitializedLocked();
}

void RobiChatLog::EnsureInitializedLocked() {
    if (initialized_) return;
    initialized_ = true;

    const esp_partition_t* chats_part =
        esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "chats");
    if (chats_part != nullptr && chats_part->size >= 64 * 1024) {
        region_ = std::make_unique<EspPartitionRegion>(chats_part, 0, chats_part->size);
        if (chats_part->size >= 1024 * 1024 && (chats_part->size % (1024 * 1024)) == 0) {
            backend_name_ = "chats_" + std::to_string(chats_part->size / (1024 * 1024)) + "mb";
        } else {
            backend_name_ = "chats_" + std::to_string(chats_part->size / 1024) + "kb";
        }
    } else {
        const esp_partition_t* ota1 = esp_partition_find_first(
            ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_1, nullptr);
        const esp_partition_t* running = esp_ota_get_running_partition();
        if (ota1 != nullptr && running != ota1 && ota1->size >= 0x200000) {
            constexpr size_t kTailBytes = 0x100000;  // 1 MB tail of unused ota_1
            region_ = std::make_unique<EspPartitionRegion>(ota1, ota1->size - kTailBytes, kTailBytes);
            backend_name_ = "ota1_1mb";
        } else {
            region_ = std::make_unique<RamFallbackRegion>(16);  // 64 KB PSRAM fallback
            backend_name_ = "ram_only";
        }
    }

    if (!engine_.Mount(region_.get())) {
        ESP_LOGW(TAG, "Chat log mount failed on %s; falling back to RAM", backend_name_.c_str());
        region_ = std::make_unique<RamFallbackRegion>(16);
        backend_name_ = "ram_only";
        engine_.Mount(region_.get());
    }

    auto st = engine_.GetStats();
    ESP_LOGI(TAG, "Chat log ready (%s, %u KB, %lu sessions, %lu turns)",
             backend_name_.c_str(),
             static_cast<unsigned>(st.total_bytes / 1024),
             static_cast<unsigned long>(st.total_sessions),
             static_cast<unsigned long>(st.total_turns));
}

void RobiChatLog::SetAudioBusyProvider(std::function<bool()> cb) {
    std::lock_guard<std::mutex> lock(mutex_);
    audio_busy_cb_ = std::move(cb);
}

uint32_t RobiChatLog::CurrentUnixTimestamp() {
    std::time_t now = std::time(nullptr);
    if (now >= kMinValidUnixSec && now < kMaxValidUnixSec) {
        return static_cast<uint32_t>(now);
    }
    return 0;
}

void RobiChatLog::SyncClockFromUnix(int64_t unix_sec) {
    if (unix_sec < kMinValidUnixSec || unix_sec >= kMaxValidUnixSec) return;
    std::time_t now = std::time(nullptr);
    if (now >= kMinValidUnixSec) return;  // SNTP or earlier sync already set a valid wall clock
    timeval tv = {};
    tv.tv_sec = static_cast<time_t>(unix_sec);
    tv.tv_usec = 0;
    if (settimeofday(&tv, nullptr) == 0) {
        ESP_LOGI(TAG, "Wall clock synced from portal fallback: %lld", static_cast<long long>(unix_sec));
    }
}

void RobiChatLog::BeginSession(const std::string& scope) {
    std::lock_guard<std::mutex> lock(mutex_);
    EnsureInitializedLocked();
    active_scope_ = robi::Utf8SafeTruncate(scope.empty() ? "assistant" : scope,
                                          robi::RobiChatLogEngine::kMaxScopeBytes);
    if (active_scope_.empty()) active_scope_ = "assistant";
    active_session_id_ = 0;  // Lazy allocation on first non-empty turn
}

void RobiChatLog::RecordTurn(const std::string& scope, const std::string& role,
                             const std::string& text) {
    std::string trimmed = TrimWhitespace(text);
    if (trimmed.empty() || IsInternalBracketPrompt(trimmed)) return;
    std::string clean_text =
        robi::Utf8SafeTruncate(trimmed, robi::RobiChatLogEngine::kMaxTextBytes);
    if (clean_text.empty()) return;

    const uint8_t role_code = (role == "assistant") ? robi::RobiChatLogEngine::kRoleAssistant
                                                    : robi::RobiChatLogEngine::kRoleUser;
    const uint32_t ts = CurrentUnixTimestamp();

    std::lock_guard<std::mutex> lock(mutex_);
    EnsureInitializedLocked();

    std::string eff_scope = scope.empty() ? active_scope_ : scope;
    eff_scope = robi::Utf8SafeTruncate(eff_scope, robi::RobiChatLogEngine::kMaxScopeBytes);
    if (eff_scope.empty()) eff_scope = "assistant";

    if (active_session_id_ == 0) {
        active_session_id_ = engine_.AllocateSessionId();
    }

    if (pending_turns_.size() >= kMaxPendingTurns) {
        pending_turns_.erase(pending_turns_.begin());
    }
    pending_turns_.push_back({active_session_id_, ts, role_code, std::move(eff_scope), std::move(clean_text)});
    ScheduleFlushLocked(2500000ULL);  // 2.5s deferred flash commit
}

void RobiChatLog::EndSession() {
    std::lock_guard<std::mutex> lock(mutex_);
    active_session_id_ = 0;
    if (!pending_turns_.empty()) {
        ScheduleFlushLocked(250000ULL);  // Flush promptly 250ms after session ends
    }
}

void RobiChatLog::ScheduleFlushLocked(uint64_t delay_us) {
    if (flush_timer_ == nullptr) {
        esp_timer_create_args_t targs = {};
        targs.callback = [](void*) { RobiChatLog::GetInstance().FlushPendingFromInternalStack(); };
        targs.dispatch_method = ESP_TIMER_TASK;
        targs.name = "robi_chat_fl";
        if (esp_timer_create(&targs, &flush_timer_) != ESP_OK) {
            flush_timer_ = nullptr;
            return;
        }
    }
    esp_timer_stop(flush_timer_);
    esp_timer_start_once(flush_timer_, delay_us);
}

void RobiChatLog::FlushPendingFromInternalStack() {
    std::function<bool()> busy_cb;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        busy_cb = audio_busy_cb_;
    }
    if (busy_cb && busy_cb()) {
        std::lock_guard<std::mutex> lock(mutex_);
        ScheduleFlushLocked(2000000ULL);  // Defer 2s while audio/mic/speaker is active
        return;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    EnsureInitializedLocked();

    if (pending_clear_all_) {
        pending_clear_all_ = false;
        pending_deletes_.clear();
        pending_turns_.clear();
        active_session_id_ = 0;
        engine_.ClearAll();
        return;
    }

    if (!pending_deletes_.empty()) {
        for (uint32_t sid : pending_deletes_) {
            engine_.DeleteSession(sid);
        }
        pending_deletes_.clear();
    }

    if (!pending_turns_.empty()) {
        for (const auto& pt : pending_turns_) {
            engine_.AppendTurn(pt.session_id, pt.timestamp, pt.role, pt.scope, pt.text);
        }
        pending_turns_.clear();
    }
}

std::string RobiChatLog::GetBackendName() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return backend_name_;
}

robi::ChatStorageStats RobiChatLog::GetStats() const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto st = engine_.GetStats();
    auto merged = BuildMergedSessionsLocked("", 10000);
    st.total_sessions = static_cast<uint32_t>(merged.size());
    st.total_turns = 0;
    for (const auto& m : merged) {
        st.total_turns += m.turn_count;
    }
    return st;
}

std::vector<robi::ChatSessionMeta> RobiChatLog::BuildMergedSessionsLocked(
    const std::string& scope_filter, size_t max_items) const {
    if (pending_clear_all_) {
        return {};
    }
    auto list = engine_.ListSessions(scope_filter, 10000);

    auto is_deleted = [this](uint32_t sid) {
        return std::find(pending_deletes_.begin(), pending_deletes_.end(), sid) != pending_deletes_.end();
    };
    list.erase(std::remove_if(list.begin(), list.end(),
                              [&](const robi::ChatSessionMeta& m) { return is_deleted(m.session_id); }),
               list.end());

    for (const auto& pt : pending_turns_) {
        if (is_deleted(pt.session_id)) continue;
        if (!scope_filter.empty() && pt.scope != scope_filter) continue;
        robi::ChatSessionMeta* found = nullptr;
        for (auto& m : list) {
            if (m.session_id == pt.session_id) {
                found = &m;
                break;
            }
        }
        if (found == nullptr) {
            list.push_back({});
            found = &list.back();
            found->session_id = pt.session_id;
            found->scope = pt.scope;
            found->start_ts = pt.timestamp;
            found->last_ts = pt.timestamp;
            found->preview = robi::Utf8SafeTruncate(pt.text, robi::RobiChatLogEngine::kMaxPreviewBytes);
        } else {
            if (found->start_ts == 0 && pt.timestamp > 0) found->start_ts = pt.timestamp;
            if (pt.timestamp > 0) found->last_ts = pt.timestamp;
            if (found->preview.empty()) {
                found->preview = robi::Utf8SafeTruncate(pt.text, robi::RobiChatLogEngine::kMaxPreviewBytes);
            }
        }
        ++found->turn_count;
    }

    std::sort(list.begin(), list.end(), [](const robi::ChatSessionMeta& a, const robi::ChatSessionMeta& b) {
        return a.session_id > b.session_id;
    });
    if (list.size() > max_items) {
        list.resize(max_items);
    }
    return list;
}

std::vector<robi::ChatSessionMeta> RobiChatLog::ListSessions(const std::string& scope_filter,
                                                             size_t max_items) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const_cast<RobiChatLog*>(this)->EnsureInitializedLocked();
    return BuildMergedSessionsLocked(scope_filter, max_items);
}

bool RobiChatLog::ReadSession(uint32_t session_id, robi::ChatSessionMeta& meta_out,
                              std::vector<robi::ChatTurnRecord>& turns_out) const {
    turns_out.clear();
    meta_out = {};
    if (session_id == 0) return false;

    std::lock_guard<std::mutex> lock(mutex_);
    const_cast<RobiChatLog*>(this)->EnsureInitializedLocked();
    if (pending_clear_all_) return false;
    if (std::find(pending_deletes_.begin(), pending_deletes_.end(), session_id) != pending_deletes_.end()) {
        return false;
    }

    engine_.ReadSessionTurns(session_id, turns_out);

    uint32_t next_seq = turns_out.empty() ? 1 : (turns_out.back().seq + 1);
    for (const auto& pt : pending_turns_) {
        if (pt.session_id != session_id) continue;
        robi::ChatTurnRecord tr;
        tr.seq = next_seq++;
        tr.session_id = pt.session_id;
        tr.timestamp = pt.timestamp;
        tr.role = pt.role;
        tr.scope = pt.scope;
        tr.text = pt.text;
        turns_out.push_back(std::move(tr));
    }

    if (turns_out.empty()) return false;

    meta_out.session_id = session_id;
    meta_out.scope = turns_out.front().scope;
    meta_out.turn_count = static_cast<uint16_t>(turns_out.size());
    meta_out.preview = robi::Utf8SafeTruncate(turns_out.front().text, robi::RobiChatLogEngine::kMaxPreviewBytes);
    for (const auto& t : turns_out) {
        if (t.timestamp > 0) {
            if (meta_out.start_ts == 0) meta_out.start_ts = t.timestamp;
            meta_out.last_ts = t.timestamp;
        }
    }
    return true;
}

void RobiChatLog::ExportAll(
    const std::function<bool(const robi::ChatSessionMeta&, const std::vector<robi::ChatTurnRecord>&)>& cb) const {
    std::vector<robi::ChatSessionMeta> sessions = ListSessions("", 10000);
    robi::ChatSessionMeta meta;
    std::vector<robi::ChatTurnRecord> turns;
    for (const auto& s : sessions) {
        if (ReadSession(s.session_id, meta, turns)) {
            if (!cb(meta, turns)) break;
        }
    }
}

bool RobiChatLog::RequestDeleteSession(uint32_t session_id) {
    if (session_id == 0) return false;
    std::function<bool()> busy_cb;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        busy_cb = audio_busy_cb_;
    }
    const bool busy = (busy_cb && busy_cb());

    std::lock_guard<std::mutex> lock(mutex_);
    EnsureInitializedLocked();

    pending_turns_.erase(
        std::remove_if(pending_turns_.begin(), pending_turns_.end(),
                       [session_id](const PendingTurn& pt) { return pt.session_id == session_id; }),
        pending_turns_.end());

    if (!busy) {
        engine_.DeleteSession(session_id);
        return true;
    }
    if (std::find(pending_deletes_.begin(), pending_deletes_.end(), session_id) == pending_deletes_.end()) {
        pending_deletes_.push_back(session_id);
    }
    ScheduleFlushLocked(1500000ULL);
    return true;
}

bool RobiChatLog::RequestClearAll() {
    std::function<bool()> busy_cb;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        busy_cb = audio_busy_cb_;
    }
    const bool busy = (busy_cb && busy_cb());

    std::lock_guard<std::mutex> lock(mutex_);
    EnsureInitializedLocked();
    pending_turns_.clear();
    pending_deletes_.clear();
    active_session_id_ = 0;

    if (!busy) {
        pending_clear_all_ = false;
        return engine_.ClearAll();
    }
    pending_clear_all_ = true;
    ScheduleFlushLocked(1500000ULL);
    return true;
}
