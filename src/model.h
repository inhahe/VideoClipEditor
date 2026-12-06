#pragma once
#include <string>
#include <vector>
#include <algorithm>
#include <cstdint>

// Every position and length in the project -- in a clip, on the timeline, into a
// source file -- is counted in frames of audio at this rate. One time base for
// everything means audio edits stay sample-accurate and the timeline arithmetic
// (snapping, ripple, overlap) never mixes units; video frames are found from it
// (timebase.h), never the other way round.
constexpr int kRate = 48000;

// The most any volume can be (+24 dB): a clip's, a track's or the mix's.
constexpr float kMaxClipGain = 16.0f;

// How long a still picture lasts when it is first added as a clip.
constexpr int64_t kStillDefaultFrames = 5LL * kRate;

// A media file the project uses: a video, an audio file or a still picture. Sources
// are only ever *read*; every edit lives in the clips that refer to them. They are
// registered with the Document (not part of a Project snapshot), so undo never
// removes one and a file found again under another name (Locate) is found again in
// every state of the history at once.
struct Source {
    int id = 0;
    std::wstring path;
    int64_t frames = 0;        // how long it plays; 0 for a still (it lasts as long as asked)
    bool hasVideo = false;     // pictures to show (a video stream, or a still)
    bool hasAudio = false;
    bool still = false;        // a single picture (png, jpg, ...), not a stream
    int width = 0, height = 0; // the picture as shown: upright, square pixels
    int fpsNum = 0, fpsDen = 0;// video frame rate; 0/0 for audio and stills
    uint64_t fileTime = 0;     // last write time (FILETIME ticks) when it was probed
    uint64_t fileSize = 0;

    bool hasFps() const { return fpsNum > 0 && fpsDen > 0; }
};

// One stretch of one source, as part of a clip. `muted` silences its audio without
// changing its timing -- what "Mute audio in selection" leaves behind -- while its
// pictures still show.
struct Segment {
    int sourceId = 0;
    int64_t srcStart = 0;      // first frame of the source it plays
    int64_t length = 0;
    bool muted = false;

    int64_t srcEnd() const { return srcStart + length; }
};

inline bool sameSegment(const Segment& a, const Segment& b) {
    return a.sourceId == b.sourceId && a.srcStart == b.srcStart && a.length == b.length &&
           a.muted == b.muted;
}

// Segment lists are a clip's whole edit: these are the operations every edit is made
// of, pure so the selftest reaches them.
namespace segs {

inline int64_t total(const std::vector<Segment>& v) {
    int64_t n = 0;
    for (const Segment& s : v) n += s.length;
    return n;
}

// Merge neighbours that continue each other (same source, contiguous, same mute)
// and drop empty ones. Every edit ends here, so a cut that was put back by a later
// edit leaves no join behind -- a join is where playback fades the audio out and in
// again, and a join that isn't a cut would be heard as a dip.
inline std::vector<Segment> normalize(std::vector<Segment> v) {
    std::vector<Segment> out;
    for (const Segment& s : v) {
        if (s.length <= 0) continue;
        if (!out.empty()) {
            Segment& p = out.back();
            if (p.sourceId == s.sourceId && p.muted == s.muted && p.srcEnd() == s.srcStart) {
                p.length += s.length;
                continue;
            }
        }
        out.push_back(s);
    }
    return out;
}

// The part of `v` between clip frames [b, e), clamped.
inline std::vector<Segment> slice(const std::vector<Segment>& v, int64_t b, int64_t e) {
    std::vector<Segment> out;
    int64_t at = 0;
    for (const Segment& s : v) {
        const int64_t s0 = at, s1 = at + s.length;
        at = s1;
        const int64_t a = std::max(b, s0), z = std::min(e, s1);
        if (z <= a) continue;
        Segment piece = s;
        piece.srcStart = s.srcStart + (a - s0);
        piece.length = z - a;
        out.push_back(piece);
    }
    return normalize(std::move(out));
}

// `v` without [b, e): the gap closed.
inline std::vector<Segment> cut(const std::vector<Segment>& v, int64_t b, int64_t e) {
    std::vector<Segment> out = slice(v, 0, b);
    const std::vector<Segment> tail = slice(v, e, total(v));
    out.insert(out.end(), tail.begin(), tail.end());
    return normalize(std::move(out));
}

// `v` with the audio of [b, e) silenced (`mute`) or brought back (!`mute`); its
// length and its pictures are unchanged.
inline std::vector<Segment> setMuted(const std::vector<Segment>& v, int64_t b, int64_t e, bool mute) {
    std::vector<Segment> out = slice(v, 0, b);
    std::vector<Segment> mid = slice(v, b, e);
    for (Segment& s : mid) s.muted = mute;
    const std::vector<Segment> tail = slice(v, e, total(v));
    out.insert(out.end(), mid.begin(), mid.end());
    out.insert(out.end(), tail.begin(), tail.end());
    return normalize(std::move(out));
}

// Which segment clip frame `t` falls in, and how far into it. A `t` at (or past) the
// end lands at the end of the last segment. False only for an empty list.
inline bool locate(const std::vector<Segment>& v, int64_t t, int& index, int64_t& offset) {
    if (v.empty()) return false;
    int64_t at = 0;
    for (int i = 0; i < (int)v.size(); ++i) {
        if (t < at + v[i].length) { index = i; offset = std::max<int64_t>(0, t - at); return true; }
        at += v[i].length;
    }
    index = (int)v.size() - 1;
    offset = v.back().length;
    return true;
}

// Where each segment starts, in clip frames.
inline std::vector<int64_t> starts(const std::vector<Segment>& v) {
    std::vector<int64_t> out;
    int64_t at = 0;
    for (const Segment& s : v) { out.push_back(at); at += s.length; }
    return out;
}

} // namespace segs

