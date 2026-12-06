#pragma once
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

// Where an MP4 / QuickTime file's first audio and video tracks start playing.
//
// Media Foundation reports each sample's time on the track's own media timeline and
// ignores the file's edit lists ('elst'), which is where the file says which part of
// that timeline is shown, and when. Two edits are near universal: a video track
// with B-frames starts its timeline a frame or two in (the decoder's reorder
// delay), and an AAC track starts with the encoder's priming samples (1024 or
// 2112), which the edit list skips. Left alone, the first frame would show
// 67 ms late, the audio would carry 21-44 ms of priming, and the two would be out of
// step by the difference -- so the times are corrected by what the edit list says,
// as ffmpeg and the platform players do.
//
// Pure (a file in, numbers out), so the selftest can feed it files of its own.
namespace mp4 {

struct TrackStart {
    bool found = false;
    // Subtract from a Media Foundation sample time to get the time it shows at:
    // the media time where the first edit begins, less any empty edit (a delay) in
    // front of it, in 100 ns units. Positive for B-frame reorder delay and priming.
    int64_t offsetHns = 0;
};
struct Starts { TrackStart video, audio; };

namespace detail {

struct Buf {
    const uint8_t* p; size_t n;
    bool has(size_t at, size_t k) const { return at <= n && k <= n - at; }
    uint32_t u32(size_t at) const {
        return has(at, 4) ? ((uint32_t)p[at] << 24) | ((uint32_t)p[at + 1] << 16) |
                            ((uint32_t)p[at + 2] << 8) | p[at + 3] : 0;
    }
    uint64_t u64(size_t at) const { return ((uint64_t)u32(at) << 32) | u32(at + 4); }
};

// The child boxes of [at, end): (type, payload start, payload end).
struct Box { uint32_t type; size_t body, end; };
inline std::vector<Box> children(const Buf& b, size_t at, size_t end) {
    std::vector<Box> out;
    while (at + 8 <= end && b.has(at, 8)) {
        uint64_t size = b.u32(at);
        const uint32_t type = b.u32(at + 4);
        size_t hdr = 8;
        if (size == 1) { if (!b.has(at + 8, 8)) break; size = b.u64(at + 8); hdr = 16; }
        else if (size == 0) size = end - at;
        if (size < hdr || size > end - at) break;
        out.push_back({ type, at + hdr, at + (size_t)size });
        at += (size_t)size;
    }
    return out;
}
constexpr uint32_t fourcc(const char (&s)[5]) {
    return ((uint32_t)(uint8_t)s[0] << 24) | ((uint32_t)(uint8_t)s[1] << 16) |
           ((uint32_t)(uint8_t)s[2] << 8) | (uint32_t)(uint8_t)s[3];
}
inline const Box* find(const std::vector<Box>& v, uint32_t type) {
    for (const Box& b : v) if (b.type == type) return &b;
    return nullptr;
}
// mvhd / mdhd: the timescale, after version, flags and the two dates.
inline uint32_t timescaleOf(const Buf& b, const Box& box) {
    const uint8_t version = b.has(box.body, 1) ? b.p[box.body] : 0;
    return b.u32(box.body + (version == 1 ? 20 : 12));
}

} // namespace detail

// The track starts of the 'moov' box `moov` (its whole bytes).
inline Starts fromMoov(const uint8_t* data, size_t n) {
    using namespace detail;
    Starts out;
    const Buf b{ data, n };
    const std::vector<Box> top = children(b, 0, n);
    const Box* moov = find(top, fourcc("moov"));
    // Accept the payload of a moov box as well as one with its header.
    const size_t mBody = moov ? moov->body : 0, mEnd = moov ? moov->end : n;
    const std::vector<Box> mc = children(b, mBody, mEnd);
    const Box* mvhd = find(mc, fourcc("mvhd"));
    const uint32_t movieScale = mvhd ? timescaleOf(b, *mvhd) : 0;
    for (const Box& trak : mc) {
        if (trak.type != fourcc("trak")) continue;
        const std::vector<Box> tc = children(b, trak.body, trak.end);
        const Box* mdia = find(tc, fourcc("mdia"));
        if (!mdia) continue;
        const std::vector<Box> dc = children(b, mdia->body, mdia->end);
        const Box* hdlr = find(dc, fourcc("hdlr"));
        const Box* mdhd = find(dc, fourcc("mdhd"));
        if (!hdlr || !mdhd) continue;
        const uint32_t handler = b.u32(hdlr->body + 8);
        TrackStart* slot = handler == fourcc("vide") ? &out.video
                         : handler == fourcc("soun") ? &out.audio : nullptr;
        if (!slot || slot->found) continue;   // the first track of each kind
        slot->found = true;
        const uint32_t mediaScale = timescaleOf(b, *mdhd);
        const Box* edts = find(tc, fourcc("edts"));
        if (!edts || mediaScale == 0) continue;
        const std::vector<Box> ec = children(b, edts->body, edts->end);
        const Box* elst = find(ec, fourcc("elst"));
        if (!elst) continue;
        const uint8_t version = b.has(elst->body, 1) ? b.p[elst->body] : 0;
        const uint32_t count = b.u32(elst->body + 4);
        const size_t entry = version == 1 ? 20 : 12;
        size_t at = elst->body + 8;
        double delaySec = 0.0;
        for (uint32_t i = 0; i < count && i < 64 && b.has(at, entry); ++i, at += entry) {
            uint64_t dur; int64_t mediaTime;
            if (version == 1) { dur = b.u64(at); mediaTime = (int64_t)b.u64(at + 8); }
            else { dur = b.u32(at); mediaTime = (int32_t)b.u32(at + 4); }
            if (mediaTime == -1) {                 // an empty edit: the track starts later
                if (movieScale) delaySec += (double)dur / movieScale;
                continue;
            }
            const double start = (double)mediaTime / mediaScale;
            slot->offsetHns = (int64_t)((start - delaySec) * 1e7 + (start >= delaySec ? 0.5 : -0.5));
            break;
        }
    }
    return out;
}

// When each sample of the first video track of the 'moov' box `moov` (its whole bytes,
// or its payload) shows: its presentation time on the track's media timeline, in 100 ns
// -- the time Media Foundation reports for it, before the edit list -- in the order the
// samples are stored. From the sample tables: 'stts' gives each sample's decode time,
// 'ctts' (if there) the offset to when it shows. Empty for a fragmented file (its
// samples are in its fragments, the tables here holding the first or none) or where
// the tables don't add up: the caller then reads the samples themselves.
inline std::vector<int64_t> videoTimesFromMoov(const uint8_t* data, size_t n) {
    using namespace detail;
    constexpr uint64_t kMaxSamples = 20000000;   // 92 hours at 60 fps: more is a damaged table
    const Buf b{ data, n };
    const std::vector<Box> top = children(b, 0, n);
    const Box* moov = find(top, fourcc("moov"));
    const size_t mBody = moov ? moov->body : 0, mEnd = moov ? moov->end : n;
    const std::vector<Box> mc = children(b, mBody, mEnd);
    // A fragmented file ('mvex': movie fragments follow) may describe only its first
    // fragment's samples here, or none: its frames are read instead.
    if (find(mc, fourcc("mvex"))) return {};
    for (const Box& trak : mc) {
        if (trak.type != fourcc("trak")) continue;
        const std::vector<Box> tc = children(b, trak.body, trak.end);
        const Box* mdia = find(tc, fourcc("mdia"));
        if (!mdia) continue;
        const std::vector<Box> dc = children(b, mdia->body, mdia->end);
        const Box* hdlr = find(dc, fourcc("hdlr"));
        const Box* mdhd = find(dc, fourcc("mdhd"));
        const Box* minf = find(dc, fourcc("minf"));
        if (!hdlr || b.u32(hdlr->body + 8) != fourcc("vide")) continue;
        // The first video track: what Media Foundation's first video stream is.
        if (!mdhd || !minf) return {};
        const uint32_t scale = timescaleOf(b, *mdhd);
        const std::vector<Box> ic = children(b, minf->body, minf->end);
        const Box* stbl = find(ic, fourcc("stbl"));
        if (!stbl || scale == 0) return {};
        const std::vector<Box> sc = children(b, stbl->body, stbl->end);
        const Box* stts = find(sc, fourcc("stts"));
        const Box* ctts = find(sc, fourcc("ctts"));
        const Box* stsz = find(sc, fourcc("stsz"));
        if (!stts || !stsz || !b.has(stsz->body, 12) || stsz->end - stsz->body < 12) return {};
        const uint64_t samples = b.u32(stsz->body + 8);
        if (samples == 0 || samples > kMaxSamples) return {};
        // Decode times, run-length coded: (count, delta) pairs, which must cover every sample.
        std::vector<int64_t> t;
        t.reserve((size_t)samples);
        const uint32_t sttsEntries = b.u32(stts->body + 4);
        uint64_t dts = 0;
        for (uint32_t i = 0; i < sttsEntries; ++i) {
            const size_t at = stts->body + 8 + (size_t)i * 8;
            if (at + 8 > stts->end || !b.has(at, 8)) return {};
            const uint32_t count = b.u32(at), delta = b.u32(at + 4);
            if (count > samples - t.size()) return {};
            for (uint32_t k = 0; k < count; ++k) { t.push_back((int64_t)dts); dts += delta; }
        }
        if (t.size() != samples) return {};
        // Composition offsets, the same way; signed, as files write them (version 1
        // says so, and version 0 files store negative offsets too).
        if (ctts) {
            const uint32_t cttsEntries = b.u32(ctts->body + 4);
            size_t s = 0;
            for (uint32_t i = 0; i < cttsEntries; ++i) {
                const size_t at = ctts->body + 8 + (size_t)i * 8;
                if (at + 8 > ctts->end || !b.has(at, 8)) return {};
                const uint32_t count = b.u32(at);
                const int32_t offset = (int32_t)b.u32(at + 4);
                if (count > samples - s) return {};
                for (uint32_t k = 0; k < count; ++k) t[s++] += offset;
            }
            if (s != samples) return {};
        }
        for (int64_t& v : t) v = (int64_t)std::llround((double)v * 1e7 / scale);
        return t;
    }
    return {};
}

namespace detail {
// The 'moov' box of the MP4 / QuickTime file at `path`, its payload; empty for a file
// that isn't one, or a moov too large to be real.
inline std::vector<uint8_t> loadMoov(const std::wstring& path) {
    std::vector<uint8_t> body;
    FILE* f = _wfopen(path.c_str(), L"rb");
    if (!f) return body;
    uint8_t hdr[16];
    int64_t at = 0;
    for (int guard = 0; guard < 4096; ++guard) {
        if (_fseeki64(f, at, SEEK_SET) != 0 || fread(hdr, 1, 8, f) != 8) break;
        const Buf h{ hdr, 16 };
        uint64_t size = h.u32(0);
        const uint32_t type = h.u32(4);
        size_t hl = 8;
        if (size == 1) { if (fread(hdr + 8, 1, 8, f) != 8) break; size = h.u64(8); hl = 16; }
        else if (size == 0) { _fseeki64(f, 0, SEEK_END); size = (uint64_t)(_ftelli64(f) - at); }
        if (size < hl) break;
        if (type == fourcc("moov")) {
            if (size > (64ull << 20)) break;    // no real moov is this large
            body.resize((size_t)(size - hl));
            _fseeki64(f, at + (int64_t)hl, SEEK_SET);
            if (fread(body.data(), 1, body.size(), f) != body.size()) body.clear();
            break;
        }
        // The first box of an MP4 is 'ftyp'; anything else this early is another format.
        if (guard == 0 && type != fourcc("ftyp") && type != fourcc("moov") && type != fourcc("wide") &&
            type != fourcc("free") && type != fourcc("mdat") && type != fourcc("skip"))
            break;
        at += (int64_t)size;
    }
    fclose(f);
    return body;
}
} // namespace detail

// videoTimesFromMoov for the file at `path`; empty for a file that isn't an MP4 /
// QuickTime file.
inline std::vector<int64_t> videoTimes(const std::wstring& path) {
    const std::vector<uint8_t> moov = detail::loadMoov(path);
    return moov.empty() ? std::vector<int64_t>() : videoTimesFromMoov(moov.data(), moov.size());
}

// The track starts of the file at `path`; nothing found for a file that isn't an
// MP4 / QuickTime file (whose times are then taken as Media Foundation gives them).
inline Starts read(const std::wstring& path) {
    const std::vector<uint8_t> moov = detail::loadMoov(path);
    return moov.empty() ? Starts{} : fromMoov(moov.data(), moov.size());
}

} // namespace mp4
