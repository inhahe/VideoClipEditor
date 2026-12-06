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
    // when the file has none, until it is read, or when it can't be.
    AudioBufferPtr audio;
    PeakCachePtr peaks;
    bool audioDone = false;          // the sound has been read (or there is none, or it failed)
    std::wstring soundError;         // why its sound couldn't be read (the file not at all, or its sound)
    // Whether the pictures can be decoded is known (the pictures lane checks every
    // file before, and between, thumbnails), and whether they can't (then `error` says
    // why: no decoder, or -- found making thumbnails -- one that failed).
    bool picturesChecked = false, picturesFailed = false;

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
    // does. False without an index, or past the last frame's end (no picture there:
    // the sound may run on); before pictures that start late, the stretch up to the first.
    bool frameEdges(int64_t f, int64_t& start, int64_t& next) const;
};

// Reads sources in the background and hands what it reads to the UI thread: the
// window is posted `msg` and calls drain(), which moves it into the store.
// Everything here is called on the UI thread except the workers' own loops.
//
// Two lanes, each a worker thread taking sources in the order they were asked for:
// one reads the sound, the other the pictures (thumbnails, frame times). Playback
// and export need the sound of every file they use, and a lane of its own keeps it
// from waiting behind other files' thumbnails, which on long 4K footage take a while.
// The pictures lane checks every file it has been given -- is there a decoder for its
// pictures -- before making any file's thumbnails, and between the steps of making
// them, so an export knows of a file it would come out black for without waiting for
// anything else.
class MediaStore {
public:
    MediaStore();
    ~MediaStore();
    MediaStore(const MediaStore&) = delete;
    MediaStore& operator=(const MediaStore&) = delete;

    // Start the workers; finished work wakes `notify` with `msg`.
    void start(HWND notify, UINT msg);
    // Stop the workers, abandoning what they are reading.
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
    enum Lane { kSound = 0, kPictures = 1, kLanes = 2 };
    // `serial` tells one request of a source from the next (a reload): what is still
    // being read for the one before is dropped when it is done.
    struct Job { int sourceId; std::wstring path; uint64_t generation, serial; };
    // A piece of finished work, made on a worker and applied by drain().
    struct Result {
        int sourceId = 0;
        uint64_t generation = 0, serial = 0;
        bool failed = false;
        std::wstring error;
        bool soundDone = false;           // carries the sound: what was read (null if
        AudioBufferPtr audio;             // there is none), or why it couldn't be
        PeakCachePtr peaks;
        std::wstring soundError;
        bool picturesChecked = false;     // carries whether the pictures decode
        bool picturesFailed = false;      // ...and they don't (with `failed`)
        std::vector<media::FramePtr> thumbs;   // more thumbnails, appended...
        bool replaceThumbs = false;            // ...or all of them, in place of what there was
        bool thumbsDone = false;
        bool hasFrameStarts = false;           // carries the frame index
        std::vector<int64_t> frameStarts;
    };
    void run(Lane lane);
    void readSound(const Job& job);
    void checkPictures(const Job& job);
    // Run the checks queued meanwhile (pictures lane only): called between the steps of
    // a file's thumbnails, so that a check -- what an export waits for -- never waits
    // for another file's thumbnails.
    void servePendingChecks();
    void readPictures(const Job& job);
    void post(Result&& r);
    bool cancelled(uint64_t generation) const;
    // The `keepGoing` callback long reads take (decodeFile, frameTimes): whether the
    // work of `generation` is still wanted.
    struct StillWanted {
        const MediaStore* store; uint64_t generation;
        static bool ask(void* self) {
            auto* w = (StillWanted*)self;
            return !w->store->cancelled(w->generation);
        }
    };
    // StillWanted for the pictures lane's long reads, serving pending checks as it asks.
    struct ServingChecks {
        MediaStore* store; uint64_t generation;
        static bool ask(void* self) {
            auto* w = (ServingChecks*)self;
            w->store->servePendingChecks();
            return !w->store->cancelled(w->generation);
        }
    };

    HWND notify_ = nullptr;
    UINT msg_ = 0;
    std::map<int, SourceMedia> media_;   // UI thread only
    std::map<int, uint64_t> serials_;    // UI thread only: each source's latest request
    uint64_t nextSerial_ = 1;            // UI thread only

    mutable std::mutex mtx_;
    std::condition_variable cv_;
    std::deque<Job> jobs_[kLanes];
    std::deque<Job> checks_;             // the pictures lane's checks, taken before its jobs
    std::deque<Result> done_;
    uint64_t generation_ = 1;            // bumped by clear(): older work is dropped
    bool quit_ = false;
    bool working_[kLanes] = {};
    std::thread threads_[kLanes];
};
