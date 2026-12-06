#pragma once
#include "model.h"
#include <algorithm>
#include <climits>
#include <cstdint>
#include <functional>
#include <utility>
#include <vector>

// What plays, worked out from the project: which source's pictures show at each
// instant, and which stretches of which sources' sound are mixed where. Playback
// and export are both driven from these lists and from nothing else, so what is
// seen and heard in the app is what an export writes; pure, so the selftest checks
// the rules directly.
namespace plan {

// A stretch of picture: [start, end) in the time being played (the timeline's, or a
// clip's), showing `sourceId` from its frame `srcAt` on. Between spans the picture
// is black.
struct VideoSpan {
    int64_t start = 0, end = 0;
    int sourceId = 0;
    int64_t srcAt = 0;
    bool still = false;
    int64_t srcFrame(int64_t t) const { return srcAt + (t - start); }
};

// A stretch of sound: `length` frames from `start`, read from `sourceId` from its
// frame `srcAt` on, at volume `gain`.
struct AudioSpan {
    int64_t start = 0, length = 0;
    int sourceId = 0;
    int64_t srcAt = 0;
    float gain = 1.0f;
};

using SourceLookup = std::function<const Source*(int)>;

// The pictures of `c`, placed at `at` (0 for the clip's own time), clipped to `limit`
// frames of it -- a placement's length, should it ever be shorter than the clip.
// Segments of sources without pictures leave gaps: an audio clip is transparent.
inline std::vector<VideoSpan> clipVideo(const Clip& c, const SourceLookup& src, int64_t at = 0,
                                        int64_t limit = INT64_MAX) {
    std::vector<VideoSpan> out;
    int64_t pos = 0;
    for (const Segment& s : c.segments) {
        const int64_t s0 = pos, s1 = std::min(pos + s.length, limit);
        pos += s.length;
        if (s1 <= s0) break;
        const Source* so = src(s.sourceId);
        if (!so || !so->hasVideo) continue;
        // Continues the span before it (a mute changes the sound, not the picture).
        if (!out.empty() && out.back().sourceId == s.sourceId && out.back().end == at + s0 &&
            out.back().srcFrame(at + s0) == s.srcStart && !so->still) {
            out.back().end = at + s1;
            continue;
        }
        VideoSpan v;
        v.start = at + s0; v.end = at + s1;
        v.sourceId = s.sourceId; v.srcAt = s.srcStart; v.still = so->still;
        out.push_back(v);
    }
    return out;
}

// The sound of `c`, placed at `at`, at volume `gain`, clipped to `limit` frames. A
// muted segment, and one of a source with no sound, plays nothing.
inline std::vector<AudioSpan> clipAudio(const Clip& c, const SourceLookup& src, float gain,
                                        int64_t at = 0, int64_t limit = INT64_MAX) {
    std::vector<AudioSpan> out;
    int64_t pos = 0;
    for (const Segment& s : c.segments) {
        const int64_t s0 = pos, s1 = std::min(pos + s.length, limit);
        pos += s.length;
        if (s1 <= s0) break;
        const Source* so = src(s.sourceId);
        if (s.muted || !so || !so->hasAudio) continue;
        AudioSpan a;
        a.start = at + s0; a.length = s1 - s0;
        a.sourceId = s.sourceId; a.srcAt = s.srcStart; a.gain = gain;
        out.push_back(a);
    }
    return out;
}

// [a, b) less every interval of `covered` (sorted, disjoint): the parts still showing.
inline std::vector<std::pair<int64_t, int64_t>> uncovered(
        int64_t a, int64_t b, const std::vector<std::pair<int64_t, int64_t>>& covered) {
    std::vector<std::pair<int64_t, int64_t>> out;
    int64_t at = a;
    for (const auto& c : covered) {
        if (c.second <= at) continue;
        if (c.first >= b) break;
        if (c.first > at) out.push_back({ at, c.first });
        at = std::max(at, c.second);
        if (at >= b) break;
    }
    if (at < b) out.push_back({ at, b });
    return out;
}
// Add [a, b) to `covered`, keeping it sorted and disjoint.
inline void cover(std::vector<std::pair<int64_t, int64_t>>& covered, int64_t a, int64_t b) {
    std::vector<std::pair<int64_t, int64_t>> out;
    bool placed = false;
    for (const auto& c : covered) {
        if (c.second < a) { out.push_back(c); continue; }
        if (c.first > b) {
            if (!placed) { out.push_back({ a, b }); placed = true; }
            out.push_back(c);
            continue;
        }
        a = std::min(a, c.first);
        b = std::max(b, c.second);
    }
    if (!placed) out.push_back({ a, b });
    covered.swap(out);
}

// The pictures of the whole timeline: at every instant, those of the top track that
// has one there. Tracks are listed top first, and a track in front covers the ones
// behind it wherever it has a picture -- and only there, so a gap in it, an audio
// clip on it or a hidden track shows what is behind.
inline std::vector<VideoSpan> timelineVideo(const Project& p, const SourceLookup& src) {
    std::vector<VideoSpan> out;
    std::vector<std::pair<int64_t, int64_t>> covered;
    for (const Track& t : p.tracks) {
        if (t.hidden) continue;
        std::vector<std::pair<int64_t, int64_t>> mine;
        for (const PlacedClip& pc : t.clips) {
            const Clip* c = p.findClip(pc.clipId);
            if (!c) continue;
            for (const VideoSpan& v : clipVideo(*c, src, pc.startFrame, pc.lengthFrames)) {
                for (const auto& piece : uncovered(v.start, v.end, covered)) {
                    VideoSpan s = v;
                    s.start = piece.first; s.end = piece.second;
                    s.srcAt = v.srcFrame(piece.first);
                    out.push_back(s);
                }
                mine.push_back({ v.start, v.end });
            }
        }
        // A track's own clips never overlap, so covering after the whole track and
        // covering after each clip come to the same thing.
        for (const auto& m : mine) cover(covered, m.first, m.second);
    }
    std::sort(out.begin(), out.end(),
              [](const VideoSpan& a, const VideoSpan& b) { return a.start < b.start; });
    return out;
}

// The sound of the whole timeline: every placement on every track that isn't muted,
// each at its clip's volume times its track's times the mix volume. Overlapping
// sound -- clips on different tracks -- is mixed.
inline std::vector<AudioSpan> timelineAudio(const Project& p, const SourceLookup& src) {
    std::vector<AudioSpan> out;
    for (const Track& t : p.tracks) {
        if (t.muted) continue;
        for (const PlacedClip& pc : t.clips) {
            const Clip* c = p.findClip(pc.clipId);
            if (!c) continue;
            const std::vector<AudioSpan> a = clipAudio(*c, src, p.mixGainOf(t, *c), pc.startFrame,
                                                       pc.lengthFrames);
            out.insert(out.end(), a.begin(), a.end());
        }
    }
    return out;
}

// The span showing at `t`, or null for black.
inline const VideoSpan* at(const std::vector<VideoSpan>& v, int64_t t) {
    auto it = std::upper_bound(v.begin(), v.end(), t,
                               [](int64_t x, const VideoSpan& s) { return x < s.start; });
    if (it == v.begin()) return nullptr;
    --it;
    return (t >= it->start && t < it->end) ? &*it : nullptr;
}

} // namespace plan
