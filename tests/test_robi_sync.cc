#include "../firmware/robi/robi_audio_sync.h"
#include "../firmware/robi/robi_face_math.h"
#include "../firmware/robi/robi_games.h"
#include "../firmware/robi/robi_imu.h"
#include "../firmware/robi/robi_mdns.h"
#include "../firmware/robi/robi_motion.h"
#include "../firmware/robi/robi_sfx.h"
#include "../firmware/robi/robi_utf8.h"

#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace {

bool IsStrictlyValidUtf8(std::string_view s) {
    size_t pos = 0;
    while (pos < s.size()) {
        size_t n = robi::Utf8ValidCodepointLen(s, pos);
        if (n == 0) return false;
        pos += n;
    }
    return true;
}

void TestUtf8SafeTruncateAndSanitize() {
    const std::string sample = "😄 שלום רובי! בוא נשחק חידון חלל ודינוזאורים 🚀🌟 עם נועה בת 8!";
    assert(IsStrictlyValidUtf8(sample));

    // Truncate at EVERY possible byte boundary 0..sample.size()+5 and verify strict RFC 3629 UTF-8
    for (size_t max_b = 0; max_b <= sample.size() + 5; ++max_b) {
        std::string cut = robi::Utf8SafeTruncate(sample, max_b);
        assert(cut.size() <= max_b);
        assert(IsStrictlyValidUtf8(cut));
    }

    // Corrupt string with dangling Hebrew lead byte 0xD7 at end (exact bug from substr(0, 240))
    std::string broken = "תשובה בעברית";
    broken.push_back(static_cast<char>(0xD7));
    assert(!IsStrictlyValidUtf8(broken));
    std::string healed = robi::Utf8Sanitize(broken);
    assert(healed == "תשובה בעברית");
    assert(IsStrictlyValidUtf8(healed));

    // Reject overlong 2-byte (0xC0 0xAF) and UTF-16 surrogate (0xED 0xA0 0x80)
    std::string malicious = {'A', static_cast<char>(0xC0), static_cast<char>(0xAF),
                             static_cast<char>(0xED), static_cast<char>(0xA0), static_cast<char>(0x80), 'B'};
    assert(robi::Utf8Sanitize(malicious) == "AB");
}

void TestDcRemovalAndVoiceLevel() {
    constexpr size_t kN = 512;
    std::vector<int16_t> pcm(kN);
    for (size_t i = 0; i < kN; ++i) {
        double s = 1200.0 * std::sin(2.0 * 3.141592653589793 * static_cast<double>(i) / 32.0);
        pcm[i] = static_cast<int16_t>(285 + static_cast<int>(std::lround(s)));  // ES7210 +285 DC offset
    }

    float rms = robi::RemoveDcAndComputeRms(pcm.data(), pcm.size());
    // Theoretical RMS of 1200 amplitude sine is 1200 / sqrt(2) ~= 848.5
    assert(rms > 835.0f && rms < 862.0f);

    int64_t post_sum = 0;
    for (int16_t v : pcm) post_sum += v;
    assert(std::abs(post_sum) < static_cast<int64_t>(kN));  // Zero-mean within +/-1 LSB

    std::vector<int16_t> quiet(512, 30);
    assert(robi::ComputeVoiceLevel0To100(quiet.data(), quiet.size()) == 0);
    int mid_lvl = robi::ComputeVoiceLevel0To100(pcm.data(), pcm.size());
    assert(mid_lvl > 15 && mid_lvl < 80);

    std::vector<int16_t> loud(512, 6000);
    assert(robi::ComputeVoiceLevel0To100(loud.data(), loud.size()) == 100);
}

void TestSampleSyncedEmotionRing() {
    std::vector<int16_t> backing(32768, 0);
    robi::SampleSyncedJitterRing ring;
    ring.AttachBuffer(backing.data(), backing.size());

    std::atomic<bool> stopping{false};
    std::atomic<bool> drop_turn{false};
    std::vector<int16_t> chunk(6000, 42);

    // Clause 1 at sample 0: "happy"
    ring.QueueEmotionAtWriteCursor("happy");
    ring.PushSamples(chunk.data(), 6000, stopping, drop_turn);   // 0..6000
    ring.PushSamples(chunk.data(), 6000, stopping, drop_turn);   // 6000..12000

    // Clause 2 at sample 12000: "surprised"
    ring.QueueEmotionAtWriteCursor("surprised");
    ring.PushSamples(chunk.data(), 6000, stopping, drop_turn);   // 12000..18000

    // Clause 3 at sample 18000: "winking"
    ring.QueueEmotionAtWriteCursor("winking");
    ring.PushSamples(chunk.data(), 6000, stopping, drop_turn);   // 18000..24000

    std::string emo;
    // At popped == 0: ONLY "happy" is due! "surprised" (12000) must NOT fire early!
    assert(ring.PopDueEmotion(false, emo) && emo == "happy");
    assert(!ring.PopDueEmotion(false, emo));

    std::vector<int16_t> out(1200);
    for (int f = 0; f < 9; ++f) {  // Pop 9 * 1200 = 10800 samples (< 12000)
        assert(ring.PopSamples(out.data(), 1200) == 1200);
        assert(!ring.PopDueEmotion(false, emo));
    }

    // Pop 10th frame -> popped_samples == 12000 -> "surprised" fires on exact boundary!
    assert(ring.PopSamples(out.data(), 1200) == 1200);
    assert(ring.PopDueEmotion(false, emo) && emo == "surprised");
    assert(!ring.PopDueEmotion(false, emo));

    // Pop 5 more frames -> popped_samples == 18000 -> "winking" fires on exact boundary!
    for (int f = 0; f < 4; ++f) {
        assert(ring.PopSamples(out.data(), 1200) == 1200);
        assert(!ring.PopDueEmotion(false, emo));
    }
    assert(ring.PopSamples(out.data(), 1200) == 1200);
    assert(ring.PopDueEmotion(false, emo) && emo == "winking");
}

