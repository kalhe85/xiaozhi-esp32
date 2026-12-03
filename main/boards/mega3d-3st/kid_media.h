// Media player for the kid "Listen" app: Ogg Opus songs from the assets
// partition and MP3 story pages from the internet. Plays through the stock
// AudioService (Opus packets to its decoder, decoded MP3 as PCM), so the
// chat and alarm sounds keep working; a conversation simply stops it.
#pragma once

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "kid/platform.h"

class AudioService;

class KidMedia {
public:
    explicit KidMedia(AudioService& audio);

    bool PlayAsset(const std::string& name);
    bool PlayUrl(const std::string& url, const std::string& next_url);
    void Pause();
    void Resume();
    void Stop();
    kid::Platform::MediaStatus Status();
    // Playing (not paused): keeps the device awake.
    bool Playing();

private:
    enum class Kind { kNone, kAsset, kUrl };

    AudioService& audio_;
    std::mutex mutex_;
    std::condition_variable cv_;
    TaskHandle_t task_ = nullptr;

    // What to play; a change of `job_` makes the worker drop what it does.
    uint32_t job_ = 0;
    bool job_pending_ = false;
    Kind kind_ = Kind::kNone;
    std::string source_;       // asset name or URL
    std::string next_url_;
    int resume_from_ms_ = 0;   // assets: where to start after a pause

    kid::Platform::MediaStatus status_;

    // Downloads: a queue served by one task, and the last pages fetched.
    TaskHandle_t fetch_task_ = nullptr;
    std::deque<std::string> fetch_queue_;
    std::string fetching_url_;
    std::string failed_url_;
    std::deque<std::pair<std::string, std::string>> cache_;  // url, MP3 bytes

    bool worker_busy_ = false;

    bool Start(Kind kind, const std::string& source, const std::string& next_url);
    // Drops the current job and silences what it queued.
    void Quiet();
    void StartTask();
    static void TaskEntry(void* arg);
    void Run();
    void RunAsset(uint32_t job, const std::string& name, int start_ms);
    void RunUrl(uint32_t job, const std::string& url, const std::string& next_url);
    bool Cancelled(uint32_t job);
    // Blocks until what was queued has been heard (or the job is dropped).
    void WaitPlayedOut(uint32_t job);
    void Finish(uint32_t job, bool ok);
    // Queues a download (first: before anything else queued).
    void Fetch(const std::string& url, bool first);
    static void FetchEntry(void* arg);
    void FetchLoop();
    static bool Download(const std::string& url, std::string& out);
};
