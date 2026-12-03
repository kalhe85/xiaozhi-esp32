#include "kid_media.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <vector>

#include <esp_heap_caps.h>
#include <esp_log.h>

#include "application.h"
#include "assets.h"
#include "audio/audio_service.h"
#include "audio/demuxer/ogg_demuxer.h"
#include "board.h"
#include "esp_ae_rate_cvt.h"
#include "esp_audio_dec.h"
#include "esp_mp3_dec.h"

namespace {

const char* TAG = "KidMedia";
constexpr size_t kMaxDownload = 3 * 1024 * 1024;
constexpr int kHttpTimeoutMs = 8000;
constexpr int kQueuedMs = 1200;  // AudioService keeps about this much Opus queued
constexpr size_t kAssetChunk = 4096;
constexpr int kPcmChunkMs = 120;
constexpr size_t kCachedPages = 3;

// A conversation (wake word, chat button) owns the speaker: stop for it.
bool ChatTookOver() {
    switch (Application::GetInstance().GetDeviceState()) {
        case kDeviceStateConnecting:
        case kDeviceStateListening:
        case kDeviceStateSpeaking:
        case kDeviceStateUpgrading:
            return true;
        default:
            return false;
    }
}

// Length of the MPEG audio frame starting at p (Layer III only), 0 if none.
// Only the MP3 decoder is linked (the generic parsers pull in every codec).
size_t Mp3FrameLength(const uint8_t* p, size_t avail) {
    static const uint16_t kRates1[] = {0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320};
    static const uint16_t kRates2[] = {0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160};
    static const uint32_t kHz[] = {44100, 48000, 32000};
    if (avail < 4 || p[0] != 0xFF || (p[1] & 0xE0) != 0xE0) return 0;
    const int version = (p[1] >> 3) & 3;  // 3: MPEG-1, 2: MPEG-2, 0: MPEG-2.5
    const int layer = (p[1] >> 1) & 3;    // 1: Layer III
    const int rate = p[2] >> 4;
    const int hz = (p[2] >> 2) & 3;
    if (version == 1 || layer != 1 || rate == 0 || rate == 15 || hz == 3) return 0;
    const bool mpeg1 = version == 3;
    const uint32_t kbps = mpeg1 ? kRates1[rate] : kRates2[rate];
    const uint32_t sample_rate = kHz[hz] >> (mpeg1 ? 0 : version == 2 ? 1 : 2);
    const uint32_t padding = (p[2] >> 1) & 1;
    return (mpeg1 ? 144000 : 72000) * kbps / sample_rate + padding;
}

// Skips an ID3v2 tag at the start of the file.
size_t SkipId3(const uint8_t* p, size_t size) {
    if (size < 10 || p[0] != 'I' || p[1] != 'D' || p[2] != '3') return 0;
    const size_t len = (size_t(p[6] & 0x7F) << 21) | (size_t(p[7] & 0x7F) << 14) |
                       (size_t(p[8] & 0x7F) << 7) | size_t(p[9] & 0x7F);
    const size_t total = 10 + len + ((p[5] & 0x10) ? 10 : 0);
    return total <= size ? total : size;
}

}  // namespace

KidMedia::KidMedia(AudioService& audio) : audio_(audio) {}

void KidMedia::StartTask() {
    if (task_) return;
    // Internal-RAM stack: the MP3 decoder and Ogg parsing run here.
    xTaskCreate(TaskEntry, "kid_media", 8192, this, 4, &task_);
}

void KidMedia::Quiet() {
    // Let the worker drop its job, then flush what it queued, so the next
    // sound (another song, an alarm) is heard at once.
    bool had_audio = false;
    for (int i = 0; i < 40; ++i) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            had_audio = had_audio || worker_busy_;
            if (!worker_busy_) break;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (had_audio && !ChatTookOver()) audio_.ResetDecoder();
}

bool KidMedia::Start(Kind kind, const std::string& source, const std::string& next_url) {
    StartTask();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ++job_;
        job_pending_ = false;
    }
    Quiet();
    std::lock_guard<std::mutex> lock(mutex_);
    ++job_;
    job_pending_ = true;
    kind_ = kind;
    source_ = source;
    next_url_ = next_url;
    resume_from_ms_ = 0;
    status_ = {};
    status_.active = true;
    status_.loading = true;
    cv_.notify_all();
    return true;
}