void TestConcurrentRingWrapAround() {
    std::vector<int16_t> backing(8192, 0);
    auto ring_ptr = std::make_unique<robi::SampleSyncedJitterRing>();
    auto& ring = *ring_ptr;
    ring.AttachBuffer(backing.data(), backing.size());

    std::atomic<bool> stopping{false};
    std::atomic<bool> drop_turn{false};
    constexpr size_t kTotalSamples = 96000;  // ~12 full ring wrap-arounds

    std::thread producer([&]() {
        std::vector<int16_t> in_chunk(480);
        size_t sent = 0;
        while (sent < kTotalSamples) {
            size_t n = std::min<size_t>(480, kTotalSamples - sent);
            for (size_t i = 0; i < n; ++i) {
                in_chunk[i] = static_cast<int16_t>((sent + i) & 0x7FFFu);
            }
            if (sent % 24000 == 0) {
                ring.QueueEmotionAtWriteCursor("cool");
            }
            ring.PushSamples(in_chunk.data(), n, stopping, drop_turn);
            sent += n;
        }
    });

    size_t received = 0;
    std::vector<int16_t> out_chunk(1200);
    while (received < kTotalSamples) {
        size_t got = ring.PopSamples(out_chunk.data(), out_chunk.size());
        if (got == 0) {
            ring.WaitFor(std::chrono::milliseconds(5), [&](size_t c) { return c > 0; });
            continue;
        }
        ring.NotifyOne();
        for (size_t i = 0; i < got; ++i) {
            int16_t expected = static_cast<int16_t>((received + i) & 0x7FFFu);
            assert(out_chunk[i] == expected);
        }
        received += got;
    }

    producer.join();
    assert(ring.written_samples() == kTotalSamples);
    assert(ring.popped_samples() == kTotalSamples);
}

void TestAdaptiveSpeechTracker() {
    // 1. Waveshare ES7210 +30dB idle self-noise (~250..295 RMS on 60ms AFE frames) must NEVER false-trigger
    robi::AdaptiveSpeechTracker tracker;
    tracker.ResetSession();
    for (int i = 0; i < 100; ++i) {
        float idle_rms = (i % 5 == 0) ? 295.0f : 250.0f;
        auto d = tracker.OnFrame(idle_rms, 60);
        assert(!d.start_utterance && !d.in_speech && !d.commit_utterance);
    }

    // 2. Single 60ms click/pop (700 RMS) must NOT trigger speech onset
    {
        auto d1 = tracker.OnFrame(700.0f, 60);
        assert(!d1.start_utterance && !d1.in_speech);
        for (int i = 0; i < 20; ++i) {
            auto d2 = tracker.OnFrame(250.0f, 60);
            assert(!d2.start_utterance && !d2.in_speech && !d2.commit_utterance);
        }
    }

    // 3. Normal speech with mid-sentence 300ms pause, returning to 260 RMS board noise -> commits at 600ms!
    {
        auto f1 = tracker.OnFrame(1600.0f, 60);  // 60ms (< 120ms)
        assert(!f1.start_utterance && !f1.in_speech);
        auto f2 = tracker.OnFrame(1800.0f, 60);  // 120ms -> ONSET!
        assert(f2.start_utterance && f2.in_speech && !f2.commit_utterance);

        for (int i = 0; i < 6; ++i) {
            auto d = tracker.OnFrame(1500.0f, 60);
            assert(d.in_speech && !d.commit_utterance);
        }
        // 300ms word pause (5 * 60ms < 600ms) must NOT prematurely cut off the child
        for (int i = 0; i < 5; ++i) {
            auto d = tracker.OnFrame(260.0f, 60);
            assert(d.in_speech && !d.commit_utterance);
        }
        // Second word resumes -> resets silence accumulator cleanly
        for (int i = 0; i < 5; ++i) {
            auto d = tracker.OnFrame(1700.0f, 60);
            assert(d.in_speech && !d.commit_utterance);
        }
        // Post-speech return to 260 RMS board noise -> commits on 10th frame (600ms)
        int commits = 0;
        for (int i = 0; i < 10; ++i) {
            auto d = tracker.OnFrame(260.0f, 60);
            if (i < 9) {
                assert(d.in_speech && !d.commit_utterance);
            } else {
                assert(d.commit_utterance);
                ++commits;
            }
        }
        assert(commits == 1);
        assert(!tracker.in_speech());
    }

    // 4. Real Waveshare 3D-enclosure telemetry (9..15 RMS ambient, 921 RMS speech) + soft 85 RMS speech
    {
        tracker.ResetSession();
        for (int i = 0; i < 6; ++i) {
            auto idle = tracker.OnFrame((i & 1) ? 15.0f : 9.0f, 60);
            assert(!idle.in_speech && !idle.start_utterance);
        }
        assert(tracker.noise_floor_rms() <= 16.0f);
        assert(tracker.current_onset_thresh() <= 70.0f);

        // Even soft speech (85 RMS) triggers onset in 2 frames (120ms) and commits cleanly at 11 RMS
        auto w1 = tracker.OnFrame(85.0f, 60);
        assert(!w1.start_utterance);
        auto w2 = tracker.OnFrame(95.0f, 60);
        assert(w2.start_utterance && w2.in_speech);

        for (int i = 0; i < 6; ++i) {
            auto d = tracker.OnFrame(140.0f, 60);
            assert(d.in_speech && !d.commit_utterance);
        }
        bool committed = false;
        for (int i = 0; i < 10; ++i) {
            if (tracker.OnFrame(11.0f, 60).commit_utterance) committed = true;
        }
        assert(committed);
    }

    // 5. Immediate speech on Frame #1 right after OGG_POPUP (360 RMS) triggers on Frame #2 (120ms)
    {
        tracker.ResetSession();
        auto s1 = tracker.OnFrame(360.0f, 60);
        assert(!s1.start_utterance);
        auto s2 = tracker.OnFrame(380.0f, 60);
        assert(s2.start_utterance && s2.in_speech);
    }

    // 6. Speech pre-gain normalizer boosts soft 200 RMS speech cleanly and leaves 2400 RMS untouched
    {
        std::vector<int16_t> quiet(160, 200);
        for (size_t i = 0; i < quiet.size(); ++i) {
            quiet[i] = (i & 1) ? 200 : -200;
        }
        float gain = 1.0f;
        for (int f = 0; f < 6; ++f) {
            std::fill(quiet.begin(), quiet.end(), static_cast<int16_t>(200));
            for (size_t i = 0; i < quiet.size(); ++i) quiet[i] = (i & 1) ? 200 : -200;
            robi::NormalizeSpeechPcm(quiet.data(), quiet.size(), 200.0f, gain);
        }
        assert(gain > 3.5f && gain <= 4.6f);
        assert(std::abs(quiet[0]) >= 700 && std::abs(quiet[0]) <= 1000);

        float loud_gain = 1.0f;
        std::vector<int16_t> loud(160, 2400);
        robi::NormalizeSpeechPcm(loud.data(), loud.size(), 2400.0f, loud_gain);
        assert(loud_gain <= 1.01f);
        assert(loud[0] == 2400);
    }

    // 7. Extreme continuous background shouting (1800 RMS non-stop) hits 8.0s safety cap instead of hanging forever
    {
        tracker.ResetSession();
        int cap_commits = 0;
        for (int i = 0; i < 145; ++i) {  // 145 * 60ms = 8.7s
            if (tracker.OnFrame(1800.0f, 60).commit_utterance) ++cap_commits;
        }
        assert(cap_commits == 1);
    }
}

