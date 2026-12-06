#include "robi_gemini_live.h"
#include "robi_config.h"
#include "robi_face_math.h"
#include "robi_games.h"
#include "robi_motion.h"
#include "robi_utf8.h"

#include "application.h"
#include "assets/lang_config.h"
#include "audio_codec.h"
#include "backlight.h"
#include "board.h"
#include "display.h"

#include <cJSON.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <esp_tls.h>
#include <esp_wifi.h>
#include <mbedtls/base64.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <wifi_manager.h>

#include <algorithm>
#include <cmath>
#include <cstring>

#define TAG "GeminiLive"

extern "C" {

int __real_esp_tls_conn_new_sync(const char* hostname, int hostlen, int port,
                                 const esp_tls_cfg_t* cfg, esp_tls_t* tls);

int __wrap_esp_tls_conn_new_sync(const char* hostname, int hostlen, int port,
                                 const esp_tls_cfg_t* cfg, esp_tls_t* tls) {
    int rc = 0;
    if (cfg != nullptr) {
        esp_tls_cfg_t patched = *cfg;
        if (patched.timeout_ms <= 0) {
            patched.timeout_ms = 5000;
        }
        rc = __real_esp_tls_conn_new_sync(hostname, hostlen, port, &patched, tls);
    } else {
        rc = __real_esp_tls_conn_new_sync(hostname, hostlen, port, cfg, tls);
    }
    if (rc == 1 && tls != nullptr) {
        int sockfd = -1;
        if (esp_tls_get_conn_sockfd(tls, &sockfd) == ESP_OK && sockfd >= 0) {
            // Disable Nagle's algorithm so 64ms audio chunks, audioStreamEnd, and toolResponses
            // never stall 65-200ms waiting for a prior TCP ACK over WiFi.
            // Note: Do NOT set IP_TOS = 0xA0 (CS5/WMM), which stalls/drops frames on home routers
            // with QoS Map Supported = 0 on congested 2.4GHz channels.
            int nodelay = 1;
            setsockopt(sockfd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
        }
    }
    return rc;
}

ssize_t __real_esp_tls_conn_read(esp_tls_t* tls, void* data, size_t datalen);

ssize_t __wrap_esp_tls_conn_read(esp_tls_t* tls, void* data, size_t datalen) {
    if (uxTaskPriorityGet(nullptr) < 5) {
        vTaskPrioritySet(nullptr, 5);
    }
    return __real_esp_tls_conn_read(tls, data, datalen);
}

}  // extern "C"

namespace {

constexpr EventBits_t kEvtSetupComplete = (1 << 0);
constexpr EventBits_t kEvtWsClosed = (1 << 1);

constexpr EventBits_t kDoneRx = (1 << 0);
constexpr EventBits_t kDoneTx = (1 << 1);
constexpr EventBits_t kDonePlay = (1 << 2);
constexpr EventBits_t kDoneAll = kDoneRx | kDoneTx | kDonePlay;

constexpr size_t kPsramRingSamples = 786432;        // 1.5 MB = 32.77s @ 24kHz (zero mid-sentence overflow)
constexpr size_t kPsramRingMediumSamples = 393216;  // 768 KB fallback = 16.38s @ 24kHz
constexpr size_t kFallbackRingSamples = 48000;
constexpr size_t kPreBufferStrongSamples = 4800;    // 200ms @ 24kHz snappy start on normal WiFi
constexpr size_t kPreBufferWeakSamples = 8400;      // 350ms @ 24kHz cushion on very weak WiFi (<-78 dBm)
constexpr size_t kRebufferStrongSamples = 4800;     // 200ms @ 24kHz recovery cushion
constexpr size_t kRebufferWeakSamples = 8400;       // 350ms @ 24kHz recovery cushion on weak WiFi
constexpr size_t kPlaybackFrameSamples = 1200;      // 50ms @ 24kHz
constexpr size_t kUplinkBatchBytes = 1920;          // 60ms @ 16kHz int16 (1:1 match with AfeAudioEngine!)
constexpr int64_t kPostPlaybackGuardUs = 120000LL;  // 120ms speaker room-reverb settle

std::atomic<int64_t> g_model_cooldown_until_us[3] = {{0}, {0}, {0}};
std::atomic<bool> g_model_minimal_setup[3] = {{false}, {false}, {false}};
std::mutex g_last_model_mutex;
std::string g_last_connected_model;
std::string g_fast_rest_model;
std::atomic<uint32_t> g_trivia_round_counter{0};
GeminiLiveProtocol* g_active_protocol = nullptr;

std::string Base64Encode(const uint8_t* src, size_t len) {
    if (len == 0) return {};
    size_t olen = 0;
    mbedtls_base64_encode(nullptr, 0, &olen, src, len);
    std::string out(olen, '\0');
    if (mbedtls_base64_encode(reinterpret_cast<unsigned char*>(out.data()), out.size(), &olen,
                              src, len) != 0) {
        return {};
    }
    out.resize(olen);
    return out;
}

bool IsWifiOnlineWithIp() {
    auto& wm = WifiManager::GetInstance();
    return wm.IsConnected() && !wm.GetIpAddress().empty();
}

bool WaitForWifiOnline(int max_wait_ms) {
    if (IsWifiOnlineWithIp()) return true;
    ESP_LOGW(TAG, "WiFi not connected when opening session; nudging reconnect (up to %d ms)", max_wait_ms);
    esp_wifi_connect();
    for (int waited = 0; waited < max_wait_ms; waited += 200) {
        vTaskDelay(pdMS_TO_TICKS(200));
        if (IsWifiOnlineWithIp()) {
            return true;
        }
    }
    return IsWifiOnlineWithIp();
}

std::string DiscoverActiveFlashModel(const std::string& api_key) {
    auto network = Board::GetInstance().GetNetwork();
    auto http = network ? network->CreateHttp(0) : nullptr;
    if (!http) return {};
    std::string url =
        "https://generativelanguage.googleapis.com/v1beta/models?pageSize=40&key=" + api_key;
    std::string best_name;
    int best_score = -1;
    if (auto opened = http->Open("GET", url); opened) {
        auto sc = http->GetStatusCode();
        if (sc && *sc == 200) {
            std::string raw = http->ReadAll();
            cJSON* rj = cJSON_ParseWithLength(raw.data(), raw.size());
            if (rj) {
                const cJSON* models = cJSON_GetObjectItemCaseSensitive(rj, "models");
                if (cJSON_IsArray(models)) {
                    const cJSON* m = nullptr;
                    cJSON_ArrayForEach(m, models) {
                        const cJSON* nm = cJSON_GetObjectItemCaseSensitive(m, "name");
                        const cJSON* methods = cJSON_GetObjectItemCaseSensitive(m, "supportedGenerationMethods");
                        if (!cJSON_IsString(nm) || !nm->valuestring || !cJSON_IsArray(methods)) continue;
                        bool supports_gen = false;
                        const cJSON* mt = nullptr;
                        cJSON_ArrayForEach(mt, methods) {
                            if (cJSON_IsString(mt) && mt->valuestring &&
                                std::strcmp(mt->valuestring, "generateContent") == 0) {
                                supports_gen = true;
                                break;
                            }
                        }
                        if (!supports_gen) continue;
                        std::string id = nm->valuestring;
                        if (id.rfind("models/", 0) == 0) id = id.substr(7);
                        if (id.find("gemini-") != 0) continue;
                        if (id.find("live") != std::string::npos ||
                            id.find("audio") != std::string::npos ||
                            id.find("tts") != std::string::npos ||
                            id.find("image") != std::string::npos ||
                            id.find("embedding") != std::string::npos ||
                            id.find("vision") != std::string::npos) {
                            continue;
                        }
                        int score = 10;
                        if (id.find("flash") != std::string::npos) score += 100;
                        if (id.find("lite") != std::string::npos) score += 20;
                        if (id.find("gemini-4") == 0) score += 60;
                        else if (id.find("gemini-3") == 0) score += 45;
                        else if (id.find("gemini-2") == 0) score -= 40;
                        if (id.find("latest") != std::string::npos) score += 15;
                        if (id.find("preview") != std::string::npos || id.find("exp") != std::string::npos) {
                            score -= 10;
                        }
                        if (score > best_score || (score == best_score && id > best_name)) {
                            best_score = score;
                            best_name = id;
                        }
                    }
                }
                cJSON_Delete(rj);
            }
        } else {
            ESP_LOGW(TAG, "ListModels discovery HTTP status=%d", sc ? *sc : -1);
        }
        http->Close();
    }
    if (!best_name.empty()) {
        ESP_LOGI(TAG, "Auto-discovered active Gemini Flash REST model: %s", best_name.c_str());
    }
    return best_name;
}

bool CallGeminiFastRestGenerate(const std::string& api_key, const std::string& req_body,
                                const char* purpose, std::string& text_out) {
    text_out.clear();
    if (api_key.empty() || !IsWifiOnlineWithIp()) return false;

    std::vector<std::string> candidates;
    {
        std::lock_guard<std::mutex> lk(g_last_model_mutex);
        if (!g_fast_rest_model.empty()) {
            candidates.push_back(g_fast_rest_model);
        }
    }
    static const char* const kDefaults[] = {
        "gemini-3.5-flash-lite",
        "gemini-flash-latest",
        "gemini-3.8-flash",
        "gemini-3.6-flash",
    };
    for (const char* d : kDefaults) {
        if (std::find(candidates.begin(), candidates.end(), d) == candidates.end()) {
            candidates.emplace_back(d);
        }
    }

    auto try_one = [&](const std::string& model_id, int& status_out) -> bool {
        status_out = -1;
        auto network = Board::GetInstance().GetNetwork();
        auto http = network ? network->CreateHttp(0) : nullptr;
        if (!http) return false;
        http->SetHeader("Content-Type", "application/json");
        http->SetContent(std::string(req_body));
        std::string url = "https://generativelanguage.googleapis.com/v1beta/models/" +
                          model_id + ":generateContent?key=" + api_key;
        bool ok = false;
        if (auto opened = http->Open("POST", url); opened) {
            auto sc = http->GetStatusCode();
            status_out = sc ? *sc : -1;
            if (status_out == 200) {
                std::string raw = http->ReadAll();
                cJSON* rj = cJSON_ParseWithLength(raw.data(), raw.size());
                if (rj) {
                    const cJSON* cands = cJSON_GetObjectItemCaseSensitive(rj, "candidates");
                    const cJSON* cand0 = cJSON_IsArray(cands) ? cJSON_GetArrayItem(cands, 0) : nullptr;
                    const cJSON* cont = cand0 ? cJSON_GetObjectItemCaseSensitive(cand0, "content") : nullptr;
                    const cJSON* rparts = cont ? cJSON_GetObjectItemCaseSensitive(cont, "parts") : nullptr;
                    if (cJSON_IsArray(rparts)) {
                        const cJSON* rp = nullptr;
                        cJSON_ArrayForEach(rp, rparts) {
                            if (cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(rp, "thought"))) {
                                continue;
                            }
                            const cJSON* txt = cJSON_GetObjectItemCaseSensitive(rp, "text");
                            if (cJSON_IsString(txt) && txt->valuestring != nullptr) {
                                text_out += txt->valuestring;
                            }
                        }
                    }
                    cJSON_Delete(rj);
                }
                if (!text_out.empty()) {
                    std::lock_guard<std::mutex> lk(g_last_model_mutex);
                    g_fast_rest_model = model_id;
                    ESP_LOGI(TAG, "%s OK on %s (%u bytes)", purpose, model_id.c_str(),
                             static_cast<unsigned>(text_out.size()));
                    ok = true;
                }
            } else {
                ESP_LOGW(TAG, "%s HTTP status=%d on %s", purpose, status_out, model_id.c_str());
            }
            http->Close();
        } else {
            ESP_LOGW(TAG, "%s HTTP open failed on %s", purpose, model_id.c_str());
        }
        return ok;
    };

    bool saw_404 = false;
    for (const auto& m : candidates) {
        int st = -1;
        if (try_one(m, st)) return true;
        if (st == 404) {
            saw_404 = true;
        } else if (st == -1) {
            // Network/TLS unreachable: don't burn multiple TLS timeouts
            return false;
        }
    }

    if (saw_404) {
        std::string disc = DiscoverActiveFlashModel(api_key);
        if (!disc.empty() &&
            std::find(candidates.begin(), candidates.end(), disc) == candidates.end()) {
            int st = -1;
            if (try_one(disc, st)) return true;
        }
    }
    return false;
}

}  // namespace

