#pragma once
#include <windows.h>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

// Reading pictures out of media files: what a file holds (probe), and its frames at
// a given time, scaled to a given size (Reader). Video goes through Media
// Foundation's Source Reader, on the GPU when there is one that will decode it;
// still pictures through WIC. Audio is decoded separately (decoder.h).
namespace media {

// Set up what every Reader shares: a Direct3D 11 device for hardware decoding,
// when the machine has one that can do video. Call once, after Media Foundation has
// started (mfio::startup), and shutdown() before it stops. Readers decode in
// software first, and on the device only what software can't (Reader::open).
void startup();
void shutdown();
// Whether there is a device for the readers software can't decode.
bool hardwareDecoding();

// What a file holds, as far as the editor cares.
struct Info {
    bool ok = false;
    std::wstring error;            // when !ok: what went wrong, for the user
    bool hasVideo = false;         // a video stream, or a still picture
    bool hasAudio = false;
    bool still = false;            // a single picture (WIC), not a stream
    int codedW = 0, codedH = 0;    // the frame as stored
    int parNum = 1, parDen = 1;    // its pixel shape
    int rotation = 0;              // degrees clockwise the stored frame turns to stand upright
    int width = 0, height = 0;     // the picture as shown: upright, square pixels
    int fpsNum = 0, fpsDen = 0;    // nominal frame rate; 0/0 when unknown or a still
    GUID videoSubtype{};           // the video stream's format as stored (H.264, HEVC, ...)
    int64_t durationHns = 0;       // 0 for a still
    // What to subtract from Media Foundation's sample times to get the times the
    // file shows them at (its edit lists, which Media Foundation ignores: mp4.h).
    // Every time this module hands out is already corrected.
    int64_t videoOffsetHns = 0, audioOffsetHns = 0;
};
Info probe(const std::wstring& path);
// Whether the pictures `in` (a probe's) describes have a decoder on this machine, or
// need none (uncompressed, or a still WIC has read): a moment's question, no decoder
// opened. A file with one can still fail to decode; this tells the far commoner case,
// a codec that isn't installed (HEVC without its extension, say).
bool decodable(const Info& in);

// A decoded picture: top-down rows of 32-bit pixels, 0xFFRRGGBB (what GDI's
// BI_RGB DIBs take).
struct Frame {
    int w = 0, h = 0;
    std::vector<uint32_t> px;
    int64_t pts = -1;              // when it starts showing, in source hns; -1 for a still
    int64_t dur = 0;               // how long it shows (0 if unknown)
};
using FramePtr = std::shared_ptr<const Frame>;

// When each video frame of `path` starts: the presentation times of its first video
// stream's samples (hns, sorted, corrected by the edit list as everything here is),
// without decoding a frame. An MP4's come from its sample tables (mp4::videoTimes),
// read in a moment however long the file; other files' samples are read one by one,
// the whole video stream from disk. The real frame edges, where a nominal frame rate
// only approximates them (a phone's variable-rate video). Empty without video, or if
// it can't be read; `keepGoing` is asked every thousand frames read and false stops
// it (and the result is incomplete).
std::vector<int64_t> frameTimes(const std::wstring& path, int64_t videoOffsetHns,
                                bool (*keepGoing)(void*), void* ctx);

// The largest (w', h') with w's shape that fits in (boxW, boxH), never larger than
// (w, h) itself unless `upscale`; both even, at least 2. Even, because the video
// processor and the encoders work in 2x2 chroma blocks.
void fitSize(int w, int h, int boxW, int boxH, bool upscale, int& outW, int& outH);

// `src` scaled into a new w x h frame (area-averaged going down, bilinear going up).
FramePtr scaled(const Frame& src, int w, int h);
// Draw `src` into the `dw` x `dh` canvas `dst`, scaled to fit and centred; what it
// doesn't cover is left as it was (the caller clears to black first).
void blitFit(const Frame& src, uint32_t* dst, int dw, int dh);

// How far ahead of where a Reader is frameAt may be asked and still decode forward
// rather than seek: a little under a typical key-frame interval, past which a seek to
// the key frame before the time decodes less.
constexpr int64_t kForwardHns = 15000000;   // 1.5 s

// The pictures of one file, decoded at a fixed size. Not thread-safe: one thread
// uses a reader at a time (each worker keeps its own).
class Reader {
public:
    Reader();
    ~Reader();
    Reader(const Reader&) = delete;
    Reader& operator=(const Reader&) = delete;

    // Open `path` for frames that fit in boxW x boxH (shape kept, upright), enlarged to
    // fit only if `enlarge` -- an export, which would otherwise scale every frame of a
    // smaller picture itself: the reader's video processor does it as it decodes. False,
    // with the reason in `err`, if there are no pictures to read.
    bool open(const std::wstring& path, int boxW, int boxH, std::wstring* err = nullptr, bool enlarge = false);
    bool isOpen() const;
    const Info& info() const;
    int outW() const;
    int outH() const;

    // The frame showing at source time `hns`: the last one starting at or before it
    // (the first, before the first). Exact: seeks to the key frame before it and
    // decodes forward when it has to, and only decodes forward when the time is just
    // ahead of where it is, so calls at increasing times -- playback, an export --
    // cost one decoded frame each. Null when nothing can be decoded at all.
    FramePtr frameAt(int64_t hns);
    // Until when the frame frameAt last returned shows, in source hns: where the frame
    // after it starts (frameAt reads one past what it returns, to know), INT64_MAX for
    // the last frame there is, or -- not known -- its own start plus its duration. Not
    // the duration alone: a file that stores none gets the nominal one, which in a
    // variable frame rate falls short of the next frame.
    int64_t shownUntil() const;
    // The frame a seek to `hns` lands on -- the key frame at or before it, usually --
    // without decoding the frames between it and `hns`. One decode instead of up to
    // a key-frame interval's worth, which on 4K footage is the difference between
    // ~20 ms and ~2 s; its own time (pts) says how near it is. For thumbnails.
    FramePtr keyFrameAt(int64_t hns);
    // Whether frameAt(hns) gets there without a seek (decoding forward a little, or
    // not at all) -- when it does, the quick key frame is no quicker.
    bool reachable(int64_t hns) const;

    // Frames decoded (the loader estimates a whole decode's cost from it) and seeks
    // made (the selftest checks playing through makes none).
    int decodedCount() const;
    int seekCount() const;

private:
    struct Impl;
    std::unique_ptr<Impl> d_;
};

// Which key frame a seek lands on, found without decoding: a seek, and the stored time
// of the first compressed sample read after it. The thumbnail pass seeks to a time
// every half second; where key frames are further apart than that, several times land
// on one key frame, and decoding it again for each (a 4K frame: ~15 ms) only to find
// the same picture is what this saves.
class KeyProbe {
public:
    KeyProbe();
    ~KeyProbe();
    KeyProbe(const KeyProbe&) = delete;
    KeyProbe& operator=(const KeyProbe&) = delete;
    // `videoOffsetHns` as the Reader's (Info::videoOffsetHns): the probe seeks where a
    // Reader would, so it lands where the Reader's seek does. False if the file can't
    // be read this way (landsOn then says nothing).
    bool open(const std::wstring& path, int64_t videoOffsetHns);
    // The stored time of the key frame a seek to `hns` (source time) lands on: equal
    // for two times, the Reader's keyFrameAt gives one picture for both. INT64_MIN when
    // it can't be told.
    int64_t landsOn(int64_t hns);
private:
    struct Impl;
    std::unique_ptr<Impl> d_;
};

} // namespace media