void TestThemeColorPreservationAcrossAllEmotions() {
    const char* emotions[] = {
        "neutral", "listening", "thinking", "happy", "laughing", "loving", "kissy",
        "surprised", "shocked", "winking", "cool", "confident", "confused", "silly",
        "embarrassed", "relaxed", "sad", "crying", "angry", "sleepy",
    };
    const robi::RobiThemeId themes[] = {
        robi::ROBI_THEME_CYBER_CYAN,
        robi::ROBI_THEME_SOLAR_GOLD,
        robi::ROBI_THEME_EMERALD_MATRIX,
        robi::ROBI_THEME_COSMIC_VIOLET,
        robi::ROBI_THEME_CORAL_CUTE,
    };
    const robi::RobiFaceStyle styles[] = {
        robi::ROBI_STYLE_CYBER_VISOR,
        robi::ROBI_STYLE_ROUND_KAWAII,
        robi::ROBI_STYLE_RETRO_PIXEL,
        robi::ROBI_STYLE_VISOR_CYCLOPS,
        robi::ROBI_STYLE_OWL_MECH,
    };

    for (auto th : themes) {
        uint32_t expected_hex = robi::RobiThemeBaseHex(th);
        for (auto st : styles) {
            for (const char* emo : emotions) {
                auto res = robi::RobiComputePresetParams(emo, th, st);
                uint32_t actual_hex = robi::RobiPackRgb(
                    res.params.col_r, res.params.col_g, res.params.col_b);
                // Strict invariant: NO emotion may ever hijack the user's chosen theme color!
                assert(actual_hex == expected_hex);
            }
        }
    }
}

void TestMdnsParserAndNsecBuilder() {
    // Query for "RoBi.LoCaL" AAAA (qtype = 28)
    const uint8_t query_aaaa[] = {
        0x12, 0x34, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        4, 'R', 'o', 'B', 'i', 5, 'L', 'o', 'C', 'a', 'L', 0,
        0x00, 28, 0x00, 0x01,
    };
    uint16_t qtype = 0;
    assert(robi::ParseMdnsRobiLocalQuery(query_aaaa, sizeof(query_aaaa), qtype));
    assert(qtype == 28);

    uint8_t resp[64] = {};
    const uint8_t ip[4] = {192, 168, 1, 77};
    size_t rlen = robi::BuildMdnsRobiLocalPacket(resp, 0x1234, ip, qtype);
    assert(rlen == 55);
    assert(resp[6] == 0x00 && resp[7] == 0x02);  // ANCOUNT == 2 (A + NSEC) for AAAA

    // Malicious self-referencing compression pointer loop at offset 12 (0xC0 0x0C) must terminate safely
    const uint8_t loop_pkt[] = {
        0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0xC0, 0x0C, 0x00, 0x01, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00,
    };
    assert(!robi::ParseMdnsRobiLocalQuery(loop_pkt, sizeof(loop_pkt), qtype));
}

void TestImuGesturesAndForeheadTilt() {
    robi::ImuGestureTracker trk;
    trk.Reset();
    trk.SetZFrontSign(-1.0f);  // Test inverted back-mounted PCB sign (`az = -1g` when screen faces sky)

    // 1. Desk bump / speaker bass vibration WITHOUT gyro rotation must NEVER false-trigger dizzy!
    for (int i = 0; i < 30; ++i) {
        robi::ImuSample bump = {(i % 2 == 0) ? 1.9f : -1.9f, 0.0f, -0.95f, 15.0f, 10.0f, 5.0f};
        auto ev = trk.Step(bump, 40);
        assert(!ev.shake_dizzy && !ev.enter_face_down_sleep);
    }

    // 2. Deliberate in-hand shake (alternating linear g + >165 dps gyro) triggers shake_dizzy once!
    bool got_dizzy = false;
    for (int i = 0; i < 8; ++i) {
        float dir = (i % 2 == 0) ? 1.0f : -1.0f;
        robi::ImuSample shake = {2.1f * dir, 0.2f, -0.3f, 0.0f, 220.0f * dir, 90.0f};
        auto ev = trk.Step(shake, 40);
        if (ev.shake_dizzy) {
            assert(!got_dizzy);  // Cooldown prevents immediate duplicate trigger
            got_dizzy = true;
        }
    }
    assert(got_dizzy);

    // 3. Flipping flat face-down (`az = +0.96g` -> `screen_z = -0.96g`) enters sleep after 650ms,
    //    and lifting back up exits sleep cleanly!
    bool entered_sleep = false;
    for (int i = 0; i < 20; ++i) {
        robi::ImuSample face_down = {0.05f, -0.04f, 0.96f, 2.0f, 1.0f, 0.0f};
        auto ev = trk.Step(face_down, 40);
        if (ev.enter_face_down_sleep) entered_sleep = true;
    }
    assert(entered_sleep && trk.is_face_down());

    bool exited_sleep = false;
    for (int i = 0; i < 8; ++i) {
        robi::ImuSample picked_up = {0.0f, 0.92f, -0.35f, 25.0f, 0.0f, 0.0f};
        auto ev = trk.Step(picked_up, 40);
        if (ev.exit_face_down_sleep) exited_sleep = true;
    }
    assert(exited_sleep && !trk.is_face_down());

    // 4. Forehead game ("נחש מה על המצח"): works at ANY 360-degree roll of the round screen!
    trk.SetForeheadMode(true);
    // Wait out initial 300ms refractory + arm upright at rotated 60-degree grip (`ax=0.85, ay=0.50, az=0.0`)
    for (int i = 0; i < 16; ++i) {
        auto ev = trk.Step({0.85f, 0.50f, 0.02f, 5.0f, 5.0f, 5.0f}, 40);
        assert(ev.forehead_action == robi::ForeheadAction::kNone);
    }
    assert(trk.is_forehead_armed());

    // Nod glass toward floor (`screen_z = -0.82g` -> `az = +0.82g` since z_front_sign == -1) -> kCorrectDown!
    int correct_hits = 0;
    for (int i = 0; i < 6; ++i) {
        auto ev = trk.Step({0.45f, 0.25f, 0.82f, 60.0f, 0.0f, 0.0f}, 40);
        if (ev.forehead_action == robi::ForeheadAction::kCorrectDown) ++correct_hits;
        assert(ev.forehead_action != robi::ForeheadAction::kSkipUp);
    }
    assert(correct_hits == 1);

    // Immediate rebound overshoot upward within 650ms refractory must NOT false-trigger kSkipUp!
    for (int i = 0; i < 10; ++i) {
        auto ev = trk.Step({0.45f, 0.25f, -0.85f, -80.0f, 0.0f, 0.0f}, 40);
        assert(ev.forehead_action == robi::ForeheadAction::kNone);
    }

    // Re-arm neutral upright, then tilt glass toward ceiling (`az = -0.80g` -> `screen_z = +0.80g`) -> kSkipUp!
    for (int i = 0; i < 15; ++i) {
        trk.Step({-0.50f, 0.85f, -0.05f, 3.0f, 3.0f, 3.0f}, 40);
    }
    assert(trk.is_forehead_armed());
    int skip_hits = 0;
    for (int i = 0; i < 6; ++i) {
        auto ev = trk.Step({-0.30f, 0.45f, -0.80f, -55.0f, 0.0f, 0.0f}, 40);
        if (ev.forehead_action == robi::ForeheadAction::kSkipUp) ++skip_hits;
    }
    assert(skip_hits == 1);
}