// A named piece of the project's media in the library: one or more stretches of
// source files, played back to back. Clips never own media -- crop, delete and
// mute rewrite the list, and the files stay as they are.
struct Clip {
    int id = 0;
    std::wstring name;
    std::vector<Segment> segments;
    float gain = 1.0f;             // linear volume multiplier
    uint64_t timestamp = 0;        // FILETIME ticks: the source file's mtime for a
                                   // clip added from a file, else when it was made.
                                   // Used for "sort by time" in the library.

    int64_t frames() const { return segs::total(segments); }
    double durationSec() const { return (double)frames() / kRate; }
};

// A clip instance placed on a track at a timeline position (in project frames).
struct PlacedClip {
    int clipId = 0;
    int64_t startFrame = 0;         // timeline position
    int64_t lengthFrames = 0;       // the clip's length, kept up to date by every clip edit
    int64_t endFrame() const { return startFrame + lengthFrames; }
};

struct Track {
    int id = 0;
    std::wstring name;
    std::vector<PlacedClip> clips;  // kept sorted by startFrame, never overlapping
    bool muted = false;             // its audio is left out of the mix
    bool hidden = false;            // its pictures are left out of the picture
    float gain = 1.0f;              // linear volume multiplier

    void sortClips() {
        std::sort(clips.begin(), clips.end(),
            [](const PlacedClip& a, const PlacedClip& b) { return a.startFrame < b.startFrame; });
    }
    // The space in front of clip `index`: from the end of the clip before it, or
    // from the start of the timeline if it is the first. Never negative, since
    // clips on a track never overlap.
    int64_t gapBefore(int index) const {
        if (index < 0 || index >= (int)clips.size()) return 0;
        return clips[index].startFrame - (index > 0 ? clips[index - 1].endFrame() : 0);
    }

    // Slide clip `index` and every clip after it by `delta` frames, keeping the
    // distances *between* them exactly as they are -- a "ripple". Changing one
    // gap therefore leaves every later gap alone, which is the whole point:
    // moving one clip normally would eat into or open up the next gap too.
    //
    // Returns the delta actually applied. Sliding left stops once the block is
    // flush against the clip in front (or the start of the timeline), because
    // there is nowhere further to go without overlapping; sliding right is
    // unbounded, as the timeline has no end.
    int64_t ripple(int index, int64_t delta) {
        if (index < 0 || index >= (int)clips.size()) return 0;
        delta = std::max(delta, -gapBefore(index));
        if (delta == 0) return 0;
        for (int i = index; i < (int)clips.size(); ++i) clips[i].startFrame += delta;
        return delta;
    }

    // Would placing [start,start+len) collide with an existing clip (ignoring index `ignore`)?
    bool overlaps(int64_t start, int64_t len, int ignore = -1) const {
        int64_t end = start + len;
        for (int i = 0; i < (int)clips.size(); ++i) {
            if (i == ignore) continue;
            const auto& c = clips[i];
            if (start < c.endFrame() && c.startFrame < end) return true;
        }
        return false;
    }
};

// The picture the timeline makes: its size and frame rate. Export defaults to it,
// the viewer shows the timeline at its shape, and the timeline's frame grid is its
// frame rate. Unset (0) until the first video comes into the project, which then
// sets it, so a project of phone clips is the size and rate of the phone's video.
struct VideoFormat {
    int width = 0, height = 0;
    int fpsNum = 0, fpsDen = 0;
    bool set() const { return width > 0 && height > 0 && fpsNum > 0 && fpsDen > 0; }
};

struct Project {
    std::vector<Clip> library;
    std::vector<Track> tracks;       // tracks[0] is the top one, in front of the rest
    int nextClipId = 1;
    int nextTrackId = 1;
    // The mix volume (linear): on top of every track's and clip's volume wherever the
    // tracks are mixed -- Play All and Export. A clip heard on its own (its card,
    // Export clip) plays at its own volume and is not affected.
    float mixGain = 1.0f;
    VideoFormat format;

    Clip* findClip(int id) {
        for (auto& c : library) if (c.id == id) return &c;
        return nullptr;
    }
    const Clip* findClip(int id) const {
        for (auto& c : library) if (c.id == id) return &c;
        return nullptr;
    }
    Track* findTrack(int id) {
        for (auto& t : tracks) if (t.id == id) return &t;
        return nullptr;
    }
    const Track* findTrack(int id) const {
        for (auto& t : tracks) if (t.id == id) return &t;
        return nullptr;
    }
    int64_t timelineLengthFrames() const {
        int64_t mx = 0;
        for (auto& t : tracks)
            for (auto& pc : t.clips)
                mx = std::max(mx, pc.endFrame());
        return mx;
    }
    // A placement's volume in the mix: its clip's, times its track's, times the mix
    // volume -- in that order, so playback and the exported file round alike.
    float mixGainOf(const Track& t, const Clip& c) const { return c.gain * t.gain * mixGain; }
};
