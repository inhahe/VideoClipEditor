#include "document.h"
#include "folders.h"
#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <unordered_map>

// ---------------------------------------------------------------- sources
const Source* Document::findSource(int id) const {
    for (const Source& s : sources_) if (s.id == id) return &s;
    return nullptr;
}

int Document::addSource(const Source& s) {
    for (const Source& e : sources_)
        if (CompareStringOrdinal(e.path.c_str(), (int)e.path.size(), s.path.c_str(), (int)s.path.size(),
                                 TRUE) == CSTR_EQUAL &&
            e.fileSize == s.fileSize && e.fileTime == s.fileTime)
            return e.id;
    Source n = s;
    n.id = nextSourceId_++;
    sources_.push_back(n);
    return n.id;
}

void Document::relinkSource(int id, const Source& probed) {
    for (Source& s : sources_) {
        if (s.id != id) continue;
        const int keep = s.id;
        s = probed;
        s.id = keep;
        relinked_ = true;
        return;
    }
}

// ---------------------------------------------------------------- the project
void Document::init() {
    project_ = Project{};
    view_ = ViewState{};
    sources_.clear();
    nextSourceId_ = 1;
    Track t;
    t.id = project_.nextTrackId++;
    t.name = L"Track 1";
    project_.tracks.push_back(std::move(t));
    undo_.init(project_);
    markSaved();
}

// The first video among `segs`, as a format: what a project without one takes on.
// Not a still: a photo's size (a camera's 6000 x 4000) is no picture to make a video
// in, and no frame rate.
static bool formatFrom(const Document& d, const std::vector<Segment>& segs, VideoFormat& f) {
    for (const Segment& s : segs) {
        const Source* so = d.findSource(s.sourceId);
        if (!so || !so->hasVideo || so->width <= 0 || so->still) continue;
        f.width = so->width; f.height = so->height;
        f.fpsNum = so->hasFps() ? so->fpsNum : 30;
        f.fpsDen = so->hasFps() ? so->fpsDen : 1;
        return true;
    }
    return false;
}

VideoFormat Document::effectiveFormat() const {
    if (project_.format.set()) return project_.format;
    VideoFormat f;
    for (const Clip& c : project_.library)
        if (formatFrom(*this, c.segments, f)) return f;
    return VideoFormat{};
}

std::vector<Segment> Document::canonical(std::vector<Segment> segs) const {
    std::vector<Segment> out;
    for (Segment s : segs) {
        const Source* so = findSource(s.sourceId);
        const bool still = so && so->still;
        if (still) { s.srcStart = 0; s.muted = false; }
        if (still && s.length > 0 && !out.empty() && out.back().sourceId == s.sourceId) {
            out.back().length += s.length;
            continue;
        }
        out.push_back(s);
    }
    return segs::normalize(std::move(out));
}

int Document::addClip(const std::wstring& name, std::vector<Segment> segs, uint64_t timestamp,
                      const std::wstring& undoDesc) {
    segs = canonical(std::move(segs));
    if (segs.empty()) return -1;
    Clip c;
    c.id = project_.nextClipId++;
    c.name = name;
    c.segments = std::move(segs);
    c.timestamp = timestamp;
    if (!project_.format.set()) {
        VideoFormat f;
        if (formatFrom(*this, c.segments, f)) project_.format = f;
    }
    const int id = c.id;
    project_.library.push_back(std::move(c));
    commit(undoDesc);
    return id;
}

// Is all of `c` inside `take` -- each stretch of it within one of the take's, in the
// same file? A piece cut from the take is; a sibling cut from another part of the same
// file is not, nor is anything once the take has been put on other media.
static bool insideOf(const Clip& c, const Clip& take) {
    return std::all_of(c.segments.begin(), c.segments.end(), [&](const Segment& s) {
        return std::any_of(take.segments.begin(), take.segments.end(), [&](const Segment& t) {
            return t.sourceId == s.sourceId && s.srcStart >= t.srcStart &&
                   s.srcStart + s.length <= t.srcStart + t.length;
        });
    });
}