void TestSfxSynthAndGamesEngine() {
    // 1. Verify all 8 procedural SFX IDs produce non-empty, click-free, non-clipping 24kHz PCM
    for (int id = 0; id <= 7; ++id) {
        auto pcm = robi::SynthesizeSfxPcm(static_cast<robi::RobiSfxId>(id), 24000);
        assert(pcm.size() >= 1200 && pcm.size() <= 24000);
        int max_abs = 0;
        for (int16_t s : pcm) {
            max_abs = std::max(max_abs, std::abs(static_cast<int>(s)));
        }
        assert(max_abs > 2000 && max_abs <= 28000);
        assert(pcm.back() == 0);  // Trailing zero settle sample
    }

    // 2. Verify every built-in Hebrew & English word across all 5 categories is strict valid UTF-8
    for (const auto& cat : robi::kHeadsUpCategories) {
        assert(IsStrictlyValidUtf8(cat.title_he));
        assert(cat.count_he >= 30 && cat.count_en >= 20);
        for (size_t i = 0; i < cat.count_he; ++i) {
            assert(std::strlen(cat.words_he[i]) > 0);
            assert(IsStrictlyValidUtf8(cat.words_he[i]));
        }
        for (size_t i = 0; i < cat.count_en; ++i) {
            assert(std::strlen(cat.words_en[i]) > 0);
            assert(IsStrictlyValidUtf8(cat.words_en[i]));
        }
    }

    // 3. Test HeadsUpEngine full lifecycle (3s countdown -> play -> flash -> summary)
    robi::HeadsUpEngine hu;
    hu.SeedRng(42);
    hu.StartOfflineRound(-1, false, 20);
    assert(hu.phase() == robi::HeadsUpEngine::Phase::kCountdown);
    assert(hu.countdown_sec() == 3);

    bool started = false;
    for (int i = 0; i < 32; ++i) {
        auto ev = hu.Step(100);
        if (ev.round_started) started = true;
    }
    assert(started && hu.phase() == robi::HeadsUpEngine::Phase::kPlaying);
    std::string w1 = hu.CurrentWord();
    assert(!w1.empty() && IsStrictlyValidUtf8(w1));

    assert(hu.MarkCorrect());
    assert(hu.phase() == robi::HeadsUpEngine::Phase::kFlashCorrect);
    assert(hu.correct_count() == 1);
    for (int i = 0; i < 10; ++i) hu.Step(100);
    assert(hu.phase() == robi::HeadsUpEngine::Phase::kPlaying);
    assert(hu.CurrentWord() != w1);

    // 4. Test deterministic 8-Question TriviaEngine (Solo + Head-to-Head + Shuffling + Fallback)
    for (const auto& tcat : robi::kTriviaCategories) {
        assert(IsStrictlyValidUtf8(tcat.title_he));
        assert(IsStrictlyValidUtf8(tcat.ai_topic_he));
        assert(tcat.count_he >= 8 && tcat.count_en >= 6);
        for (size_t i = 0; i < tcat.count_he; ++i) {
            assert(std::strlen(tcat.items_he[i].q) > 0 && IsStrictlyValidUtf8(tcat.items_he[i].q));
            assert(std::strlen(tcat.items_he[i].o0) > 0 && IsStrictlyValidUtf8(tcat.items_he[i].o0));
            assert(std::strlen(tcat.items_he[i].o1) > 0 && IsStrictlyValidUtf8(tcat.items_he[i].o1));
            assert(std::strlen(tcat.items_he[i].o2) > 0 && IsStrictlyValidUtf8(tcat.items_he[i].o2));
            assert(std::strlen(tcat.items_he[i].o3) > 0 && IsStrictlyValidUtf8(tcat.items_he[i].o3));
        }
        for (size_t i = 0; i < tcat.count_en; ++i) {
            assert(std::strlen(tcat.items_en[i].q) > 0 && IsStrictlyValidUtf8(tcat.items_en[i].q));
            assert(std::strlen(tcat.items_en[i].o0) > 0 && IsStrictlyValidUtf8(tcat.items_en[i].o0));
            assert(std::strlen(tcat.items_en[i].o1) > 0 && IsStrictlyValidUtf8(tcat.items_en[i].o1));
            assert(std::strlen(tcat.items_en[i].o2) > 0 && IsStrictlyValidUtf8(tcat.items_en[i].o2));
            assert(std::strlen(tcat.items_en[i].o3) > 0 && IsStrictlyValidUtf8(tcat.items_en[i].o3));
        }
    }

    robi::TriviaEngine tr;
    tr.SeedRng(20261118u);
    tr.StartOfflineDeck(-1, /*head_to_head=*/true, "לביא", "אורי", /*english=*/false, 8);
    assert(tr.IsActive() && tr.phase() == robi::TriviaEngine::Phase::kQuestion);
    assert(tr.total_questions() == 8);

    bool slot_seen[4] = {false, false, false, false};
    for (size_t qi = 0; qi < 8; ++qi) {
        assert(tr.question_index() == qi);
        assert(tr.CurrentPlayerIndex() == static_cast<int>(qi % 2));
        assert(tr.CurrentPlayerName() == ((qi % 2 == 0) ? "לביא" : "אורי"));
        const auto* q = tr.CurrentQuestion();
        assert(q != nullptr && q->options.size() == 4);
        assert(q->correct_index >= 0 && q->correct_index < 4);
        slot_seen[q->correct_index] = true;

        // Lavi (even turns: 0,2,4,6) answers 3/4 right; Ori (odd turns: 1,3,5,7) answers 4/4 right!
        std::string sc_line = tr.FormatScoreText();
        assert(!sc_line.empty() && IsStrictlyValidUtf8(sc_line));
        assert(sc_line.find(" | ") != std::string::npos);
        assert(sc_line.find("   ") == std::string::npos);
        int pick = (qi == 2) ? ((q->correct_index + 1) % 4) : q->correct_index;
        assert(tr.SubmitAnswer(pick));
        assert(tr.phase() == robi::TriviaEngine::Phase::kReveal);
        assert(!tr.SubmitAnswer(0));  // Double-tap during reveal must be ignored!

        bool next_q = false;
        bool summary = false;
        for (int step = 0; step < 16; ++step) {
            auto tev = tr.Step(100);
            if (tev.advanced_to_next_question) next_q = true;
            if (tev.finished_to_summary) summary = true;
        }
        if (qi < 7) {
            assert(next_q && !summary);
            assert(tr.phase() == robi::TriviaEngine::Phase::kQuestion);
        } else {
            assert(summary && !next_q);
            assert(tr.phase() == robi::TriviaEngine::Phase::kSummary);
        }
    }
    assert(tr.score(0) == 3 && tr.score(1) == 4);
    assert(tr.FormatHeaderText().find("אורי") != std::string::npos);
    assert(IsStrictlyValidUtf8(tr.FormatSummaryBody()));
    int distinct_slots = (slot_seen[0] ? 1 : 0) + (slot_seen[1] ? 1 : 0) +
                         (slot_seen[2] ? 1 : 0) + (slot_seen[3] ? 1 : 0);
    assert(distinct_slots >= 2);  // Options were genuinely shuffled across indices

    // Test preserve_first_question_order for voice-launched custom deck + loading timeout fallback
    std::vector<robi::TriviaQuestionItem> custom_qs = {
        {"שאלה ראשונה קבועה?", {"נכון1", "לא2", "לא3", "לא4"}, 0},
        {"שאלה שנייה?", {"נכון2", "לא2", "לא3", "לא4"}, 0},
        {"שאלה שלישית?", {"נכון3", "לא2", "לא3", "לא4"}, 0},
        {"שאלה רביעית?", {"נכון4", "לא2", "לא3", "לא4"}, 0},
    };
    tr.StartCustomDeck("כדורגל", custom_qs, 2, false, "לביא", "אורי", false, 4, true);
    assert(tr.CurrentQuestion() != nullptr);
    assert(tr.CurrentQuestion()->question == "שאלה ראשונה קבועה?");
    assert(tr.CurrentQuestion()->options[static_cast<size_t>(tr.CurrentQuestion()->correct_index)] == "נכון1");

    tr.BeginLoading("חלל", false, "לביא", "אורי", false);
    assert(tr.phase() == robi::TriviaEngine::Phase::kLoading);
    bool timed_out = false;
    for (int i = 0; i < 92; ++i) {
        if (tr.Step(100).loading_timed_out) timed_out = true;
    }
    assert(timed_out);

    // 5. Test RobiGameHub request-id cancellation, anti-repeat rolling memory, & mic-mute gate
    auto& hub = robi::RobiGameHub::GetInstance();
    uint32_t r1 = hub.NextTriviaRequestId();
    uint32_t r2 = hub.NextTriviaRequestId();
    hub.DeliverAsyncTriviaDeck(r1, custom_qs);  // Stale r1 must be ignored!
    std::vector<robi::TriviaQuestionItem> popped_qs;
    assert(!hub.PopAsyncTriviaDeck(r2, popped_qs));
    hub.DeliverAsyncTriviaDeck(r2, custom_qs);
    assert(hub.PopAsyncTriviaDeck(r2, popped_qs) && popped_qs.size() == 4);
    assert(!hub.PopAsyncTriviaDeck(r2, popped_qs));

    // Verify rolling 40-question anti-repeat history & offline unseen prioritization
    std::vector<robi::TriviaQuestionItem> many_qs;
    for (int i = 0; i < 48; ++i) {
        many_qs.push_back({"שאלת בדיקה #" + std::to_string(i), {"א", "ב", "ג", "ד"}, 0});
    }
    hub.RecordPlayedTriviaQuestions(many_qs);
    auto recent16 = hub.GetRecentTriviaQuestions(16);
    assert(recent16.size() == 16);
    assert(recent16.front() == "שאלת בדיקה #32");
    assert(recent16.back() == "שאלת בדיקה #47");  // Most recent at back
    auto recent_all = hub.GetRecentTriviaQuestions(50);
    assert(recent_all.size() == 40);  // Capped at rolling 40

    // Offline Mega-Mix deck should pick 8 completely unseen questions in Round 2!
    robi::TriviaEngine tr_r1;
    tr_r1.SeedRng(1001u);
    tr_r1.StartOfflineDeck(-1, false, "לביא", "אורי", false, 8);
    std::vector<std::string> seen_r1;
    for (const auto& item : tr_r1.deck()) seen_r1.push_back(item.question);
    robi::TriviaEngine tr_r2;
    tr_r2.SeedRng(1001u);  // Even with identical RNG seed, avoid_questions forces 8 fresh questions!
    tr_r2.StartOfflineDeck(-1, false, "לביא", "אורי", false, 8, seen_r1);
    assert(tr_r2.deck().size() == 8);
    for (const auto& item : tr_r2.deck()) {
        assert(std::find(seen_r1.begin(), seen_r1.end(), item.question) == seen_r1.end());
    }

    hub.SetMicMutedForScreenGame(true);
    assert(hub.IsMicMutedForScreenGame());
    hub.SetMicMutedForScreenGame(false);
    assert(!hub.IsMicMutedForScreenGame());

    auto dizzy_res = robi::RobiComputePresetParams("dizzy", robi::ROBI_THEME_CYBER_CYAN,
                                                   robi::ROBI_STYLE_CYBER_VISOR);
    assert(dizzy_res.tremor_shock);
    assert(std::strcmp(robi::RobiNormalizeEmotionName("wink"), "winking") == 0);
    assert(std::strcmp(robi::RobiNormalizeEmotionName("love"), "loving") == 0);
}

