#ifndef ROBI_CHAT_LOG_H_
#define ROBI_CHAT_LOG_H_

#include "robi_chat_log_core.h"

#include <esp_timer.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

class RobiChatLog {
public:
    static RobiChatLog& GetInstance();

    void EnsureInitialized();
    void SetAudioBusyProvider(std::function<bool()> cb);

    void BeginSession(const std::string& scope);
    void RecordTurn(const std::string& scope, const std::string& role, const std::string& text);
    void EndSession();

    std::string GetBackendName() const;
    robi::ChatStorageStats GetStats() const;
    std::vector<robi::ChatSessionMeta> ListSessions(const std::string& scope_filter = "",
                                                    size_t max_items = 150) const;
    bool ReadSession(uint32_t session_id, robi::ChatSessionMeta& meta_out,
                     std::vector<robi::ChatTurnRecord>& turns_out) const;
    void ExportAll(
        const std::function<bool(const robi::ChatSessionMeta&, const std::vector<robi::ChatTurnRecord>&)>& cb) const;

    bool RequestDeleteSession(uint32_t session_id);
    bool RequestClearAll();

    static void SyncClockFromUnix(int64_t unix_sec);
    static uint32_t CurrentUnixTimestamp();

private:
    RobiChatLog() = default;

    struct PendingTurn {
        uint32_t session_id = 0;
        uint32_t timestamp = 0;
        uint8_t role = 0;
        std::string scope;
        std::string text;
    };

    void EnsureInitializedLocked();
    void ScheduleFlushLocked(uint64_t delay_us);
    void FlushPendingFromInternalStack();
    std::vector<robi::ChatSessionMeta> BuildMergedSessionsLocked(const std::string& scope_filter,
                                                                 size_t max_items) const;

    mutable std::mutex mutex_;
    bool initialized_ = false;
    std::string backend_name_ = "uninitialized";
    std::unique_ptr<robi::IFlashRegion> region_;
    robi::RobiChatLogEngine engine_;

    uint32_t active_session_id_ = 0;
    std::string active_scope_ = "assistant";
    std::vector<PendingTurn> pending_turns_;
    std::vector<uint32_t> pending_deletes_;
    bool pending_clear_all_ = false;

    std::function<bool()> audio_busy_cb_;
    esp_timer_handle_t flush_timer_ = nullptr;
};

#endif  // ROBI_CHAT_LOG_H_