bool KidMedia::PlayAsset(const std::string& name) { return Start(Kind::kAsset, name, ""); }

bool KidMedia::PlayUrl(const std::string& url, const std::string& next_url) {
    return Start(Kind::kUrl, url, next_url);
}

void KidMedia::Pause() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!status_.active || status_.paused) return;
        ++job_;
        job_pending_ = false;
        status_.paused = true;
        status_.loading = false;
        resume_from_ms_ = status_.position_ms;
    }
    Quiet();
}

void KidMedia::Resume() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!status_.active || !status_.paused) return;
    ++job_;
    job_pending_ = true;
    status_.paused = false;
    // A story page starts again from its beginning (they are short).
    if (kind_ == Kind::kUrl) resume_from_ms_ = 0;
    cv_.notify_all();
}

void KidMedia::Stop() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ++job_;
        job_pending_ = false;
        kind_ = Kind::kNone;
        status_ = {};
    }
    Quiet();
}

kid::Platform::MediaStatus KidMedia::Status() {
    std::lock_guard<std::mutex> lock(mutex_);
    return status_;
}

bool KidMedia::Playing() {
    std::lock_guard<std::mutex> lock(mutex_);
    return status_.active && !status_.paused;
}

bool KidMedia::Cancelled(uint32_t job) {
    if (ChatTookOver()) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (job_ == job) {
            ++job_;
            job_pending_ = false;
            kind_ = Kind::kNone;
            status_ = {};
        }
        return true;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    return job_ != job;
}

void KidMedia::TaskEntry(void* arg) { static_cast<KidMedia*>(arg)->Run(); }

void KidMedia::Run() {
    while (true) {
        uint32_t job;
        Kind kind;
        std::string source, next_url;
        int start_ms;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            worker_busy_ = false;
            cv_.wait(lock, [this] { return job_pending_; });
            job_pending_ = false;
            worker_busy_ = true;
            job = job_;
            kind = kind_;
            source = source_;
            next_url = next_url_;
            start_ms = resume_from_ms_;
        }
        if (kind == Kind::kAsset) {
            RunAsset(job, source, start_ms);
        } else if (kind == Kind::kUrl) {
            RunUrl(job, source, next_url);
        }
    }
}

void KidMedia::Finish(uint32_t job, bool ok) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (job_ != job) return;
    kind_ = Kind::kNone;
    const int position = status_.position_ms;
    status_ = {};
    status_.finished = ok;
    status_.failed = !ok;
    status_.position_ms = position;
}

void KidMedia::WaitPlayedOut(uint32_t job) {
    while (!Cancelled(job) && !audio_.IsPlaybackIdle()) {
        vTaskDelay(pdMS_TO_TICKS(50));
    }
}

void KidMedia::RunAsset(uint32_t job, const std::string& name, int start_ms) {
    void* ptr = nullptr;
    size_t size = 0;
    if (!Assets::GetInstance().GetAssetData(name, ptr, size) || size == 0) {
        ESP_LOGE(TAG, "No asset %s", name.c_str());
        Finish(job, false);
        return;
    }
    const auto* data = static_cast<const uint8_t*>(ptr);

    int media_ms = 0;  // position of the next packet
    bool stop = false;
    auto demuxer_owner = std::make_unique<OggDemuxer>();  // big: not on the stack
    OggDemuxer& demuxer = *demuxer_owner;
    demuxer.OnPacket([&](const uint8_t* packet, int sample_rate, int frame_ms, size_t len) {
        if (stop) return;
        const int at = media_ms;
        media_ms += frame_ms;
        if (at < start_ms) return;  // resuming after a pause
        if (Cancelled(job)) {
            stop = true;
            return;
        }
        auto p = std::make_unique<AudioStreamPacket>();
        p->sample_rate = sample_rate;
        p->frame_duration = frame_ms;
        p->payload.assign(packet, packet + len);
        if (!audio_.PushPacketToDecodeQueue(std::move(p), true)) {
            stop = true;
            return;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        if (job_ == job) {
            status_.loading = false;
            status_.position_ms = std::max(0, at - kQueuedMs);
        }
    });
    demuxer.Reset();
    for (size_t off = 0; off < size && !stop; off += kAssetChunk) {
        demuxer.Process(data + off, std::min(kAssetChunk, size - off));
        if (demuxer.HasError()) {
            ESP_LOGE(TAG, "Bad Ogg in %s", name.c_str());
            Finish(job, false);
            return;
        }
    }
    if (stop || Cancelled(job)) return;
    WaitPlayedOut(job);
    if (Cancelled(job)) return;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (job_ == job) status_.position_ms = media_ms;
    }
    Finish(job, true);
}