void TestNoiseGatedUplinkAgcAndExpander() {
    // 1. Active quiet speech (250 RMS) gets boosted cleanly toward ~2200 RMS (max 4.2x)
    float gain = 1.0f;
    std::vector<int16_t> frame(320);
    for (int f = 0; f < 6; ++f) {
        for (size_t i = 0; i < frame.size(); ++i) frame[i] = (i & 1) ? 250 : -250;
        robi::ProcessUplinkFramePcm(frame.data(), frame.size(), 250.0f, 30.0f, 90.0f,
                                    /*is_voice_active=*/true, /*in_hangover=*/false, gain);
    }
    assert(gain > 3.2f && gain <= 4.21f);
    assert(std::abs(frame[0]) >= 800 && std::abs(frame[0]) <= 1100);

    // 2. Post-speech consonant hangover NEVER amplifies noise/silence, decays gain toward 1.0x
    for (size_t i = 0; i < frame.size(); ++i) frame[i] = (i & 1) ? 80 : -80;
    float gain_before_hang = gain;
    float ret_hang = robi::ProcessUplinkFramePcm(frame.data(), frame.size(), 80.0f, 30.0f, 90.0f,
                                                 /*is_voice_active=*/false, /*in_hangover=*/true, gain);
    assert(ret_hang == 1.0f);
    assert(frame[0] == -80 && frame[1] == 80);  // Unboosted, unmodified natural consonant tail!
    assert(gain < gain_before_hang);

    // 3. Post-hangover background noise floor gets -18 dB (>> 3) soft downward expansion
    for (size_t i = 0; i < frame.size(); ++i) frame[i] = (i & 1) ? 160 : -160;
    float ret_exp = robi::ProcessUplinkFramePcm(frame.data(), frame.size(), 160.0f, 110.0f, 220.0f,
                                                /*is_voice_active=*/false, /*in_hangover=*/false, gain);
    assert(ret_exp <= 0.13f);
    assert(std::abs(frame[0]) <= 20 && std::abs(frame[1]) <= 20);

    // 4. Strong mid-level sound well above noise gate passes untouched at 1.0x
    for (size_t i = 0; i < frame.size(); ++i) frame[i] = (i & 1) ? 700 : -700;
    float ret_pass = robi::ProcessUplinkFramePcm(frame.data(), frame.size(), 700.0f, 110.0f, 220.0f,
                                                 /*is_voice_active=*/false, /*in_hangover=*/false, gain);
    assert(ret_pass == 1.0f);
    assert(frame[0] == -700 && frame[1] == 700);
}