// Where a clip cut from library[at] goes: right after it, behind the clips already
// there that lie inside it -- the pieces cut from it before -- so the pieces of a take
// follow it in the order they were made. A piece of a piece goes after that piece,
// before its siblings.
static size_t afterPieces(const std::vector<Clip>& lib, size_t at) {
    size_t i = at + 1;
    while (i < lib.size() && insideOf(lib[i], lib[at])) ++i;
    return i;
}

int Document::addClipFromRange(int srcClipId, int64_t begin, int64_t end,
                               const std::wstring& name, const std::wstring& undoDesc) {
    const Clip* src = project_.findClip(srcClipId);
    if (!src) return -1;
    std::vector<Segment> segs = canonical(segs::slice(src->segments, begin, end));
    if (segs.empty()) return -1;
    Clip c;
    c.id = project_.nextClipId++;
    c.name = name;
    c.segments = std::move(segs);
    c.gain = src->gain;   // a piece of a take sounds as the take did
    FILETIME ft{}; GetSystemTimeAsFileTime(&ft);
    c.timestamp = ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime;   // when it was made
    const int id = c.id;
    auto& lib = project_.library;
    const size_t at = afterPieces(lib, (size_t)(src - lib.data()));
    lib.insert(lib.begin() + (ptrdiff_t)at, std::move(c));   // `src` dangles from here on
    commit(undoDesc);
    return id;
}

void Document::renameClip(int id, const std::wstring& name) {
    Clip* c = project_.findClip(id);
    if (!c || c->name == name) return;
    c->name = name;
    commit(L"Rename to '" + name + L"'");
}

void clampSelection(const Project& project, int& clipId, int64_t& start, int64_t& end) {
    const Clip* c = clipId >= 0 ? project.findClip(clipId) : nullptr;
    if (c) {
        const int64_t nf = c->frames();
        start = std::max<int64_t>(0, std::min(start, nf));
        end   = std::max<int64_t>(0, std::min(end, nf));
        if (end > start) return;     // still a usable range -- leave it alone
    }
    clipId = -1; start = end = 0;
}

void Document::removeClip(int id) {
    Clip* c = project_.findClip(id);
    if (!c) return;
    const std::wstring nm = c->name;
    for (auto& t : project_.tracks) {
        auto& v = t.clips;
        v.erase(std::remove_if(v.begin(), v.end(),
            [&](const PlacedClip& p) { return p.clipId == id; }), v.end());
    }
    auto& lib = project_.library;
    lib.erase(std::remove_if(lib.begin(), lib.end(),
        [&](const Clip& x) { return x.id == id; }), lib.end());
    commit(L"Delete clip '" + nm + L"'");
}

void Document::moveClipInLibrary(int clipId, int targetIndex) {
    auto& lib = project_.library;
    int from = -1;
    for (int i = 0; i < (int)lib.size(); ++i) if (lib[i].id == clipId) { from = i; break; }
    if (from < 0) return;
    if (targetIndex < 0) targetIndex = 0;
    if (targetIndex > (int)lib.size()) targetIndex = (int)lib.size();
    // Dropping just before or just after the current slot is a no-op.
    if (targetIndex == from || targetIndex == from + 1) return;
    Clip c = std::move(lib[from]);
    lib.erase(lib.begin() + from);
    if (targetIndex > from) --targetIndex;   // account for the removal above
    lib.insert(lib.begin() + targetIndex, std::move(c));
    commit(L"Reorder clips");
}

void Document::sortLibrary(bool byName) {
    auto& lib = project_.library;
    if (lib.size() < 2) return;
    std::vector<int> before;
    for (const Clip& c : lib) before.push_back(c.id);
    std::stable_sort(lib.begin(), lib.end(), [byName](const Clip& a, const Clip& b) {
        if (byName) {
            const int cmp = _wcsicmp(a.name.c_str(), b.name.c_str());
            if (cmp != 0) return cmp < 0;
            return a.id < b.id;
        }
        if (a.timestamp != b.timestamp) return a.timestamp < b.timestamp;
        return a.id < b.id;
    });
    bool changed = false;
    for (size_t i = 0; i < lib.size(); ++i) if (lib[i].id != before[i]) { changed = true; break; }
    if (!changed) return;
    commit(byName ? L"Sort clips by name" : L"Sort clips by time");
}