bool KidMedia::Download(const std::string& url, std::string& out) {
    out.clear();
    auto* network = Board::GetInstance().GetNetwork();
    if (!network) return false;
    auto http = network->CreateHttp(4);
    if (!http) return false;
    http->SetTimeout(kHttpTimeoutMs);
    http->SetHeader("Accept-Encoding", "identity");
    bool ok = false;
    if (http->Open("GET", url)) {
        auto status = http->GetStatusCode();
        if (status && *status == 200) {
            const size_t length = http->GetBodyLength();
            if (length > 0 && length <= kMaxDownload) out.reserve(length);
            std::vector<char> buf(4096);
            ok = true;
            while (true) {
                auto n = http->Read(buf.data(), buf.size());
                if (!n) {
                    ok = false;
                    break;
                }
                if (*n == 0) break;
                if (out.size() + *n > kMaxDownload) {
                    ok = false;
                    break;
                }
                out.append(buf.data(), *n);
            }
            if (length > 0 && out.size() != length) ok = false;
        } else {
            ESP_LOGW(TAG, "HTTP status %d", status ? *status : -1);
        }
    }
    http->Close();
    if (!ok) out.clear();
    return ok && !out.empty();
}

void KidMedia::Fetch(const std::string& url, bool first) {
    if (url.empty()) return;
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& c : cache_) {
        if (c.first == url) return;
    }
    if (url == fetching_url_) return;
    for (const auto& q : fetch_queue_) {
        if (q == url) return;
    }
    if (first) {
        fetch_queue_.clear();  // older wishes (other pages) can wait their turn again
        fetch_queue_.push_front(url);
    } else {
        fetch_queue_.push_back(url);
    }
    failed_url_.clear();
    if (!fetch_task_) {
        xTaskCreate(FetchEntry, "kid_fetch", 6144, this, 3, &fetch_task_);
    }
    cv_.notify_all();
}

void KidMedia::FetchEntry(void* arg) { static_cast<KidMedia*>(arg)->FetchLoop(); }

void KidMedia::FetchLoop() {
    // One download at a time (each TLS session needs ~40 KB of internal RAM).
    while (true) {
        std::string url;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            cv_.wait(lock, [this] { return !fetch_queue_.empty(); });
            url = fetch_queue_.front();
            fetch_queue_.pop_front();
            fetching_url_ = url;
        }
        std::string data;
        const bool ok = Download(url, data);
        std::lock_guard<std::mutex> lock(mutex_);
        fetching_url_.clear();
        if (ok) {
            cache_.emplace_back(url, std::move(data));
            while (cache_.size() > kCachedPages) cache_.pop_front();
        } else {
            failed_url_ = url;
        }
        cv_.notify_all();
    }
}