void TestContinuousStreamingVadAndNoisyRoom() {
    robi::AdaptiveSpeechTracker tr;
    tr.ResetSession();
    // Lively living room with guests (~120 RMS steady ambient background)
    for (int i = 0; i < 30; ++i) {
        auto d = tr.OnFrame(120.0f + static_cast<float>(i % 3) * 8.0f, 60);
        assert(!d.stream_active && !d.start_utterance && !d.strong_speech_ended);
    }
    assert(tr.noise_floor_rms() >= 110.0f && tr.noise_floor_rms() <= 145.0f);

    // Frame #1 of speech immediately wakes stream & requests pre-roll flush (0ms first-syllable clip!)
    auto f1 = tr.OnFrame(1100.0f, 60);
    assert(f1.stream_active && f1.flush_preroll && f1.voice_active && !f1.start_utterance);

    // Frame #2 confirms utterance onset (120ms) without re-flushing pre-roll
    auto f2 = tr.OnFrame(1300.0f, 60);
    assert(f2.stream_active && !f2.flush_preroll && f2.start_utterance && f2.in_speech && f2.voice_active);

    for (int i = 0; i < 8; ++i) {
        auto d = tr.OnFrame(1450.0f, 60);
        assert(d.stream_active && d.in_speech && d.voice_active && !d.strong_speech_ended);
    }

    // User finishes sentence -> room drops back to 130 RMS background
    int hangover_frames = 0;
    int strong_end_count = 0;
    int commit_count = 0;
    int tail_active_frames = 0;
    for (int i = 0; i < 35; ++i) {
        auto d = tr.OnFrame(130.0f, 60);
        if (d.in_hangover) ++hangover_frames;
        if (d.strong_speech_ended) ++strong_end_count;
        if (d.commit_utterance) ++commit_count;
        if (d.stream_active) ++tail_active_frames;
    }
    assert(hangover_frames == 4);       // Exact 240ms consonant hangover (4 * 60ms)
    assert(strong_end_count == 1);      // Fires once at 420ms quiet
    assert(commit_count == 1);          // Commits at 600ms
    assert(tail_active_frames == 25);   // Full 1500ms continuous clean silence tail (25 * 60ms)
    assert(!tr.stream_active());        // Cleanly stops streaming after 1500ms tail

    // Continuous 9s monologue must NEVER falsely emit strong_speech_ended while user is still speaking!
    tr.ResetSession();
    for (int i = 0; i < 155; ++i) {
        auto d = tr.OnFrame(1600.0f, 60);
        assert(!d.strong_speech_ended);
    }
}