void Document::refitPlacements(int clipId) {
    const Clip* c = project_.findClip(clipId);
    const int64_t len = c ? c->frames() : 0;
    for (Track& t : project_.tracks) {
        bool touched = false;
        for (PlacedClip& p : t.clips)
            if (p.clipId == clipId && p.lengthFrames != len) { p.lengthFrames = len; touched = true; }
        if (!touched) continue;
        t.sortClips();
        // A placement that grew into the next clip pushes it, and everything after
        // it, along by the overlap: the later clips keep their spacing.
        for (int i = 1; i < (int)t.clips.size(); ++i) {
            const int64_t over = t.clips[(size_t)i - 1].endFrame() - t.clips[(size_t)i].startFrame;
            if (over > 0)
                for (int j = i; j < (int)t.clips.size(); ++j) t.clips[(size_t)j].startFrame += over;
        }
    }
}

bool Document::setClipSegments(int id, std::vector<Segment> segs, const std::wstring& desc) {
    Clip* c = project_.findClip(id);
    if (!c) return false;
    segs = canonical(std::move(segs));
    if (segs.empty()) return false;
    bool same = segs.size() == c->segments.size();
    for (size_t i = 0; same && i < segs.size(); ++i) same = sameSegment(segs[i], c->segments[i]);
    if (same) return false;
    c->segments = std::move(segs);
    refitPlacements(id);
    commit(desc);
    return true;
}

// ---------------------------------------------------------------- tracks
int Document::addTrack() {
    Track t;
    t.id = project_.nextTrackId++;
    t.name = L"Track " + std::to_wstring(project_.tracks.size() + 1);
    const int id = t.id;
    project_.tracks.push_back(std::move(t));
    commit(L"Add track");
    return id;
}

void Document::removeTrack(int id) {
    auto& v = project_.tracks;
    const size_t before = v.size();
    v.erase(std::remove_if(v.begin(), v.end(), [&](const Track& t) { return t.id == id; }), v.end());
    if (v.size() != before) commit(L"Remove track");
}

void Document::renameTrack(int id, const std::wstring& name) {
    Track* t = project_.findTrack(id);
    if (!t || t->name == name) return;
    t->name = name;
    commit(L"Rename track");
}

bool Document::setTrackMuted(int id, bool muted) {
    Track* t = project_.findTrack(id);
    if (!t || t->muted == muted) return false;
    t->muted = muted;
    commit((muted ? L"Mute track '" : L"Unmute track '") + t->name + L"'");
    return true;
}

bool Document::setTrackHidden(int id, bool hidden) {
    Track* t = project_.findTrack(id);
    if (!t || t->hidden == hidden) return false;
    t->hidden = hidden;
    commit((hidden ? L"Hide the pictures of track '" : L"Show the pictures of track '") + t->name + L"'");
    return true;
}

bool Document::moveTrack(int id, int by) {
    auto& v = project_.tracks;
    int i = -1;
    for (int k = 0; k < (int)v.size(); ++k) if (v[(size_t)k].id == id) { i = k; break; }
    const int j = i + by;
    if (i < 0 || j < 0 || j >= (int)v.size() || by == 0) return false;
    const std::wstring nm = v[(size_t)i].name;
    Track t = std::move(v[(size_t)i]);
    v.erase(v.begin() + i);
    v.insert(v.begin() + j, std::move(t));
    commit((by < 0 ? L"Move track '" + nm + L"' up" : L"Move track '" + nm + L"' down"));
    return true;
}

bool Document::placeClip(int trackId, int clipId, int64_t startFrame, const std::wstring& desc) {
    Track* t = project_.findTrack(trackId);
    const Clip* c = project_.findClip(clipId);
    if (!t || !c) return false;
    const int64_t len = c->frames();
    if (startFrame < 0) startFrame = 0;
    if (t->overlaps(startFrame, len)) return false;
    PlacedClip p; p.clipId = clipId; p.startFrame = startFrame; p.lengthFrames = len;
    t->clips.push_back(p);
    t->sortClips();
    commit(desc);
    return true;
}

