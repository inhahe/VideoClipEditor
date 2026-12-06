#pragma once
#include "media.h"
#include "plan.h"
#include <windows.h>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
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

    // The frame to draw at time `t` of what is being shown: the one decoded for it,
    // or while that is still coming, the last one drawn. Null for black (nothing
    // there, or nothing decoded yet). `exact` says whether it is the frame for `t`.
    media::FramePtr frameFor(int64_t t, bool* exact = nullptr);

    // Files that couldn't be opened for pictures, by source id, with why: the
    // viewer says so instead of showing black without a word.
    std::wstring problem(int sourceId) const;

private:
    struct Out {
        int64_t start = 0, end = 0;   // when it shows, in the picture's time
        media::FramePtr frame;        // null: black
        bool exact = true;            // false: a key frame shown while the exact one decodes
    };
    void run();
    // Decode what shows at `t` of `pic`; `quick` takes the key frame instead.
    Out produce(const Picture& pic, int64_t t, bool quick);
    media::Reader* reader(int sourceId, const std::wstring& path);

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
    uint64_t queueFor_ = 0;          // the request the queue was decoded for
    media::FramePtr lastShown_;
    std::map<int, std::wstring> problems_;
    std::thread thread_;

    // The worker's own: open files, least recently used first.
    struct Open { int sourceId; std::unique_ptr<media::Reader> rd; };
    std::deque<Open> readers_;
    uint64_t readersBox_ = 0;
};