void TestDacCursorMultiTurnEmotionsAndOddWrap() {
    std::vector<int16_t> backing(4096, 0);
    robi::SampleSyncedJitterRing ring;
    ring.AttachBuffer(backing.data(), backing.size());
    std::atomic<bool> stopping{false};
    std::atomic<bool> drop_turn{false};

    // Turn 1: push 2400 samples with "happy"@0, "surprised"@1200, pop all 2400 ahead of DAC cursor
    std::vector<int16_t> t1(1200);
    for (size_t i = 0; i < t1.size(); ++i) t1[i] = static_cast<int16_t>(i);
    ring.QueueEmotionAtWriteCursor("happy");
    ring.PushSamples(t1.data(), 1200, stopping, drop_turn);
    ring.QueueEmotionAtWriteCursor("surprised");
    ring.PushSamples(t1.data(), 1200, stopping, drop_turn);

    std::vector<int16_t> out(2400);
    assert(ring.PopSamples(out.data(), 2400) == 2400);
    assert(ring.popped_samples() == 2400);

    // DAC cursor at 600: ONLY "happy" is due even though ring already popped 2400 into 700ms queue!
    std::string emo;
    assert(ring.PopDueEmotionAt(600, false, emo) && emo == "happy");
    assert(!ring.PopDueEmotionAt(600, false, emo));
    assert(ring.PopDueEmotionAt(1200, false, emo) && emo == "surprised");
    assert(!ring.PopDueEmotionAt(2400, false, emo));

    // Turn 2 WITHOUT Clear(): verify monotonic offsets stay 100% aligned across turns + odd wrap memcpy!
    uint64_t turn2_dac = ring.popped_samples();  // 2400
    assert(turn2_dac == 2400);
    ring.QueueEmotionAtWriteCursor("cool");  // scheduled at 2400
    std::vector<int16_t> odd1(3000);
    for (size_t i = 0; i < odd1.size(); ++i) odd1[i] = static_cast<int16_t>(10000 + i);
    ring.PushSamples(odd1.data(), 3000, stopping, drop_turn);  // wraps across 4096 boundary!
    ring.QueueEmotionAtWriteCursor("winking");  // scheduled at 5400
    std::vector<int16_t> odd2(777);
    for (size_t i = 0; i < odd2.size(); ++i) odd2[i] = static_cast<int16_t>(20000 + i);
    ring.PushSamples(odd2.data(), 777, stopping, drop_turn);

    assert(ring.PopDueEmotionAt(turn2_dac, false, emo) && emo == "cool");
    assert(!ring.PopDueEmotionAt(turn2_dac + 2999, false, emo));
    assert(ring.PopDueEmotionAt(turn2_dac + 3000, false, emo) && emo == "winking");

    std::vector<int16_t> verify_buf(3777);
    assert(ring.PopSamples(verify_buf.data(), 3777) == 3777);
    for (size_t i = 0; i < 3000; ++i) assert(verify_buf[i] == static_cast<int16_t>(10000 + i));
    for (size_t i = 0; i < 777; ++i) assert(verify_buf[3000 + i] == static_cast<int16_t>(20000 + i));
}

