// nn::audio AudioOut (FMOD's output path). Buffers appended by the game are played in order by a host
// thread; finished buffers move to a "released" list and the game's SystemEvent is signaled.
//
// Backends: AAudio on Android (blocking writes), or a real-time "null" sink elsewhere.
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <condition_variable>
#include <vector>
#include <cstring>
#include <deque>
#include <mutex>
#include <chrono>
#include <string>
#include <thread>

#include "common/log.h"
#include "common/platform.h"
#include "hle/os/os.h"
#include "hle/registry.h"
#include "runtime/runtime.h"

#if defined(__ANDROID__)
#include <aaudio/AAudio.h>
#endif

namespace {
constexpr const char* kTag = "audio";
constexpr uint32_t kOk = 0;
constexpr uint32_t kAudioInUnavailable = 153u | (1u << 9);
constexpr int kSampleRate = 48000;
constexpr int kChannels = 2;

// Guest AudioOutBuffer: our layout within the SDK's struct.
struct GuestBuffer {
    void* data;
    size_t buffer_size;
    size_t data_size;
    void* reserved;
};

// nn::audio::AudioOutParameter
struct AudioOutParameter {
    int32_t sample_rate;
    uint16_t channel_count;
    uint16_t reserved;
    uint32_t magic;
};

class AudioOut {
public:
    AudioOut(void* system_event, int channels) : event_(system_event), channels_(channels > 0 ? channels : 2) {}
    ~AudioOut() { Stop(); }

