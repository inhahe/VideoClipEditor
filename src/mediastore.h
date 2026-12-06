#pragma once
#include "audio_buffer.h"
#include "media.h"
#include "model.h"
#include <windows.h>
#include <condition_variable>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// What the app has read out of a source file: its sound, the waveform of it, and a
// row of small pictures for drawing it. None of it is project data -- it can always
// be read again from the file -- so it lives here, beside the project, keyed by
// source id, and never in the undo history.
struct SourceMedia {
    enum class State { Loading, Ready, Failed };
    State state = State::Loading;
    std::wstring error;              // when Failed: why, for the user

    // The whole sound at kRate, sample 0 at time 0 of the file (decoder.h); null
    // when the file has none, or until it is read.
    AudioBufferPtr audio;
    PeakCachePtr peaks;
    bool audioDone = false;          // the sound has been read (or there is none)

    // Pictures for filmstrips, in time order, each with the time it shows at (pts,
    // source hns). Key frames first, which are as dense as the file's key frames
    // allow; replaced by exact ones where those are sparse and a file is short enough
    // to decode whole for them.
    std::vector<media::FramePtr> thumbs;
    bool thumbsDone = false;

    // Where each video frame starts, in source frames, sorted (media::frameTimes). Empty
    // for sound and stills, and until it has been read.
    std::vector<int64_t> frameStarts;

    // The thumbnail nearest to source frame `f`, or null if there is none yet.
    const media::Frame* thumbAt(int64_t f) const;
    // The frame showing at source frame `f`: where it starts and where the next one
    // does. False without an index.
    bool frameEdges(int64_t f, int64_t& start, int64_t& next) const;
};

// Reads sources in the background, one at a time on a worker thread, in the order
// they were asked for, and hands what it reads to the UI thread: the window is
// posted `msg` and calls drain(), which moves it into the store. Everything here is
// called on the UI thread except the worker's own loop.
class MediaStore {
public:
    MediaStore();
    ~MediaStore();
    MediaStore(const MediaStore&) = delete;
    MediaStore& operator=(const MediaStore&) = delete;

    // Start the worker; finished work wakes `notify` with `msg`.
    void start(HWND notify, UINT msg);
    // Stop the worker, abandoning what it is reading.
    void stop();

    // What has been read of `sourceId`, or null if it was never asked for.
    const SourceMedia* get(int sourceId) const;
    // Make sure `s` is read (again, if `reload`: the file was found elsewhere).
    // Cheap when it has been asked for already.
    void request(const Source& s, bool reload = false);
    // Forget everything, abandoning what is being read: another project is opened.
    void clear();
    // Move finished work into the store. True if anything changed (repaint).
    bool drain();
    // Whether anything is still being read.
    bool busy() const;

    // Thumbnails are read to fit in this box.
    static constexpr int kThumbW = 160, kThumbH = 90;

private:
    struct Job { int sourceId; std::wstring path; uint64_t generation; };
    // A piece of finished work, made on the worker and applied by drain().
    struct Result {
        int sourceId = 0;
        uint64_t generation = 0;
        bool failed = false;
        std::wstring error;
        bool hasAudio = false;            // carries the sound (null if there is none)
        AudioBufferPtr audio;
        PeakCachePtr peaks;
        std::vector<media::FramePtr> thumbs;   // more thumbnails, appended...
        bool replaceThumbs = false;            // ...or all of them, in place of what there was
        bool thumbsDone = false;
        bool hasFrameStarts = false;           // carries the frame index
        std::vector<int64_t> frameStarts;
    };
    void run();
    void work(const Job& job);
    void post(Result&& r);
    bool cancelled(uint64_t generation) const;

    HWND notify_ = nullptr;
    UINT msg_ = 0;
    std::map<int, SourceMedia> media_;   // UI thread only

    mutable std::mutex mtx_;
    std::condition_variable cv_;
    std::deque<Job> jobs_;
    std::deque<Result> done_;
    uint64_t generation_ = 1;            // bumped by clear(): older work is dropped
    bool quit_ = false;
    bool working_ = false;
    std::thread thread_;
};