void TestMotionEngineAndSafety() {
    // 1. PCA9685 50Hz tick math (1500us = ~307 ticks, 500..2500us clamped, kPcaFullOff = 0x1000)
    assert(robi::PulseUsToPca9685Tick(1500) == 307);
    assert(robi::PulseUsToPca9685Tick(1000) == 205);
    assert(robi::PulseUsToPca9685Tick(2000) == 410);
    assert(robi::PulseUsToPca9685Tick(100) == robi::PulseUsToPca9685Tick(500));
    assert(robi::PulseUsToPca9685Tick(9000) == robi::PulseUsToPca9685Tick(2500));
    assert(robi::kPcaFullOff == 0x1000);

    // 2. Standalone / disabled isolation: no hardware -> inactive, commands rejected, FULL_OFF outputs
    robi::MotionEngine eng;
    robi::MotionConfig cfg;
    eng.Configure(cfg, /*hardware_detected=*/false);
    assert(!eng.GetStatus().active);
    assert(!eng.QueueDrive(robi::MotionDriveDir::kForward, 500));
    assert(!eng.QueueEmote(robi::MotionEmote::kWave));
    {
        auto f = eng.Step(robi::MotionSafetyInputs{}, 20);
        for (auto t : f.ch_off_tick) assert(t == robi::kPcaFullOff);
    }

    // Mode "off" with hardware present stays inactive
    cfg.mode = "off";
    eng.Configure(cfg, /*hardware_detected=*/true);
    assert(!eng.GetStatus().active);
    assert(!eng.QueueDrive(robi::MotionDriveDir::kForward, 500));

    // Mode "wheels": arms_enabled == false, wheel commands work, arm channels remain FULL_OFF
    cfg.mode = "wheels";
    eng.Configure(cfg, /*hardware_detected=*/true);
    assert(eng.GetStatus().active);
    assert(eng.GetStatus().wheels_enabled);
    assert(!eng.GetStatus().arms_enabled);
    assert(!eng.QueueEmote(robi::MotionEmote::kArmsUp));
    assert(eng.QueueEmote(robi::MotionEmote::kWave));  // Graceful wheel wiggle fallback
    {
        auto f = eng.Step(robi::MotionSafetyInputs{}, 20);
        assert(f.ch_off_tick[0] != robi::kPcaFullOff && f.ch_off_tick[1] != robi::kPcaFullOff);
        assert(f.ch_off_tick[2] == robi::kPcaFullOff && f.ch_off_tick[3] == robi::kPcaFullOff);
    }

    // 3. Full mode: differential drive polarity, invert, trim, and zero-creep FULL_OFF at rest
    cfg.mode = "auto";
    cfg.speed_pct = 50;
    cfg.invert_left = false;
    cfg.invert_right = false;
    cfg.left_trim_us = 10;
    cfg.right_trim_us = -10;
    eng.Configure(cfg, true);
    eng.EmergencyStop("reset");

    robi::MotionSafetyInputs desk_safe;
    desk_safe.cliff_pin_high = true;  // Unplugged / not yet armed in "auto" cliff mode
    desk_safe.imu_available = true;
    desk_safe.ax = 0.0f;
    desk_safe.ay = 0.97f;
    desk_safe.az = 0.24f;  // 14-degree Waveshare upright resting angle
    eng.Step(desk_safe, 20);  // Seed upright vector

    assert(eng.QueueDrive(robi::MotionDriveDir::kForward, 300, 50));
    auto fwd = eng.Step(desk_safe, 20);
    // Left forward > 1500us (>307), Right forward mirrored < 1500us (<307)
    assert(fwd.ch_off_tick[0] > 307 && fwd.ch_off_tick[1] < 307);
    assert(fwd.ch_off_tick[0] == robi::PulseUsToPca9685Tick(1500 + 160 + 10));
    assert(fwd.ch_off_tick[1] == robi::PulseUsToPca9685Tick(1500 - 160 - 10));

    // Invert left flips left channel direction
    cfg.invert_left = true;
    eng.Configure(cfg, true);
    auto fwd_inv = eng.Step(desk_safe, 20);
    assert(fwd_inv.ch_off_tick[0] == robi::PulseUsToPca9685Tick(1500 - 160 + 10));
    cfg.invert_left = false;
    cfg.left_trim_us = 0;
    cfg.right_trim_us = 0;
    eng.Configure(cfg, true);
    eng.EmergencyStop("reset");

    // 4. Closed-loop gyro 90-degree turn completes early once yaw accumulates >= 90 deg
    assert(eng.QueueTurn(/*turn_right=*/true, 90, 65));
    robi::MotionSafetyInputs turning = desk_safe;
    turning.gz_dps = 180.0f;  // 180 deg/s -> reaches 90 deg in 500ms (well before ~810ms backstop)
    int turn_ms = 0;
    for (int i = 0; i < 40; ++i) {
        eng.Step(turning, 20);
        turn_ms += 20;
        if (!eng.GetStatus().busy) break;
    }
    assert(!eng.GetStatus().busy);
    assert(turn_ms >= 480 && turn_ms <= 540);
    assert(eng.GetStatus().last_stop_reason == "completed");

    // 5. Cliff sensor auto-arm & emergency brake + gentle reverse retreat
    // Before arming (unplugged TCRT5000 stays HIGH), forward drive is NOT false-blocked
    assert(!eng.GetStatus().cliff_armed);
    assert(eng.QueueDrive(robi::MotionDriveDir::kForward, 600, 60));
    eng.Step(desk_safe, 20);
    assert(eng.GetStatus().busy);

    // Plug in TCRT5000 on desk (LOW for >= 100ms) -> arms cliff guard cleanly
    robi::MotionSafetyInputs on_desk = desk_safe;
    on_desk.cliff_pin_high = false;
    for (int i = 0; i < 6; ++i) eng.Step(on_desk, 20);
    assert(eng.GetStatus().cliff_armed && !eng.GetStatus().cliff_triggered);

    // Hit table edge (HIGH for 40ms) while driving forward -> brakes forward, retreats backward 140ms, then stops!
    robi::MotionSafetyInputs over_cliff = desk_safe;
    over_cliff.cliff_pin_high = true;
    eng.Step(over_cliff, 20);
    auto cliff_hit = eng.Step(over_cliff, 20);
    assert(eng.GetStatus().cliff_triggered);
    assert(eng.GetStatus().last_stop_reason == "cliff_edge");
    // During retreat, left spins backward (<307) and right spins backward (>307)
    assert(cliff_hit.ch_off_tick[0] < 307 && cliff_hit.ch_off_tick[1] > 307);
    for (int i = 0; i < 8; ++i) eng.Step(over_cliff, 20);
    auto post_retreat = eng.Step(over_cliff, 20);
    assert(post_retreat.ch_off_tick[0] == robi::kPcaFullOff &&
           post_retreat.ch_off_tick[1] == robi::kPcaFullOff);
    // Forward drive rejected while still over cliff
    assert(!eng.QueueDrive(robi::MotionDriveDir::kForward, 500));
    // Returning to desk (LOW for >= 80ms) clears cliff_triggered
    for (int i = 0; i < 5; ++i) eng.Step(on_desk, 20);
    assert(!eng.GetStatus().cliff_triggered);

    // 6. IMU pickup / tip-over cutoff
    assert(eng.QueueDrive(robi::MotionDriveDir::kForward, 800, 60));
    robi::MotionSafetyInputs picked = on_desk;
    picked.ax = 0.92f;
    picked.ay = 0.0f;
    picked.az = 0.39f;  // ~90 deg side tilt (dot with upright ~0.09 < 0.62)
    for (int i = 0; i < 7; ++i) eng.Step(picked, 20);
    assert(!eng.GetStatus().busy);
    assert(eng.GetStatus().last_stop_reason == "picked_up");

    // 7. Emote choreography ("wave" & "happy_dance") drives arms smoothly then detaches to FULL_OFF
    assert(eng.QueueEmote(robi::MotionEmote::kWave));
    bool saw_arm_motion = false;
    for (int i = 0; i < 120; ++i) {
        auto ef = eng.Step(on_desk, 20);
        if (ef.ch_off_tick[3] != robi::kPcaFullOff) {
            saw_arm_motion = true;
            assert(ef.ch_off_tick[3] >= robi::PulseUsToPca9685Tick(950) &&
                   ef.ch_off_tick[3] <= robi::PulseUsToPca9685Tick(2050));
        }
    }
    assert(saw_arm_motion);
    assert(!eng.GetStatus().busy);
    auto detached = eng.Step(on_desk, 20);
    for (auto t : detached.ch_off_tick) assert(t == robi::kPcaFullOff);
}

}  // namespace

int main() {
    TestUtf8SafeTruncateAndSanitize();
    TestDcRemovalAndVoiceLevel();
    TestSampleSyncedEmotionRing();
    TestConcurrentRingWrapAround();
    TestAdaptiveSpeechTracker();
    TestNoiseGatedUplinkAgcAndExpander();
    TestContinuousStreamingVadAndNoisyRoom();
    TestDacCursorMultiTurnEmotionsAndOddWrap();
    TestThemeColorPreservationAcrossAllEmotions();
    TestMdnsParserAndNsecBuilder();
    TestImuGesturesAndForeheadTilt();
    TestSfxSynthAndGamesEngine();
    TestMotionEngineAndSafety();
    std::printf("ALL ROBI v3.2 SYNC, IMU, SFX, GAMES & MOTION UNIT TESTS PASSED!\n");
    return 0;
}