    bool Open() {
#if defined(__ANDROID__)
        // Low latency is asked for, and Android may refuse it: the Poco X6 (issue #105) gave a normal stream with
        // 80 ms bursts and 160 ms of buffer, and every sound came a quarter of a second after its action. Tried in
        // order, the first low-latency stream kept: exclusive (MMAP, the shortest path where the phone has it) at
        // 48 kHz; shared at 48 kHz; shared at the phone's own rate (a resampled stream is often what is refused:
        // the samples are converted here instead). With none, the one with the shortest bursts. All marked as a
        // game's audio (some phones send plain media through their long-buffer path).
        // The device pulls the samples through a callback (Fill) from a ring the worker thread keeps filled. With
        // blocking writes Android refused the fast path on every phone without MMAP, in our own process before the
        // audio server was asked ("AUDIO_OUTPUT_FLAG_FAST denied by client, not shared buffer and transfer =
        // TRANSFER_SYNC": the Thor's logcat): a writing stream gets it only from a thread that can call Java.
        struct Try {
            aaudio_sharing_mode_t sharing;
            int32_t rate;
        };
        const Try tries[] = {{AAUDIO_SHARING_MODE_EXCLUSIVE, kSampleRate},
                             {AAUDIO_SHARING_MODE_SHARED, kSampleRate},
                             {AAUDIO_SHARING_MODE_SHARED, AAUDIO_UNSPECIFIED}};
        AAudioStream* best = nullptr;
        aaudio_result_t last_error = AAUDIO_OK;
        for (const Try& t : tries) {
            AAudioStreamBuilder* b = nullptr;
            if (AAudio_createStreamBuilder(&b) != AAUDIO_OK) break;
            AAudioStreamBuilder_setFormat(b, AAUDIO_FORMAT_PCM_I16);
            AAudioStreamBuilder_setChannelCount(b, kChannels);
            AAudioStreamBuilder_setSampleRate(b, t.rate);
            AAudioStreamBuilder_setPerformanceMode(b, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
            AAudioStreamBuilder_setSharingMode(b, t.sharing);
            AAudioStreamBuilder_setUsage(b, AAUDIO_USAGE_GAME);
            AAudioStreamBuilder_setContentType(b, AAUDIO_CONTENT_TYPE_SONIFICATION);
            AAudioStreamBuilder_setDataCallback(b, &AudioOut::DataCallback, this);
            AAudioStreamBuilder_setErrorCallback(b, &AudioOut::ErrorCallback, this);
            AAudioStream* s = nullptr;
            const aaudio_result_t r = AAudioStreamBuilder_openStream(b, &s);
            AAudioStreamBuilder_delete(b);
            if (r != AAUDIO_OK || !s) {
                last_error = r;
                continue;
            }
            const int32_t rate = AAudioStream_getSampleRate(s);
            if (rate < 8000 || rate > 192000 || AAudioStream_getFormat(s) != AAUDIO_FORMAT_PCM_I16 ||
                AAudioStream_getChannelCount(s) != kChannels) {
                AAudioStream_close(s);
                continue;
            }
            const bool low = AAudioStream_getPerformanceMode(s) == AAUDIO_PERFORMANCE_MODE_LOW_LATENCY;
            if (!best || AAudioStream_getFramesPerBurst(s) * 1000LL / rate <
                             AAudioStream_getFramesPerBurst(best) * 1000LL / AAudioStream_getSampleRate(best)) {
                if (best) AAudioStream_close(best);
                best = s;
            } else {
                AAudioStream_close(s);
            }
            if (low) break;
        }
        {
            std::lock_guard<std::mutex> lk(stream_m_);
            stream_ = best;
            rate_ = best ? AAudioStream_getSampleRate(best) : kSampleRate;
            lost_.store(AAUDIO_OK);
            resample_pos_ = 0;
            resample_prev_[0] = resample_prev_[1] = 0;
        }
        if (!best) {
            LOGE(kTag, "AAudio openStream failed: %s", AAudio_convertResultToText(last_error));
        } else {
            // Queued ahead of the device: the stream's own buffer (two bursts on a low-latency stream, a few ms; a
            // normal stream takes a whole burst at a time: one burst and 10 ms more) and the ring (Play: 20 ms, a
            // normal stream's burst more). Both grow on underruns (GrowOnUnderrun).
            const int32_t cap = AAudioStream_getBufferCapacityInFrames(best);
            const int32_t burst = AAudioStream_getFramesPerBurst(best);
            const bool low = AAudioStream_getPerformanceMode(best) == AAUDIO_PERFORMANCE_MODE_LOW_LATENCY;
            const int32_t want = low ? 2 * burst : burst + rate_ * 10 / 1000;
            AAudioStream_setBufferSizeInFrames(best, std::min(want, cap));
            ring_limit_.store(std::min<int32_t>(kRingFrames / 2, rate_ * 20 / 1000 + (low ? 0 : burst)));
            xruns_seen_ = AAudioStream_getXRunCount(best);
            LOGI(kTag, "AAudio stream: %d Hz%s, burst %d frames (%.1f ms), buffer %d of %d frames (%.1f ms) + %.1f ms "
                 "queued, %s, %s, callback",
                 rate_, rate_ != kSampleRate ? " (resampled from 48000)" : "", burst, burst * 1000.0 / rate_,
                 AAudioStream_getBufferSizeInFrames(best), cap, AAudioStream_getBufferSizeInFrames(best) * 1000.0 / rate_,
                 ring_limit_.load() * 1000.0 / rate_,
                 low ? "low latency" : "normal (low latency refused by the phone)",
                 AAudioStream_getSharingMode(best) == AAUDIO_SHARING_MODE_EXCLUSIVE ? "exclusive" : "shared");
        }
#endif
        return true;
    }

    void Start() {
        if (running_) return;
        running_ = true;
#if defined(__ANDROID__)
        if (stream_) AAudioStream_requestStart(stream_);
#endif
        worker_ = std::thread([this] { Run(); });
#if defined(__ANDROID__)
        if (stream_ && smooth_) {
            pacing_ = true;
            pacer_ = std::thread([this] { Pace(); });
        }
#endif
    }

    void Stop() {
        {
            std::lock_guard<std::mutex> lk(m_);
            if (!running_) return;
            running_ = false;
        }
        cv_.notify_all();
        pace_cv_.notify_all();
        if (worker_.joinable()) worker_.join();
        if (pacer_.joinable()) pacer_.join();
#if defined(__ANDROID__)
        if (stream_) {
            AAudioStream_requestStop(stream_);
            AAudioStream_close(stream_);
            stream_ = nullptr;
        }
#endif
    }

    void Append(GuestBuffer* b) {
        {
            std::lock_guard<std::mutex> lk(m_);
            queued_.push_back(b);
        }
        cv_.notify_all();
    }

    GuestBuffer* PopReleased() {
        std::lock_guard<std::mutex> lk(m_);
        if (released_.empty()) return nullptr;
        GuestBuffer* b = released_.front();
        released_.pop_front();
        return b;
    }

private:
    void Run() {
        while (true) {
            GuestBuffer* b;
            {
                std::unique_lock<std::mutex> lk(m_);
                // Also wakes for a pause (the settings menu, the background) while the game sends nothing: the
                // stream is paused at once, not when the game's next buffer comes. Left running with nothing to
                // play, some phones' audio paths repeat their last few ms of samples (a loud static tone).
                while (!cv_.wait_for(lk, std::chrono::milliseconds(50),
                                     [&] { return !running_ || !queued_.empty() || dsr::platform::IsPaused(); })) {}
                if (!running_) return;
                b = queued_.empty() ? nullptr : queued_.front();
            }
            if (dsr::platform::IsPaused()) {
                // In the background: the stream is paused (silence, no audio focus held) and nothing more is
                // played or released, so the game's audio thread waits too.
#if defined(__ANDROID__)
                if (stream_) AAudioStream_requestPause(stream_);
#endif
                dsr::platform::WaitWhilePaused();
#if defined(__ANDROID__)
                if (stream_) AAudioStream_requestStart(stream_);
#endif
            }
            if (!b) continue;  // woken by the pause alone
            const size_t frames = b->data_size / (sizeof(int16_t) * size_t(channels_));
            const int16_t* pcm = ToStereo(static_cast<const int16_t*>(b->data), frames);
            Report(pcm, frames);
            const uint64_t played = Play(pcm, frames);  // in the stream's frames (its rate)
#if defined(__ANDROID__)
            written_ = ring_w_.load(std::memory_order_relaxed);  // what reached the ring (a reopen drops the rest)
            (void)played;
#else
            written_ += played;
#endif
            bool now_released = false;
            {
                std::lock_guard<std::mutex> lk(m_);
                queued_.pop_front();
                if (Smooth()) {
                    accepted_.push_back({b, written_});
                } else {
                    released_.push_back(b);
                    now_released = true;
                }
            }
            if (now_released) Released(1);
            pace_cv_.notify_all();
        }
    }

    // Buffer release timing. Android takes audio in bursts (tens of ms of samples at once on a normal-mode
    // stream), and the game was told a buffer was done the moment its samples were accepted: release times came
    // in clumps. Games that time video by audio progress (the opening movie) then showed frames in bursts and
    // held them. Accepted buffers are now released when a smoothly interpolated read position (the device's
    // read counter, advanced at the sample rate between its steps, capped at one burst ahead) says the device
    // has room for them: the same moment on average, without the clumps.
    struct Accepted {
        GuestBuffer* b;
        uint64_t end;  // frames written up to and including this buffer
    };
    bool Smooth() const { return pacing_; }  // the pacer thread runs (it also copes with the stream going away)
    void Released(int n) {
        TraceReleases(n);
        if (event_) dsr::hle::os::SignalSystemEvent(event_);
    }
    void Pace() {
#if defined(__ANDROID__)
        int64_t last_read = -1;
        std::chrono::steady_clock::time_point last_change{};
        for (;;) {
            {
                std::unique_lock<std::mutex> lk(m_);
                pace_cv_.wait_for(lk, std::chrono::milliseconds(2));
                if (!running_) {
                    for (const Accepted& a : accepted_) released_.push_back(a.b);
                    accepted_.clear();
                    return;
                }
                if (accepted_.empty()) continue;
            }
            const auto now = std::chrono::steady_clock::now();
            int64_t read;
            int32_t burst, buffer, rate;
            {
                // The worker thread may replace the stream (Reopen): read it under the lock. No stream: the
                // accepted buffers are released at once (Play consumes the samples in real time meanwhile).
                std::lock_guard<std::mutex> lk(stream_m_);
                if (!stream_) {
                    int n = 0;
                    {
                        std::lock_guard<std::mutex> lk2(m_);
                        for (const Accepted& a : accepted_) released_.push_back(a.b);
                        n = int(accepted_.size());
                        accepted_.clear();
                    }
                    if (n) Released(n);
                    continue;
                }
                rate = rate_;
                burst = std::max<int32_t>(1, AAudioStream_getFramesPerBurst(stream_));
                buffer = std::max<int32_t>(1, ring_limit_.load(std::memory_order_relaxed));
                read = int64_t(ring_r_.load(std::memory_order_acquire));  // taken by the device (Fill)
            }
            if (read != last_read) {
                last_read = read;
                last_change = now;
            }
            const double since = std::chrono::duration<double>(now - last_change).count();
            const double pos = double(read) + std::min(double(burst), since * rate);
            int n = 0;
            {
                std::lock_guard<std::mutex> lk(m_);
                while (!accepted_.empty() && double(accepted_.front().end) <= pos + buffer) {
                    released_.push_back(accepted_.front().b);
                    accepted_.pop_front();
                    n++;
                }
            }
            if (n) Released(n);
        }
#endif
    }
    // Diagnostics (movie stutter): intervals between the first releases of each stream, logged once.
    std::chrono::steady_clock::time_point trace_last_{};
    std::string trace_;
    int traced_ = 0;
    void TraceReleases(int n) {
        if (traced_ >= 120) return;
        const auto now = std::chrono::steady_clock::now();
        if (traced_ > 0) {
            char b[24];
            snprintf(b, sizeof(b), " %.0f%s", std::chrono::duration<double, std::milli>(now - trace_last_).count(),
                     n > 1 ? ("x" + std::to_string(n)).c_str() : "");
            trace_ += b;
        }
        trace_last_ = now;
        if (++traced_ == 120)
            LOGI(kTag, "audio out (%d ch) buffer releases, ms apart (xN: N at once):%s", channels_, trace_.c_str());
    }

    // The game may open the output with 1, 2 or 6 (5.1: FL FR FC LFE BL BR) channels; the host stream is
    // always stereo.
    const int16_t* ToStereo(const int16_t* in, size_t frames) {
        if (channels_ == 2) return in;
        stereo_.resize(frames * 2);
        for (size_t i = 0; i < frames; i++) {
            const int16_t* f = in + i * size_t(channels_);
            int l, r;
            if (channels_ == 1) {
                l = r = f[0];
            } else if (channels_ >= 6) {
                const float c = 0.7071f * f[2], lfe = 0.5f * f[3];
                l = int(f[0] + c + 0.7071f * f[4] + lfe);
                r = int(f[1] + c + 0.7071f * f[5] + lfe);
            } else {
                l = f[0];
                r = f[1];
            }
            stereo_[2 * i] = int16_t(std::clamp(l, -32768, 32767));
            stereo_[2 * i + 1] = int16_t(std::clamp(r, -32768, 32767));
        }
        return stereo_.data();
    }

    // Every ~10 s of audio, log how many buffers were played and their peak level, so "no sound" can
    // be told apart from "the game produces only silence".
    void Report(const int16_t* pcm, size_t frames) {
        for (size_t i = 0; i < frames * 2; i++) peak_ = std::max(peak_, std::abs(int(pcm[i])));
        frames_played_ += frames;
        buffers_played_++;
        if (frames_played_ >= next_report_) {
            int32_t xruns = 0;
#if defined(__ANDROID__)
            if (stream_) xruns = AAudioStream_getXRunCount(stream_) + int32_t(ring_underruns_.load());
#endif
            LOGI(kTag, "audio out (%d ch): %llu buffers, %.1f s played, peak level %d/32767 (%s), %d underruns",
                 channels_, (unsigned long long)buffers_played_, double(frames_played_) / kSampleRate, peak_,
                 peak_ < 64 ? "silence" : "sound", xruns);
            next_report_ = frames_played_ + 10 * kSampleRate;
            peak_ = 0;
        }
    }

    // Plays 48 kHz stereo samples: into the ring the device's callback takes them from, waiting while it holds
    // ring_limit_ frames. Returns how many frames that was at the stream's rate (written_ counts those).
    uint64_t Play(const int16_t* pcm, size_t frames) {
        uint64_t out_frames = frames;
#if defined(__ANDROID__)
        if (const aaudio_result_t e = lost_.load(); e != AAUDIO_OK && stream_) {
            // Error callback (output device changed: headphones, Bluetooth, the audio server restarting its tracks):
            // the stream never works again; a new one on the current device.
            Reopen(AAudio_convertResultToText(e));
        } else if (!stream_) {
            Reopen("no stream");  // a reopen that failed earlier: tried again now and then
        }
        if (stream_) {
            if (rate_ != kSampleRate) pcm = Resample(pcm, frames, &frames);
            out_frames = frames;
            auto last_progress = std::chrono::steady_clock::now();
            uint64_t last_r = ring_r_.load(std::memory_order_acquire);
            while (frames) {
                const uint64_t w = ring_w_.load(std::memory_order_relaxed), r = ring_r_.load(std::memory_order_acquire);
                const int64_t space = int64_t(ring_limit_.load(std::memory_order_relaxed)) - int64_t(w - r);
                if (space <= 0) {
                    const auto now = std::chrono::steady_clock::now();
                    if (r != last_r) {
                        last_r = r;
                        last_progress = now;
                    } else if (now - last_progress > std::chrono::milliseconds(300) || lost_.load() != AAUDIO_OK) {
                        // No callbacks for 300 ms (a stream that stopped without an error): a new stream; the rest of
                        // this buffer is dropped.
                        const aaudio_result_t e = lost_.load();
                        Reopen(e != AAUDIO_OK ? AAudio_convertResultToText(e) : "no callbacks");
                        break;
                    }
                    std::this_thread::sleep_for(std::chrono::microseconds(1000));
                    continue;
                }
                const size_t n = std::min(frames, size_t(space));
                for (size_t i = 0; i < n; i++) {
                    const size_t at = size_t((w + i) & (kRingFrames - 1)) * 2;
                    ring_[at] = pcm[i * 2];
                    ring_[at + 1] = pcm[i * 2 + 1];
                }
                ring_w_.store(w + n, std::memory_order_release);
                pcm += n * kChannels;
                frames -= n;
            }
            if (stream_) GrowOnUnderrun();
            return out_frames;
        }
        // No stream: the samples are dropped (the ring keeps pace with what was played), consumed in real time below.
        ring_w_.fetch_add(frames, std::memory_order_relaxed);
        ring_r_.store(ring_w_.load(std::memory_order_relaxed), std::memory_order_release);
#endif
        (void)pcm;
        // No stream (null sink, or a write that failed): the samples are consumed in real time, so the game's audio
        // thread keeps its pace. Returning at once made it hand over buffers as fast as it could (a busy thread).
        if (frames) std::this_thread::sleep_for(std::chrono::microseconds(frames * 1'000'000 / kSampleRate));
        return out_frames;
    }

#if defined(__ANDROID__)
    // ---- the device's side (AAudio's callback thread: no locks, no allocation) ----
    static constexpr uint64_t kRingFrames = 16384;  // 341 ms at 48 kHz
    std::vector<int16_t> ring_ = std::vector<int16_t>(kRingFrames * 2);
    std::atomic<uint64_t> ring_w_{0}, ring_r_{0};  // frames written by Play / taken by Fill, ever
    std::atomic<int32_t> ring_limit_{960};         // frames Play keeps queued in the ring at most
    std::atomic<uint32_t> ring_underruns_{0};
    std::atomic<aaudio_result_t> lost_{AAUDIO_OK};  // set by the error callback
    bool had_data_ = false;                         // Fill: the previous callback found samples
    static aaudio_data_callback_result_t DataCallback(AAudioStream*, void* user, void* data, int32_t n) {
        static_cast<AudioOut*>(user)->Fill(static_cast<int16_t*>(data), n);
        return AAUDIO_CALLBACK_RESULT_CONTINUE;
    }
    static void ErrorCallback(AAudioStream*, void* user, aaudio_result_t error) {
        static_cast<AudioOut*>(user)->lost_.store(error == AAUDIO_OK ? AAUDIO_ERROR_DISCONNECTED : error);
    }
    void Fill(int16_t* out, int32_t n) {
        const uint64_t r = ring_r_.load(std::memory_order_relaxed), w = ring_w_.load(std::memory_order_acquire);
        const size_t k = size_t(std::min<uint64_t>(w - r, uint64_t(std::max(0, n))));
        for (size_t i = 0; i < k; i++) {
            const size_t at = size_t((r + i) & (kRingFrames - 1)) * 2;
            out[i * 2] = ring_[at];
            out[i * 2 + 1] = ring_[at + 1];
        }
        if (k < size_t(n)) {
            memset(out + k * 2, 0, (size_t(n) - k) * 2 * sizeof(int16_t));
            if (k > 0 || had_data_) ring_underruns_.fetch_add(1, std::memory_order_relaxed);  // ran dry mid-sound
        }
        had_data_ = k == size_t(n);
        ring_r_.store(r + k, std::memory_order_release);
    }
#endif

#if defined(__ANDROID__)
    // 48 kHz -> the stream's rate, linear interpolation between neighbouring frames (the position and the last frame
    // carried over from buffer to buffer).
    int32_t rate_ = kSampleRate;
    double resample_pos_ = 0;  // in input frames, from the previous buffer's last frame (-1 .. 0 = between them)
    int16_t resample_prev_[2] = {0, 0};
    std::vector<int16_t> resampled_;
    const int16_t* Resample(const int16_t* in, size_t frames, size_t* out_frames) {
        const double step = double(kSampleRate) / double(rate_);
        resampled_.clear();
        resampled_.reserve(size_t(double(frames) / step + 4) * 2);
        double t = resample_pos_;
        auto at = [&](long i, int c) -> int { return i < 0 ? resample_prev_[c] : in[size_t(i) * 2 + size_t(c)]; };
        while (frames && t <= double(frames) - 1.0) {
            const long i = long(std::floor(t));
            const double f = t - double(i);
            for (int c = 0; c < 2; c++) {
                const int a = at(i, c), b = i + 1 < long(frames) ? at(i + 1, c) : a;
                resampled_.push_back(int16_t(std::lround(a + (b - a) * f)));
            }
            t += step;
        }
        if (frames) {
            resample_pos_ = t - double(frames);  // relative to this buffer's last frame, which becomes "previous"
            resample_prev_[0] = in[(frames - 1) * 2];
            resample_prev_[1] = in[(frames - 1) * 2 + 1];
        }
        *out_frames = resampled_.size() / 2;
        return resampled_.data();
    }
    // Underruns (a click or a gap): the device's own (the stream's buffer grows by a burst, up to its capacity and
    // 60 ms) or the ring's (the game's samples came late: the ring keeps 5 ms more, up to 120 ms).
    int32_t xruns_seen_ = 0;
    uint32_t ring_underruns_seen_ = 0;
    int grows_logged_ = 0;
    void GrowOnUnderrun() {
        const int32_t xr = AAudioStream_getXRunCount(stream_);
        if (xr > xruns_seen_) {
            xruns_seen_ = xr;
            const int32_t size = AAudioStream_getBufferSizeInFrames(stream_);
            const int32_t limit = std::min(AAudioStream_getBufferCapacityInFrames(stream_), rate_ * 60 / 1000);
            if (size < limit) {
                const int32_t grow = std::max(AAudioStream_getFramesPerBurst(stream_), 1);
                AAudioStream_setBufferSizeInFrames(stream_, std::min(limit, size + grow));
                if (grows_logged_++ < 8)
                    LOGI(kTag, "audio underrun in the device (%d so far): stream buffer %.1f -> %.1f ms", xr,
                         size * 1000.0 / rate_, AAudioStream_getBufferSizeInFrames(stream_) * 1000.0 / rate_);
            }
        } else if (xr < xruns_seen_) {
            xruns_seen_ = xr;  // a new stream
        }
        const uint32_t ru = ring_underruns_.load(std::memory_order_relaxed);
        if (ru != ring_underruns_seen_) {
            ring_underruns_seen_ = ru;
            const int32_t size = ring_limit_.load(std::memory_order_relaxed);
            const int32_t limit = std::min<int32_t>(kRingFrames / 2, rate_ * 120 / 1000);
            if (size < limit) {
                ring_limit_.store(std::min(limit, size + rate_ * 5 / 1000), std::memory_order_relaxed);
                if (grows_logged_++ < 8)
                    LOGI(kTag, "audio underrun, the game's samples late (%u so far): %.1f -> %.1f ms queued", ru,
                         size * 1000.0 / rate_, ring_limit_.load() * 1000.0 / rate_);
            }
        }
    }
#endif

#if defined(__ANDROID__)
    // Closes the stream and opens a new one on the current output device, at most every 500 ms (a device with no
    // output at all would otherwise be retried for every buffer). True if a new stream is playing.
    bool Reopen(const char* why) {
        const auto now = std::chrono::steady_clock::now();
        if (now - last_reopen_ < std::chrono::milliseconds(500)) return false;
        last_reopen_ = now;
        AAudioStream* old;
        {
            std::lock_guard<std::mutex> lk(stream_m_);
            old = stream_;
            stream_ = nullptr;
        }
        if (old) {
            AAudioStream_requestStop(old);
            AAudioStream_close(old);
        }
        Open();
        if (!stream_) {
            if (reopens_failed_++ < 5) LOGW(kTag, "AAudio stream lost (%s): no new stream yet; retrying", why);
            return false;
        }
        AAudioStream_requestStart(stream_);
        reopens_++;
        LOGI(kTag, "AAudio stream lost (%s): a new stream was opened (%d so far)", why, reopens_);
        return true;
    }
#endif

    void* event_;
    int channels_;
    std::vector<int16_t> stereo_;
    uint64_t frames_played_ = 0, buffers_played_ = 0, next_report_ = 0;
    int peak_ = 0;
    std::mutex m_;
    std::condition_variable cv_;
    std::deque<GuestBuffer*> queued_, released_;
    std::deque<Accepted> accepted_;  // written to the device, not yet released (smoothing)
    std::condition_variable pace_cv_;
    std::thread pacer_;
    uint64_t written_ = 0;
    bool smooth_ = dsr::GetRuntime().config.audio_smooth;
    bool pacing_ = false;
    std::thread worker_;
    bool running_ = false;
#if defined(__ANDROID__)
    // Written by the worker thread (Open / Reopen), read by Pace: swapped under stream_m_.
    AAudioStream* stream_ = nullptr;
    std::mutex stream_m_;
    int reopens_ = 0, reopens_failed_ = 0;
    std::chrono::steady_clock::time_point last_reopen_{};
#endif
};

AudioOut* Out(void* guest) { return *static_cast<AudioOut**>(guest); }
}  // namespace

HLE_FUNC(_ZN2nn5audio27InitializeAudioOutParameterEPNS0_17AudioOutParameterE, void, audio_InitializeAudioOutParameter,
         (AudioOutParameter * p)) {
    p->sample_rate = kSampleRate;
    p->channel_count = kChannels;
    p->reserved = 0;
    p->magic = 0x1234abcd;
}
// AudioOut* is the game's object; its first 8 bytes hold our host pointer. SystemEvent* (nn::os::SystemEvent
// class) begins with a SystemEventType.
HLE_FUNC(_ZN2nn5audio19OpenDefaultAudioOutEPNS0_8AudioOutEPNS_2os11SystemEventERKNS0_17AudioOutParameterE, uint32_t,
         audio_OpenDefaultAudioOut, (void* out, void* system_event, const AudioOutParameter* p)) {
    LOGI(kTag, "OpenDefaultAudioOut(rate=%d ch=%u)", p->sample_rate, p->channel_count);
    if (system_event) dsr::hle::os::InitSystemEvent(system_event, true, false);
    auto* ao = new AudioOut(system_event, p->channel_count);
    ao->Open();
    *static_cast<AudioOut**>(out) = ao;
    return kOk;
}
HLE_FUNC(_ZN2nn5audio13StartAudioOutEPNS0_8AudioOutE, uint32_t, audio_StartAudioOut, (void* out)) {
    Out(out)->Start();
    return kOk;
}
HLE_FUNC(_ZN2nn5audio12StopAudioOutEPNS0_8AudioOutE, void, audio_StopAudioOut, (void* out)) { Out(out)->Stop(); }
HLE_FUNC(_ZN2nn5audio13CloseAudioOutEPNS0_8AudioOutE, void, audio_CloseAudioOut, (void* out)) {
    delete Out(out);
    *static_cast<AudioOut**>(out) = nullptr;
}
HLE_FUNC(_ZN2nn5audio21SetAudioOutBufferInfoEPNS0_14AudioOutBufferEPvmm, void, audio_SetAudioOutBufferInfo,
         (GuestBuffer * b, void* data, size_t size, size_t data_size)) {
    b->data = data;
    b->buffer_size = size;
    b->data_size = data_size;
    b->reserved = nullptr;
}
HLE_FUNC(_ZN2nn5audio28GetAudioOutBufferDataPointerEPKNS0_14AudioOutBufferE, void*, audio_GetAudioOutBufferDataPointer,
         (const GuestBuffer* b)) {
    return b->data;
}
HLE_FUNC(_ZN2nn5audio20AppendAudioOutBufferEPNS0_8AudioOutEPNS0_14AudioOutBufferE, bool, audio_AppendAudioOutBuffer,
         (void* out, GuestBuffer* b)) {
    Out(out)->Append(b);
    return true;
}
HLE_FUNC(_ZN2nn5audio25GetReleasedAudioOutBufferEPNS0_8AudioOutE, GuestBuffer*, audio_GetReleasedAudioOutBuffer,
         (void* out)) {
    return Out(out)->PopReleased();
}

// ---- AudioIn (microphone): report no devices ----------------------------------------------------------
HLE_FUNC(_ZN2nn5audio12ListAudioInsEPNS0_11AudioInInfoEi, int, audio_ListAudioIns, (void*, int)) { return 0; }
HLE_FUNC(_ZN2nn5audio26InitializeAudioInParameterEPNS0_16AudioInParameterE, void, audio_InitializeAudioInParameter,
         (AudioOutParameter * p)) {
    p->sample_rate = kSampleRate;
    p->channel_count = 1;
}
HLE_FUNC(_ZN2nn5audio11OpenAudioInEPNS0_7AudioInEPKcRKNS0_16AudioInParameterE, uint32_t, audio_OpenAudioIn,
         (void*, const char*, const void*)) {
    return kAudioInUnavailable;
}
HLE_FUNC(_ZN2nn5audio12StartAudioInEPNS0_7AudioInE, uint32_t, audio_StartAudioIn, (void*)) { return kAudioInUnavailable; }
HLE_FUNC(_ZN2nn5audio11StopAudioInEPNS0_7AudioInE, void, audio_StopAudioIn, (void*)) {}
HLE_FUNC(_ZN2nn5audio12CloseAudioInEPNS0_7AudioInE, void, audio_CloseAudioIn, (void*)) {}
HLE_FUNC(_ZN2nn5audio24GetReleasedAudioInBufferEPNS0_7AudioInE, void*, audio_GetReleasedAudioInBuffer, (void*)) {
    return nullptr;
}
HLE_FUNC(_ZN2nn5audio19AppendAudioInBufferEPNS0_7AudioInEPNS0_13AudioInBufferE, bool, audio_AppendAudioInBuffer,
         (void*, void*)) {
    return false;
}
HLE_ALIAS(_ZN2nn5audio20SetAudioInBufferInfoEPNS0_13AudioInBufferEPvmm, audio_SetAudioOutBufferInfo);
HLE_ALIAS(_ZN2nn5audio27GetAudioInBufferDataPointerEPKNS0_13AudioInBufferE, audio_GetAudioOutBufferDataPointer);
HLE_FUNC(_ZN2nn5audio20GetAudioInSampleRateEPKNS0_7AudioInE, int, audio_GetAudioInSampleRate, (const void*)) {
    return kSampleRate;
}
HLE_FUNC(_ZN2nn5audio22GetAudioInChannelCountEPKNS0_7AudioInE, int, audio_GetAudioInChannelCount, (const void*)) {
    return 1;
}
HLE_FUNC(_ZN2nn5audio22GetAudioInSampleFormatEPKNS0_7AudioInE, int, audio_GetAudioInSampleFormat, (const void*)) {
    return 2;  // SampleFormat_PcmInt16
}