bool Document::moveClip(int fromTrackId, int placedIndex, int toTrackId, int64_t newStart,
                        const std::wstring& desc) {
    Track* from = project_.findTrack(fromTrackId);
    Track* to = project_.findTrack(toTrackId);
    if (!from || !to) return false;
    if (placedIndex < 0 || placedIndex >= (int)from->clips.size()) return false;
    PlacedClip moving = from->clips[(size_t)placedIndex];
    if (newStart < 0) newStart = 0;
    const int ignore = (from == to) ? placedIndex : -1;
    if (to->overlaps(newStart, moving.lengthFrames, ignore)) return false;
    if (from == to && newStart == moving.startFrame) return false;
    moving.startFrame = newStart;
    from->clips.erase(from->clips.begin() + placedIndex);
    to->clips.push_back(moving);
    to->sortClips();
    from->sortClips();
    commit(desc);
    return true;
}

void Document::removePlaced(int trackId, int placedIndex, const std::wstring& desc) {
    Track* t = project_.findTrack(trackId);
    if (!t || placedIndex < 0 || placedIndex >= (int)t->clips.size()) return;
    t->clips.erase(t->clips.begin() + placedIndex);
    commit(desc);
}

int64_t Document::rippleClips(int trackId, int placedIndex, int64_t delta, const std::wstring& desc) {
    Track* t = project_.findTrack(trackId);
    if (!t) return 0;
    const int64_t applied = t->ripple(placedIndex, delta);
    if (applied != 0) commit(desc);
    return applied;
}

// ---------------------------------------------------------------- volume, format
// The one rule every volume is set by: clamped to what a volume can be, and an undo
// step only when it actually moved.
static bool setVolume(float& at, float g) {
    if (std::isnan(g)) return false;
    g = std::max(0.0f, std::min(kMaxClipGain, g));
    if (g == at) return false;
    at = g;
    return true;
}

bool Document::setClipGain(int id, float g, const std::wstring& desc) {
    Clip* c = project_.findClip(id);
    if (!c || !setVolume(c->gain, g)) return false;
    commit(desc);
    return true;
}

bool Document::setTrackGain(int id, float g, const std::wstring& desc) {
    Track* t = project_.findTrack(id);
    if (!t || !setVolume(t->gain, g)) return false;
    commit(desc);
    return true;
}

bool Document::setMixGain(float g, const std::wstring& desc) {
    if (!setVolume(project_.mixGain, g)) return false;
    commit(desc);
    return true;
}

bool Document::setFormat(const VideoFormat& f, const std::wstring& desc) {
    if (!f.set()) return false;
    const VideoFormat& o = project_.format;
    if (o.width == f.width && o.height == f.height && o.fpsNum == f.fpsNum && o.fpsDen == f.fpsDen)
        return false;
    project_.format = f;
    commit(desc);
    return true;
}

// ---------------------------------------------------------------- undo / history
std::wstring Document::undoDesc() const {
    return undo_.current() ? undo_.current()->desc : L"";
}

void Document::restore(const Project& p) {
    const int nextClip = std::max(p.nextClipId, project_.nextClipId);
    const int nextTrack = std::max(p.nextTrackId, project_.nextTrackId);
    project_ = p;
    project_.nextClipId = nextClip;
    project_.nextTrackId = nextTrack;
}

void Document::undo() {
    if (!undo_.canUndo()) return;
    restore(undo_.undo());
}

void Document::redo(int branch) {
    if (!undo_.canRedo()) return;
    if (branch < 0 || branch >= undo_.redoBranchCount()) branch = undo_.defaultRedoBranch();
    restore(undo_.redo(branch));
}

std::vector<Document::HistoryEntry> Document::history() const {
    int cur = 0;
    const std::vector<const UndoNode*> chain = undo_.chain(&cur);
    std::vector<HistoryEntry> out;
    out.reserve(chain.size());
    for (int i = 0; i < (int)chain.size(); ++i) {
        HistoryEntry e;
        e.desc = chain[(size_t)i]->desc;
        e.applied = i <= cur;
        e.current = i == cur;
        e.saved = chain[(size_t)i] == savedNode_;
        e.branches = (int)chain[(size_t)i]->children.size();
        out.push_back(std::move(e));
    }
    return out;
}

int Document::historyIndex() const {
    int cur = 0;
    undo_.chain(&cur);
    return cur;
}

Document::HistoryPosition Document::historyPosition() const {
    HistoryPosition p;
    undo_.chainCounts(&p.steps, &p.undone);
    if (canUndo()) p.nextUndo = undoDesc();
    if (canRedo()) {
        p.nextRedo = redoChildDesc(defaultRedoBranch());
        p.redoChoices = redoBranchCount();
    }
    return p;
}

