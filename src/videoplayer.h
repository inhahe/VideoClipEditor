#pragma once
#include "media.h"
#include "plan.h"
#include <windows.h>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>

// The pictures the viewer shows, decoded on a thread of their own.
//
// The window says what is being shown -- a Picture: the spans of a clip or of the
// timeline (plan.h) and the files they come from -- and where in it, and whether
// it is playing. Playing, the worker decodes ahead along the spans, a few frames,
// so the viewer always has the frame for the moment the sound has reached; paused,
// it decodes the one frame asked for -- first the key frame before it, which is
// quick, and then the exact frame. Asked for something else meanwhile (scrubbing),
// it drops what it was doing for the newest request.
//
// The window posts nothing to it but requests, and takes frames back with
// frameFor(); when a frame it may be waiting for is ready, the worker posts `msg`.
class VideoPlayer {
public:
    // What is being shown. Immutable once handed over; a new one replaces it.
    struct Picture {
        std::vector<plan::VideoSpan> spans;     // in the time being played
        std::map<int, std::wstring> paths;      // source id -> file
        int64_t length = 0;                     // where it ends
    };
    using PicturePtr = std::shared_ptr<const Picture>;

    VideoPlayer();
    ~VideoPlayer();
    VideoPlayer(const VideoPlayer&) = delete;
    VideoPlayer& operator=(const VideoPlayer&) = delete;

    void start(HWND notify, UINT msg);
    void stop();

    // Show `pic` at time `t`; `playing` decodes ahead from there.
    void show(PicturePtr pic, int64_t t, bool playing);
    // Decode to fit this box (the viewer's size in pixels). Changing it reopens the
    // files, so the window only changes it once a resize has settled.
    void setBox(int w, int h);

    // The frame to draw at time `t` of what is being shown: the one decoded for it, or
    // while that is still coming, the newest one there is whose time has passed (which
    // may never have been returned before: frames go by unseen when the decoder is
    // behind). Null for black (nothing there, or nothing decoded yet). `exact` says
    // whether it is the frame for `t`.
    media::FramePtr frameFor(int64_t t, bool* exact = nullptr);

    // Why source `sourceId` at `path` couldn't be opened for pictures, if it couldn't:
    // the viewer says so instead of showing black without a word. Empty if it opened,
    // or hasn't been tried at that path.
    std::wstring problem(int sourceId, const std::wstring& path) const;

    // Open source `sourceId` afresh when it is next shown: its file was located, maybe
    // at the path it had (a file put back). What is shown is decoded again.
    void reload(int sourceId);
    // Close every file, forget why any couldn't be opened, and drop what is shown:
    // another project, whose source ids are its own. Nothing shows until show().
    void forgetAll();

    // For the selftest: each frame the worker produces while playing takes `ms` more
    // (Sleep's: up to a 15.6 ms tick longer), so the clock has moved on before it is
    // out -- which the selftest's small video does not otherwise do reliably. It slows
    // each picture, not each frame decoded: the frames decoded forward through on the
    // way to one cost nothing extra (see known-issues.md). 0 or less: no slowing.
    void slowDecodingForTest(int ms) { slowMs_ = ms; }
    // For the selftest: how many pictures the worker has produced while playing, so far
    // -- what a playing picture could have shown, however busy the machine was.
    int producedForTest() const { return produced_; }

private:
    struct Out {
        int64_t start = 0, end = 0;   // when it shows, in the picture's time
        media::FramePtr frame;        // null: black
        bool exact = true;            // false: a key frame shown while the exact one decodes
    };
    void run();
    // Decode what shows at `t` of `pic`; `quick` takes the key frame instead.
    Out produce(const Picture& pic, int64_t t, bool quick);
    // The open reader for source `sourceId` at `path`, opening it if need be; null if
    // it won't open (remembered, with why, in problems_).
    media::Reader* reader(int sourceId, const std::wstring& path);
    // Close the readers reload() and forgetAll() asked to (worker only, before it
    // decodes anything).
    void dropForgotten();

    HWND notify_ = nullptr;
    UINT msg_ = 0;

    mutable std::mutex mtx_;
    std::condition_variable cv_;
    bool quit_ = false;
    PicturePtr pic_;
    int64_t target_ = 0;
    bool playing_ = false;
    uint64_t request_ = 0;           // bumped by every show(): the worker's "anything new?"
    int boxW_ = 1280, boxH_ = 720;
    uint64_t boxGen_ = 0;
    std::deque<Out> queue_;          // decoded, in time order, for what is shown now
    // What frameFor returns when the queue has nothing for the time asked: the newest
    // frame whose time has passed -- the one it returned last, or a newer one that went
    // by unseen (passed while queued, or out after its time). Null: black.
    media::FramePtr lastShown_;
    struct Problem { std::wstring path, why; };
    std::map<int, Problem> problems_;   // by source id: the path that wouldn't open, and why
    std::set<int> forget_;              // source ids whose readers are to be closed (reload)
    bool forgetAll_ = false;            // every reader is to be closed (forgetAll)
    std::atomic<int> slowMs_{ 0 };      // slowDecodingForTest
    std::atomic<int> produced_{ 0 };    // producedForTest
    std::thread thread_;

    // The worker's own: open files, least recently used first. A source id names a
    // file only within a project, and a located source keeps its id, so a reader is
    // found by both.
    struct Open { int sourceId; std::wstring path; std::unique_ptr<media::Reader> rd; };
    std::deque<Open> readers_;
    uint64_t readersBox_ = 0;
};