GeminiLiveProtocol::GeminiLiveProtocol() {
    g_active_protocol = this;
    server_sample_rate_ = 24000;
    server_frame_duration_ = 60;
    event_group_ = xEventGroupCreate();
    worker_done_group_ = xEventGroupCreate();
    tx_pcm_batch_.reserve(4096);

    pcm_ring_mem_ = static_cast<int16_t*>(
        heap_caps_malloc(kPsramRingSamples * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (pcm_ring_mem_ != nullptr) {
        jitter_ring_.AttachBuffer(pcm_ring_mem_, kPsramRingSamples);
    } else {
        pcm_ring_mem_ = static_cast<int16_t*>(
            heap_caps_malloc(kPsramRingMediumSamples * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (pcm_ring_mem_ != nullptr) {
            jitter_ring_.AttachBuffer(pcm_ring_mem_, kPsramRingMediumSamples);
        } else {
            pcm_ring_mem_ = static_cast<int16_t*>(malloc(kFallbackRingSamples * sizeof(int16_t)));
            jitter_ring_.AttachBuffer(pcm_ring_mem_, pcm_ring_mem_ ? kFallbackRingSamples : 0);
        }
    }

    rx_stack_ = static_cast<StackType_t*>(heap_caps_malloc(16384, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    rx_tcb_ = static_cast<StaticTask_t*>(heap_caps_malloc(sizeof(StaticTask_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    tx_stack_ = static_cast<StackType_t*>(heap_caps_malloc(10240, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    tx_tcb_ = static_cast<StaticTask_t*>(heap_caps_malloc(sizeof(StaticTask_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    play_stack_ = static_cast<StackType_t*>(heap_caps_malloc(10240, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    play_tcb_ = static_cast<StaticTask_t*>(heap_caps_malloc(sizeof(StaticTask_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
}

GeminiLiveProtocol::~GeminiLiveProtocol() {
    Application::GetInstance().GetAudioService().SetOutputPcmCallback(nullptr);
    RobiConfig::GetInstance().SetAudioBusyProvider(nullptr);
    if (g_active_protocol == this) {
        g_active_protocol = nullptr;
    }
    StopSessionInternal(false);
    if (rx_stack_) heap_caps_free(rx_stack_);
    if (rx_tcb_) heap_caps_free(rx_tcb_);
    if (tx_stack_) heap_caps_free(tx_stack_);
    if (tx_tcb_) heap_caps_free(tx_tcb_);
    if (play_stack_) heap_caps_free(play_stack_);
    if (play_tcb_) heap_caps_free(play_tcb_);
    if (pcm_ring_mem_ != nullptr) {
        jitter_ring_.AttachBuffer(nullptr, 0);
        heap_caps_free(pcm_ring_mem_);
        pcm_ring_mem_ = nullptr;
    }
    if (worker_done_group_ != nullptr) {
        vEventGroupDelete(worker_done_group_);
    }
    if (event_group_ != nullptr) {
        vEventGroupDelete(event_group_);
    }
}

GeminiLiveProtocol* GeminiLiveProtocol::GetActiveInstance() {
    return g_active_protocol;
}

void GeminiLiveProtocol::NotifySpeakingAudioReady() {
    speaking_audio_ready_.store(true, std::memory_order_release);
    jitter_ring_.NotifyAll();
}

void GeminiLiveProtocol::ClearLiveVoiceLevel() {
    live_voice_level_.store(0, std::memory_order_relaxed);
    live_voice_updated_us_.store(0, std::memory_order_relaxed);
}

int GeminiLiveProtocol::GetLiveVoiceLevel(int64_t now_us) const {
    int64_t ts = live_voice_updated_us_.load(std::memory_order_relaxed);
    if (ts <= 0 || (now_us - ts) > 350000LL) {
        return -1;
    }
    return live_voice_level_.load(std::memory_order_relaxed);
}

std::string GeminiLiveProtocol::GetActiveModel() const {
    std::lock_guard<std::mutex> lk(model_mutex_);
    return active_model_;
}

std::string GeminiLiveProtocol::GetOpenedScope() const {
    std::lock_guard<std::mutex> lk(model_mutex_);
    return opened_scope_;
}

std::string GeminiLiveProtocol::GetLastConnectedModel() {
    std::lock_guard<std::mutex> lk(g_last_model_mutex);
    return g_last_connected_model;
}

int GeminiLiveProtocol::GetModelCooldownSec(int idx) {
    if (idx < 0 || idx >= 3) return 0;
    int64_t now_us = esp_timer_get_time();
    int64_t until_us = g_model_cooldown_until_us[idx].load(std::memory_order_relaxed);
    if (until_us <= now_us) return 0;
    return static_cast<int>((until_us - now_us + 999999LL) / 1000000LL);
}

void GeminiLiveProtocol::ResetModelCooldowns() {
    for (int i = 0; i < 3; ++i) {
        g_model_cooldown_until_us[i].store(0, std::memory_order_relaxed);
        g_model_minimal_setup[i].store(false, std::memory_order_relaxed);
    }
}

void GeminiLiveProtocol::CooldownModelByName(const std::string& model_name, int64_t cooldown_sec) {
    static const char* const kModels[3] = {
        "gemini-4-live",
        "gemini-3.8-live",
        "gemini-2.5-flash-native-audio-preview-12-2025",
    };
    for (int i = 0; i < 3; ++i) {
        if (model_name == kModels[i]) {
            g_model_cooldown_until_us[i].store(esp_timer_get_time() + cooldown_sec * 1000000LL,
                                               std::memory_order_relaxed);
            break;
        }
    }
}

bool GeminiLiveProtocol::Start() {
    // Wire DAC-synchronized 20Hz lip-sync & exact played-sample cursor directly from AudioOutputTask
    Application::GetInstance().GetAudioService().SetOutputPcmCallback(
        [this](const int16_t* pcm, size_t count) {
            if (pcm == nullptr || count == 0) return;
            if (speaking_active_.load(std::memory_order_relaxed)) {
                int lvl = robi::ComputeVoiceLevel0To100(pcm, count);
                live_voice_level_.store(lvl, std::memory_order_relaxed);
                live_voice_updated_us_.store(esp_timer_get_time(), std::memory_order_relaxed);
                dac_played_samples_.fetch_add(static_cast<uint64_t>(count),
                                              std::memory_order_relaxed);
            }
        });

    // Defer NVS SPI flash writes while speaking or receiving audio so flash cache never stalls speech!
    RobiConfig::GetInstance().SetAudioBusyProvider([this]() -> bool {
        auto& app = Application::GetInstance();
        return speaking_active_.load(std::memory_order_relaxed) ||
               receiving_model_audio_.load(std::memory_order_relaxed) ||
               app.GetDeviceState() == kDeviceStateSpeaking ||
               !app.GetAudioService().IsPlaybackIdle();
    });
    return true;
}

bool GeminiLiveProtocol::IsAudioChannelOpened() const {
    return channel_opened_.load() && ws_connected_.load() && !error_occurred_;
}

void GeminiLiveProtocol::CloseAudioChannel(bool send_goodbye) {
    (void)send_goodbye;
    bool was_open = channel_opened_.load();
    StopSessionInternal(was_open);
}

void GeminiLiveProtocol::ResetTurnRuntimeFlags() {
    awaiting_response_.store(false);
    receiving_model_audio_.store(false);
    speaking_active_.store(false);
    speaking_audio_ready_.store(false);
    streaming_speech_.store(false);
    user_turn_had_speech_.store(false);
    backstop_stream_end_sent_.store(false);
    thinking_face_shown_.store(false);
    local_speech_ended_us_.store(0);
    last_input_tr_us_.store(0);
    tool_hold_until_us_.store(0);
    tool_sent_at_us_.store(0);
    awaiting_nudges_.store(0);
    ClearLiveVoiceLevel();
}

void GeminiLiveProtocol::StopSessionInternal(bool notify_closed) {
    stopping_.store(true);
    channel_opened_.store(false);
    ws_connected_.store(false);
    ResetTurnRuntimeFlags();
    turn_gen_.fetch_add(1);
    {
        std::lock_guard<std::mutex> lk(model_mutex_);
        active_model_.clear();
    }

    {
        std::lock_guard<std::mutex> lk(rx_mutex_);
        rx_queue_.clear();
    }
    rx_cv_.notify_all();

    {
        std::lock_guard<std::mutex> lk(tx_mutex_);
        tx_queue_.clear();
    }
    tx_cv_.notify_all();

    jitter_ring_.Clear();
    dac_played_samples_.store(0, std::memory_order_relaxed);
    jitter_ring_.NotifyAll();

    if (rx_task_ != nullptr || tx_task_ != nullptr || play_task_ != nullptr) {
        xEventGroupWaitBits(worker_done_group_, kDoneAll, pdFALSE, pdTRUE, pdMS_TO_TICKS(9500));
        rx_task_ = nullptr;
        tx_task_ = nullptr;
        play_task_ = nullptr;
    }

    FlushPendingTranscripts();

    if (websocket_ != nullptr) {
        websocket_.reset();
    }

    if (notify_closed && on_audio_channel_closed_ != nullptr) {
        on_audio_channel_closed_();
    }
}

void GeminiLiveProtocol::HandleFatalSocketError(const char* reason) {
    if (stopping_.load()) return;
    ESP_LOGW(TAG, "Closing broken Gemini Live session (%s)", reason ? reason : "socket_error");
    ws_connected_.store(false);
    ResetTurnRuntimeFlags();
    xEventGroupSetBits(event_group_, kEvtWsClosed);
    rx_cv_.notify_all();
    tx_cv_.notify_all();
    jitter_ring_.NotifyAll();
    if (channel_opened_.exchange(false) && !stopping_.load()) {
        if (on_audio_channel_closed_ != nullptr) {
            on_audio_channel_closed_();
        }
    }
}

std::string GeminiLiveProtocol::BuildSetupJson(const std::string& model_name,
                                               const std::string& voice_name,
                                               const std::string& lang_code,
                                               bool include_lang_code,
                                               bool include_google_search,
                                               bool include_extended_vad) const {
    std::string sys_prompt = RobiConfig::GetInstance().BuildSystemPrompt();

    cJSON* root = cJSON_CreateObject();
    cJSON* setup = cJSON_CreateObject();
    cJSON_AddItemToObject(root, "setup", setup);

    std::string full_model = "models/" + model_name;
    cJSON_AddStringToObject(setup, "model", full_model.c_str());

    cJSON* gen_cfg = cJSON_CreateObject();
    cJSON* modalities = cJSON_CreateArray();
    cJSON_AddItemToArray(modalities, cJSON_CreateString("AUDIO"));
    cJSON_AddItemToObject(gen_cfg, "responseModalities", modalities);

    if (include_extended_vad && model_name.find("2.5") != std::string::npos) {
        // Disable hidden chain-of-thought on Gemini 2.5 Native Audio for instant conversational turns
        cJSON* tcfg = cJSON_CreateObject();
        cJSON_AddNumberToObject(tcfg, "thinkingBudget", 0);
        cJSON_AddItemToObject(gen_cfg, "thinkingConfig", tcfg);
    }

    cJSON* speech_cfg = cJSON_CreateObject();
    if (include_lang_code && !lang_code.empty()) {
        cJSON_AddStringToObject(speech_cfg, "languageCode", lang_code.c_str());
    }
    cJSON* voice_cfg = cJSON_CreateObject();
    cJSON* prebuilt = cJSON_CreateObject();
    cJSON_AddStringToObject(prebuilt, "voiceName", voice_name.c_str());
    cJSON_AddItemToObject(voice_cfg, "prebuiltVoiceConfig", prebuilt);
    cJSON_AddItemToObject(speech_cfg, "voiceConfig", voice_cfg);
    cJSON_AddItemToObject(gen_cfg, "speechConfig", speech_cfg);
    cJSON_AddItemToObject(setup, "generationConfig", gen_cfg);

    cJSON* rt_cfg = cJSON_CreateObject();
    cJSON* aad = cJSON_CreateObject();
    cJSON_AddNumberToObject(aad, "silenceDurationMs", 360);
    if (include_extended_vad) {
        cJSON_AddStringToObject(aad, "endOfSpeechSensitivity", "END_SENSITIVITY_HIGH");
        cJSON_AddNumberToObject(aad, "prefixPaddingMs", 40);
    }
    cJSON_AddItemToObject(rt_cfg, "automaticActivityDetection", aad);
    cJSON_AddItemToObject(setup, "realtimeInputConfig", rt_cfg);

    cJSON* sys_inst = cJSON_CreateObject();
    cJSON* sys_parts = cJSON_CreateArray();
    cJSON* sys_part0 = cJSON_CreateObject();
    cJSON_AddStringToObject(sys_part0, "text", sys_prompt.c_str());
    cJSON_AddItemToArray(sys_parts, sys_part0);
    cJSON_AddItemToObject(sys_inst, "parts", sys_parts);
    cJSON_AddItemToObject(setup, "systemInstruction", sys_inst);

    cJSON* tools_arr = cJSON_CreateArray();
    cJSON* tools_obj = cJSON_CreateObject();
    cJSON* fdecls = cJSON_CreateArray();

    auto add_empty_tool = [&](const char* name, const char* desc) {
        cJSON* fn = cJSON_CreateObject();
        cJSON_AddStringToObject(fn, "name", name);
        cJSON_AddStringToObject(fn, "description", desc);
        cJSON* params = cJSON_CreateObject();
        cJSON_AddStringToObject(params, "type", "OBJECT");
        cJSON_AddItemToObject(params, "properties", cJSON_CreateObject());
        cJSON_AddItemToObject(fn, "parameters", params);
        cJSON_AddItemToArray(fdecls, fn);
    };

    auto add_int_tool = [&](const char* name, const char* desc, const char* arg_name,
                            const char* arg_desc) {
        cJSON* fn = cJSON_CreateObject();
        cJSON_AddStringToObject(fn, "name", name);
        cJSON_AddStringToObject(fn, "description", desc);
        cJSON* params = cJSON_CreateObject();
        cJSON_AddStringToObject(params, "type", "OBJECT");
        cJSON* props = cJSON_CreateObject();
        cJSON* prop = cJSON_CreateObject();
        cJSON_AddStringToObject(prop, "type", "INTEGER");
        cJSON_AddStringToObject(prop, "description", arg_desc);
        cJSON_AddItemToObject(props, arg_name, prop);
        cJSON_AddItemToObject(params, "properties", props);
        cJSON* req = cJSON_CreateArray();
        cJSON_AddItemToArray(req, cJSON_CreateString(arg_name));
        cJSON_AddItemToObject(params, "required", req);
        cJSON_AddItemToObject(fn, "parameters", params);
        cJSON_AddItemToArray(fdecls, fn);
    };

    add_empty_tool("handle_exit_intent",
                   "Call AFTER saying a warm goodbye when the child wants to stop, sleep, or leave.");
    add_empty_tool("get_device_status",
                   "Get battery percentage, charging status, speaker volume, brightness, and WiFi info.");
    add_int_tool("set_volume", "Set speaker volume from 0 to 100.", "volume", "Volume 0-100");
    add_int_tool("set_brightness", "Set screen brightness from 10 to 100.", "brightness",
                 "Brightness 10-100");

    {
        cJSON* fn = cJSON_CreateObject();
        cJSON_AddStringToObject(fn, "name", "save_memory");
        cJSON_AddStringToObject(
            fn, "description",
            "Save a short note (up to 200 chars) ONLY when discovering a meaningful new personal fact or preference, or reaching a story chapter milestone. Do NOT call on routine math/quiz answers. Call AFTER finishing your spoken reply.");
        cJSON* params = cJSON_CreateObject();
        cJSON_AddStringToObject(params, "type", "OBJECT");
        cJSON* props = cJSON_CreateObject();
        cJSON* prop = cJSON_CreateObject();
        cJSON_AddStringToObject(prop, "type", "STRING");
        cJSON_AddStringToObject(prop, "description", "Short memory summary note");
        cJSON_AddItemToObject(props, "note", prop);
        cJSON_AddItemToObject(params, "properties", props);
        cJSON* req = cJSON_CreateArray();
        cJSON_AddItemToArray(req, cJSON_CreateString("note"));
        cJSON_AddItemToObject(params, "required", req);
        cJSON_AddItemToObject(fn, "parameters", params);
        cJSON_AddItemToArray(fdecls, fn);
    }

    {
        cJSON* fn = cJSON_CreateObject();
        cJSON_AddStringToObject(fn, "name", "start_trivia_game");
        cJSON_AddStringToObject(
            fn, "description",
            "Launch an interactive 8-question touch trivia game on Robi's round AMOLED screen when the user asks by voice to play trivia on any topic. Pass 8 fun, accurate 4-option questions.");
        cJSON* params = cJSON_CreateObject();
        cJSON_AddStringToObject(params, "type", "OBJECT");
        cJSON* props = cJSON_CreateObject();

        cJSON* top_prop = cJSON_CreateObject();
        cJSON_AddStringToObject(top_prop, "type", "STRING");
        cJSON_AddStringToObject(top_prop, "description", "Short trivia topic title");
        cJSON_AddItemToObject(props, "topic", top_prop);

        cJSON* h2h_prop = cJSON_CreateObject();
        cJSON_AddStringToObject(h2h_prop, "type", "BOOLEAN");
        cJSON_AddStringToObject(h2h_prop, "description", "true for 2-player head-to-head battle, false for solo");
        cJSON_AddItemToObject(props, "head_to_head", h2h_prop);

        cJSON* qs_prop = cJSON_CreateObject();
        cJSON_AddStringToObject(qs_prop, "type", "ARRAY");
        cJSON_AddStringToObject(qs_prop, "description", "8 multiple-choice trivia questions with 4 short options each");
        cJSON* q_item = cJSON_CreateObject();
        cJSON_AddStringToObject(q_item, "type", "OBJECT");
        cJSON* q_props = cJSON_CreateObject();

        cJSON* qq = cJSON_CreateObject();
        cJSON_AddStringToObject(qq, "type", "STRING");
        cJSON_AddStringToObject(qq, "description", "Concise trivia question (up to 75 chars)");
        cJSON_AddItemToObject(q_props, "question", qq);

        cJSON* qo = cJSON_CreateObject();
        cJSON_AddStringToObject(qo, "type", "ARRAY");
        cJSON_AddStringToObject(qo, "description", "4 short answer labels (1-3 words each)");
        cJSON* qo_it = cJSON_CreateObject();
        cJSON_AddStringToObject(qo_it, "type", "STRING");
        cJSON_AddItemToObject(qo, "items", qo_it);
        cJSON_AddItemToObject(q_props, "options", qo);

        cJSON* qc = cJSON_CreateObject();
        cJSON_AddStringToObject(qc, "type", "INTEGER");
        cJSON_AddStringToObject(qc, "description", "0-based index of the correct option (0..3)");
        cJSON_AddItemToObject(q_props, "correct_index", qc);

        cJSON_AddItemToObject(q_item, "properties", q_props);
        cJSON* q_req = cJSON_CreateArray();
        cJSON_AddItemToArray(q_req, cJSON_CreateString("question"));
        cJSON_AddItemToArray(q_req, cJSON_CreateString("options"));
        cJSON_AddItemToArray(q_req, cJSON_CreateString("correct_index"));
        cJSON_AddItemToObject(q_item, "required", q_req);
        cJSON_AddItemToObject(qs_prop, "items", q_item);
        cJSON_AddItemToObject(props, "questions", qs_prop);

        cJSON_AddItemToObject(params, "properties", props);
        cJSON* req = cJSON_CreateArray();
        cJSON_AddItemToArray(req, cJSON_CreateString("topic"));
        cJSON_AddItemToArray(req, cJSON_CreateString("questions"));
        cJSON_AddItemToObject(params, "required", req);
        cJSON_AddItemToObject(fn, "parameters", params);
        cJSON_AddItemToArray(fdecls, fn);
    }

    {
        cJSON* fn = cJSON_CreateObject();
        cJSON_AddStringToObject(fn, "name", "start_heads_up_round");
        cJSON_AddStringToObject(
            fn, "description",
            "Launch a 60-second 'Heads Up' forehead tilt game on Robi's screen using 12-18 generated words on the requested topic. Call right before saying a short 1-sentence kickoff.");
        cJSON* params = cJSON_CreateObject();
        cJSON_AddStringToObject(params, "type", "OBJECT");
        cJSON* props = cJSON_CreateObject();

        cJSON* top_prop = cJSON_CreateObject();
        cJSON_AddStringToObject(top_prop, "type", "STRING");
        cJSON_AddStringToObject(top_prop, "description", "Short topic title");
        cJSON_AddItemToObject(props, "topic", top_prop);

        cJSON* w_prop = cJSON_CreateObject();
        cJSON_AddStringToObject(w_prop, "type", "ARRAY");
        cJSON_AddStringToObject(w_prop, "description", "12 to 18 fun recognizable words for forehead charades");
        cJSON* w_item = cJSON_CreateObject();
        cJSON_AddStringToObject(w_item, "type", "STRING");
        cJSON_AddItemToObject(w_prop, "items", w_item);
        cJSON_AddItemToObject(props, "words", w_prop);

        cJSON_AddItemToObject(params, "properties", props);
        cJSON* req = cJSON_CreateArray();
        cJSON_AddItemToArray(req, cJSON_CreateString("topic"));
        cJSON_AddItemToArray(req, cJSON_CreateString("words"));
        cJSON_AddItemToObject(params, "required", req);
        cJSON_AddItemToObject(fn, "parameters", params);
        cJSON_AddItemToArray(fdecls, fn);
    }

    {
        cJSON* fn = cJSON_CreateObject();
        cJSON_AddStringToObject(fn, "name", "web_search");
        cJSON_AddStringToObject(
            fn, "description",
            "Search Google in real time for live weather, sports scores, current events, dates, holidays, prices, or up-to-date facts.");
        cJSON* params = cJSON_CreateObject();
        cJSON_AddStringToObject(params, "type", "OBJECT");
        cJSON* props = cJSON_CreateObject();
        cJSON* q_prop = cJSON_CreateObject();
        cJSON_AddStringToObject(q_prop, "type", "STRING");
        cJSON_AddStringToObject(q_prop, "description", "Focused Google search query");
        cJSON_AddItemToObject(props, "query", q_prop);
        cJSON_AddItemToObject(params, "properties", props);
        cJSON* req = cJSON_CreateArray();
        cJSON_AddItemToArray(req, cJSON_CreateString("query"));
        cJSON_AddItemToObject(params, "required", req);
        cJSON_AddItemToObject(fn, "parameters", params);
        cJSON_AddItemToArray(fdecls, fn);
    }

    {
        auto& motion = robi::RobiMotionService::GetInstance();
        if (motion.IsActive()) {
            const bool has_wheels = motion.HasWheels();
            const bool has_arms = motion.HasArms();
            if (has_wheels) {
                {
                    cJSON* fn = cJSON_CreateObject();
                    cJSON_AddStringToObject(fn, "name", "move_robot");
                    cJSON_AddStringToObject(
                        fn, "description",
                        "Drive Robi forward or backward on its motorized wheels. Table-edge cliff sensors stop forward motion automatically.");
                    cJSON* params = cJSON_CreateObject();
                    cJSON_AddStringToObject(params, "type", "OBJECT");
                    cJSON* props = cJSON_CreateObject();

                    cJSON* dp = cJSON_CreateObject();
                    cJSON_AddStringToObject(dp, "type", "STRING");
                    cJSON_AddStringToObject(dp, "description", "Direction: forward or backward");
                    cJSON_AddItemToObject(props, "direction", dp);

                    cJSON* durp = cJSON_CreateObject();
                    cJSON_AddStringToObject(durp, "type", "INTEGER");
                    cJSON_AddStringToObject(durp, "description", "Drive duration in milliseconds (150 to 2500, typical 500-900)");
                    cJSON_AddItemToObject(props, "duration_ms", durp);

                    cJSON* spdp = cJSON_CreateObject();
                    cJSON_AddStringToObject(spdp, "type", "INTEGER");
                    cJSON_AddStringToObject(spdp, "description", "Optional speed percentage (25 to 100)");
                    cJSON_AddItemToObject(props, "speed_pct", spdp);

                    cJSON_AddItemToObject(params, "properties", props);
                    cJSON* req = cJSON_CreateArray();
                    cJSON_AddItemToArray(req, cJSON_CreateString("direction"));
                    cJSON_AddItemToObject(params, "required", req);
                    cJSON_AddItemToObject(fn, "parameters", params);
                    cJSON_AddItemToArray(fdecls, fn);
                }
                {
                    cJSON* fn = cJSON_CreateObject();
                    cJSON_AddStringToObject(fn, "name", "turn_robot");
                    cJSON_AddStringToObject(
                        fn, "description",
                        "Rotate Robi in place left or right by a target angle in degrees using the onboard gyroscope.");
                    cJSON* params = cJSON_CreateObject();
                    cJSON_AddStringToObject(params, "type", "OBJECT");
                    cJSON* props = cJSON_CreateObject();

                    cJSON* dp = cJSON_CreateObject();
                    cJSON_AddStringToObject(dp, "type", "STRING");
                    cJSON_AddStringToObject(dp, "description", "Turn direction: left or right");
                    cJSON_AddItemToObject(props, "direction", dp);

                    cJSON* degp = cJSON_CreateObject();
                    cJSON_AddStringToObject(degp, "type", "INTEGER");
                    cJSON_AddStringToObject(degp, "description", "Degrees to turn (15 to 360, e.g. 90 or 180)");
                    cJSON_AddItemToObject(props, "degrees", degp);

                    cJSON* spdp = cJSON_CreateObject();
                    cJSON_AddStringToObject(spdp, "type", "INTEGER");
                    cJSON_AddStringToObject(spdp, "description", "Optional turn speed percentage (25 to 100)");
                    cJSON_AddItemToObject(props, "speed_pct", spdp);

                    cJSON_AddItemToObject(params, "properties", props);
                    cJSON* req = cJSON_CreateArray();
                    cJSON_AddItemToArray(req, cJSON_CreateString("direction"));
                    cJSON_AddItemToObject(params, "required", req);
                    cJSON_AddItemToObject(fn, "parameters", params);
                    cJSON_AddItemToArray(fdecls, fn);
                }
                add_empty_tool("stop_robot", "Immediately stop all wheel and arm movement.");
            }
            if (has_wheels || has_arms) {
                cJSON* fn = cJSON_CreateObject();
                cJSON_AddStringToObject(fn, "name", "perform_emote");
                cJSON_AddStringToObject(
                    fn, "description",
                    "Perform a playful physical gesture using Robi's arms and/or wheels.");
                cJSON* params = cJSON_CreateObject();
                cJSON_AddStringToObject(params, "type", "OBJECT");
                cJSON* props = cJSON_CreateObject();
                cJSON* gp = cJSON_CreateObject();
                cJSON_AddStringToObject(gp, "type", "STRING");
                cJSON_AddStringToObject(
                    gp, "description",
                    has_arms
                        ? "Gesture: wave, happy_dance, celebrate, shrug, wiggle, arms_up, or arms_down"
                        : "Gesture: wave, happy_dance, celebrate, shrug, or wiggle");
                cJSON_AddItemToObject(props, "gesture", gp);
                cJSON_AddItemToObject(params, "properties", props);
                cJSON* req = cJSON_CreateArray();
                cJSON_AddItemToArray(req, cJSON_CreateString("gesture"));
                cJSON_AddItemToObject(params, "required", req);
                cJSON_AddItemToObject(fn, "parameters", params);
                cJSON_AddItemToArray(fdecls, fn);
            }
        }
    }

    (void)include_google_search;
    cJSON_AddItemToObject(tools_obj, "functionDeclarations", fdecls);
    cJSON_AddItemToArray(tools_arr, tools_obj);
    cJSON_AddItemToObject(setup, "tools", tools_arr);

    cJSON_AddItemToObject(setup, "inputAudioTranscription", cJSON_CreateObject());
    cJSON_AddItemToObject(setup, "outputAudioTranscription", cJSON_CreateObject());

    char* printed = cJSON_PrintUnformatted(root);
    std::string out = printed ? printed : "{}";
    if (printed) cJSON_free(printed);
    cJSON_Delete(root);
    return out;
}

std::string GeminiLiveProtocol::BuildClientTurnJson(const std::string& text) {
    std::string safe_text = robi::Utf8Sanitize(text);
    cJSON* root = cJSON_CreateObject();
    cJSON* cc = cJSON_CreateObject();
    cJSON* turns = cJSON_CreateArray();
    cJSON* turn0 = cJSON_CreateObject();
    cJSON_AddStringToObject(turn0, "role", "user");
    cJSON* parts = cJSON_CreateArray();
    cJSON* p0 = cJSON_CreateObject();
    cJSON_AddStringToObject(p0, "text", safe_text.c_str());
    cJSON_AddItemToArray(parts, p0);
    cJSON_AddItemToObject(turn0, "parts", parts);
    cJSON_AddItemToArray(turns, turn0);
    cJSON_AddItemToObject(cc, "turns", turns);
    cJSON_AddBoolToObject(cc, "turnComplete", true);
    cJSON_AddItemToObject(root, "clientContent", cc);

    char* s = cJSON_PrintUnformatted(root);
    std::string out = s ? s : "";
    if (s != nullptr) cJSON_free(s);
    cJSON_Delete(root);
    return out;
}

GeminiLiveProtocol::ConnectResult GeminiLiveProtocol::TryConnectModel(
    const std::string& api_key, const std::string& model_name, const std::string& voice_name,
    const std::string& lang_code, bool include_lang_code, bool include_google_search,
    bool include_extended_vad) {
    StopSessionInternal(false);

    stopping_.store(false);
    error_occurred_ = false;
    drop_turn_.store(false);
    turn_complete_.store(false);
    close_after_turn_.store(false);
    ResetTurnRuntimeFlags();
    server_ack_received_.store(false);
    silent_nudge_used_.store(false);
    consecutive_timeouts_.store(0);
    awaiting_since_us_.store(0);
    post_playback_guard_until_us_.store(0);
    last_input_tr_us_.store(0);
    int64_t boot_now_us = esp_timer_get_time();
    last_rx_audio_us_.store(boot_now_us);
    idle_farewell_sent_ = false;
    last_activity_us_.store(boot_now_us);
    last_mic_rms_.store(0, std::memory_order_relaxed);
    peak_mic_rms_.store(0, std::memory_order_relaxed);
    last_noise_floor_rms_.store(95, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> ulk(uplink_mutex_);
        pre_roll_.clear();
        tx_pcm_batch_.clear();
        speech_tracker_.ResetSession();
        speech_pre_gain_ = 1.0f;
    }
    {
        std::lock_guard<std::mutex> clk(client_turn_mutex_);
        last_client_turn_text_.clear();
    }
    {
        std::lock_guard<std::mutex> lk(transcript_mutex_);
        pending_user_transcript_.clear();
        pending_bot_transcript_.clear();
    }

    xEventGroupClearBits(event_group_, kEvtSetupComplete | kEvtWsClosed);
    xEventGroupClearBits(worker_done_group_, kDoneAll);

    if (!IsWifiOnlineWithIp()) {
        ESP_LOGW(TAG, "WiFi is disconnected; aborting TLS connect");
        return ConnectResult::kNetworkUnreachable;
    }

    auto network = Board::GetInstance().GetNetwork();
    websocket_ = network->CreateWebSocket(1);
    if (websocket_ == nullptr) {
        ESP_LOGE(TAG, "Failed to create WebSocket instance");
        return ConnectResult::kNetworkUnreachable;
    }

    websocket_->OnData([this](const char* data, size_t len, bool binary) {
        (void)binary;
        if (stopping_.load() || len == 0 || data == nullptr) return;
        {
            std::lock_guard<std::mutex> lk(rx_mutex_);
            if (rx_queue_.size() < 256) {
                rx_queue_.emplace_back(data, len);
            }
        }
        rx_cv_.notify_one();
        last_incoming_time_ = std::chrono::steady_clock::now();
    });

    websocket_->OnDisconnected([this]() {
        ESP_LOGW(TAG, "Gemini Live WebSocket disconnected");
        ws_connected_.store(false);
        ResetTurnRuntimeFlags();
        xEventGroupSetBits(event_group_, kEvtWsClosed);
        rx_cv_.notify_all();
        tx_cv_.notify_all();
        jitter_ring_.NotifyAll();
        if (channel_opened_.exchange(false) && !stopping_.load()) {
            if (on_audio_channel_closed_ != nullptr) {
                on_audio_channel_closed_();
            }
        }
    });

    std::string url =
        "wss://generativelanguage.googleapis.com/ws/"
        "google.ai.generativelanguage.v1beta.GenerativeService.BidiGenerateContent?key=" +
        api_key;

    ESP_LOGI(TAG, "Connecting to Gemini Live (%s / %s)...", model_name.c_str(), voice_name.c_str());
    auto connected = websocket_->Connect(url.c_str());
    if (!connected) {
        ESP_LOGW(TAG, "TLS/WebSocket connect failed (%s): %s", model_name.c_str(),
                 connected.error().ToString().c_str());
        websocket_.reset();
        return ConnectResult::kNetworkUnreachable;
    }

    ws_connected_.store(true);

    // Launch worker tasks using pre-allocated PSRAM stacks so Internal SRAM is never exhausted
    rx_task_ = xTaskCreateStatic(
        [](void* arg) {
            auto* self = static_cast<GeminiLiveProtocol*>(arg);
            self->RxWorkerLoop();
            xEventGroupSetBits(self->worker_done_group_, kDoneRx);
            vTaskDelete(nullptr);
        },
        "gemini_rx", 16384, this, 5, rx_stack_, rx_tcb_);

    tx_task_ = xTaskCreateStatic(
        [](void* arg) {
            auto* self = static_cast<GeminiLiveProtocol*>(arg);
            self->TxWorkerLoop();
            xEventGroupSetBits(self->worker_done_group_, kDoneTx);
            vTaskDelete(nullptr);
        },
        "gemini_tx", 10240, this, 4, tx_stack_, tx_tcb_);

    play_task_ = xTaskCreateStatic(
        [](void* arg) {
            auto* self = static_cast<GeminiLiveProtocol*>(arg);
            self->PlaybackFeederLoop();
            xEventGroupSetBits(self->worker_done_group_, kDonePlay);
            vTaskDelete(nullptr);
        },
        "gemini_play", 10240, this, 6, play_stack_, play_tcb_);

    std::string setup_msg = BuildSetupJson(model_name, voice_name, lang_code, include_lang_code,
                                           include_google_search, include_extended_vad);
    if (!websocket_->Send(setup_msg)) {
        ESP_LOGW(TAG, "Failed to send Gemini setup message (%s)", model_name.c_str());
        StopSessionInternal(false);
        return ConnectResult::kNetworkUnreachable;
    }

    EventBits_t bits = xEventGroupWaitBits(event_group_, kEvtSetupComplete | kEvtWsClosed, pdTRUE,
                                           pdFALSE, pdMS_TO_TICKS(6000));
    if (bits & kEvtSetupComplete) {
        ESP_LOGI(TAG, "Gemini Live ready! (%s / %s, ext_vad=%d)", model_name.c_str(),
                 voice_name.c_str(), include_extended_vad ? 1 : 0);
        {
            std::lock_guard<std::mutex> lk(model_mutex_);
            active_model_ = model_name;
            opened_scope_ = RobiConfig::GetInstance().GetActiveScope();
        }
        {
            std::lock_guard<std::mutex> lk(g_last_model_mutex);
            g_last_connected_model = model_name;
        }
        turn_uplink_pcm_bytes_.store(0);
        turn_downlink_samples_.store(0);
        turn_server_tokens_.store(0);
        RobiConfig::GetInstance().RecordModelSession(model_name);
        channel_opened_.store(true);
        if (on_connected_) on_connected_();
        if (on_audio_channel_opened_) on_audio_channel_opened_();
        return ConnectResult::kConnected;
    }

    ESP_LOGW(TAG, "Gemini setup did not complete for %s (bits=0x%x)", model_name.c_str(),
             static_cast<unsigned>(bits));
    StopSessionInternal(false);
    return ConnectResult::kSetupRejected;
}

bool GeminiLiveProtocol::OpenAudioChannel() {
    auto cfg = RobiConfig::GetInstance().Get();
    if (cfg.gemini_key.empty()) {
        std::string ip = WifiManager::GetInstance().GetIpAddress();
        std::string msg = "הגדר מפתח ג'מיני בכתובת http://robi.local";
        if (!ip.empty()) {
            msg += " או http://" + ip;
        }
        SetError(msg);
        return false;
    }

    if (!WaitForWifiOnline(4000)) {
        SetError("אין חיבור ל-WiFi כרגע — מנסה להתחבר מחדש...");
        return false;
    }

    struct Candidate {
        const char* model;
        bool with_lang;
        int idx;
    };
    const Candidate base_candidates[3] = {
        {"gemini-4-live", true, 0},
        {"gemini-3.8-live", true, 1},
        {"gemini-2.5-flash-native-audio-preview-12-2025", false, 2},
    };

    Candidate ordered[3] = {base_candidates[0], base_candidates[1], base_candidates[2]};
    if (!cfg.preferred_model.empty() && cfg.preferred_model != "auto") {
        int pref_pos = -1;
        for (int i = 0; i < 3; ++i) {
            if (cfg.preferred_model == base_candidates[i].model) {
                pref_pos = i;
                break;
            }
        }
        if (pref_pos > 0) {
            ordered[0] = base_candidates[pref_pos];
            int out_i = 1;
            for (int i = 0; i < 3; ++i) {
                if (i != pref_pos) {
                    ordered[out_i++] = base_candidates[i];
                }
            }
        }
    }

    auto try_candidate = [&](const Candidate& c) -> ConnectResult {
        std::string effective_voice = cfg.voice;
        if (std::strstr(c.model, "2.5") != nullptr && !RobiConfig::IsClassicVoice(effective_voice)) {
            ESP_LOGW(TAG, "Extended voice '%s' unsupported on %s; falling back to Puck",
                     effective_voice.c_str(), c.model);
            effective_voice = "Puck";
        }
        bool use_ext_vad = !g_model_minimal_setup[c.idx].load(std::memory_order_relaxed);
        auto res = TryConnectModel(cfg.gemini_key, c.model, effective_voice, cfg.language,
                                   use_ext_vad && c.with_lang, false, use_ext_vad);
        if (res == ConnectResult::kSetupRejected && use_ext_vad && IsWifiOnlineWithIp()) {
            // Model rejected extended VAD/languageCode — remember and retry immediately with minimal setup
            g_model_minimal_setup[c.idx].store(true, std::memory_order_relaxed);
            res = TryConnectModel(cfg.gemini_key, c.model, effective_voice, cfg.language, false,
                                  false, false);
        }
        if (res == ConnectResult::kSetupRejected && !RobiConfig::IsClassicVoice(effective_voice) &&
            IsWifiOnlineWithIp()) {
            ESP_LOGW(TAG, "Voice '%s' rejected by %s; retrying with Puck",
                     effective_voice.c_str(), c.model);
            bool min_setup = g_model_minimal_setup[c.idx].load(std::memory_order_relaxed);
            res = TryConnectModel(cfg.gemini_key, c.model, "Puck", cfg.language,
                                  !min_setup && c.with_lang, false, !min_setup);
        }
        return res;
    };

    int64_t now_us = esp_timer_get_time();
    bool tried_in_first_pass[3] = {false, false, false};
    bool network_failed = false;

    for (const auto& c : ordered) {
        if (now_us < g_model_cooldown_until_us[c.idx].load(std::memory_order_relaxed)) {
            continue;
        }
        tried_in_first_pass[c.idx] = true;
        auto res = try_candidate(c);
        if (res == ConnectResult::kConnected) {
            g_model_cooldown_until_us[c.idx].store(0, std::memory_order_relaxed);
            return true;
        }
        if (res == ConnectResult::kNetworkUnreachable) {
            // All 3 models share generativelanguage.googleapis.com:443 — do 1 fast retry,
            // never burn 48s across 3 models or poison model cooldowns on a WiFi glitch!
            if (IsWifiOnlineWithIp()) {
                vTaskDelay(pdMS_TO_TICKS(350));
                if (try_candidate(c) == ConnectResult::kConnected) {
                    g_model_cooldown_until_us[c.idx].store(0, std::memory_order_relaxed);
                    return true;
                }
            }
            network_failed = true;
            break;
        }
        g_model_cooldown_until_us[c.idx].store(esp_timer_get_time() + 90LL * 1000000LL,
                                               std::memory_order_relaxed);
    }

    if (!network_failed && IsWifiOnlineWithIp()) {
        for (const auto& c : ordered) {
            if (tried_in_first_pass[c.idx]) continue;
            g_model_cooldown_until_us[c.idx].store(0, std::memory_order_relaxed);
            auto res = try_candidate(c);
            if (res == ConnectResult::kConnected) {
                return true;
            }
            if (res == ConnectResult::kNetworkUnreachable) {
                network_failed = true;
                break;
            }
            g_model_cooldown_until_us[c.idx].store(esp_timer_get_time() + 90LL * 1000000LL,
                                                   std::memory_order_relaxed);
        }
    }

    if (network_failed && WifiManager::GetInstance().IsConnected()) {
        // L2 association is alive while L3/DNS/TLS to Google failed twice: refresh WiFi link cleanly
        ESP_LOGW(TAG, "TLS host unreachable while STA associated; refreshing WiFi link");
        esp_wifi_disconnect();
    }

    SetError(Lang::Strings::SERVER_NOT_CONNECTED);
    return false;
}

bool GeminiLiveProtocol::SendText(const std::string& text) {
    if (!ws_connected_.load()) return false;
    EnqueueTxJson(robi::Utf8Sanitize(text));
    return true;
}

void GeminiLiveProtocol::EnqueueTxJson(std::string&& json_str, bool is_audio) {
    if (stopping_.load() || !ws_connected_.load() || json_str.empty()) return;
    {
        std::lock_guard<std::mutex> lk(tx_mutex_);
        if (is_audio && tx_queue_.size() >= 52) {
            // Drop oldest 64ms audio chunk if WiFi stalls >3.3s so uplink latency never snowballs
            tx_queue_.pop_front();
        } else if (tx_queue_.size() >= 140) {
            tx_queue_.pop_front();
        }
        tx_queue_.push_back(std::move(json_str));
    }
    tx_cv_.notify_one();
}

void GeminiLiveProtocol::PurgeQueuedClientContent() {
    std::lock_guard<std::mutex> lk(tx_mutex_);
    for (auto it = tx_queue_.begin(); it != tx_queue_.end();) {
        if (it->find("\"clientContent\"") != std::string::npos) {
            it = tx_queue_.erase(it);
        } else {
            ++it;
        }
    }
}

void GeminiLiveProtocol::EnqueuePcm16k(const uint8_t* pcm_bytes, size_t byte_len) {
    if (pcm_bytes == nullptr || byte_len == 0 || stopping_.load() || !ws_connected_.load()) return;
    for (size_t off = 0; off < byte_len; off += kUplinkBatchBytes) {
        size_t n = std::min(kUplinkBatchBytes, byte_len - off);
        std::string b64 = Base64Encode(pcm_bytes + off, n);
        if (b64.empty()) continue;
        std::string msg;
        msg.reserve(b64.size() + 80);
        msg += "{\"realtimeInput\":{\"audio\":{\"mimeType\":\"audio/pcm;rate=16000\",\"data\":\"";
        msg += b64;
        msg += "\"}}}";
        tx_audio_packets_.fetch_add(1, std::memory_order_relaxed);
        EnqueueTxJson(std::move(msg), /*is_audio=*/true);
    }
}

void GeminiLiveProtocol::EnqueueSilence16k(size_t duration_ms) {
    if (stopping_.load() || !ws_connected_.load() || duration_ms == 0) return;
    constexpr size_t kSilenceFrameBytes = 4800;  // 150ms @ 16kHz int16 (avoids 13-packet TLS burst)
    size_t total_bytes = (duration_ms * 16000 / 1000) * sizeof(int16_t);
    std::vector<uint8_t> zeros(std::min<size_t>(total_bytes, kSilenceFrameBytes), 0);
    size_t rem = total_bytes;
    while (rem > 0) {
        size_t chunk = std::min(rem, zeros.size());
        std::string b64 = Base64Encode(zeros.data(), chunk);
        if (!b64.empty()) {
            std::string msg;
            msg.reserve(b64.size() + 80);
            msg += "{\"realtimeInput\":{\"audio\":{\"mimeType\":\"audio/pcm;rate=16000\",\"data\":\"";
            msg += b64;
            msg += "\"}}}";
            tx_audio_packets_.fetch_add(1, std::memory_order_relaxed);
            EnqueueTxJson(std::move(msg), /*is_audio=*/true);
        }
        rem -= chunk;
    }
}

void GeminiLiveProtocol::EnqueueAudioStreamEnd() {
    EnqueueTxJson("{\"realtimeInput\":{\"audioStreamEnd\":true}}", /*is_audio=*/false);
}

bool GeminiLiveProtocol::CanExitListeningByTap() const {
    int64_t started = listen_started_us_.load();
    if (started <= 0) return true;
    return (esp_timer_get_time() - started) > 850000LL;
}

void GeminiLiveProtocol::FinishSpeechUtterance() {
    streaming_speech_.store(false);
    speech_tracker_.ResetTurn();
    speech_pre_gain_ = 1.0f;
    pre_roll_.clear();
    if (!tx_pcm_batch_.empty()) {
        EnqueuePcm16k(tx_pcm_batch_.data(), tx_pcm_batch_.size());
        tx_pcm_batch_.clear();
    }
    drop_turn_.store(false);
    turn_downlink_samples_.store(0);
    user_turn_had_speech_.store(true);
    server_ack_received_.store(false);
    silent_nudge_used_.store(false);
    backstop_stream_end_sent_.store(true);
    local_speech_ended_us_.store(esp_timer_get_time());
    {
        std::lock_guard<std::mutex> clk(client_turn_mutex_);
        last_client_turn_text_.clear();
    }
    // Explicit manual commit (face tap / push-to-talk release): flush brief 180ms zero-PCM + stream-end
    // without locking the microphone for 11 seconds!
    EnqueueSilence16k(180);
    EnqueueAudioStreamEnd();
    if (!thinking_face_shown_.exchange(true)) {
        EmitEmotion("thinking");
    }
}

bool GeminiLiveProtocol::CommitListeningUtterance() {
    std::lock_guard<std::mutex> lk(uplink_mutex_);
    if (!IsAudioChannelOpened()) return false;
    FinishSpeechUtterance();
    return true;
}

bool GeminiLiveProtocol::SendAudio(std::unique_ptr<AudioStreamPacket> packet) {
    if (!IsAudioChannelOpened() || !packet || packet->payload.empty()) {
        return false;
    }
    auto& app = Application::GetInstance();
    if (app.GetDeviceState() != kDeviceStateListening) {
        return true;
    }

    // Mute microphone uplink while interactive touch games (Trivia / Heads-Up) are on screen
    // so family room cheering/shouting never triggers parallel voice turns!
    if (robi::RobiGameHub::GetInstance().IsMicMutedForScreenGame()) {
        streaming_speech_.store(false);
        return true;
    }

    int64_t now_us = esp_timer_get_time();
    // Hold mic while speaker is playing (e.g. OGG_POPUP chime) + 120ms room reverb settle window
    if (!app.GetAudioService().IsPlaybackIdle()) {
        post_playback_guard_until_us_.store(now_us + kPostPlaybackGuardUs);
        return true;
    }
    if (now_us < post_playback_guard_until_us_.load()) {
        return true;
    }

    // Hold mic while Gemini is streaming/playing an answer or answering an explicit clientContent/tool turn
    if (awaiting_response_.load() || receiving_model_audio_.load() || speaking_active_.load() ||
        jitter_ring_.Available() > 0 || now_us < tool_hold_until_us_.load()) {
        return true;
    }

    std::lock_guard<std::mutex> lk(uplink_mutex_);

    auto* samples = reinterpret_cast<int16_t*>(packet->payload.data());
    size_t sample_count = packet->payload.size() / sizeof(int16_t);
    if (sample_count == 0) return true;

    // Fast integer DC-bias removal + single float sqrtf so Gemini Live gets clean zero-mean PCM
    float ac_rms = robi::RemoveDcAndComputeRms(samples, sample_count);
    uint32_t frame_ms = std::clamp<uint32_t>(
        static_cast<uint32_t>((sample_count * 1000u) / 16000u), 10u, 120u);
    int rms_int = static_cast<int>(ac_rms + 0.5f);
    last_mic_rms_.store(rms_int, std::memory_order_relaxed);
    if (rms_int > peak_mic_rms_.load(std::memory_order_relaxed)) {
        peak_mic_rms_.store(rms_int, std::memory_order_relaxed);
    }

    if (listening_mode_ == kListeningModeManualStop) {
        if (!streaming_speech_.exchange(true)) {
            drop_turn_.store(false);
            speech_pre_gain_ = 1.0f;
            EnqueueSilence16k(120);
            EmitEmotion("listening");
        }
        robi::NormalizeSpeechPcm(samples, sample_count, ac_rms, speech_pre_gain_);
        idle_farewell_sent_ = false;
        last_activity_us_.store(now_us);
        turn_uplink_pcm_bytes_.fetch_add(static_cast<uint32_t>(packet->payload.size()));
        tx_pcm_batch_.insert(tx_pcm_batch_.end(), packet->payload.begin(), packet->payload.end());
        if (tx_pcm_batch_.size() >= kUplinkBatchBytes) {
            EnqueuePcm16k(tx_pcm_batch_.data(), tx_pcm_batch_.size());
            tx_pcm_batch_.clear();
        }
        return true;
    }

    // Ultra-responsive continuous-utterance streaming to Google's Neural Server VAD:
    // - Wakes on Frame #1 (0ms clip, flushing 240ms rolling pre-roll).
    // - Noise-gated AGC boosts active speech cleanly, NEVER boosts silence/room noise!
    // - Streams 240ms unboosted consonant hangover followed by -18 dB clean silence tail (1500ms)
    //   so Google's neural VAD (silenceDurationMs=360ms, END_SENSITIVITY_HIGH) commits at ~360-500ms
    //   with ZERO double-VAD wait and ZERO 11-second mic-mute lockouts in lively rooms!
    auto speech_dec = speech_tracker_.OnFrame(ac_rms, frame_ms);
    const float noise_floor = speech_tracker_.noise_floor_rms();
    last_noise_floor_rms_.store(static_cast<int>(noise_floor + 0.5f), std::memory_order_relaxed);
    streaming_speech_.store(speech_tracker_.in_speech() || speech_dec.voice_active);

    if (!speech_dec.stream_active) {
        if (!tx_pcm_batch_.empty()) {
            EnqueuePcm16k(tx_pcm_batch_.data(), tx_pcm_batch_.size());
            tx_pcm_batch_.clear();
        }
        speech_pre_gain_ = 1.0f;
        if (pre_roll_.size() >= 4) {
            pre_roll_.pop_front();
        }
        pre_roll_.push_back(std::move(packet->payload));
        return true;
    }

    if (speech_dec.flush_preroll) {
        drop_turn_.store(false);
        idle_farewell_sent_ = false;
        last_activity_us_.store(now_us);
        speech_pre_gain_ = 1.0f;
        local_speech_ended_us_.store(0);
        backstop_stream_end_sent_.store(false);
        if (thinking_face_shown_.exchange(false)) {
            EmitEmotion("listening");
        }
        tx_pcm_batch_.clear();
        for (auto& old_frame : pre_roll_) {
            if (old_frame.size() >= sizeof(int16_t)) {
                auto* old_s = reinterpret_cast<int16_t*>(old_frame.data());
                size_t old_n = old_frame.size() / sizeof(int16_t);
                // Keep pre-roll clean & unboosted (gently expand pure floor) so Google VAD hears crisp onset
                float old_rms = robi::RemoveDcAndComputeRms(old_s, old_n);
                float dummy_gain = 1.0f;
                robi::ProcessUplinkFramePcm(old_s, old_n, old_rms, noise_floor,
                                            speech_tracker_.last_quiet_thresh(),
                                            /*is_voice_active=*/false, /*in_hangover=*/true,
                                            dummy_gain);
            }
            turn_uplink_pcm_bytes_.fetch_add(static_cast<uint32_t>(old_frame.size()));
            tx_pcm_batch_.insert(tx_pcm_batch_.end(), old_frame.begin(), old_frame.end());
            if (tx_pcm_batch_.size() >= kUplinkBatchBytes) {
                EnqueuePcm16k(tx_pcm_batch_.data(), tx_pcm_batch_.size());
                tx_pcm_batch_.clear();
            }
        }
        pre_roll_.clear();
    }

    if (speech_dec.start_utterance) {
        ESP_LOGI(TAG, "Speech onset (rms=%.0f, floor=%.0f, thresh=%.0f)",
                 static_cast<double>(ac_rms), static_cast<double>(noise_floor),
                 static_cast<double>(speech_tracker_.current_onset_thresh()));
        user_turn_had_speech_.store(true);
        silent_nudge_used_.store(false);
    }

    if (speech_dec.voice_active) {
        idle_farewell_sent_ = false;
        last_activity_us_.store(now_us);
        local_speech_ended_us_.store(0);
        backstop_stream_end_sent_.store(false);
        if (thinking_face_shown_.exchange(false)) {
            EmitEmotion("listening");
        }
    }

    if (speech_dec.strong_speech_ended) {
        ESP_LOGI(TAG, "Speech pause detected -> server VAD tail active (rms=%.0f, floor=%.0f)",
                 static_cast<double>(ac_rms), static_cast<double>(noise_floor));
        user_turn_had_speech_.store(true);
        local_speech_ended_us_.store(now_us);
        backstop_stream_end_sent_.store(false);
        if (!thinking_face_shown_.exchange(true)) {
            EmitEmotion("thinking");
        }
    }

    robi::ProcessUplinkFramePcm(samples, sample_count, ac_rms, noise_floor,
                                speech_tracker_.last_quiet_thresh(), speech_dec.voice_active,
                                speech_dec.in_hangover, speech_pre_gain_);
    turn_uplink_pcm_bytes_.fetch_add(static_cast<uint32_t>(packet->payload.size()));
    tx_pcm_batch_.insert(tx_pcm_batch_.end(), packet->payload.begin(), packet->payload.end());
    if (tx_pcm_batch_.size() >= kUplinkBatchBytes) {
        EnqueuePcm16k(tx_pcm_batch_.data(), tx_pcm_batch_.size());
        tx_pcm_batch_.clear();
    }

    return true;
}

void GeminiLiveProtocol::EnqueueClientTextTurn(const std::string& text) {
    std::string clean_text = robi::Utf8Sanitize(text);
    if (clean_text.empty()) return;
    ESP_LOGI(TAG, "Client text turn: %s", clean_text.c_str());

    int64_t now_us = esp_timer_get_time();
    drop_turn_.store(false);
    turn_complete_.store(false);
    turn_downlink_samples_.store(0);
    user_turn_had_speech_.store(false);
    server_ack_received_.store(false);
    awaiting_response_.store(true);
    awaiting_since_us_.store(now_us);
    awaiting_nudges_.store(0);
    last_activity_us_.store(now_us);
    {
        std::lock_guard<std::mutex> clk(client_turn_mutex_);
        last_client_turn_text_ = clean_text;
    }
    RobiConfig::GetInstance().AddDialogueTurn("user", clean_text);
    EmitEmotion("thinking");

    PurgeQueuedClientContent();
    std::string payload = BuildClientTurnJson(clean_text);
    if (!payload.empty()) {
        EnqueueTxJson(std::move(payload));
    }
}

void GeminiLiveProtocol::EnqueueSilentTurnNudge(const std::string& user_text) {
    std::string clean_text = robi::Utf8Sanitize(user_text);
    if (clean_text.empty()) return;

    int64_t now_us = esp_timer_get_time();
    drop_turn_.store(false);
    turn_complete_.store(false);
    turn_downlink_samples_.store(0);
    user_turn_had_speech_.store(false);
    server_ack_received_.store(false);
    awaiting_response_.store(true);
    awaiting_since_us_.store(now_us);
    awaiting_nudges_.store(1);
    last_activity_us_.store(now_us);
    {
        std::lock_guard<std::mutex> clk(client_turn_mutex_);
        last_client_turn_text_ = clean_text;
    }
    EmitEmotion("thinking");

    std::string payload = BuildClientTurnJson(clean_text);
    if (!payload.empty()) {
        EnqueueTxJson(std::move(payload));
    }
}

void GeminiLiveProtocol::SendWakeWordDetected(const std::string& wake_word) {
    if (wake_word.empty() || robi::IsWakeWordToken(wake_word)) {
        return;  // Standard wake words go straight to OGG_POPUP + Listening
    }
    EnqueueClientTextTurn(wake_word);
}

bool GeminiLiveProtocol::InjectUserPromptTurn(const std::string& text) {
    if (text.empty()) return false;
    Application::GetInstance().Schedule([this, text]() {
        auto& app = Application::GetInstance();
        std::string desired_scope = RobiConfig::GetInstance().GetActiveScope();
        if (app.GetDeviceState() != kDeviceStateIdle && IsAudioChannelOpened() &&
            GetOpenedScope() != desired_scope) {
            ESP_LOGI(TAG, "Persona scope changed (%s -> %s): reopening Gemini Live session",
                     GetOpenedScope().c_str(), desired_scope.c_str());
            CloseAudioChannel(false);
        }
        if (app.GetDeviceState() == kDeviceStateIdle || !IsAudioChannelOpened()) {
            app.WakeWordInvoke(text);
        } else {
            if (app.GetDeviceState() == kDeviceStateSpeaking) {
                app.AbortSpeaking(kAbortReasonNone);
            }
            EnqueueClientTextTurn(text);
        }
    });
    return true;
}

void GeminiLiveProtocol::CancelPendingTurnAudio() {
    PurgeQueuedClientContent();
    auto& app = Application::GetInstance();
    if (app.GetDeviceState() == kDeviceStateSpeaking) {
        app.AbortSpeaking(kAbortReasonNone);
        return;
    }
    if (speaking_active_.load() || receiving_model_audio_.load() ||
        awaiting_response_.load() || jitter_ring_.Available() > 0) {
        turn_gen_.fetch_add(1);
        drop_turn_.store(true);
        turn_complete_.store(false);
        ResetTurnRuntimeFlags();
        jitter_ring_.Clear();
        dac_played_samples_.store(0, std::memory_order_relaxed);
        jitter_ring_.NotifyAll();
    }
}

bool GeminiLiveProtocol::SimulateMicUtterance(int duration_ms) {
    if (!IsAudioChannelOpened()) return false;
    int clamped_ms = std::clamp(duration_ms, 300, 3000);
    xTaskCreate(
        [](void* arg) {
            int dur_ms = static_cast<int>(reinterpret_cast<intptr_t>(arg));
            auto* proto = GeminiLiveProtocol::GetActiveInstance();
            if (proto == nullptr || !proto->IsAudioChannelOpened()) {
                vTaskDelete(nullptr);
                return;
            }
            vTaskDelay(pdMS_TO_TICKS(200));
            constexpr size_t kFrameSamples = 512;  // 32ms @ 16kHz
            int active_frames = std::max(10, dur_ms / 32);
            double phase = 0.0;
            for (int f = 0; f < active_frames; ++f) {
                auto pkt = std::make_unique<AudioStreamPacket>();
                pkt->sample_rate = 16000;
                pkt->frame_duration = 32;
                pkt->payload.resize(kFrameSamples * sizeof(int16_t));
                auto* s = reinterpret_cast<int16_t*>(pkt->payload.data());
                for (size_t i = 0; i < kFrameSamples; ++i) {
                    s[i] = static_cast<int16_t>(1800.0 * std::sin(phase) + 900.0 * std::sin(phase * 2.1));
                    phase += 2.0 * 3.141592653589793 * 320.0 / 16000.0;
                }
                proto->SendAudio(std::move(pkt));
                vTaskDelay(pdMS_TO_TICKS(28));
            }
            for (int f = 0; f < 36; ++f) {
                auto pkt = std::make_unique<AudioStreamPacket>();
                pkt->sample_rate = 16000;
                pkt->frame_duration = 32;
                pkt->payload.assign(kFrameSamples * sizeof(int16_t), 0);
                proto->SendAudio(std::move(pkt));
                vTaskDelay(pdMS_TO_TICKS(28));
            }
            vTaskDelete(nullptr);
        },
        "robi_sim_mic", 4096, reinterpret_cast<void*>(static_cast<intptr_t>(clamped_ms)), 3, nullptr);
    return true;
}

void GeminiLiveProtocol::SendStartListening(ListeningMode mode) {
    std::lock_guard<std::mutex> lk(uplink_mutex_);
    listening_mode_ = mode;
    pre_roll_.clear();
    tx_pcm_batch_.clear();
    speech_tracker_.ResetTurn();
    speech_pre_gain_ = 1.0f;
    peak_mic_rms_.store(0, std::memory_order_relaxed);
    streaming_speech_.store(false);
    receiving_model_audio_.store(false);
    local_speech_ended_us_.store(0);
    backstop_stream_end_sent_.store(false);
    thinking_face_shown_.store(false);
    int64_t now_us = esp_timer_get_time();
    // Preserve awaiting_response_ when an activity-button clientContent turn was just submitted
    if (!awaiting_response_.load() || (now_us - awaiting_since_us_.load()) > 5500000LL) {
        awaiting_response_.store(false);
        awaiting_nudges_.store(0);
    }
    listen_started_us_.store(now_us);
    post_playback_guard_until_us_.store(now_us + kPostPlaybackGuardUs);
    last_activity_us_.store(now_us);
}

void GeminiLiveProtocol::SendStopListening() {
    std::lock_guard<std::mutex> lk(uplink_mutex_);
    if (streaming_speech_.load() || listening_mode_ == kListeningModeManualStop) {
        FinishSpeechUtterance();
    } else {
        pre_roll_.clear();
        tx_pcm_batch_.clear();
    }
}

void GeminiLiveProtocol::SendAbortSpeaking(AbortReason reason) {
    (void)reason;
    PurgeQueuedClientContent();
    turn_gen_.fetch_add(1);
    drop_turn_.store(true);
    turn_complete_.store(false);
    ResetTurnRuntimeFlags();
    jitter_ring_.Clear();
    dac_played_samples_.store(0, std::memory_order_relaxed);
    jitter_ring_.NotifyAll();
    Application::GetInstance().GetAudioService().ResetDecoder();
    FlushPendingTranscripts();
    EmitEmotion("v:0");
    EmitTtsState("stop");
}

void GeminiLiveProtocol::FlushPendingTranscripts() {
    std::string u;
    std::string b;
    {
        std::lock_guard<std::mutex> lk(transcript_mutex_);
        u.swap(pending_user_transcript_);
        b.swap(pending_bot_transcript_);
    }
    u = robi::CleanTranscriptText(u);
    b = robi::CleanTranscriptText(b);
    if (!u.empty()) {
        ESP_LOGI(TAG, "USER: %s", u.c_str());
        RobiConfig::GetInstance().AddDialogueTurn("user", u);
    }
    if (!b.empty()) {
        ESP_LOGI(TAG, "ROBI: %s", b.c_str());
        RobiConfig::GetInstance().AddDialogueTurn("assistant", b);
    }
}

void GeminiLiveProtocol::EmitLocalJson(const std::string& json_str) {
    if (on_incoming_json_ == nullptr) return;
    cJSON* root = cJSON_ParseWithLength(json_str.data(), json_str.size());
    if (root != nullptr) {
        on_incoming_json_(root);
        cJSON_Delete(root);
    }
}

void GeminiLiveProtocol::EmitEmotion(const std::string& emotion) {
    std::string j = "{\"type\":\"llm\",\"emotion\":\"" + emotion + "\"}";
    EmitLocalJson(j);
}

void GeminiLiveProtocol::EmitTtsState(const char* state) {
    std::string j = std::string("{\"type\":\"tts\",\"state\":\"") + state + "\"}";
    EmitLocalJson(j);
}

void GeminiLiveProtocol::TxWorkerLoop() {
    while (!stopping_.load() && ws_connected_.load()) {
        std::string msg;
        {
            std::unique_lock<std::mutex> lk(tx_mutex_);
            tx_cv_.wait_for(lk, std::chrono::milliseconds(150), [this]() {
                return stopping_.load() || !ws_connected_.load() || !tx_queue_.empty();
            });
            if (stopping_.load() || !ws_connected_.load()) break;
            if (!tx_queue_.empty()) {
                msg = std::move(tx_queue_.front());
                tx_queue_.pop_front();
            }
        }

        if (!msg.empty()) {
            if (websocket_ && !websocket_->Send(msg)) {
                ESP_LOGW(TAG, "WebSocket send failed");
                HandleFatalSocketError("ws_send_failed");
                break;
            }
        }

        int64_t now_us = esp_timer_get_time();

        // 1. Explicit clientContent / tap-commit turn timeout guard (8.5s; 90s short cooldown on 2x fail)
        if (awaiting_response_.load() && !receiving_model_audio_.load() &&
            !speaking_active_.load() && jitter_ring_.Available() == 0 && !stopping_.load()) {
            int64_t waited_us = now_us - awaiting_since_us_.load();
            // Note: Never re-send clientContent over an open TCP/TLS WebSocket; TCP guarantees
            // reliable ordered delivery, and re-sending caused Gemini to speak questions twice!
            if (waited_us > 8500000LL) {
                int timeouts = consecutive_timeouts_.fetch_add(1) + 1;
                ESP_LOGW(TAG, "Explicit turn response timed out after %.1fs (consecutive=%d)",
                         static_cast<double>(waited_us) / 1000000.0, timeouts);
                awaiting_response_.store(false);
                awaiting_nudges_.store(0);
                user_turn_had_speech_.store(false);
                server_ack_received_.store(false);
                tool_hold_until_us_.store(0);
                local_speech_ended_us_.store(0);
                backstop_stream_end_sent_.store(false);
                thinking_face_shown_.store(false);
                if (timeouts >= 2) {
                    CooldownModelByName(GetActiveModel(), 90);
                    HandleFatalSocketError("consecutive_response_timeouts");
                    break;
                }
                if (Application::GetInstance().GetDeviceState() == kDeviceStateListening) {
                    EmitEmotion("listening");
                }
            }
        }

        // 2. Non-blocking live voice turn soft backstop & clean quiet recovery:
        //    - Microphone stays live the whole time (zero 11-second lockouts or false model bans!).
        //    - Google's neural server VAD (360ms) normally commits automatically in ~360-420ms.
        //    - If 950ms elapse after local speech pause / last inputTranscription with no reply,
        //      send ONE gentle audioStreamEnd flush; if 4.5s pass with no reply (e.g. room noise
        //      that Google rightly ignored), silently restore Listening eyes with zero timeout penalty.
        if (!awaiting_response_.load() && !receiving_model_audio_.load() &&
            !speaking_active_.load() && jitter_ring_.Available() == 0 && !stopping_.load() &&
            tool_hold_until_us_.load() == 0 && !streaming_speech_.load()) {
            int64_t end_ref_us = std::max(local_speech_ended_us_.load(), last_input_tr_us_.load());
            if (end_ref_us > 0) {
                bool had_speech = user_turn_had_speech_.load();
                if (!had_speech) {
                    std::lock_guard<std::mutex> lk(transcript_mutex_);
                    had_speech = robi::HasMeaningfulSpeechText(pending_user_transcript_);
                }
                if (had_speech) {
                    int64_t quiet_since_end_us = now_us - end_ref_us;
                    if (quiet_since_end_us >= 950000LL && !backstop_stream_end_sent_.exchange(true)) {
                        ESP_LOGI(TAG, "Server VAD backstop after %.0fms quiet -> single audioStreamEnd",
                                 static_cast<double>(quiet_since_end_us) / 1000.0);
                        EnqueueAudioStreamEnd();
                    } else if (quiet_since_end_us >= 4500000LL) {
                        ESP_LOGI(TAG, "No model reply 4.5s after voice pause -> restoring listening state");
                        local_speech_ended_us_.store(0);
                        last_input_tr_us_.store(0);
                        user_turn_had_speech_.store(false);
                        backstop_stream_end_sent_.store(false);
                        {
                            std::lock_guard<std::mutex> lk(transcript_mutex_);
                            pending_user_transcript_.clear();
                        }
                        if (thinking_face_shown_.exchange(false) &&
                            Application::GetInstance().GetDeviceState() == kDeviceStateListening) {
                            EmitEmotion("listening");
                        }
                    }
                } else {
                    local_speech_ended_us_.store(0);
                    if (thinking_face_shown_.exchange(false) &&
                        Application::GetInstance().GetDeviceState() == kDeviceStateListening) {
                        EmitEmotion("listening");
                    }
                }
            }
        }

        // 3. Periodic 75s idle farewell check while channel is sitting quiet in Listening
        int64_t idle_us = now_us - last_activity_us_.load();
        if (!idle_farewell_sent_ && channel_opened_.load() && !awaiting_response_.load() &&
            !streaming_speech_.load() && !receiving_model_audio_.load() && !speaking_active_.load() &&
            local_speech_ended_us_.load() == 0 &&
            !robi::RobiGameHub::GetInstance().IsMicMutedForScreenGame() &&
            Application::GetInstance().GetDeviceState() == kDeviceStateListening &&
            idle_us > 75LL * 1000000LL) {
            idle_farewell_sent_ = true;
            close_after_turn_.store(true);
            auto lang = RobiConfig::GetInstance().Get().language;
            std::string prompt =
                (lang == "en-US")
                    ? "[The child has been quiet for a while: say a warm 1-sentence goodbye and invite them to chat again soon.]"
                    : "[הילד שקט כבר זמן מה: היפרד ממנו בחום במשפט קצר אחד והזמן אותו לדבר שוב בקרוב.]";
            EnqueueClientTextTurn(prompt);
        }
    }
}

void GeminiLiveProtocol::RxWorkerLoop() {
    std::string clause_buf;
    bool clause_had_emoji = false;
    std::string last_emo;
    std::vector<uint8_t> pcm_bytes;
    pcm_bytes.reserve(16384);

    while (!stopping_.load()) {
        std::string raw;
        {
            std::unique_lock<std::mutex> lk(rx_mutex_);
            rx_cv_.wait(lk, [this]() {
                return stopping_.load() || !ws_connected_.load() || !rx_queue_.empty();
            });
            if (stopping_.load()) break;
            if (rx_queue_.empty() && !ws_connected_.load()) break;
            if (rx_queue_.empty()) continue;
            raw = std::move(rx_queue_.front());
            rx_queue_.pop_front();
        }

        cJSON* msg = cJSON_ParseWithLength(raw.data(), raw.size());
        if (msg == nullptr) {
            continue;
        }
        rx_ws_msgs_.fetch_add(1, std::memory_order_relaxed);

        if (cJSON_HasObjectItem(msg, "setupComplete")) {
            consecutive_timeouts_.store(0);
            xEventGroupSetBits(event_group_, kEvtSetupComplete);
            cJSON_Delete(msg);
            continue;
        }

        const cJSON* um = cJSON_GetObjectItemCaseSensitive(msg, "usageMetadata");
        if (cJSON_IsObject(um)) {
            const cJSON* tot_tok = cJSON_GetObjectItemCaseSensitive(um, "totalTokenCount");
            if (cJSON_IsNumber(tot_tok) && tot_tok->valueint > 0) {
                turn_server_tokens_.fetch_add(static_cast<uint32_t>(tot_tok->valueint));
            }
        }

        const cJSON* tool_call = cJSON_GetObjectItemCaseSensitive(msg, "toolCall");
        if (cJSON_IsObject(tool_call)) {
            consecutive_timeouts_.store(0);
            server_ack_received_.store(true);
            HandleToolCalls(tool_call);
        }

        const cJSON* sc = cJSON_GetObjectItemCaseSensitive(msg, "serverContent");
        if (!cJSON_IsObject(sc)) {
            cJSON_Delete(msg);
            continue;
        }
        consecutive_timeouts_.store(0);
        server_ack_received_.store(true);

        if (cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(sc, "interrupted"))) {
            if (listening_mode_ != kListeningModeRealtime) {
                if (awaiting_response_.load() && !speaking_active_.load()) {
                    // Flush any residual chunks from a previously-aborted turn right at Google's
                    // interruption boundary so the new clientContent response starts 100% clean!
                    jitter_ring_.Clear();
                    {
                        std::lock_guard<std::mutex> lk(transcript_mutex_);
                        pending_bot_transcript_.clear();
                    }
                    clause_buf.clear();
                    clause_had_emoji = false;
                    last_emo.clear();
                } else {
                    ESP_LOGI(TAG, "Ignoring server-side interrupted flag in turn-based mode");
                }
                cJSON_Delete(msg);
                continue;
            }
            turn_gen_.fetch_add(1);
            drop_turn_.store(false);
            turn_complete_.store(false);
            ClearLiveVoiceLevel();
            jitter_ring_.Clear();
            jitter_ring_.NotifyAll();
            {
                std::lock_guard<std::mutex> lk(transcript_mutex_);
                pending_user_transcript_.clear();
                pending_bot_transcript_.clear();
            }
            clause_buf.clear();
            clause_had_emoji = false;
            last_emo.clear();
            cJSON_Delete(msg);
            continue;
        }

        const cJSON* in_tr = cJSON_GetObjectItemCaseSensitive(sc, "inputTranscription");
        if (cJSON_IsObject(in_tr)) {
            const cJSON* t = cJSON_GetObjectItemCaseSensitive(in_tr, "text");
            if (cJSON_IsString(t) && t->valuestring != nullptr && t->valuestring[0] != '\0') {
                int64_t now_tr_us = esp_timer_get_time();
                {
                    std::lock_guard<std::mutex> lk(transcript_mutex_);
                    if (pending_user_transcript_.empty()) {
                        silent_nudge_used_.store(false);
                    }
                    pending_user_transcript_ += t->valuestring;
                }
                last_input_tr_us_.store(now_tr_us);
                last_activity_us_.store(now_tr_us);
                user_turn_had_speech_.store(true);
            }
        }

        // Process modelTurn audio BEFORE outputTranscription on the same message only if needed,
        // or tag emotions at current ring write cursor BEFORE pushing new audio in the same packet
        // so an opening emoji triggers on sample 0 of that clause's audio!
        const cJSON* out_tr = cJSON_GetObjectItemCaseSensitive(sc, "outputTranscription");
        if (cJSON_IsObject(out_tr) && !drop_turn_.load()) {
            const cJSON* t = cJSON_GetObjectItemCaseSensitive(out_tr, "text");
            if (cJSON_IsString(t) && t->valuestring != nullptr) {
                std::string chunk(t->valuestring);
                {
                    std::lock_guard<std::mutex> lk(transcript_mutex_);
                    pending_bot_transcript_ += chunk;
                }
                const char* emo = robi::MatchLeadingOrInlineEmoji(chunk);
                if (emo != nullptr) {
                    clause_had_emoji = true;
                    if (last_emo != emo) {
                        last_emo = emo;
                        jitter_ring_.QueueEmotionAtWriteCursor(emo);
                    }
                }
                clause_buf += chunk;
                if (chunk.find('.') != std::string::npos || chunk.find('!') != std::string::npos ||
                    chunk.find('?') != std::string::npos || chunk.find('\n') != std::string::npos) {
                    if (!clause_had_emoji) {
                        const char* inf = robi::InferHebrewClauseEmotion(clause_buf);
                        if (inf != nullptr && last_emo != inf) {
                            last_emo = inf;
                            jitter_ring_.QueueEmotionAtWriteCursor(inf);
                        }
                    }
                    clause_buf.clear();
                    clause_had_emoji = false;
                }
            }
        }

        const cJSON* model_turn = cJSON_GetObjectItemCaseSensitive(sc, "modelTurn");
        if (cJSON_IsObject(model_turn) && !drop_turn_.load()) {
            const cJSON* parts = cJSON_GetObjectItemCaseSensitive(model_turn, "parts");
            if (cJSON_IsArray(parts)) {
                const cJSON* part = nullptr;
                cJSON_ArrayForEach(part, parts) {
                    const cJSON* inline_data = cJSON_GetObjectItemCaseSensitive(part, "inlineData");
                    if (!cJSON_IsObject(inline_data)) continue;
                    const cJSON* b64_item = cJSON_GetObjectItemCaseSensitive(inline_data, "data");
                    if (!cJSON_IsString(b64_item) || b64_item->valuestring == nullptr) continue;

                    size_t b64_len = std::strlen(b64_item->valuestring);
                    if (b64_len == 0) continue;

                    size_t max_decoded = (b64_len * 3) / 4 + 4;
                    if (pcm_bytes.size() < max_decoded) {
                        pcm_bytes.resize(max_decoded);
                    }
                    size_t decoded_len = 0;
                    if (mbedtls_base64_decode(
                            pcm_bytes.data(), pcm_bytes.size(), &decoded_len,
                            reinterpret_cast<const unsigned char*>(b64_item->valuestring),
                            b64_len) == 0 &&
                        decoded_len >= 2) {
                        int64_t now_rx_us = esp_timer_get_time();
                        last_activity_us_.store(now_rx_us);
                        last_rx_audio_us_.store(now_rx_us);
                        bool first_rx_chunk = !receiving_model_audio_.exchange(true);
                        streaming_speech_.store(false);
                        local_speech_ended_us_.store(0);
                        last_input_tr_us_.store(0);
                        backstop_stream_end_sent_.store(false);
                        thinking_face_shown_.store(false);
                        if (first_rx_chunk) {
                            std::lock_guard<std::mutex> ulk(uplink_mutex_);
                            pre_roll_.clear();
                            tx_pcm_batch_.clear();
                            speech_tracker_.ResetTurn();
                        }
                        tool_hold_until_us_.store(0);
                        tool_sent_at_us_.store(0);
                        user_turn_had_speech_.store(false);
                        turn_complete_.store(false);
                        size_t rx_samples = decoded_len / sizeof(int16_t);
                        turn_downlink_samples_.fetch_add(static_cast<uint32_t>(rx_samples));
                        jitter_ring_.PushSamples(reinterpret_cast<const int16_t*>(pcm_bytes.data()),
                                                 rx_samples, stopping_, drop_turn_);
                    }
                }
            }
        }

        if (cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(sc, "turnComplete"))) {
            clause_buf.clear();
            clause_had_emoji = false;
            last_emo.clear();

            int64_t t_sent = tool_sent_at_us_.load();
            if (tool_hold_until_us_.load() > 0 && t_sent > 0 &&
                (esp_timer_get_time() - t_sent) > 30000LL) {
                tool_hold_until_us_.store(0);
            }

            std::string peek_user_tr;
            {
                std::lock_guard<std::mutex> lk(transcript_mutex_);
                peek_user_tr = robi::CleanTranscriptText(pending_user_transcript_);
            }

            if (drop_turn_.exchange(false)) {
                jitter_ring_.Clear();
                dac_played_samples_.store(0, std::memory_order_relaxed);
                receiving_model_audio_.store(false);
                user_turn_had_speech_.store(false);
                local_speech_ended_us_.store(0);
                backstop_stream_end_sent_.store(false);
                thinking_face_shown_.store(false);
                turn_complete_.store(false);
                FlushPendingTranscripts();
            } else if (user_turn_had_speech_.exchange(false) &&
                       turn_downlink_samples_.load() == 0 &&
                       jitter_ring_.Available() == 0 &&
                       !speaking_active_.load() &&
                       tool_hold_until_us_.load() == 0 &&
                       robi::HasMeaningfulSpeechText(peek_user_tr) &&
                       !silent_nudge_used_.exchange(true)) {
                FlushPendingTranscripts();
                ESP_LOGW(TAG, "Silent turnComplete after user said '%s' — nudging spoken reply",
                         peek_user_tr.c_str());
                EnqueueSilentTurnNudge(peek_user_tr);
            } else {
                // Defer FlushPendingTranscripts() to PlaybackFeederLoop after hardware I2S drains
                // so nvs_commit() never freezes SPI flash cache mid-sentence!
                turn_complete_.store(true);
                jitter_ring_.NotifyAll();
            }
        }

        cJSON_Delete(msg);
    }
}

void GeminiLiveProtocol::PlaybackFeederLoop() {
    bool speaking_active = false;
    bool rebuffer_needed = false;
    bool rssi_sampled_for_turn = false;
    size_t prebuf_target = kPreBufferStrongSamples;
    size_t rebuf_target = kRebufferStrongSamples;
    uint32_t active_gen = 0;

    auto flush_due_emotions = [this](bool flush_all) {
        std::string due_emo;
        std::string latest_emo;
        uint64_t played = dac_played_samples_.load(std::memory_order_relaxed);
        while (jitter_ring_.PopDueEmotionAt(played, flush_all, due_emo)) {
            if (!due_emo.empty()) {
                latest_emo = std::move(due_emo);
            }
        }
        if (!latest_emo.empty()) {
            EmitEmotion(latest_emo);
        }
    };

    while (!stopping_.load()) {
        size_t min_needed = speaking_active
                                ? (rebuffer_needed ? rebuf_target : kPlaybackFrameSamples)
                                : prebuf_target;
        jitter_ring_.WaitFor(std::chrono::milliseconds(30),
                             [this, min_needed, speaking_active](size_t ring_count) {
                                 if (stopping_.load() || !ws_connected_.load()) return true;
                                 if (drop_turn_.load()) return true;
                                 if (turn_complete_.load() && (speaking_active || ring_count > 0)) return true;
                                 if (ring_count > 0 &&
                                     (esp_timer_get_time() - last_rx_audio_us_.load()) > 1500000LL) {
                                     return true;
                                 }
                                 return ring_count >= min_needed;
                             });

        if (stopping_.load() || !ws_connected_.load()) break;

        if (drop_turn_.exchange(false)) {
            receiving_model_audio_.store(false);
            ClearLiveVoiceLevel();
            if (speaking_active) {
                EmitEmotion("v:0");
                EmitTtsState("stop");
                speaking_active = false;
                speaking_active_.store(false);
            }
            rebuffer_needed = false;
            rssi_sampled_for_turn = false;
            continue;
        }

        size_t avail = jitter_ring_.Available();
        int64_t idle_rx_us = esp_timer_get_time() - last_rx_audio_us_.load();
        if (!speaking_active) {
            if (avail == 0) {
                rssi_sampled_for_turn = false;
            } else if (!rssi_sampled_for_turn) {
                // Sample WiFi RSSI ONCE per turn (never 40x/sec inside the audio hot loop!)
                rssi_sampled_for_turn = true;
                int rssi = WifiManager::GetInstance().GetRssi();
                bool weak_wifi = (rssi != 0 && rssi < -76);
                prebuf_target = weak_wifi ? kPreBufferWeakSamples : kPreBufferStrongSamples;
                rebuf_target = weak_wifi ? kRebufferWeakSamples : kRebufferStrongSamples;
            }

            if (avail >= prebuf_target ||
                ((turn_complete_.load() || idle_rx_us > 1500000LL) && avail > 0)) {
                speaking_active = true;
                speaking_active_.store(true);
                rebuffer_needed = false;
                active_gen = turn_gen_.load();
                awaiting_response_.store(false);
                awaiting_nudges_.store(0);
                local_speech_ended_us_.store(0);
                backstop_stream_end_sent_.store(false);
                thinking_face_shown_.store(false);
                {
                    std::lock_guard<std::mutex> clk(client_turn_mutex_);
                    last_client_turn_text_.clear();
                }

                if (Application::GetInstance().GetDeviceState() == kDeviceStateSpeaking) {
                    speaking_audio_ready_.store(true);
                } else {
                    speaking_audio_ready_.store(false);
                    EmitTtsState("start");
                    // Deterministic race-free wait until HandleStateChangedEvent finishes ResetDecoder()
                    for (int wait_spk = 0; wait_spk < 45; ++wait_spk) {
                        if (stopping_.load() || active_gen != turn_gen_.load() ||
                            drop_turn_.load() || speaking_audio_ready_.load(std::memory_order_acquire)) {
                            break;
                        }
                        jitter_ring_.WaitFor(std::chrono::milliseconds(10), [this, active_gen](size_t) {
                            return stopping_.load() || active_gen != turn_gen_.load() ||
                                   drop_turn_.load() ||
                                   speaking_audio_ready_.load(std::memory_order_acquire);
                        });
                    }
                }
                // Align DAC sample cursor to exact ring read offset right after ResetDecoder()
                // so multi-turn emotion timestamps stay sample-accurate across turns 1..N.
                dac_played_samples_.store(jitter_ring_.popped_samples(), std::memory_order_relaxed);
            } else {
                int64_t now_chk_us = esp_timer_get_time();
                int64_t th_until = tool_hold_until_us_.load();
                bool hold_expired = (th_until > 0 && now_chk_us >= th_until);
                if (hold_expired) {
                    tool_hold_until_us_.store(0);
                }
                if (avail == 0 && now_chk_us >= tool_hold_until_us_.load() && turn_complete_.load()) {
                    turn_complete_.store(false);
                    receiving_model_audio_.store(false);
                    awaiting_response_.store(false);
                    awaiting_nudges_.store(0);
                    local_speech_ended_us_.store(0);
                    backstop_stream_end_sent_.store(false);
                    thinking_face_shown_.store(false);
                    FlushPendingTranscripts();
                    if (Application::GetInstance().GetDeviceState() == kDeviceStateListening) {
                        EmitEmotion("listening");
                    }
                }
                continue;
            }
        }

        if (active_gen != turn_gen_.load() || drop_turn_.exchange(false)) {
            receiving_model_audio_.store(false);
            ClearLiveVoiceLevel();
            EmitEmotion("v:0");
            EmitTtsState("stop");
            speaking_active = false;
            speaking_active_.store(false);
            rebuffer_needed = false;
            rssi_sampled_for_turn = false;
            continue;
        }

        // Emit any facial emotion whose exact 24kHz audio sample has now reached the ES8311 DAC
        flush_due_emotions(false);

        avail = jitter_ring_.Available();
        idle_rx_us = esp_timer_get_time() - last_rx_audio_us_.load();
        size_t pop_threshold = rebuffer_needed ? rebuf_target : kPlaybackFrameSamples;
        if (avail >= pop_threshold ||
            ((turn_complete_.load() || idle_rx_us > 1500000LL) && avail > 0)) {
            rebuffer_needed = false;
            size_t to_pop = std::min(kPlaybackFrameSamples, avail);
            std::vector<int16_t> pcm_frame(to_pop);
            size_t got = jitter_ring_.PopSamples(pcm_frame.data(), to_pop);
            jitter_ring_.NotifyOne();

            if (got > 0) {
                if (got < pcm_frame.size()) {
                    pcm_frame.resize(got);
                }
                audio_frames_played_.fetch_add(1);

                // Direct hardware-clocked playback push (bypasses OpusCodecTask & manual vTaskDelay!):
                // AudioService holds up to 14 * 50ms = 700ms (+80ms I2S DMA) of smooth audio cushion;
                // PushRawPcmForPlayback blocks on audio_queue_cv_ only when the 700ms cushion is full!
                auto& as = Application::GetInstance().GetAudioService();
                while (!stopping_.load() && active_gen == turn_gen_.load() && !drop_turn_.load()) {
                    if (Application::GetInstance().GetDeviceState() != kDeviceStateSpeaking) {
                        break;
                    }
                    if (as.PushRawPcmForPlayback(std::move(pcm_frame), 40)) {
                        break;
                    }
                    flush_due_emotions(false);
                }
            }
            continue;
        }

        // Ring has fewer than kPlaybackFrameSamples (or 0 when drained)
        if (!turn_complete_.load()) {
            auto& as = Application::GetInstance().GetAudioService();
            if (as.IsPlaybackIdle()) {
                if (esp_timer_get_time() < tool_hold_until_us_.load()) {
                    rebuffer_needed = true;
                    continue;
                }
                if (avail == 0 && idle_rx_us > 1500000LL) {
                    ESP_LOGW(TAG, "Synthesizing turnComplete after 1.5s audio stream idle");
                    turn_complete_.store(true);
                } else {
                    rebuffer_needed = true;
                    continue;
                }
            } else {
                continue;
            }
        }

        // Turn is complete and ring is completely drained; wait for 780ms I2S DMA queue to finish playing
        auto& as = Application::GetInstance().GetAudioService();
        int wait_loops = 0;
        bool more_audio_arrived = false;
        while (!stopping_.load() && active_gen == turn_gen_.load() &&
               !as.IsPlaybackIdle() && wait_loops < 150) {
            flush_due_emotions(false);
            if (jitter_ring_.Available() > 0 || esp_timer_get_time() < tool_hold_until_us_.load()) {
                more_audio_arrived = true;
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(20));
            ++wait_loops;
        }
        if (more_audio_arrived) {
            turn_complete_.store(false);
            continue;
        }

        flush_due_emotions(true);
        turn_complete_.store(false);
        receiving_model_audio_.store(false);
        speaking_active = false;
        speaking_active_.store(false);
        speaking_audio_ready_.store(false);
        rebuffer_needed = false;
        rssi_sampled_for_turn = false;
        ClearLiveVoiceLevel();

        if (!stopping_.load() && active_gen == turn_gen_.load()) {
            turns_completed_.fetch_add(1);
            uint32_t up_bytes = turn_uplink_pcm_bytes_.exchange(0);
            uint32_t down_samples = turn_downlink_samples_.exchange(0);
            uint32_t srv_tok = turn_server_tokens_.exchange(0);
            uint32_t up_sec = (up_bytes + 16000) / 32000;
            uint32_t down_sec = (down_samples + 12000) / 24000;
            uint32_t audio_sec_delta = std::max<uint32_t>(1, up_sec + down_sec);
            if (srv_tok == 0) {
                srv_tok = audio_sec_delta * 35 + 140;
            }
            awaiting_response_.store(false);
            awaiting_nudges_.store(0);
            int64_t end_us = esp_timer_get_time();
            post_playback_guard_until_us_.store(end_us + kPostPlaybackGuardUs);
            EmitEmotion("v:0");
            last_activity_us_.store(end_us);
            EmitTtsState("stop");

            // Persist dialogue & usage AFTER speech stops & tts=stop is posted (never mid-speech!)
            FlushPendingTranscripts();
            RobiConfig::GetInstance().RecordModelTurn(GetActiveModel(), audio_sec_delta, srv_tok);

            if (close_after_turn_.exchange(false)) {
                vTaskDelay(pdMS_TO_TICKS(220));
                Application::GetInstance().Schedule([this]() {
                    if (IsAudioChannelOpened()) {
                        CloseAudioChannel(false);
                    }
                });
            }
        }
    }
}

void GeminiLiveProtocol::HandleToolCalls(const cJSON* tool_call) {
    const cJSON* fcalls = cJSON_GetObjectItemCaseSensitive(tool_call, "functionCalls");
    if (!cJSON_IsArray(fcalls)) return;

    cJSON* root = cJSON_CreateObject();
    cJSON* tr = cJSON_CreateObject();
    cJSON* f_resps = cJSON_CreateArray();
    bool expect_continuation = false;

    const cJSON* fc = nullptr;
    cJSON_ArrayForEach(fc, fcalls) {
        const cJSON* id_it = cJSON_GetObjectItemCaseSensitive(fc, "id");
        const cJSON* name_it = cJSON_GetObjectItemCaseSensitive(fc, "name");
        const cJSON* args = cJSON_GetObjectItemCaseSensitive(fc, "args");
        if (!cJSON_IsString(name_it) || name_it->valuestring == nullptr) continue;

        std::string fc_id = (cJSON_IsString(id_it) && id_it->valuestring) ? id_it->valuestring : "";
        std::string name = name_it->valuestring;
        ESP_LOGI(TAG, "Gemini tool call: %s", name.c_str());

        cJSON* res_obj = cJSON_CreateObject();
        if (name == "handle_exit_intent") {
            close_after_turn_.store(true);
            cJSON_AddStringToObject(res_obj, "result", "session_will_close_after_turn");
        } else if (name == "save_memory") {
            bool already_spoke = speaking_active_.load() || receiving_model_audio_.load() ||
                                 turn_downlink_samples_.load() > 0;
            if (!already_spoke) {
                expect_continuation = true;
            }
            const cJSON* n = args ? cJSON_GetObjectItemCaseSensitive(args, "note") : nullptr;
            if (cJSON_IsString(n) && n->valuestring != nullptr) {
                RobiConfig::GetInstance().AddMemoryNote(n->valuestring);
                cJSON_AddStringToObject(res_obj, "result",
                                        already_spoke ? "saved_silently_turn_already_spoken" : "saved");
            } else {
                cJSON_AddStringToObject(res_obj, "result", "ignored");
            }
        } else if (name == "start_trivia_game") {
            expect_continuation = true;
            robi::VoiceTriviaStartCmd cmd;
            const cJSON* top = args ? cJSON_GetObjectItemCaseSensitive(args, "topic") : nullptr;
            if (cJSON_IsString(top) && top->valuestring != nullptr) {
                cmd.topic = top->valuestring;
            }
            const cJSON* h2h = args ? cJSON_GetObjectItemCaseSensitive(args, "head_to_head") : nullptr;
            if (cJSON_IsBool(h2h)) {
                cmd.head_to_head = cJSON_IsTrue(h2h);
            }
            const cJSON* qs = args ? cJSON_GetObjectItemCaseSensitive(args, "questions") : nullptr;
            if (cJSON_IsArray(qs)) {
                const cJSON* qit = nullptr;
                cJSON_ArrayForEach(qit, qs) {
                    if (cmd.questions.size() >= 10) break;
                    if (!cJSON_IsObject(qit)) continue;
                    robi::TriviaQuestionItem item;
                    const cJSON* qstr = cJSON_GetObjectItemCaseSensitive(qit, "question");
                    if (cJSON_IsString(qstr) && qstr->valuestring != nullptr) {
                        item.question = robi::Utf8SafeTruncate(qstr->valuestring, 115);
                    }
                    const cJSON* oarr = cJSON_GetObjectItemCaseSensitive(qit, "options");
                    if (cJSON_IsArray(oarr)) {
                        const cJSON* o = nullptr;
                        cJSON_ArrayForEach(o, oarr) {
                            if (item.options.size() >= 4) break;
                            if (cJSON_IsString(o) && o->valuestring != nullptr && o->valuestring[0] != '\0') {
                                item.options.push_back(robi::Utf8SafeTruncate(o->valuestring, 36));
                            }
                        }
                    }
                    const cJSON* ci = cJSON_GetObjectItemCaseSensitive(qit, "correct_index");
                    if (cJSON_IsNumber(ci)) {
                        item.correct_index = ci->valueint;
                    }
                    if (!item.question.empty() && item.options.size() >= 2) {
                        cmd.questions.push_back(std::move(item));
                    }
                }
            }
            std::string first_q = (cmd.questions.size() >= 4) ? cmd.questions[0].question : "";
            robi::RobiGameHub::GetInstance().SetMicMutedForScreenGame(true);
            robi::RobiGameHub::GetInstance().QueueVoiceTriviaStart(std::move(cmd));
            if (!first_q.empty()) {
                std::string instr =
                    "Trivia card #1/8 is now live on Robi's screen! Enthusiastically read ONLY Question #1 aloud in ONE short sentence without revealing the answer: " +
                    first_q;
                cJSON_AddStringToObject(res_obj, "result", instr.c_str());
            } else {
                cJSON_AddStringToObject(res_obj, "result",
                                        "trivia_deck_loading_give_a_1_sentence_cheerful_kickoff");
            }
        } else if (name == "start_heads_up_round") {
            if (!speaking_active_.load() && turn_downlink_samples_.load() == 0) {
                expect_continuation = true;
            }
            close_after_turn_.store(true);
            std::string topic;
            const cJSON* top = args ? cJSON_GetObjectItemCaseSensitive(args, "topic") : nullptr;
            if (cJSON_IsString(top) && top->valuestring != nullptr) {
                topic = top->valuestring;
            }
            std::vector<std::string> words;
            const cJSON* w_arr = args ? cJSON_GetObjectItemCaseSensitive(args, "words") : nullptr;
            if (cJSON_IsArray(w_arr)) {
                const cJSON* w = nullptr;
                cJSON_ArrayForEach(w, w_arr) {
                    if (words.size() >= 25) break;
                    if (cJSON_IsString(w) && w->valuestring != nullptr && w->valuestring[0] != '\0') {
                        words.emplace_back(w->valuestring);
                    }
                }
            }
            robi::RobiGameHub::GetInstance().QueueCustomHeadsUp(topic, words);
            cJSON_AddStringToObject(res_obj, "result",
                                    "round_queued_say_one_short_kickoff_sentence_now");
        } else if (name == "move_robot") {
            const bool already_spoke = speaking_active_.load() || receiving_model_audio_.load() ||
                                       turn_downlink_samples_.load() > 0;
            if (!already_spoke) {
                expect_continuation = true;
            }
            const cJSON* dir_it = args ? cJSON_GetObjectItemCaseSensitive(args, "direction") : nullptr;
            const cJSON* dur_it = args ? cJSON_GetObjectItemCaseSensitive(args, "duration_ms") : nullptr;
            const cJSON* spd_it = args ? cJSON_GetObjectItemCaseSensitive(args, "speed_pct") : nullptr;
            std::string dir_str =
                (cJSON_IsString(dir_it) && dir_it->valuestring) ? dir_it->valuestring : "forward";
            int dur_ms = cJSON_IsNumber(dur_it) ? dur_it->valueint : 700;
            int spd_pct = cJSON_IsNumber(spd_it) ? spd_it->valueint : 0;

            auto& motion = robi::RobiMotionService::GetInstance();
            const auto d = robi::ParseDriveDirName(dir_str);
            bool ok = (d == robi::MotionDriveDir::kForward || d == robi::MotionDriveDir::kBackward) &&
                      motion.Drive(d, dur_ms, spd_pct);
            auto st = motion.GetStatus();
            if (!ok && st.cliff_triggered) {
                EmitEmotion("surprised");
                cJSON_AddStringToObject(res_obj, "result", "blocked_by_cliff_edge_sensor");
            } else if (ok) {
                EmitEmotion("happy");
                cJSON_AddStringToObject(res_obj, "result", "driving");
            } else {
                cJSON_AddStringToObject(res_obj, "result", "motion_unavailable_or_invalid");
            }
            cJSON_AddBoolToObject(res_obj, "cliff_triggered", st.cliff_triggered);
            cJSON_AddStringToObject(res_obj, "last_stop_reason", st.last_stop_reason.c_str());
        } else if (name == "turn_robot") {
            const bool already_spoke = speaking_active_.load() || receiving_model_audio_.load() ||
                                       turn_downlink_samples_.load() > 0;
            if (!already_spoke) {
                expect_continuation = true;
            }
            const cJSON* dir_it = args ? cJSON_GetObjectItemCaseSensitive(args, "direction") : nullptr;
            const cJSON* deg_it = args ? cJSON_GetObjectItemCaseSensitive(args, "degrees") : nullptr;
            const cJSON* spd_it = args ? cJSON_GetObjectItemCaseSensitive(args, "speed_pct") : nullptr;
            std::string dir_str =
                (cJSON_IsString(dir_it) && dir_it->valuestring) ? dir_it->valuestring : "right";
            int deg = cJSON_IsNumber(deg_it) ? deg_it->valueint : 90;
            int spd_pct = cJSON_IsNumber(spd_it) ? spd_it->valueint : 0;

            auto& motion = robi::RobiMotionService::GetInstance();
            const bool turn_right = (dir_str != "left" && dir_str != "turn_left");
            bool ok = motion.Turn(turn_right, deg, spd_pct);
            auto st = motion.GetStatus();
            if (ok) {
                EmitEmotion("cool");
                cJSON_AddStringToObject(res_obj, "result", "turning");
            } else {
                cJSON_AddStringToObject(res_obj, "result", "motion_unavailable");
            }
            cJSON_AddBoolToObject(res_obj, "cliff_triggered", st.cliff_triggered);
            cJSON_AddStringToObject(res_obj, "last_stop_reason", st.last_stop_reason.c_str());
        } else if (name == "perform_emote") {
            const bool already_spoke = speaking_active_.load() || receiving_model_audio_.load() ||
                                       turn_downlink_samples_.load() > 0;
            if (!already_spoke) {
                expect_continuation = true;
            }
            const cJSON* g_it = args ? cJSON_GetObjectItemCaseSensitive(args, "gesture") : nullptr;
            std::string g_str =
                (cJSON_IsString(g_it) && g_it->valuestring) ? g_it->valuestring : "wave";
            const auto em = robi::ParseEmoteName(g_str);
            auto& motion = robi::RobiMotionService::GetInstance();
            bool ok = motion.Emote(em);
            auto st = motion.GetStatus();
            if (ok) {
                EmitEmotion((em == robi::MotionEmote::kShrug) ? "confused" : "happy");
                cJSON_AddStringToObject(res_obj, "result", "performing_emote");
            } else {
                cJSON_AddStringToObject(res_obj, "result", "emote_unavailable");
            }
            cJSON_AddBoolToObject(res_obj, "cliff_triggered", st.cliff_triggered);
            cJSON_AddStringToObject(res_obj, "last_stop_reason", st.last_stop_reason.c_str());
        } else if (name == "stop_robot") {
            const bool already_spoke = speaking_active_.load() || receiving_model_audio_.load() ||
                                       turn_downlink_samples_.load() > 0;
            if (!already_spoke) {
                expect_continuation = true;
            }
            auto& motion = robi::RobiMotionService::GetInstance();
            motion.Stop("user_stop");
            auto st = motion.GetStatus();
            cJSON_AddStringToObject(res_obj, "result", "stopped");
            cJSON_AddBoolToObject(res_obj, "cliff_triggered", st.cliff_triggered);
            cJSON_AddStringToObject(res_obj, "last_stop_reason", st.last_stop_reason.c_str());
        } else {
            expect_continuation = true;
            if (name == "set_volume") {
                int vol = 70;
                const cJSON* v = args ? cJSON_GetObjectItemCaseSensitive(args, "volume") : nullptr;
                if (cJSON_IsNumber(v)) vol = std::clamp(v->valueint, 0, 100);
                Application::GetInstance().Schedule([vol]() {
                    if (auto* codec = Board::GetInstance().GetAudioCodec()) {
                        codec->SetOutputVolume(vol);
                    }
                });
                cJSON_AddNumberToObject(res_obj, "volume", vol);
                cJSON_AddStringToObject(res_obj, "result", "ok");
            } else if (name == "set_brightness") {
                int bri = 80;
                const cJSON* b = args ? cJSON_GetObjectItemCaseSensitive(args, "brightness") : nullptr;
                if (cJSON_IsNumber(b)) bri = std::clamp(b->valueint, 10, 100);
                Application::GetInstance().Schedule([bri]() {
                    if (auto* bl = Board::GetInstance().GetBacklight()) {
                        bl->SetBrightness(static_cast<uint8_t>(bri), true);
                    }
                });
                cJSON_AddNumberToObject(res_obj, "brightness", bri);
                cJSON_AddStringToObject(res_obj, "result", "ok");
            } else if (name == "get_device_status") {
                std::string st = Board::GetInstance().GetDeviceStatusJson();
                cJSON_AddStringToObject(res_obj, "status", st.c_str());
            } else if (name == "web_search") {
                EmitEmotion("thinking");
                const cJSON* q_it = args ? cJSON_GetObjectItemCaseSensitive(args, "query") : nullptr;
                std::string query = (cJSON_IsString(q_it) && q_it->valuestring != nullptr)
                                        ? robi::Utf8SafeTruncate(q_it->valuestring, 180)
                                        : "";
                std::string answer;
                auto cfg = RobiConfig::GetInstance().Get();
                if (!query.empty() && !cfg.gemini_key.empty() && IsWifiOnlineWithIp()) {
                    cJSON* s_root = cJSON_CreateObject();
                    cJSON* contents = cJSON_CreateArray();
                    cJSON* c0 = cJSON_CreateObject();
                    cJSON* parts = cJSON_CreateArray();
                    cJSON* p0 = cJSON_CreateObject();
                    std::string full_q =
                        (cfg.language == "en-US")
                            ? (query + " (Give a concise, factual, up-to-date summary in 2-3 sentences.)")
                            : (query + " (תן סיכום עובדתי עדכני, מדויק וקצר בעברית ב-2 עד 3 משפטים.)");
                    cJSON_AddStringToObject(p0, "text", full_q.c_str());
                    cJSON_AddItemToArray(parts, p0);
                    cJSON_AddItemToObject(c0, "parts", parts);
                    cJSON_AddItemToArray(contents, c0);
                    cJSON_AddItemToObject(s_root, "contents", contents);

                    cJSON* s_tools = cJSON_CreateArray();
                    cJSON* gs = cJSON_CreateObject();
                    cJSON_AddItemToObject(gs, "google_search", cJSON_CreateObject());
                    cJSON_AddItemToArray(s_tools, gs);
                    cJSON_AddItemToObject(s_root, "tools", s_tools);

                    cJSON* gcfg = cJSON_CreateObject();
                    cJSON_AddNumberToObject(gcfg, "maxOutputTokens", 320);
                    cJSON_AddNumberToObject(gcfg, "temperature", 0.1);
                    cJSON_AddItemToObject(s_root, "generationConfig", gcfg);

                    char* req_str = cJSON_PrintUnformatted(s_root);
                    std::string req_body = req_str ? req_str : "{}";
                    if (req_str) cJSON_free(req_str);
                    cJSON_Delete(s_root);

                    CallGeminiFastRestGenerate(cfg.gemini_key, req_body, "web_search", answer);
                }
                answer = robi::Utf8SafeTruncate(answer, 900);
                if (!answer.empty()) {
                    cJSON_AddStringToObject(res_obj, "search_results", answer.c_str());
                } else {
                    cJSON_AddStringToObject(res_obj, "search_results",
                                            "Live search unavailable right now; answer briefly from general knowledge.");
                }
            } else {
                cJSON_AddStringToObject(res_obj, "result", "unknown_tool");
            }
        }

        cJSON* item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "id", fc_id.c_str());
        cJSON_AddStringToObject(item, "name", name.c_str());
        cJSON_AddItemToObject(item, "response", res_obj);
        cJSON_AddItemToArray(f_resps, item);
    }

    if (expect_continuation) {
        int64_t now_us = esp_timer_get_time();
        tool_sent_at_us_.store(now_us);
        // Hold up to 2.8s for post-tool spoken continuation (released early on first audio or post-tool turnComplete)
        tool_hold_until_us_.store(now_us + 2800000LL);
        awaiting_response_.store(true);
        awaiting_since_us_.store(now_us);
        awaiting_nudges_.store(0);
        turn_complete_.store(false);
    }

    cJSON_AddItemToObject(tr, "functionResponses", f_resps);
    cJSON_AddItemToObject(root, "toolResponse", tr);
    char* printed = cJSON_PrintUnformatted(root);
    if (printed != nullptr) {
        EnqueueTxJson(std::string(printed));
        cJSON_free(printed);
    }
    cJSON_Delete(root);
}

void GeminiLiveProtocol::RequestAsyncAiTriviaDeck(uint32_t req_id, const std::string& topic_desc,
                                                  bool head_to_head, bool english) {
    struct AsyncDeckReq {
        uint32_t req_id;
        std::string topic_desc;
        bool head_to_head;
        bool english;
    };
    auto* ctx = new AsyncDeckReq{req_id, topic_desc, head_to_head, english};
    if (xTaskCreate(
            [](void* arg) {
                std::unique_ptr<AsyncDeckReq> req(static_cast<AsyncDeckReq*>(arg));
                std::vector<robi::TriviaQuestionItem> parsed_items;

                auto cfg = RobiConfig::GetInstance().Get();
                if (!cfg.gemini_key.empty() && IsWifiOnlineWithIp()) {
                    std::string audience;
                    if (cfg.persona_mode != "assistant" && !cfg.kids.empty()) {
                        for (size_t i = 0; i < cfg.kids.size(); ++i) {
                            if (i > 0) audience += ", ";
                            audience += cfg.kids[i].name + " (age " + std::to_string(cfg.kids[i].age) + ")";
                        }
                    } else {
                        audience = req->english ? "smart family & adults" : "משפחה ומבוגרים";
                    }

                    const uint32_t rnd_num =
                        g_trivia_round_counter.fetch_add(1) +
                        static_cast<uint32_t>(esp_timer_get_time() & 0xFFFFu);
                    static const char* const kAnglesHe[] = {
                        "שיאי עולם מדהימים ועובדות מפתיעות",
                        "שאלות טריקיות ומפתיעות שלא שואלים בדרך כלל",
                        "סיפורים מרתקים, המצאות ותגליות",
                        "זיהוי לפי רמזים קצרים ומקוריים",
                        "השוואות מפתיעות (הכי גדול, הכי מהיר, הכי עתיק)",
                        "עובדות שכיף לספר לחברים בבית ספר",
                    };
                    static const char* const kAnglesEn[] = {
                        "amazing world records and surprising facts",
                        "clever less-common twists and fun surprises",
                        "cool inventions, discoveries, and records",
                        "short creative clue-based questions",
                        "surprising comparisons (fastest, oldest, biggest)",
                        "fun mind-blowing facts kids love sharing",
                    };
                    const char* angle = req->english
                                            ? kAnglesEn[rnd_num % (sizeof(kAnglesEn) / sizeof(kAnglesEn[0]))]
                                            : kAnglesHe[rnd_num % (sizeof(kAnglesHe) / sizeof(kAnglesHe[0]))];

                    auto recent_qs = robi::RobiGameHub::GetInstance().GetRecentTriviaQuestions(14);
                    std::string avoid_block;
                    if (!recent_qs.empty()) {
                        avoid_block = req->english ? "\nDO NOT repeat or paraphrase any of these recent questions: "
                                                   : "\nאל תחזור ואל תשאל שאלות דומות לאלו שכבר נשאלו לאחרונה: ";
                        for (size_t i = 0; i < recent_qs.size(); ++i) {
                            if (i > 0) avoid_block += " | ";
                            avoid_block += recent_qs[i];
                        }
                    }

                    std::string prompt;
                    if (req->english) {
                        prompt =
                            "Generate a JSON array of 8 fresh, creative, factually accurate multiple-choice trivia questions in English about: " +
                            req->topic_desc + ". Creative angle for Round #" + std::to_string(rnd_num) + ": " + angle +
                            ". Audience: " + audience +
                            ". Return ONLY a compact JSON array with this exact schema: "
                            "[{\"q\":\"Short question max 48 chars?\",\"o\":[\"Right answer\",\"Wrong 2\",\"Wrong 3\",\"Wrong 4\"],\"c\":0}]. "
                            "Rules: 4 short button options per question (1-3 words, max 18 chars each), c is the 0-based index of the 100% factually correct option." +
                            avoid_block;
                    } else {
                        prompt =
                            "צור מערך JSON קומפקטי של 8 שאלות טריוויה חדשות, מקוריות, מפתיעות ומדויקות בעברית תקנית בנושא: " +
                            req->topic_desc + ". זווית מיוחדת לסיבוב #" + std::to_string(rnd_num) + ": " + angle +
                            ". מותאם עבור: " + audience +
                            ". החזר אך ורק מערך JSON תקין במבנה: "
                            "[{\"q\":\"שאלה קצרה עד 46 תווים?\",\"o\":[\"תשובה נכונה\",\"מסיח 2\",\"מסיח 3\",\"מסיח 4\"],\"c\":0}]. "
                            "חוקים: בדיוק 4 אפשרויות קצרות בכל שאלה (1 עד 3 מילים, עד 18 תווים לכפתור), ודא עובדתית שהתשובה באינדקס c נכונה ב-100%, גוון והימנע משאלות בנאליות." +
                            avoid_block;
                    }

                    cJSON* jroot = cJSON_CreateObject();
                    cJSON* contents = cJSON_CreateArray();
                    cJSON* c0 = cJSON_CreateObject();
                    cJSON* parts = cJSON_CreateArray();
                    cJSON* p0 = cJSON_CreateObject();
                    cJSON_AddStringToObject(p0, "text", prompt.c_str());
                    cJSON_AddItemToArray(parts, p0);
                    cJSON_AddItemToObject(c0, "parts", parts);
                    cJSON_AddItemToArray(contents, c0);
                    cJSON_AddItemToObject(jroot, "contents", contents);

                    cJSON* gcfg = cJSON_CreateObject();
                    cJSON_AddStringToObject(gcfg, "responseMimeType", "application/json");
                    cJSON_AddNumberToObject(gcfg, "temperature", 0.95);
                    cJSON_AddNumberToObject(gcfg, "maxOutputTokens", 3072);
                    cJSON_AddItemToObject(jroot, "generationConfig", gcfg);

                    char* body_c = cJSON_PrintUnformatted(jroot);
                    std::string body = body_c ? body_c : "{}";
                    if (body_c) cJSON_free(body_c);
                    cJSON_Delete(jroot);

                    std::string json_txt;
                    if (CallGeminiFastRestGenerate(cfg.gemini_key, body, "AI trivia", json_txt)) {
                        size_t lb = json_txt.find('[');
                        size_t rb = json_txt.rfind(']');
                        if (lb != std::string::npos && rb != std::string::npos && rb > lb) {
                            std::string slice = json_txt.substr(lb, rb - lb + 1);
                            cJSON* arr = cJSON_ParseWithLength(slice.data(), slice.size());
                            if (cJSON_IsArray(arr)) {
                                const cJSON* it = nullptr;
                                cJSON_ArrayForEach(it, arr) {
                                    if (parsed_items.size() >= 8) break;
                                    if (!cJSON_IsObject(it)) continue;
                                    robi::TriviaQuestionItem qi;
                                    const cJSON* qf = cJSON_GetObjectItemCaseSensitive(it, "q");
                                    if (!qf) qf = cJSON_GetObjectItemCaseSensitive(it, "question");
                                    if (cJSON_IsString(qf) && qf->valuestring != nullptr) {
                                        qi.question = robi::Utf8SafeTruncate(qf->valuestring, 115);
                                    }
                                    const cJSON* of = cJSON_GetObjectItemCaseSensitive(it, "o");
                                    if (!of) of = cJSON_GetObjectItemCaseSensitive(it, "options");
                                    if (cJSON_IsArray(of)) {
                                        const cJSON* opt = nullptr;
                                        cJSON_ArrayForEach(opt, of) {
                                            if (qi.options.size() >= 4) break;
                                            if (cJSON_IsString(opt) && opt->valuestring != nullptr &&
                                                opt->valuestring[0] != '\0') {
                                                qi.options.push_back(robi::Utf8SafeTruncate(opt->valuestring, 36));
                                            }
                                        }
                                    }
                                    const cJSON* cf = cJSON_GetObjectItemCaseSensitive(it, "c");
                                    if (!cf) cf = cJSON_GetObjectItemCaseSensitive(it, "correct_index");
                                    if (cJSON_IsNumber(cf)) {
                                        qi.correct_index = cf->valueint;
                                    }
                                    bool dup = std::find(recent_qs.begin(), recent_qs.end(), qi.question) !=
                                               recent_qs.end();
                                    if (!dup) {
                                        for (const auto& existing : parsed_items) {
                                            if (existing.question == qi.question) {
                                                dup = true;
                                                break;
                                            }
                                        }
                                    }
                                    if (!dup && !qi.question.empty() && qi.options.size() >= 2) {
                                        parsed_items.push_back(std::move(qi));
                                    }
                                }
                            }
                            if (arr) cJSON_Delete(arr);
                        }
                    }
                }

                ESP_LOGI(TAG, "Async AI trivia deck ready (req=%lu, count=%u)",
                         static_cast<unsigned long>(req->req_id),
                         static_cast<unsigned>(parsed_items.size()));
                robi::RobiGameHub::GetInstance().DeliverAsyncTriviaDeck(req->req_id, std::move(parsed_items));
                vTaskDelete(nullptr);
            },
            "robi_triv_ai", 7168, ctx, 4, nullptr) != pdPASS) {
        delete ctx;
        robi::RobiGameHub::GetInstance().DeliverAsyncTriviaDeck(req_id, {});
    }
}