// The index is re-resolved against a freshly built chain rather than taking a node
// pointer from the caller: the History window hands back a row number it was given
// earlier, and a node pointer held across that boundary would dangle the moment
// anything committed in between.
bool Document::gotoHistory(int index) {
    int cur = 0;
    const std::vector<const UndoNode*> chain = undo_.chain(&cur);
    if (index < 0 || index >= (int)chain.size() || index == cur) return false;
    restore(undo_.gotoNode(chain[(size_t)index]));
    return true;
}

// ---------------------------------------------------------------- the .vcep file
//
// One binary file: the sources (paths, never media), then a table of every distinct
// clip record and every distinct track record any stored state uses, then each state
// as indices into those tables, then the history tree over the states, then the view.
// A step of the history differs from the one before it in a clip or a track or two,
// so with the records shared a step costs a few bytes -- the whole history is cheap
// to keep, and kept by default.
//
// Little-endian, sizes as u32, strings as a u32 count of UTF-16 code units. The reader
// checks every length against what is left of the file and every index against its
// table, and refuses the whole file rather than load half of one.
namespace {

constexpr uint32_t kMagic = 0x50454356;   // "VCEP"
constexpr uint32_t kVersion = 1;
constexpr uint32_t kEnd = 0x21444E45;     // "END!"

struct Writer {
    std::string b;
    void raw(const void* p, size_t n) { b.append((const char*)p, n); }
    void u8(uint8_t v) { raw(&v, 1); }
    void u32(uint32_t v) { raw(&v, 4); }
    void i32(int32_t v) { raw(&v, 4); }
    void i64(int64_t v) { raw(&v, 8); }
    void u64(uint64_t v) { raw(&v, 8); }
    void f32(float v) { raw(&v, 4); }
    void str(const std::wstring& s) { u32((uint32_t)s.size()); raw(s.data(), s.size() * 2); }
};

struct Reader {
    const char* p; size_t n; size_t at = 0; bool ok = true;
    bool take(void* out, size_t k) {
        if (!ok || k > n - at) { ok = false; std::memset(out, 0, k); return false; }
        std::memcpy(out, p + at, k); at += k; return true;
    }
    uint8_t u8() { uint8_t v = 0; take(&v, 1); return v; }
    uint32_t u32() { uint32_t v = 0; take(&v, 4); return v; }
    int32_t i32() { int32_t v = 0; take(&v, 4); return v; }
    int64_t i64() { int64_t v = 0; take(&v, 8); return v; }
    uint64_t u64() { uint64_t v = 0; take(&v, 8); return v; }
    float f32() { float v = 0; take(&v, 4); return v; }
    std::wstring str() {
        const uint32_t k = u32();
        if (!ok || (size_t)k * 2 > n - at) { ok = false; return L""; }
        std::wstring s(k, L'\0');
        if (k) take(&s[0], (size_t)k * 2);
        return s;
    }
    // A count that can't be right: more entries than bytes left to hold them.
    uint32_t count(size_t minBytesEach) {
        const uint32_t k = u32();
        if (!ok || (minBytesEach && (size_t)k > (n - at) / minBytesEach)) { ok = false; return 0; }
        return k;
    }
};

std::string clipBytes(const Clip& c) {
    Writer w;
    w.i32(c.id); w.str(c.name); w.f32(c.gain); w.u64(c.timestamp);
    w.u32((uint32_t)c.segments.size());
    for (const Segment& s : c.segments) { w.i32(s.sourceId); w.i64(s.srcStart); w.i64(s.length); w.u8(s.muted ? 1 : 0); }
    return w.b;
}
std::string trackBytes(const Track& t) {
    Writer w;
    w.i32(t.id); w.str(t.name); w.f32(t.gain); w.u8(t.muted ? 1 : 0); w.u8(t.hidden ? 1 : 0);
    w.u32((uint32_t)t.clips.size());
    for (const PlacedClip& p : t.clips) { w.i32(p.clipId); w.i64(p.startFrame); w.i64(p.lengthFrames); }
    return w.b;
}

// Records shared across states, in the order first met.
struct Tables {
    std::vector<std::string> clips, tracks;
    std::unordered_map<std::string, uint32_t> clipIx, trackIx;
    uint32_t add(std::vector<std::string>& v, std::unordered_map<std::string, uint32_t>& ix, std::string&& s) {
        auto it = ix.find(s);
        if (it != ix.end()) return it->second;
        const uint32_t i = (uint32_t)v.size();
        ix.emplace(s, i);
        v.push_back(std::move(s));
        return i;
    }
};

void writeState(Writer& w, Tables& t, const Project& p) {
    w.i32(p.nextClipId); w.i32(p.nextTrackId); w.f32(p.mixGain);
    w.i32(p.format.width); w.i32(p.format.height); w.i32(p.format.fpsNum); w.i32(p.format.fpsDen);
    w.u32((uint32_t)p.library.size());
    for (const Clip& c : p.library) w.u32(t.add(t.clips, t.clipIx, clipBytes(c)));
    w.u32((uint32_t)p.tracks.size());
    for (const Track& k : p.tracks) w.u32(t.add(t.tracks, t.trackIx, trackBytes(k)));
}

bool readClip(Reader& r, Clip& c) {
    c.id = r.i32(); c.name = r.str(); c.gain = r.f32(); c.timestamp = r.u64();
    const uint32_t n = r.count(21);
    for (uint32_t i = 0; i < n && r.ok; ++i) {
        Segment s;
        s.sourceId = r.i32(); s.srcStart = r.i64(); s.length = r.i64(); s.muted = r.u8() != 0;
        if (s.length <= 0 || s.srcStart < 0) r.ok = false;
        c.segments.push_back(s);
    }
    if (!(c.gain >= 0.0f && c.gain <= kMaxClipGain)) c.gain = 1.0f;
    return r.ok && c.id > 0;
}
bool readTrack(Reader& r, Track& t) {
    t.id = r.i32(); t.name = r.str(); t.gain = r.f32();
    t.muted = r.u8() != 0; t.hidden = r.u8() != 0;
    const uint32_t n = r.count(20);
    for (uint32_t i = 0; i < n && r.ok; ++i) {
        PlacedClip p;
        p.clipId = r.i32(); p.startFrame = r.i64(); p.lengthFrames = r.i64();
        if (p.startFrame < 0 || p.lengthFrames < 0) r.ok = false;
        t.clips.push_back(p);
    }
    if (!(t.gain >= 0.0f && t.gain <= kMaxClipGain)) t.gain = 1.0f;
    t.sortClips();
    return r.ok && t.id > 0;
}

} // namespace

