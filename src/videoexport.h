#pragma once
#include "engine.h"
#include "media.h"
#include "plan.h"
#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <vector>

// Writing video files: an MP4 of H.264 pictures and AAC sound, through Media
// Foundation's Sink Writer (which uses the graphics card's encoder when there is
// one).
namespace vexport {

struct Options {
    int width = 1920, height = 1080;      // even: the encoder works in 2x2 blocks
    int fpsNum = 30, fpsDen = 1;
    int videoKbps = 10000;
    int audioKbps = 192;                  // AAC takes 96, 128, 160 or 192
    bool audio = true;                    // write a sound track
    int keyframeSpacing = 0;              // frames between key frames; 0: the encoder's choice
};

// A sensible bit rate for a picture of this size and rate at `quality` 0 (small
// file) .. 2 (high): bits per pixel per frame of 0.07 / 0.12 / 0.2.
int suggestedKbps(int width, int height, int fpsNum, int fpsDen, int quality);

// `w` x `h` made the largest size of its shape, no larger, that Windows' own H.264
// encoder takes: 4096 a side at most, and level 5.2's 36,864 macroblocks (4096 x 2304);
// even. A graphics card's encoder may take more, and an export tries it first, but the
// software one is what every PC has and what a default must fit: a camera's 6000 x 4000
// photo, or a 5K video, is refused as it is.
void fitEncoder(int& w, int& h);

// The low level: frames and sound in, an MP4 out. Times are the caller's, in hns.
// The file is written to its scratch file beside `path` (mfio::exportScratch) and
// moved there by finish() (mfio::finishExport):
// until then, whatever is at `path` -- an earlier export being replaced -- is left
// alone, and a failed or cancelled export takes nothing with it.
class VideoWriter {
public:
    VideoWriter();
    ~VideoWriter();
    VideoWriter(const VideoWriter&) = delete;
    VideoWriter& operator=(const VideoWriter&) = delete;
    bool open(const std::wstring& path, const Options& o, std::wstring* err);
    // One picture of exactly width x height, top-down 0xFFRRGGBB.
    bool writeVideo(const uint32_t* px, int64_t timeHns, int64_t durHns);
    // Interleaved stereo float at 48 kHz; clamped to full scale and written as 16-bit.
    bool writeAudio(const float* stereo, int frames, int64_t timeHns);
    // Complete the file and put it at `path` -- or, where that can't be replaced, beside
    // it under `keptAs` (mfio::finishExport).
    bool finish(std::wstring* err, std::wstring* keptAs = nullptr);
    // Drop what was written: a cancelled or failed export leaves nothing behind.
    void abandon();
private:
    struct Impl;
    std::unique_ptr<Impl> d_;
};

// Everything an export needs, gathered on the UI thread, so the thread that writes
// the file touches nothing of the project.
struct Job {
    Options opts;
    std::wstring path;
    std::vector<plan::VideoSpan> video;   // what shows when (plan.h)
    std::map<int, std::wstring> paths;    // source id -> file
    std::vector<TimelineSegment> audio;   // what sounds when, as playback mixes it
    int64_t length = 0;                   // project frames
};

// Write `job` to its file: each frame of the picture's frame grid as the spans show
// it, fitted into the frame and centred (black around a picture of another shape),
// and the sound mixed as playback mixes it. `cancel` stops it (nothing is left of
// what was written; VideoWriter); `progress` runs 0..1. `report`, if given, says
// what the file holds that the caller may want to know of. Synchronous -- Exporter runs
// it on a thread.
struct Report {
    float peak = 0.0f;              // the sound's loudest sample before the clamp to full
                                    // scale: past 1, the file's sound is clipped there
    std::vector<int> unreadable;    // sources whose pictures couldn't be decoded: black there
    std::wstring keptAs;            // where the file went, the path asked for being in use; empty if there
};
bool render(const Job& job, const std::atomic<bool>* cancel, std::atomic<double>* progress,
            std::wstring* err, Report* report = nullptr);

// The sources whose pictures `job` shows that can't be decoded, each opened as render
// opens it -- at the export's size -- and closed again: source id -> why. What the
// export would come out black for, to be told before it is written. `cancel` stops it
// (what was found so far is returned); `progress` runs 0..1.
std::map<int, std::wstring> unreadablePictures(const Job& job, const std::atomic<bool>* cancel,
                                               std::atomic<double>* progress);

// render() on a thread of its own, for the window to watch.
class Exporter {
public:
    ~Exporter();
    void start(Job job);
    bool running() const { return running_.load(); }
    double progress() const { return progress_.load(); }
    void cancel() { cancel_.store(true); }
    bool cancelled() const { return cancel_.load(); }
    // Once it has stopped: whether the file was written, and if not, why; and what
    // render reported of it.
    bool ok() const { return ok_; }
    const std::wstring& error() const { return err_; }
    const Report& report() const { return report_; }
    void join() { if (thread_.joinable()) thread_.join(); }
private:
    std::thread thread_;
    std::atomic<bool> running_{ false }, cancel_{ false };
    std::atomic<double> progress_{ 0.0 };
    bool ok_ = false;
    std::wstring err_;
    Report report_;
};

} // namespace vexport