void KidMedia::RunUrl(uint32_t job, const std::string& url, const std::string& next_url) {
    // The page usually is fetched already (asked for while the previous one
    // played); otherwise wait for it without blocking a newer request.
    Fetch(url, true);
    std::string mp3;
    bool failed = false;
    {
        std::unique_lock<std::mutex> lock(mutex_);
        while (job_ == job) {
            auto it = std::find_if(cache_.begin(), cache_.end(),
                                   [&](const auto& c) { return c.first == url; });
            if (it != cache_.end()) {
                mp3 = it->second;
                break;
            }
            if (failed_url_ == url) {
                failed_url_.clear();
                failed = true;
                break;
            }
            cv_.wait_for(lock, std::chrono::milliseconds(100));
        }
    }
    if (Cancelled(job)) return;
    if (failed || mp3.empty()) {
        ESP_LOGW(TAG, "Download failed");
        Finish(job, false);
        return;
    }
    Fetch(next_url, false);

    void* dec = nullptr;
    if (esp_mp3_dec_open(nullptr, 0, &dec) != ESP_AUDIO_ERR_OK || !dec) {
        ESP_LOGE(TAG, "No MP3 decoder");
        Finish(job, false);
        return;
    }

    const int out_rate = Board::GetInstance().GetAudioCodec()->output_sample_rate();
    esp_ae_rate_cvt_handle_t resampler = nullptr;
    int in_rate = 0, channels = 0;
    std::vector<uint8_t> frame(1152 * 2 * sizeof(int16_t));
    std::vector<int16_t> pending;  // mono, at in_rate
    int heard_ms = 0;
    bool stop = false;

    auto flush = [&](bool all) {
        if (in_rate <= 0) return;
        const size_t chunk = static_cast<size_t>(in_rate) * kPcmChunkMs / 1000;
        while (!stop && (pending.size() >= chunk || (all && !pending.empty()))) {
            const size_t n = std::min(chunk, pending.size());
            std::vector<int16_t> pcm;
            if (resampler) {
                uint32_t max_out = 0;
                esp_ae_rate_cvt_get_max_out_sample_num(resampler, n, &max_out);
                pcm.resize(max_out);
                uint32_t produced = max_out;
                esp_ae_rate_cvt_process(resampler, (esp_ae_sample_t)pending.data(), n,
                                        (esp_ae_sample_t)pcm.data(), &produced);
                pcm.resize(produced);
            } else {
                pcm.assign(pending.begin(), pending.begin() + n);
            }
            pending.erase(pending.begin(), pending.begin() + n);
            if (Cancelled(job) || !audio_.PushPcmToPlaybackQueue(std::move(pcm), true)) {
                stop = true;
                return;
            }
            heard_ms += static_cast<int>(n * 1000 / in_rate);
            std::lock_guard<std::mutex> lock(mutex_);
            if (job_ == job) {
                status_.loading = false;
                status_.position_ms = heard_ms;
            }
        }
    };

    const auto* data = reinterpret_cast<const uint8_t*>(mp3.data());
    const size_t size = mp3.size();
    size_t off = SkipId3(data, size);
    bool ok = true;
    while (!stop && off + 4 <= size) {
        size_t len = Mp3FrameLength(data + off, size - off);
        if (len == 0 || off + len > size) {
            ++off;  // not a frame here: look for the next sync
            continue;
        }
        esp_audio_dec_in_raw_t raw = {};
        raw.buffer = const_cast<uint8_t*>(data + off);
        raw.len = len;
        esp_audio_dec_out_frame_t out = {};
        out.buffer = frame.data();
        out.len = frame.size();
        esp_audio_dec_info_t info = {};
        esp_audio_err_t ret = esp_mp3_dec_decode(dec, &raw, &out, &info);
        if (ret == ESP_AUDIO_ERR_BUFF_NOT_ENOUGH) {
            frame.resize(out.needed_size);
            continue;
        }
        off += len;
        if (ret != ESP_AUDIO_ERR_OK) {
            ESP_LOGW(TAG, "MP3 frame error %d", ret);
            continue;  // skip a bad frame
        }
        if (out.decoded_size == 0) continue;
        if (in_rate == 0) {
            in_rate = info.sample_rate;
            channels = std::max<int>(1, info.channel);
            if (in_rate <= 0) {
                ok = false;
                break;
            }
            if (in_rate != out_rate) {
                esp_ae_rate_cvt_cfg_t rc = {};
                rc.src_rate = in_rate;
                rc.dest_rate = out_rate;
                rc.channel = 1;
                rc.bits_per_sample = ESP_AUDIO_BIT16;
                rc.complexity = 2;
                rc.perf_type = ESP_AE_RATE_CVT_PERF_TYPE_SPEED;
                esp_ae_rate_cvt_open(&rc, &resampler);
            }
        }
        const auto* s = reinterpret_cast<const int16_t*>(out.buffer);
        const size_t samples = out.decoded_size / sizeof(int16_t) / channels;
        for (size_t i = 0; i < samples; ++i) {
            int v = 0;
            for (int c = 0; c < channels; ++c) v += s[i * channels + c];
            pending.push_back(static_cast<int16_t>(v / channels));
        }
        flush(false);
    }
    flush(true);
    esp_mp3_dec_close(dec);
    if (resampler) esp_ae_rate_cvt_close(resampler);

    if (Cancelled(job)) return;
    if (!ok && heard_ms == 0) {
        Finish(job, false);
        return;
    }
    WaitPlayedOut(job);
    if (Cancelled(job)) return;
    Finish(job, true);
}