bool Document::saveProject(const std::wstring& path, bool withHistory) {
    Tables tables;
    Writer states;
    std::vector<const UndoNode*> nodes;
    if (withHistory) {
        nodes = undo_.allNodes();
        for (const UndoNode* n : nodes) writeState(states, tables, n->snapshot);
    }
    // The live project is what the file is about, whatever the history says: it is
    // written as its own state, last (a volume drag's live value excepted -- the UI
    // puts the step's value back before saving). Without the history it is the only one.
    writeState(states, tables, project_);
    const int currentState = (int)nodes.size();

    // Only the sources some stored state uses.
    std::vector<int> used;
    auto use = [&](const Project& p) {
        for (const Clip& c : p.library)
            for (const Segment& s : c.segments)
                if (std::find(used.begin(), used.end(), s.sourceId) == used.end()) used.push_back(s.sourceId);
    };
    use(project_);
    for (const UndoNode* n : nodes) use(n->snapshot);

    Writer w;
    w.u32(kMagic); w.u32(kVersion);
    uint32_t nSources = 0;
    for (const Source& s : sources_) if (std::find(used.begin(), used.end(), s.id) != used.end()) ++nSources;
    w.u32(nSources);
    for (const Source& s : sources_) {
        if (std::find(used.begin(), used.end(), s.id) == used.end()) continue;
        w.i32(s.id); w.str(s.path); w.i64(s.frames);
        w.u8((uint8_t)((s.hasVideo ? 1 : 0) | (s.hasAudio ? 2 : 0) | (s.still ? 4 : 0)));
        w.i32(s.width); w.i32(s.height); w.i32(s.fpsNum); w.i32(s.fpsDen);
        w.u64(s.fileTime); w.u64(s.fileSize);
    }
    w.u32((uint32_t)tables.clips.size());
    for (const std::string& c : tables.clips) w.raw(c.data(), c.size());
    w.u32((uint32_t)tables.tracks.size());
    for (const std::string& t : tables.tracks) w.raw(t.data(), t.size());
    w.u32((uint32_t)nodes.size() + 1);
    w.raw(states.b.data(), states.b.size());
    // The history: each node's parent (earlier in the list), its remembered redo
    // branch, its name and its state, which is the node's own index.
    w.u8(withHistory ? 1 : 0);
    if (withHistory) {
        // Each node's index from a map built once: a history carried across sessions
        // grows without bound, and saving has to stay linear in it.
        std::unordered_map<const UndoNode*, int> index;
        index.reserve(nodes.size());
        for (size_t i = 0; i < nodes.size(); ++i) index.emplace(nodes[i], (int)i);
        auto at = [&](const UndoNode* n) { auto it = index.find(n); return it == index.end() ? -1 : it->second; };
        w.u32((uint32_t)nodes.size());
        for (const UndoNode* n : nodes) {
            w.i32(at(n->parent));
            w.i32(n->lastChild);
            w.str(n->desc);
        }
        w.i32(at(undo_.current()));
    }
    w.i32(currentState);
    w.i32(view_.selClipId); w.i64(view_.selStart); w.i64(view_.selEnd); w.i64(view_.playheadFrame);
    w.u32(kEnd);

    // Written beside the old file and swapped in, so a save that fails part way
    // leaves the last good project where it was.
    // Not a .vcep: one left by a save that never finished (the power gone between the
    // write and the move) mustn't be offered as a project, and the next save replaces it.
    const std::wstring tmp = path + L".saving";
    HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD wrote = 0;
    const bool ok = WriteFile(h, w.b.data(), (DWORD)w.b.size(), &wrote, nullptr) && wrote == w.b.size() &&
                    FlushFileBuffers(h);
    CloseHandle(h);
    // The project is still in memory: a save that can't be finished leaves nothing
    // beside the file, and is tried again.
    if (!ok || !folders::moveIntoPlace(tmp, path)) {
        DeleteFileW(tmp.c_str());
        return false;
    }
    markSaved();
    return true;
}

bool Document::loadProject(const std::wstring& path, std::wstring* err) {
    auto fail = [&](const wchar_t* why) { if (err) *err = why; return false; };
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return fail(L"The file can't be opened.");
    LARGE_INTEGER size{};
    GetFileSizeEx(h, &size);
    if (size.QuadPart > (1LL << 30)) { CloseHandle(h); return fail(L"The file is far too large to be a project."); }
    std::string data((size_t)size.QuadPart, '\0');
    DWORD got = 0;
    const bool readOk = data.empty() || (ReadFile(h, &data[0], (DWORD)data.size(), &got, nullptr) && got == data.size());
    CloseHandle(h);
    if (!readOk) return fail(L"The file can't be read.");

    Reader r{ data.data(), data.size() };
    if (r.u32() != kMagic) return fail(L"This isn't a Video Clip Editor project.");
    const uint32_t version = r.u32();
    if (version != kVersion) return fail(L"This project was saved by a newer version of the app.");

    std::vector<Source> sources;
    int maxSource = 0;
    const uint32_t nSources = r.count(49);
    for (uint32_t i = 0; i < nSources && r.ok; ++i) {
        Source s;
        s.id = r.i32(); s.path = r.str(); s.frames = r.i64();
        const uint8_t fl = r.u8();
        s.hasVideo = fl & 1; s.hasAudio = (fl & 2) != 0; s.still = (fl & 4) != 0;
        s.width = r.i32(); s.height = r.i32(); s.fpsNum = r.i32(); s.fpsDen = r.i32();
        s.fileTime = r.u64(); s.fileSize = r.u64();
        if (s.id <= 0) r.ok = false;
        maxSource = std::max(maxSource, s.id);
        sources.push_back(std::move(s));
    }
    auto sourceKnown = [&](int id) {
        for (const Source& s : sources) if (s.id == id) return true;
        return false;
    };

    std::vector<Clip> clips;
    const uint32_t nClips = r.count(24);
    for (uint32_t i = 0; i < nClips && r.ok; ++i) {
        Clip c;
        if (!readClip(r, c)) break;
        for (const Segment& s : c.segments) if (!sourceKnown(s.sourceId)) r.ok = false;
        clips.push_back(std::move(c));
    }
    std::vector<Track> tracks;
    const uint32_t nTracks = r.count(18);
    for (uint32_t i = 0; i < nTracks && r.ok; ++i) {
        Track t;
        if (!readTrack(r, t)) break;
        tracks.push_back(std::move(t));
    }
    if (!r.ok) return fail(L"The project file is damaged.");

    std::vector<Project> states;
    int maxClip = 0, maxTrack = 0;
    const uint32_t nStates = r.count(36);
    for (uint32_t i = 0; i < nStates && r.ok; ++i) {
        Project p;
        p.nextClipId = r.i32(); p.nextTrackId = r.i32(); p.mixGain = r.f32();
        p.format.width = r.i32(); p.format.height = r.i32();
        p.format.fpsNum = r.i32(); p.format.fpsDen = r.i32();
        if (!(p.mixGain >= 0.0f && p.mixGain <= kMaxClipGain)) p.mixGain = 1.0f;
        const uint32_t nc = r.count(4);
        for (uint32_t k = 0; k < nc && r.ok; ++k) {
            const uint32_t ix = r.u32();
            if (ix >= clips.size()) { r.ok = false; break; }
            p.library.push_back(clips[ix]);
            maxClip = std::max(maxClip, clips[ix].id);
        }
        const uint32_t nt = r.count(4);
        for (uint32_t k = 0; k < nt && r.ok; ++k) {
            const uint32_t ix = r.u32();
            if (ix >= tracks.size()) { r.ok = false; break; }
            p.tracks.push_back(tracks[ix]);
            maxTrack = std::max(maxTrack, tracks[ix].id);
        }
        states.push_back(std::move(p));
    }
    if (!r.ok || states.empty()) return fail(L"The project file is damaged.");

    const bool hasHistory = r.u8() != 0;
    std::vector<UndoTree::FlatNode> flat;
    int currentNode = -1;
    if (hasHistory) {
        const uint32_t nNodes = r.count(12);
        if (nNodes + 1 != states.size()) r.ok = false;
        for (uint32_t i = 0; i < nNodes && r.ok; ++i) {
            UndoTree::FlatNode f;
            f.parent = r.i32(); f.lastChild = r.i32(); f.desc = r.str();
            f.snapshot = states[i];
            flat.push_back(std::move(f));
        }
        currentNode = r.i32();
    }
    const int currentState = r.i32();
    ViewState v;
    v.selClipId = r.i32(); v.selStart = r.i64(); v.selEnd = r.i64(); v.playheadFrame = r.i64();
    if (r.u32() != kEnd) r.ok = false;
    if (!r.ok || currentState < 0 || currentState >= (int)states.size())
        return fail(L"The project file is damaged.");

    // All of it read: only now does the document change.
    project_ = states[(size_t)currentState];
    sources_ = std::move(sources);
    nextSourceId_ = maxSource + 1;
    // Ids are never reused within a session, across every state the history can
    // reach as well as the current one.
    project_.nextClipId = std::max(project_.nextClipId, maxClip + 1);
    project_.nextTrackId = std::max(project_.nextTrackId, maxTrack + 1);
    if (project_.tracks.empty()) {
        Track t; t.id = project_.nextTrackId++; t.name = L"Track 1";
        project_.tracks.push_back(std::move(t));
    }
    bool rebuilt = false;
    if (hasHistory) {
        for (UndoTree::FlatNode& f : flat) {
            f.snapshot.nextClipId = std::max(f.snapshot.nextClipId, maxClip + 1);
            f.snapshot.nextTrackId = std::max(f.snapshot.nextTrackId, maxTrack + 1);
        }
        rebuilt = undo_.rebuild(flat, currentNode);
    }
    // A missing or damaged history costs the history, not the project.
    if (!rebuilt) undo_.init(project_);
    view_ = v;
    clampSelection(project_, view_.selClipId, view_.selStart, view_.selEnd);
    view_.playheadFrame = std::max<int64_t>(0, view_.playheadFrame);
    markSaved();
    return true;
}
