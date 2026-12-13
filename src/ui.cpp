#include "app.h"
#include "assoc.h"
#include "document.h"
#include "exepath.h"
#include "engine.h"
#include "handoff.h"
#include "decoder.h"
#include "encoder.h"
#include "waveform.h"
#include "dialogs.h"
#include "launch.h"
#include "layout.h"
#include "media.h"
#include "mediastore.h"
#include "placement.h"
#include "plan.h"
#include "appicon.h"
#include "resource.h"
#include "timebase.h"
#include "transport.h"
#include "selhistory.h"
#include "snap.h"
#include "folders.h"
#include "videoexport.h"
#include "videoplayer.h"
#include "volume.h"
#include <commctrl.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <windowsx.h>
#include <string>
#include <vector>
#include <deque>
#include <atomic>
#include <map>
#include <optional>
#include <set>
#include <thread>
#include <algorithm>
#include <climits>
#include <cmath>

#define WM_APP_PLAYEND (WM_APP + 1)
// Wakes the main loop to open what is in App::launchQueue: posted once the window is
// up, and whenever another copy hands a command line over.
#define WM_APP_LAUNCH (WM_APP + 2)
// Posted by the audio thread: playback moved to another output device, or lost the last.
#define WM_APP_DEVICE (WM_APP + 3)
// Posted by the media loader: more of a source has been read (MediaStore::drain).
#define WM_APP_MEDIA (WM_APP + 4)
// Posted by the video player: a frame the viewer may be waiting for is ready.
#define WM_APP_FRAME (WM_APP + 5)

// The timer that settles the viewer's decode size once a resize has stopped.
static const UINT_PTR kBoxTimer = 2;

// A path given on a command line, made absolute against this process's working
// directory -- the project path is kept (title, Save, where exports default to), and
// a copy handing files over runs in a different directory from the one receiving --
// and with any 8.3 short names in it spelt out, so the title shows the real name.
static std::wstring fullPath(const std::wstring& p) {
    const DWORD need = GetFullPathNameW(p.c_str(), 0, nullptr, nullptr);
    if (need == 0) return p;
    std::wstring out(need, L'\0');
    const DWORD n = GetFullPathNameW(p.c_str(), need, &out[0], nullptr);
    out.resize(n < need ? n : 0);
    if (out.empty()) return p;
    const DWORD longNeed = GetLongPathNameW(out.c_str(), nullptr, 0);   // 0 if it doesn't exist
    if (longNeed == 0) return out;
    std::wstring longer(longNeed, L'\0');
    const DWORD m = GetLongPathNameW(out.c_str(), &longer[0], longNeed);
    if (m == 0 || m >= longNeed) return out;
    longer.resize(m);
    return longer;
}

// The files a command line names (launch::isFileArg), each made absolute (fullPath). A
// request is kept in this form from the moment it arrives: it may be opened only after
// a file dialog has moved the working directory, or by another copy of the app.
static std::vector<std::wstring> launchFiles(const std::vector<std::wstring>& args) {
    std::vector<std::wstring> files;
    for (const std::wstring& a : args)
        if (launch::isFileArg(a)) files.push_back(fullPath(a));
    return files;
}

// Where this app keeps what it remembers between sessions, under HKEY_CURRENT_USER:
// the window's placement, and the folder of the last project opened or saved.
static const wchar_t* kRegKey = L"Software\\VideoClipEditor";
static const wchar_t* kLastProjectFolder = L"LastProjectFolder";

// A file's last write time and size, as a Source records them.
static void fileStamp(const std::wstring& path, uint64_t& time, uint64_t& size) {
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    time = size = 0;
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) return;
    time = ((uint64_t)fad.ftLastWriteTime.dwHighDateTime << 32) | fad.ftLastWriteTime.dwLowDateTime;
    size = ((uint64_t)fad.nFileSizeHigh << 32) | fad.nFileSizeLow;
}

// ----------------------------------------------------------------- theme colors
namespace col {
    const COLORREF bg        = RGB(28, 28, 32);
    const COLORREF panel     = RGB(36, 37, 43);
    const COLORREF transport = RGB(44, 46, 54);
    const COLORREF card      = RGB(52, 54, 63);
    const COLORREF cardSel   = RGB(60, 74, 104);
    const COLORREF cardEdge  = RGB(70, 72, 84);
    const COLORREF waveBg    = RGB(40, 42, 50);
    const COLORREF wave      = RGB(96, 170, 240);
    const COLORREF waveMuted = RGB(84, 90, 104);
    const COLORREF waveSel   = RGB(255, 196, 92);
    const COLORREF selRect   = RGB(66, 78, 96);
    const COLORREF accent    = RGB(78, 202, 122);
    const COLORREF accentDk  = RGB(52, 150, 92);
    const COLORREF stop      = RGB(224, 96, 96);
    const COLORREF warn      = RGB(214, 150, 60);
    const COLORREF text      = RGB(232, 232, 238);
    const COLORREF dim       = RGB(158, 160, 172);
    const COLORREF btn       = RGB(62, 64, 74);
    const COLORREF btnHot    = RGB(78, 82, 96);
    const COLORREF playhead  = RGB(255, 240, 120);
    const COLORREF ruler     = RGB(30, 31, 37);
    const COLORREF clipBlk   = RGB(70, 108, 150);
    const COLORREF clipBlkSel= RGB(96, 140, 196);
    const COLORREF film      = RGB(24, 25, 30);
    const COLORREF picture   = RGB(0, 0, 0);
}

// ----------------------------------------------------------------- transport ids
enum TB { TB_ADD, TB_TRACK, TB_EXPORT, TB_PLAYALL, TB_STOP, TB_UNDO, TB_REDO, TB_HISTORY, TB_COUNT };
// The viewer's own buttons, under its picture: to the start, a frame back, play/pause,
// a frame on, to the end.
enum VB { VB_START, VB_BACK, VB_PLAY, VB_FWD, VB_END, VB_COUNT };

// ----------------------------------------------------------------- context menu ids
enum {
    IDM_PLAY = 100, IDM_PLAYSEL, IDM_CLEARSEL, IDM_SAVESEL, IDM_CROP,
    IDM_EDIT, IDM_RENAME, IDM_DELETE,
    IDM_MUTESEL, IDM_UNMUTESEL, IDM_DELETESEL,
    IDM_EXPORTCLIP, IDM_EXPORTSEL, IDM_EXPORTCLIPAUDIO,
    IDM_SETVOL,             // type the clip's volume in
    IDM_STOPCLIP,           // stop the clip and take its cursor back to the start
    IDM_STILLLEN,           // a still picture's length
    IDM_LOCATE,             // find a missing file
    IDM_ADDMEDIA,
    IDM_ADDTL_BASE = 200,   // + track index
    IDM_TL_REMOVE = 300, IDM_TL_GAP, IDM_TL_CLOSEGAP, IDM_TL_RIPPLE,
    IDM_TL_SETVOL, IDM_TL_EDIT,
    IDM_TRK_RENAME = 320, IDM_TRK_REMOVE, IDM_TRK_SETVOL, IDM_TRK_MIXVOL,
    IDM_TRK_MUTE, IDM_TRK_HIDE, IDM_TRK_UP, IDM_TRK_DOWN,
    IDM_SORT_NAME = 340, IDM_SORT_TIME,
    IDM_REDO_BASE = 400,
};

// Menu bar command ids
enum {
    IDC_ADDFILES = 1000, IDC_NEWPROJ, IDC_OPENPROJ, IDC_SAVEPROJ, IDC_SAVEPROJAS,
    IDC_EXPORTVIDEO, IDC_EXPORTAUDIO, IDC_EXIT,
    IDC_UNDO, IDC_REDO, IDC_HISTORY, IDC_ADDTRACK, IDC_CONTROLS, IDC_RIPPLEMODE,
    IDC_SAVEHISTORY, IDC_ASSOC, IDC_MIXVOL, IDC_FORMAT
};

// A laid-out card: its clip, its frame, and its parts (layout::cardRects) -- `volPct`
// is the readout beside the volume slider, which a double-click types a volume into.
struct CardLayout : layout::CardRects { int clipId = -1; RECT card{}; };
// A 64-bit FNV-1a hash of the values mixed into it: the fingerprints that say whether
// what something is made of has changed (a playing source re-armed, pictures rebuilt).
struct Fingerprint {
    uint64_t h = 1469598103934665603ull;
    void mix(uint64_t v) { for (int i = 0; i < 8; ++i) { h ^= (v >> (i * 8)) & 0xFF; h *= 1099511628211ull; } }
};
struct PlacedLayout { int trackId, index, clipId; RECT rc; };
// `volLab` is the "Volume  100%" row above the track's slider; `hideRc` and `muteRc`
// the toggles for its pictures and its sound.
struct TrackLayout { int trackId; RECT header, lane; RECT nameRc, delRc, volRc, volLab, hideRc, muteRc; };

enum class Mode { None, WaveSelect, CardDrag, ClipMove, TimelineSeek, ClipVolume, TrackVolume, MixVolume,
                  ZoomDrag, TlVScroll, TlHScroll, SplitDrag, ViewerScrub, EdRulerSeek };

// What the viewer shows: the timeline, or a clip; where in it; and whether it plays.
struct ViewerTarget {
    bool timeline = true;
    int clipId = -1;
    int64_t t = 0;
    bool playing = false;
};

static bool contains(const std::vector<int>& ids, int id) {
    return std::find(ids.begin(), ids.end(), id) != ids.end();
}

struct App {
    HWND hwnd = nullptr;
    Document doc;
    PlaybackEngine engine;
    MediaStore store;
    VideoPlayer player;
    vexport::Exporter exporter;
    float sc = 1.0f;               // dpi scale
    HFONT fNorm=0, fSmall=0, fBold=0, fBig=0;

    RECT rcTransport{}, rcLibrary{}, rcTimeline{}, rcViewer{}, rcSplit{};
    RECT tbRects[TB_COUNT]{};
    RECT zoomRc{};                 // global time-scale slider (transport bar)
    RECT timeRc{}, scaleLabRc{};   // position/length readout and the "Scale" caption
    RECT mixLabRc{}, mixVolRc{}, mixPctRc{};   // the mix volume: caption, slider, readout
    int transportH = 0;            // laid-out toolbar height (grows when it wraps)
    // The viewer's parts: what it shows (header), the picture, the scrub bar under it,
    // and its buttons.
    RECT vHead{}, vPic{}, vScrub{}, vBtn[VB_COUNT]{};
    int vHot = -1;                 // hovered viewer button
    // The viewer's share of the width beside the library; the splitter between them
    // moves it.
    float viewerFrac = 0.40f;
    int splitGrab = 0;

    std::wstring projectPath;      // current .vcep path (empty = unsaved)
    bool lastTitleDirty = false;   // last unsaved-changes state reflected in the title

    // Transient status badge: undo and redo say what they did, and commands whose
    // result is off-screen say where it went. Expires on the timer.
    std::wstring toastText;
    std::wstring toastDetail;   // a dimmer second line; empty for a one-line toast
    DWORD toastUntil = 0;
    // The toolbar's tooltips (Undo / Redo / History name what they would do), and
    // the text handed to the one being shown.
    HWND tip = nullptr;
    bool tipsOn = true;
    std::wstring tipText;
    RECT tipRects[TB_COUNT]{};

    // Clips just added to the library (revealClips): their cards are outlined until
    // flashUntil. Those added while the library is off screen -- under the full-window
    // editor, or the window minimized -- wait in revealLater until it is back.
    std::vector<int> flashIds;
    DWORD flashUntil = 0;
    std::vector<int> revealLater;
    // The toast up now is about cards it must not cover (paintToast moves down off
    // them), or promises a reveal that will speak for itself once it happens. Both
    // are reset by every toast().
    std::vector<int> toastAvoid;
    bool toastPromisesReveal = false;

    // scroll / zoom
    int libScroll = 0, libContentH = 0;
    int cardsScroll = 0;   // the libScroll the cards were last laid out at
    double pxPerSec = 60.0;
    int tlScrollX = 0, tlScrollY = 0, tlContentH = 0;
    int trackHeaderW = 128, rulerH = 22;
    int vscrollGrab = 0;           // grab offset within the timeline scrollbar thumb
    int hscrollGrab = 0;           // ...and within the horizontal one
    layout::SliderZoom sliderZoom{};   // what the Scale slider's current drag holds still
    // Whether the view chases the playhead during timeline playback. Cleared by any
    // manual scroll; set again when playback starts, when the playhead is clicked
    // somewhere, and when it comes back into the view by itself (layout::followTick).
    bool followPlayhead = true;

    // layout caches (rebuilt each layout())
    std::vector<CardLayout> cards;
    std::vector<PlacedLayout> placed;
    std::vector<TrackLayout> trackLays;

    // playback / preview state.
    // previewCursor is the authoritative play position for the previewed clip: the
    // cursor is drawn there, and play/resume always (re)starts there, so a seek made
    // while stopped or paused is honoured.
    int previewClipId = -1;
    bool previewIsSel = false;     // the armed source spans the selection, not the whole clip
    int64_t previewCursor = 0;     // frame within clip (display + start point)
    int64_t previewBegin = 0;      // frame range the armed source covers, [begin,end)
    int64_t previewEnd = 0;
    bool previewSeekPending = false;  // cursor moved while not playing; re-arm on resume
    bool timelinePlaying = false;
    int64_t playheadFrame = 0;
    // Which arrangement the engine's timeline snapshot was built from; see
    // timelineFingerprint(). 0 = the engine holds no arrangement of ours.
    uint64_t armedFingerprint = 0;
    // The sources last handed to the engine, kept so a volume changed while they play
    // is heard at once (syncPlaybackGains): the timeline's, and the preview's with the
    // clip it plays.
    std::shared_ptr<TimelineSource> armedTimeline;
    std::shared_ptr<TimelineSource> armedPreview;
    int armedPreviewClipId = -1;
    uint64_t armedPreviewFp = 0;   // previewSoundFp of the clip when it was armed

    // What the viewer was last told to show (updateViewer), and the pictures it is
    // shown from, rebuilt when what they are made of changes.
    VideoPlayer::PicturePtr timelinePic, clipPic;
    uint64_t timelinePicFp = 0, clipPicFp = 0;
    int clipPicId = -1;
    VideoPlayer::PicturePtr shownPic;
    int64_t shownT = -1;
    bool shownPlaying = false;
    bool viewerJumped = false;     // the position moved by a seek, not by playing on
    // What is on screen, for invalidating only what a playback tick moves
    // (refreshPlaying, pollViewerFrame): the picture last drawn in the viewer, and
    // where the timeline's playhead was last drawn.
    media::FramePtr paintedFrame;
    std::wstring paintedMessage;   // what the viewer said in its place, with no frame
    int paintedPlayheadX = INT_MIN / 2, paintedCursorX = INT_MIN / 2;
    // While a selection edge is dragged, the viewer shows the frame at the edge.
    int scrubClipId = -1;
    int64_t scrubFrame = 0;
    // The viewer's picture area as last laid out; the player decodes to fit it once a
    // resize has settled (kBoxTimer).
    int boxW = 0, boxH = 0;

    // selection (belongs to selClipId)
    int selClipId = -1;
    int64_t selStart = 0, selEnd = 0;
    int64_t waveAnchor = 0;        // fixed edge while sweeping/edge-dragging a card selection
    bool waveEdgeDrag = false;     // true when a card WaveSelect drag grabbed an existing edge

    // The selection as it stood when the current mouse gesture began, so Esc can put
    // it back (see cancelDrag).
    int selSaveClipId = -1;
    int64_t selSaveStart = 0, selSaveEnd = 0;

    // Selection history, so Ctrl+Z steps back through selections as well as edits.
    selhist::History selHist;

    // Command lines still to open, oldest first, each as its files' absolute paths
    // (launchFiles): this copy's own, then any that later copies handed over. Opened
    // only from the main message loop -- see openLaunchRequests.
    std::deque<std::vector<std::wstring>> launchQueue;
    // How many calls of the window procedure are on the stack (WndProc). Every dialog,
    // message box and menu runs its modal loop inside one, so 0 means none is open.
    int wndProcDepth = 0;
    // Where this copy of the program is (exepath.h), looked up once.
    const std::wstring exe = exePath();
    HMENU fileMenu = nullptr;   // the menu bar's File menu (buildMenu)
    // The project file as it was when last opened or saved here (setProjectPath).
    launch::FileIdentity projectIdentity;

    // interaction
    Mode mode = Mode::None;
    POINT downPt{};
    bool dragged = false;
    int dragClipId = -1;           // CardDrag / ClipMove source clip; ClipVolume's clip
    int volTrackId = -1;           // TrackVolume drag target
    float volDragFrom = 1.0f;      // the volume a Clip/Track/MixVolume drag started from
    int moveTrackId = -1, moveIndex = -1;
    int64_t moveGrabOffset = 0;    // frames from clip start to grab point
    // Whether a saved project carries its edit history. On by default.
    bool saveHistory = true;

    bool rippleMode = false;      // standing preference (session-scoped)
    bool rippleShift = false;     // Shift seen during this drag (latched)
    bool rippleDrag = false;      // == rippleMode != rippleShift, for this drag
    // Where a clip being dragged along a lane would land, and the state machine that
    // decides it (snap.h). Computed once per pointer update and stored.
    snapping::Sticky dragSnap;
    int64_t dragSnapStart = 0;
    int dragSnapTrackId = -1;
    int hotTB = -1;
    int hotSelClip = -1;           // card whose selection-action button is hovered
    int hotSelBtn = 0;             // 0 none, 1 crop, 2 save-selection

    // full-window clip editor
    int editClipId = -1;           // >=0 => editor overlay is active for this clip
    bool editFineToggle = false;   // user forced the fine-tune edge strips on
    int editDrag = 0;              // 0 none, 1 main-select, 2 left strip, 3 right strip
    int64_t stripAnchorStart = 0;  // window start snapshot while dragging a strip
    int64_t stripSpanFrames = 0;   // width (frames) shown by each fine-tune strip
    int64_t stripFixedEdge = 0;    // the opposite (non-dragged) selection edge, captured at drag start
    int64_t stripDragFrame = 0;    // frame under the cursor for the strip currently being dragged
    int64_t mainDragAnchor = 0;    // fixed anchor frame while sweeping a selection on the main lane
    bool mainEdgeDrag = false;     // true when an editor main-view drag grabbed an existing selection edge
    int64_t rulerFrame = -1;       // a ruler drag (Mode::EdRulerSeek): the frame it last sought
    bool rulerSelPlay = false;     // ... and whether it began while the selection played
    int edHot = 0;                 // hovered editor button (see EB_* below)
    // editor layout rects (rebuilt in computeEditorLayout)
    // The ruler is a line of text, edRulerText, over the band of its ticks, edTicks.
    RECT edMain{}, edRulerText{}, edTicks{}, edLeft{}, edRight{}, edViewer{};
    enum { EB_NONE, EB_PLAY, EB_PLAYSEL, EB_FINE, EB_CROP, EB_MUTE, EB_DELSEL, EB_SAVE,
           EB_CLEAR, EB_DONE, EB_COUNT };
    RECT edBtn[EB_COUNT]{};
    int edToolbarH = 0;            // computed in computeEditorLayout; the row wraps when narrow
    bool timerFast = false;        // timer is at playhead-animation rate (see setTimerRate)

    // ------------------------------------------------------------- helpers
    int S(int v) const { return (int)(v * sc + 0.5f); }
    bool hasSel() const { return selClipId >= 0 && selEnd > selStart; }
    // Play All has something to play only when clips are on the timeline.
    bool timelineHasContent() const { return doc.project().timelineLengthFrames() > 0; }
    const Source* sourceOf(int id) const { return doc.findSource(id); }
    const SourceMedia* mediaOf(int sourceId) const { return store.get(sourceId); }

    // The frame of a clip's pictures showing at clip frame `t`: where it starts (`a`)
    // and where the next one does (`b`), in clip frames -- from the file's own frame
    // times once they have been read (MediaStore), which is exact even for a phone's
    // variable-rate video, and from its nominal frame rate until then -- within the
    // segment `t` is in. False where the clip plays only sound there (a file's sound
    // running on past its last frame included), or a still. `num`/`den` get the
    // nominal rate.
    // With `useIndex` false, the nominal grid even where the frame times are known --
    // where to step past a file's last frame, its sound running on.
    bool clipFrameEdges(const Clip& c, int64_t t, int64_t& a, int64_t& b, int* num = nullptr,
                        int* den = nullptr, bool useIndex = true) const {
        int i = 0; int64_t off = 0;
        if (!segs::locate(c.segments, t, i, off)) return false;
        const Segment& s = c.segments[(size_t)i];
        const Source* so = sourceOf(s.sourceId);
        if (!so || !so->hasVideo || so->still) return false;
        if (num) { *num = so->fpsNum; *den = so->fpsDen; }
        const int64_t src = s.srcStart + off;
        int64_t fs = 0, fe = 0;
        const SourceMedia* m = mediaOf(s.sourceId);
        if (useIndex && m && m->frameStarts.size() >= 2) {
            // The file's own frames: where they say there is none (its sound runs on
            // past the last), there is none -- every sample a place to cut.
            if (!m->frameEdges(src, fs, fe)) return false;
        } else if (so->hasFps()) {   // no index yet: the nominal grid
            const int64_t k = tb::gridIndex(src, so->fpsNum, so->fpsDen);
            fs = tb::gridStart(k, so->fpsNum, so->fpsDen);
            fe = tb::gridStart(k + 1, so->fpsNum, so->fpsDen);
        } else {
            return false;
        }
        // Within the segment: one that ends part way through a frame of its file ends
        // that frame there, where the next segment's frames begin.
        const int64_t segStart = t - off, segEnd = segStart + s.length;
        a = std::max(segStart, segStart + (fs - s.srcStart));
        b = std::min(segEnd, segStart + (fe - s.srcStart));
        return true;
    }
    // Clip frame `t` moved to the nearest boundary between two of the clip's video
    // frames there -- where a cut can go without splitting a frame -- but not out of the
    // segment it is in. Sound-only stretches keep every sample.
    int64_t snapClip(const Clip& c, int64_t t) const {
        const int64_t n = c.frames();
        t = std::max<int64_t>(0, std::min(t, n));
        int64_t a, b;
        if (t == n || !clipFrameEdges(c, t, a, b)) return t;
        return (t - a <= b - t) ? a : b;
    }
    int64_t snapClipId(int clipId, int64_t t) const {
        const Clip* c = doc.project().findClip(clipId);
        return c ? snapClip(*c, t) : t;
    }
    // A timeline position moved to the project's frame grid.
    int64_t snapTimeline(int64_t f) const {
        const VideoFormat fm = doc.effectiveFormat();
        return fm.set() ? tb::snapToGrid(std::max<int64_t>(0, f), fm.fpsNum, fm.fpsDen) : std::max<int64_t>(0, f);
    }

    // How close (px, each side) the cursor must be to a selection edge to grab it.
    int selEdgeGrab() const { return S(8); }
    // Which edge of a selection drawn at [sx0, sx1] the cursor at x is grabbing:
    // 0 = neither, 1 = left/start edge, 2 = right/end edge.
    int hitSelEdge(int x, int sx0, int sx1) const {
        int g = selEdgeGrab();
        int dl = std::abs(x - sx0), dr = std::abs(x - sx1);
        bool nl = dl <= g, nr = dr <= g;
        if (nl && nr) return dl <= dr ? 1 : 2;
        if (nl) return 1;
        if (nr) return 2;
        return 0;
    }
    bool draggingSelEdge() const {
        return editDrag == 2 || editDrag == 3 || mainEdgeDrag ||
               (mode == Mode::WaveSelect && waveEdgeDrag);
    }
    bool overSelEdge(POINT p) const {
        if (!hasSel()) return false;
        if (editorActive()) {
            if (selClipId != editClipId) return false;
            if (editFineNeeded() && (PtInRect(&edLeft, p) || PtInRect(&edRight, p))) return true;
            if (PtInRect(&edMain, p)) return hitSelEdge(p.x, edMainX(selStart), edMainX(selEnd)) != 0;
            return false;
        }
        if (!PtInRect(&rcLibrary, p)) return false;
        for (auto& c : cards) if (c.clipId == selClipId) {
            if (!PtInRect(&c.wave, p)) return false;
            const Clip* cl = doc.project().findClip(selClipId);
            int64_t nf = cl ? cl->frames() : 0;
            if (nf <= 0) return false;
            int ww = std::max(1, (int)(c.wave.right - c.wave.left));
            int sx0 = c.wave.left + (int)((double)selStart / nf * ww);
            int sx1 = c.wave.left + (int)((double)selEnd / nf * ww);
            return hitSelEdge(p.x, sx0, sx1) != 0;
        }
        return false;
    }
    bool draggingCard() const { return mode == Mode::CardDrag && dragged; }
    bool overCardDragHandle(POINT p) const {
        if (editorActive() || !PtInRect(&rcLibrary, p)) return false;
        for (auto& c : cards) if (PtInRect(&c.top, p)) {
            if (PtInRect(&c.play, p) || PtInRect(&c.stop, p) || PtInRect(&c.del, p)) return false;
            return true;
        }
        return false;
    }
    bool overSplitter(POINT p) const { return !editorActive() && PtInRect(&rcSplit, p); }

    void makeFonts() {
        if (fNorm) { DeleteObject(fNorm); DeleteObject(fSmall); DeleteObject(fBold); DeleteObject(fBig); }
        auto mk = [&](int h, int w) {
            return CreateFontW(-S(h), 0, 0, 0, w, 0, 0, 0, DEFAULT_CHARSET,
                OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, VARIABLE_PITCH,
                L"Segoe UI");
        };
        fNorm = mk(14, FW_NORMAL); fSmall = mk(12, FW_NORMAL);
        fBold = mk(14, FW_SEMIBOLD); fBig = mk(17, FW_SEMIBOLD);
    }

    // Global time scale (pixels per second) bounds + log mapping for the slider.
    static constexpr double kZoomMin = 2.0, kZoomMax = 2000.0;
    float zoomToFrac() const {
        double lo = std::log(kZoomMin), hi = std::log(kZoomMax);
        return (float)((std::log(pxPerSec) - lo) / (hi - lo));
    }
    static double zoomAtFrac(float f) {
        f = std::max(0.0f, std::min(1.0f, f));
        double lo = std::log(kZoomMin), hi = std::log(kZoomMax);
        return std::exp(lo + f * (hi - lo));
    }
    void zoomAbout(double newPxPerSec, const layout::ZoomAnchor& a) {
        pxPerSec = std::max(kZoomMin, std::min(kZoomMax, newPxPerSec));
        tlScrollX = layout::scrollKeeping(a, pxPerFrame());
        clampScroll();
    }
    void zoomFromSlider(float frac) {
        zoomAbout(zoomAtFrac(frac),
                  layout::sliderZoomStep(sliderZoom, playheadFrame, tlScrollX, pxPerFrame()));
    }

    // frames <-> timeline pixel x (client coords)
    double pxPerFrame() const { return pxPerSec / kRate; }
    int frameToX(int64_t f) const {
        return rcTimeline.left + trackHeaderW - tlScrollX + (int)(f * pxPerFrame());
    }
    int64_t xToFrame(int x) const {
        double f = (x - (rcTimeline.left + trackHeaderW) + tlScrollX) / pxPerFrame();
        return f < 0 ? 0 : (int64_t)f;
    }

    // ----------------------------------------------------- full-window clip editor
    bool editorActive() const { return editClipId >= 0; }
    int64_t editClipFrames() const {
        const Clip* c = doc.project().findClip(editClipId);
        return c ? c->frames() : 0;
    }
    void openClipEditor(int clipId) {
        if (!doc.project().findClip(clipId)) return;
        editClipId = clipId;
        editDrag = 0; editFineToggle = false; edHot = EB_NONE;
        if (selClipId != clipId) { selClipId = clipId; selStart = selEnd = 0; }
        // The editor's viewer shows this clip: whatever else was playing stops.
        if (timelinePlaying || (previewClipId >= 0 && previewClipId != clipId)) stopAll();
        if (previewClipId != clipId) { previewClipId = clipId; previewCursor = 0; previewSeekPending = true; }
        int64_t cf = editClipFrames();
        stripSpanFrames = std::min<int64_t>(std::max<int64_t>(1, cf), (int64_t)(kRate * 0.6));
        viewerJumped = true;
        computeLayout();
        refresh();
    }
    void closeClipEditor() {
        // A gesture under way in the editor ends with it -- however it closes (an undo
        // can take its clip away mid-drag): left running, a scrub would carry on in the
        // main window. Only when it was open: a project being replaced closes it too,
        // and handles the main window's gestures itself.
        if (editorActive()) {
            if (isEditorScrub(mode)) mode = Mode::None;
            editDrag = 0;
            if (GetCapture() == hwnd) ReleaseCapture();
        }
        editClipId = -1; editDrag = 0; scrubClipId = -1; viewerJumped = true;
        revealPending();
        refresh();
    }

    // Are the fine-tune strips applicable to this clip at all (toggle on, or the
    // main view too coarse to nudge precisely by hand)? Independent of selection.
    bool editFineApplicable() const {
        if (selClipId != editClipId) return false;
        if (editFineToggle) return true;
        int64_t cf = editClipFrames();
        if (cf <= 0) return false;
        double durSec = (double)cf / kRate;
        int w = std::max(1, (int)(edMain.right - edMain.left));
        double pxPerSecMain = w / std::max(0.001, durSec);
        return pxPerSecMain < 100.0;
    }
    bool editFineNeeded() const {
        if (!editFineApplicable()) return false;
        if (editDrag == 1) return true;
        return hasSel() && selClipId == editClipId;
    }

    int edMainX(int64_t f) const {
        int64_t cf = std::max<int64_t>(1, editClipFrames());
        int w = (int)(edMain.right - edMain.left);
        return edMain.left + (int)((double)f / cf * w);
    }
    int64_t edMainFrame(int x) const {
        int64_t cf = std::max<int64_t>(1, editClipFrames());
        int w = std::max(1, (int)(edMain.right - edMain.left));
        double t = (double)(x - edMain.left) / w;
        t = std::max(0.0, std::min(1.0, t));
        return (int64_t)(t * cf);
    }
    // window (frames) shown by a fine strip centred on `center`
    void stripWindow(int64_t center, int64_t& ws, int64_t& we) const {
        int64_t cf = editClipFrames();
        int64_t span = std::min<int64_t>(std::max<int64_t>(1, stripSpanFrames), std::max<int64_t>(1, cf));
        ws = center - span / 2; we = ws + span;
        if (ws < 0) { ws = 0; we = span; }
        if (we > cf) { we = cf; ws = std::max<int64_t>(0, cf - span); }
    }

    // ----- editor interaction ------------------------------------------------
    void edButton(int id) {
        switch (id) {
        // Each transport button owns its own range: it pauses only what it
        // started, and switches playback to itself when the other one is running.
        case EB_PLAY: togglePreview(editClipId, false, true); break;   // whole clip
        case EB_PLAYSEL: if (hasSel() && selClipId == editClipId) togglePreview(editClipId, true, true); break;
        case EB_FINE: editFineToggle = !editFineToggle; break;
        case EB_CROP: if (hasSel() && selClipId == editClipId) cropSelection(); break;
        case EB_MUTE:
            if (const SelSound ss = selectionSound(editClipId); ss.any) muteSelection(editClipId, !ss.allMuted);
            break;
        case EB_DELSEL: deleteSelection(editClipId); break;
        case EB_SAVE: if (hasSel() && selClipId == editClipId) saveSelectionAsClip(); break;
        case EB_CLEAR: {
            // Undoable like a drag: this is the one-click way to lose a selection.
            selhist::Sel prev = curSel();
            selClipId = editClipId; selStart = selEnd = 0;
            recordSelChange(prev);
            break;
        }
        case EB_DONE: closeClipEditor(); return;
        }
        refresh();
    }
    void updateStripEdge(const RECT& box, int x) {
        int64_t cf = editClipFrames();
        int64_t span = std::min<int64_t>(std::max<int64_t>(1, stripSpanFrames), std::max<int64_t>(1, cf));
        int w = std::max(1, (int)(box.right - box.left));
        double t = (double)(x - box.left) / w; t = std::max(0.0, std::min(1.0, t));
        int64_t f = stripAnchorStart + (int64_t)(t * span);
        f = snapClipId(editClipId, std::max<int64_t>(0, std::min<int64_t>(cf, f)));
        stripDragFrame = f;
        // Keep a valid (non-collapsing) selection even if the dragged edge crosses
        // the fixed one: the selection is simply the span between the two.
        selStart = std::min(f, stripFixedEdge);
        selEnd   = std::max(f, stripFixedEdge);
        scrubTo(editClipId, f);
    }
    void beginStripDrag(int which, int64_t edge, const RECT& box, int x) {
        editDrag = which;
        stripFixedEdge = (which == 2) ? selEnd : selStart;  // the edge we are NOT dragging
        int64_t ws, we; stripWindow(edge, ws, we); stripAnchorStart = ws;
        updateStripEdge(box, x);
        SetCapture(hwnd); refresh();
    }
    void edDown(POINT p, bool /*dbl*/) {
        SetFocus(hwnd);
        downPt = p; dragged = false;
        for (int i = EB_PLAY; i < EB_COUNT; ++i)
            if (PtInRect(&edBtn[i], p)) { edButton(i); return; }
        if (viewerDown(p, false)) return;
        bool sel = hasSel() && selClipId == editClipId;
        if (editFineNeeded() && sel) {
            if (PtInRect(&edLeft, p))  { beginStripDrag(2, selStart, edLeft, p.x);  return; }
            if (PtInRect(&edRight, p)) { beginStripDrag(3, selEnd, edRight, p.x);    return; }
        }
        // The ruler, as on the timeline: press or drag along it to move the clip's
        // cursor. The selection stays, which a click on the lane clears.
        const RECT ruler = { edRulerText.left, edRulerText.top, edTicks.right, edTicks.bottom };
        if (PtInRect(&ruler, p)) {
            mode = Mode::EdRulerSeek; SetCapture(hwnd);
            rulerFrame = -1;
            rulerSelPlay = previewClipId == editClipId && previewIsSel && engine.isPlaying();
            rulerSeekTo(p.x);
            return;
        }
        if (PtInRect(&edMain, p)) {
            int64_t f = snapClipId(editClipId, edMainFrame(p.x));
            // Grab an existing selection edge (if the cursor is near one) so the
            // user can nudge one side without redrawing the whole selection.
            mainEdgeDrag = false;
            if (hasSel() && selClipId == editClipId) {
                int edge = hitSelEdge(p.x, edMainX(selStart), edMainX(selEnd));
                if (edge == 1)      { mainDragAnchor = selEnd;   mainEdgeDrag = true; }
                else if (edge == 2) { mainDragAnchor = selStart; mainEdgeDrag = true; }
            }
            editDrag = 1; selClipId = editClipId;
            if (!mainEdgeDrag) { mainDragAnchor = f; selStart = selEnd = f; }
            SetCapture(hwnd); refresh();
        }
    }
    void edMove(POINT p) {
        int oldHot = edHot; edHot = EB_NONE;
        for (int i = EB_PLAY; i < EB_COUNT; ++i) if (PtInRect(&edBtn[i], p)) edHot = i;
        if (mode == Mode::ViewerScrub) { viewerScrubTo(p.x); return; }
        if (mode == Mode::EdRulerSeek) { rulerSeekTo(p.x); return; }
        if (editDrag == 0) { if (edHot != oldHot || viewerHover(p)) refresh(); return; }
        if (!dragged && (std::abs(p.x - downPt.x) > S(3) || std::abs(p.y - downPt.y) > S(3))) dragged = true;
        if (editDrag == 1) {
            // Keep a valid selection even when the cursor sweeps past the anchor,
            // so the highlight (and strips) never blink out mid-drag.
            int64_t f = snapClipId(editClipId, edMainFrame(p.x));
            selStart = std::min(mainDragAnchor, f);
            selEnd   = std::max(mainDragAnchor, f);
            if (dragged) scrubTo(editClipId, f);
        }
        else if (editDrag == 2) updateStripEdge(edLeft, p.x);
        else if (editDrag == 3) updateStripEdge(edRight, p.x);
        refresh();
    }
    // The frame to put the editor's cursor at for x along the lane or the ruler: snapped
    // to a picture's start, and never the clip's very end, which a playing preview takes
    // as "start again" -- the start of the last frame instead.
    int64_t editorSeekFrame(int x) const {
        const Clip* c = doc.project().findClip(editClipId);
        if (!c) return 0;
        const int64_t cf = c->frames();
        int64_t f = snapClip(*c, edMainFrame(x));
        if (f >= cf && cf > 0) {
            int64_t a = 0, b = 0;
            f = clipFrameEdges(*c, cf - 1, a, b) ? a : cf - 1;
        }
        return f;
    }
    // A press-and-drag along the editor's ruler: the clip's cursor to the frame under x.
    // A move that lands on the same frame seeks nothing (the sound would jump back to
    // it); a drag begun while the selection played plays it again inside it.
    void rulerSeekTo(int x) {
        const int64_t f = editorSeekFrame(x);
        if (f == rulerFrame) return;
        rulerFrame = f;
        seekClip(editClipId, f, rulerSelPlay);
    }
    void edUp(POINT p) {
        if (isEditorScrub(mode)) {
            mode = Mode::None; if (GetCapture() == hwnd) ReleaseCapture(); refresh(); return;
        }
        // Ended before the capture is let go, as in onLUp (see onCaptureLost).
        int d = editDrag; editDrag = 0;
        if (GetCapture() == hwnd) ReleaseCapture();
        scrubClipId = -1;
        if (d == 1) {
            if (!dragged && !mainEdgeDrag) {
                selClipId = editClipId; selStart = selEnd = 0;
                seekClip(editClipId, editorSeekFrame(p.x));
            }
        }
        mainEdgeDrag = false;
        // d == 0 means the drag was already cancelled with Esc, which put the
        // selection back itself and so must not leave a history entry.
        if (d != 0) recordSelChangeFromDrag();
        viewerJumped = true;
        refresh();
    }
    void edWheel(POINT p, int delta) {
        if (!PtInRect(&edLeft, p) && !PtInRect(&edRight, p)) return;
        int64_t cf = std::max<int64_t>(1, editClipFrames());
        double f = (delta > 0 ? 1.0 / 1.2 : 1.2);
        stripSpanFrames = (int64_t)(stripSpanFrames * f);
        stripSpanFrames = std::max<int64_t>((int64_t)(kRate * 0.05), std::min<int64_t>(cf, stripSpanFrames));
        refresh();
    }
    // Show `clipId` at `f` in the viewer while an edge is dragged: where the cut will be.
    void scrubTo(int clipId, int64_t f) { scrubClipId = clipId; scrubFrame = f; }

    // --------------------------------------------------------- layout
    int trackLaneH() const { return S(84); }
    int trackGap()   const { return S(6); }
    // The narrowest the library may be: one card and the space beside it.
    int minLibraryW() const { const layout::CardMetrics cm = layout::cardMetrics(sc); return cm.minW + 2 * cm.pad; }
    int minViewerW() const { return S(260); }

    void computeLayout() {
        RECT rc; GetClientRect(hwnd, &rc);
        // The toolbar sizes itself first: it wraps to a second row on a narrow
        // window, and everything below starts under whatever height that came to.
        layoutTransport(rc.right);
        const int tH = std::max(transportH, S(62));
        rcTransport = { 0, 0, rc.right, tH };
        trackHeaderW = layout::cardMetrics(sc).headerW;   // holds the cards' volume slider
        rulerH = S(22);

        // The timeline along the bottom, sized to just fit its tracks; above it the
        // library, and the viewer beside it.
        int nTracks = (int)doc.project().tracks.size();
        int laneH = trackLaneH(), gap = trackGap();
        int neededTL = rulerH + nTracks * (laneH + gap) + gap;
        // A horizontal scrollbar eats into the lanes from below, so the pane has to
        // be that much taller to still "just fit" its tracks.
        if (tlContentW() > rc.right - trackHeaderW) neededTL += sbT();
        const int avail = rc.bottom - tH;
        const int minUpper = S(280);
        int tlH = neededTL;
        if (tlH > avail - minUpper) tlH = avail - minUpper;   // keep the library and viewer
        const int floorTL = rulerH + gap;
        if (tlH < floorTL) tlH = std::min(floorTL, avail);    // sanity floor
        const int upperBottom = rc.bottom - tlH;
        rcTimeline = { 0, upperBottom, rc.right, rc.bottom };

        const int splitW = S(6);
        int vw = (int)(viewerFrac * rc.right + 0.5f);
        vw = std::min(vw, (int)rc.right - minLibraryW() - splitW);
        vw = std::max(vw, std::min(minViewerW(), (int)rc.right / 2));
        rcViewer = { rc.right - vw, tH, rc.right, upperBottom };
        rcSplit = { rcViewer.left - splitW, tH, rcViewer.left, upperBottom };
        rcLibrary = { 0, tH, rcSplit.left, upperBottom };
        layoutViewer(rcViewer);

        layoutTracks();
        layoutCards();
        if (editorActive()) computeEditorLayout(rc);
        noteViewerBox();
    }

    // The viewer's parts inside `r`: a header naming what it shows, the picture, a
    // scrub bar for its whole length, and a row of buttons.
    void layoutViewer(const RECT& r) {
        vHead = { r.left, r.top, r.right, r.top + S(24) };
        const int bh = S(28), bw = S(40), bgap = S(6);
        const int rowTop = r.bottom - bh - S(6);
        const int total = VB_COUNT * bw + (VB_COUNT - 1) * bgap;
        int x = (r.left + r.right) / 2 - total / 2;
        for (int i = 0; i < VB_COUNT; ++i) { vBtn[i] = { x, rowTop, x + bw, rowTop + bh }; x += bw + bgap; }
        vScrub = { r.left + S(10), rowTop - S(16), r.right - S(10), rowTop - S(6) };
        vPic = { r.left, vHead.bottom, r.right, vScrub.top - S(6) };
        if (vPic.bottom < vPic.top) vPic.bottom = vPic.top;
    }

    // Tell the player the picture area's size -- once it has stopped changing: a new
    // size reopens the files, which mustn't happen for every pixel of a drag.
    void noteViewerBox() {
        const int w = std::max(16, (int)(vPic.right - vPic.left)), h = std::max(16, (int)(vPic.bottom - vPic.top));
        if (w == boxW && h == boxH) return;
        const bool first = boxW == 0;
        boxW = w; boxH = h;
        if (first) player.setBox(w, h);
        else SetTimer(hwnd, kBoxTimer, 300, nullptr);
    }

    void computeEditorLayout(const RECT& rc) {
        int pad = S(14);
        const int by = S(10), bh = S(34), gap = S(8), doneW = S(96);
        const int avail = std::max(S(200), (int)rc.right - pad - doneW - S(16));
        // In the order of layout::editorToolbarWidths, whose negative entry is the
        // gap between the transport and the edits.
        static const int order[] = { EB_PLAY, EB_PLAYSEL, EB_FINE, EB_NONE, EB_CROP,
                                     EB_MUTE, EB_DELSEL, EB_SAVE, EB_CLEAR };
        const std::vector<int> widths = layout::editorToolbarWidths(sc);
        auto f = layout::flowButtons(widths, pad, by, bh, gap, avail, S(10));
        for (size_t i = 0; i < widths.size(); ++i)
            if (order[i] != EB_NONE) edBtn[order[i]] = f.rects[i];
        int doneLeft = std::max(f.endX, (int)rc.right - pad - doneW);
        edBtn[EB_DONE] = { doneLeft, f.endY, doneLeft + doneW, f.endY + bh };
        edToolbarH = std::max(f.height, S(56));

        const int contentTop = edToolbarH + S(4);
        const int contentBot = rc.bottom - pad;
        // The main lane spans the full width whatever else shows, so it is set first
        // and editFineNeeded() can measure its scale.
        edMain = { pad, contentTop, rc.right - pad, contentBot };
        const layout::EditorContent e =
            layout::editorContent(sc, pad, contentTop, rc.right - pad, contentBot, pad, editFineNeeded());
        edViewer = e.viewer; edRulerText = e.rulerText; edTicks = e.ticks; edMain = e.lane;
        edLeft = e.left; edRight = e.right;
        layoutViewer(edViewer);
    }

    // Four groups: transport actions from the left, then the mix volume and the time
    // readout, and the history group (Scale slider, Undo, Redo, History) pinned to
    // the right; layout::flowTransport drops whichever group would collide onto a
    // new row and the toolbar grows to match.
    void layoutTransport(int width) {
        const layout::TransportMetrics m = layout::transportMetrics(sc);
        const int h = m.h, gap = m.gap;
        const auto f = layout::flowTransport(width, m.margin, gap, m.leftW,
                                             m.mixGap, m.mixW, m.timeGap, m.timeW, m.rightW);
        auto rowY = [&](int row) { return m.y0 + row * (h + gap); };
        auto sliderIn = [&](int x0, int w, int y) {
            return RECT{ x0, y + h / 2 - m.sliderH / 2, x0 + w, y + h / 2 + m.sliderH / 2 };
        };

        int x = m.margin;
        auto put = [&](TB id, int w) { tbRects[id] = { x, m.y0, x + w, m.y0 + h }; x += w + gap; };
        put(TB_ADD, m.addW);
        put(TB_TRACK, m.trackW);
        put(TB_EXPORT, m.exportW);
        x += m.playGap - gap;
        put(TB_PLAYALL, m.playW);
        put(TB_STOP, m.stopW);

        const int my = rowY(f.mixRow);
        mixLabRc = { f.mixX, my, f.mixX + m.mixLabW, my + h };
        mixVolRc = sliderIn(mixLabRc.right + m.capGap, m.mixSliderW, my);
        mixPctRc = { mixVolRc.right + m.pctGap, my, mixVolRc.right + m.pctGap + m.mixPctW, my + h };

        const int ry = rowY(f.rightRow);
        int rx = f.rightX + m.rightW;
        tbRects[TB_HISTORY] = { rx - m.historyW, ry, rx, ry + h }; rx -= m.historyW + gap;
        tbRects[TB_REDO] = { rx - m.redoW, ry, rx, ry + h }; rx -= m.redoW + gap;
        tbRects[TB_UNDO] = { rx - m.undoW, ry, rx, ry + h }; rx -= m.undoW + m.undoGap;
        zoomRc = sliderIn(rx - m.zoomW, m.zoomW, ry);
        scaleLabRc = { zoomRc.left - m.scaleLabW - m.capGap, ry, zoomRc.left - m.capGap, ry + h };

        const int ty = rowY(f.midRow);
        const int timeRight = (f.midRow == f.rightRow) ? scaleLabRc.left - S(8)
                                                       : width - m.margin;
        timeRc = { f.midX, ty, timeRight, ty + h };

        transportH = rowY(f.rows - 1) + h + S(12);
    }

    void layoutCards() {
        cards.clear();
        const auto& lib = doc.project().library;
        // Card widths are proportional to clip duration at the shared timeline scale
        // (pxPerSec), so a clip is drawn the same length here as it is on a track.
        // Floored so the controls fit (layout::cardMetrics), capped to the viewport.
        const layout::CardMetrics cm = layout::cardMetrics(sc);
        const int pad = cm.pad, cardH = cm.h, minW = cm.minW;
        int maxRight = rcLibrary.right - pad;
        int maxW = std::max(minW, (int)(rcLibrary.right - rcLibrary.left) - 2 * pad);
        int x = rcLibrary.left + pad;
        int y = rcLibrary.top + pad - libScroll;
        cardsScroll = libScroll;
        int rowH = cardH + pad;
        int rows = lib.empty() ? 0 : 1;
        for (const auto& c : lib) {
            int cardW = (int)(c.durationSec() * pxPerSec + 0.5);
            cardW = std::max(minW, std::min(cardW, maxW));
            if (x + cardW > maxRight && x > rcLibrary.left + pad) {
                x = rcLibrary.left + pad; y += rowH; rows++;
            }
            CardLayout cl; cl.clipId = c.id;
            cl.card = { x, y, x + cardW, y + cardH };
            static_cast<layout::CardRects&>(cl) = layout::cardRects(cm, cl.card);
            cards.push_back(cl);
            x += cardW + pad;
        }
        libContentH = rows > 0 ? pad + rows * rowH : 0;
    }

    void layoutTracks() {
        trackLays.clear(); placed.clear();
        const auto& tracks = doc.project().tracks;
        const layout::CardMetrics cm = layout::cardMetrics(sc);
        int laneH = trackLaneH();
        int y = rcTimeline.top + rulerH - tlScrollY;
        int laneLeft = rcTimeline.left + trackHeaderW;
        for (int ti = 0; ti < (int)tracks.size(); ++ti) {
            const Track& t = tracks[ti];
            TrackLayout tl; tl.trackId = t.id;
            tl.header = { rcTimeline.left, y, laneLeft, y + laneH };
            tl.lane = { laneLeft, y, rcTimeline.right, y + laneH };
            // The name row: the name, then the pictures and sound toggles and the x.
            tl.delRc = { tl.header.right - S(26), y + S(6), tl.header.right - S(8), y + S(24) };
            tl.muteRc = { tl.delRc.left - S(22), y + S(5), tl.delRc.left - S(2), y + S(25) };
            tl.hideRc = { tl.muteRc.left - S(22), y + S(5), tl.muteRc.left - S(2), y + S(25) };
            tl.nameRc = { tl.header.left + S(8), y + S(6), tl.hideRc.left - S(4), y + S(24) };
            // The same length and inset as a card's slider (layout::cardMetrics), so a
            // drag is the same change of volume on either.
            tl.volRc = { tl.header.left + cm.volLeft, y + laneH - S(24),
                         tl.header.left + cm.volLeft + cm.volW, y + laneH - S(8) };
            tl.volLab = { tl.header.left + S(8), y + S(30), tl.header.right - S(10), y + laneH - S(25) };
            trackLays.push_back(tl);
            for (int ci = 0; ci < (int)t.clips.size(); ++ci) {
                const PlacedClip& pc = t.clips[ci];
                int x0 = frameToX(pc.startFrame);
                int x1 = frameToX(pc.endFrame());
                PlacedLayout pl; pl.trackId = t.id; pl.index = ci; pl.clipId = pc.clipId;
                pl.rc = { x0, y + S(4), x1, y + laneH - S(4) };
                placed.push_back(pl);
            }
            y += laneH + trackGap();
        }
        tlContentH = (y + tlScrollY) - (rcTimeline.top + rulerH) + trackGap();
    }

    // --------------------------------------------------------- painting
    // Draw the update region `upd` (client coordinates; `bounds` is its bounding box)
    // into a back buffer and copy it to the window. Drawing is clipped to the region,
    // and a panel -- or a card, or a clip on a lane -- the region misses isn't drawn at
    // all (RectVisible): while something plays, only what moves is invalidated
    // (refreshPlaying), and the library's thumbnails and the lanes' filmstrips are
    // most of what a whole-window paint costs.
    void paint(HDC hdc, const RECT& client, HRGN upd, const RECT& bounds) {
        HDC mem = back.dc(hdc, client.right, client.bottom);
        SaveDC(mem);   // what the painters leave selected doesn't outlive the paint
        SetBkMode(mem, TRANSPARENT);
        SelectClipRgn(mem, upd);
        auto touches = [&](const RECT& r) { return RectVisible(mem, &r) != FALSE; };

        fill(mem, bounds, col::bg);
        if (editorActive()) {
            paintEditor(mem, client);
        } else {
            if (touches(rcLibrary)) paintLibrary(mem);
            if (touches(rcViewer)) paintViewer(mem, rcViewer);
            if (touches(rcSplit)) fill(mem, rcSplit, mode == Mode::SplitDrag ? col::accentDk : col::bg);
            if (touches(rcTimeline)) paintTimeline(mem);
            if (touches(rcTransport)) paintTransport(mem);
            paintDragOverlay(mem);
        }
        paintToast(mem, client);   // above both views: it reports on either

        BitBlt(hdc, bounds.left, bounds.top, bounds.right - bounds.left, bounds.bottom - bounds.top,
               mem, bounds.left, bounds.top, SRCCOPY);
        RestoreDC(mem, -1);
    }
    // The back buffer paint() draws in, kept from one paint to the next: a playback
    // tick repaints a few strips, and a window-sized bitmap made for each would cost
    // more than drawing them.
    struct BackBuffer {
        HDC mem = nullptr; HBITMAP bmp = nullptr; HGDIOBJ old = nullptr; int w = 0, h = 0;
        // The buffer's DC, holding a bitmap of wantW x wantH compatible with `like`
        // (remade when the size changes; what it held is then gone).
        HDC dc(HDC like, int wantW, int wantH) {
            wantW = std::max(wantW, 1); wantH = std::max(wantH, 1);
            if (!mem) mem = CreateCompatibleDC(like);
            if (!bmp || w != wantW || h != wantH) {
                release();
                bmp = CreateCompatibleBitmap(like, wantW, wantH);
                old = SelectObject(mem, bmp);
                w = wantW; h = wantH;
            }
            return mem;
        }
        void release() { if (bmp) { SelectObject(mem, old); DeleteObject(bmp); bmp = nullptr; } }
        ~BackBuffer() { release(); if (mem) DeleteDC(mem); }
    } back;
    void invalidate(const RECT& r) { InvalidateRect(hwnd, &r, FALSE); }
    // The strip the timeline's playhead covers at x: its line, and its handle on the ruler.
    RECT playheadColumn(int x) const {
        return { x - S(6), rcTimeline.top, x + S(6) + 1, rcTimeline.bottom };
    }
    // What moves on a playback tick: the toolbar's position readout, the viewer's
    // timecode and scrub bar (its picture when the frame changes: pollViewerFrame), and
    // the timeline's playhead or the previewed card's cursor. Starting and stopping
    // repaint everything (onTimer). The full-window editor, a gesture in progress and a
    // toast over the panels repaint everything too: what they draw follows the cursor
    // or floats over several panels.
    void refreshPlaying() {
        if (editorActive() || mode != Mode::None || !toastText.empty()) { refresh(); return; }
        invalidate(timeRc);
        invalidate(vHead);
        invalidate({ vScrub.left - S(5), vScrub.top, vScrub.right + S(5), vScrub.bottom });   // the knob overhangs the ends
        if (timelinePlaying) {
            const int x = frameToX(playheadFrame);
            if (x != paintedPlayheadX) { invalidate(playheadColumn(paintedPlayheadX)); invalidate(playheadColumn(x)); }
        } else if (previewClipId >= 0) {
            const Clip* c = doc.project().findClip(previewClipId);
            for (const CardLayout& cl : cards) {
                if (!c || cl.clipId != previewClipId) continue;
                const int x = cardCursorX(cl, *c);
                if (x == paintedCursorX) continue;
                for (int at : { paintedCursorX, x }) invalidate({ at - S(1), cl.wave.top, at + S(1) + 1, cl.wave.bottom });
            }
        }
    }
    // Where a card's playback cursor is drawn: previewCursor across its strip.
    int cardCursorX(const CardLayout& cl, const Clip& c) const {
        const int64_t nf = std::max<int64_t>(1, c.frames());
        const double perPx = (double)nf / std::max(1, (int)(cl.wave.right - cl.wave.left));
        return cl.wave.left + (int)(previewCursor / perPx);
    }
    // While something plays, the player's queue moves on only as frames are asked for
    // (VideoPlayer::frameFor), and the picture changes only when the frame for now is a
    // different one: ask each tick, and redraw the picture when it is -- or, with no
    // frame, when what is said there instead (a gap, a file that can't be shown, which
    // one) is different.
    void pollViewerFrame() {
        if (editorActive()) return;   // repainted whole each tick, which asks
        const ViewerTarget v = viewerTarget();
        const media::FramePtr f = player.frameFor(v.t);
        if (f != paintedFrame || (!f && viewerMessage(v) != paintedMessage)) invalidate(vPic);
    }

    static std::wstring fmtHMSms(double s) {
        if (s < 0) s = 0;
        int mm = (int)(s / 60); double rem = s - mm * 60;
        wchar_t b[32]; swprintf(b, 32, L"%d:%06.3f", mm, rem);
        return b;
    }
    static std::wstring fmtTime(double sec) {
        if (sec < 0) sec = 0;
        int m = (int)(sec / 60); double s = sec - m * 60;
        wchar_t b[32]; swprintf(b, 32, L"%d:%05.2f", m, s); return b;
    }

    // ---- pictures -----------------------------------------------------------
    // Draw `f` stretched into `dst`. HALFTONE averages when it shrinks (a thumbnail, a
    // frame bigger than the viewer); COLORONCOLOR is cheaper and fine near 1:1.
    static void drawFrame(HDC h, const media::Frame& f, const RECT& dst, bool smooth) {
        if (f.w <= 0 || f.h <= 0 || f.px.empty() || dst.right <= dst.left || dst.bottom <= dst.top) return;
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bi.bmiHeader.biWidth = f.w;
        bi.bmiHeader.biHeight = -f.h;   // top-down
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        const int mode = SetStretchBltMode(h, smooth ? HALFTONE : COLORONCOLOR);
        if (smooth) SetBrushOrgEx(h, 0, 0, nullptr);
        StretchDIBits(h, dst.left, dst.top, dst.right - dst.left, dst.bottom - dst.top,
                      0, 0, f.w, f.h, f.px.data(), &bi, DIB_RGB_COLORS, SRCCOPY);
        SetStretchBltMode(h, mode);
    }
    // The largest rect of shape w:h centred in `box`.
    static RECT fitRect(int w, int h, const RECT& box) {
        const int bw = box.right - box.left, bh = box.bottom - box.top;
        if (w <= 0 || h <= 0 || bw <= 0 || bh <= 0) return box;
        int fw = bw, fh = (int)((double)bw * h / w + 0.5);
        if (fh > bh) { fh = bh; fw = (int)((double)bh * w / h + 0.5); }
        const int x = box.left + (bw - fw) / 2, y = box.top + (bh - fh) / 2;
        return { x, y, x + fw, y + fh };
    }
    // Darken `r` by `alpha` (0..255): what a selection leaves outside itself.
    HDC dimDC = nullptr;
    void dim(HDC h, const RECT& r, BYTE alpha) {
        if (r.right <= r.left || r.bottom <= r.top) return;
        if (!dimDC) {
            dimDC = CreateCompatibleDC(nullptr);
            BITMAPINFO bi{}; bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            bi.bmiHeader.biWidth = 1; bi.bmiHeader.biHeight = 1; bi.bmiHeader.biPlanes = 1;
            bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
            void* bits = nullptr;
            HBITMAP b = CreateDIBSection(nullptr, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
            if (bits) *(uint32_t*)bits = 0;
            SelectObject(dimDC, b);
        }
        BLENDFUNCTION bf{ AC_SRC_OVER, 0, alpha, 0 };
        AlphaBlend(h, r.left, r.top, r.right - r.left, r.bottom - r.top, dimDC, 0, 0, 1, 1, bf);
    }

    // Whether any of a clip's segments has pictures.
    bool hasVideo(const std::vector<Segment>& segments) const {
        for (const Segment& s : segments)
            if (const Source* so = sourceOf(s.sourceId)) if (so->hasVideo) return true;
        return false;
    }
    bool clipHasVideo(const Clip& c) const { return hasVideo(c.segments); }
    // The shape of a clip's pictures (its first video's), for its thumbnails.
    double clipAspect(const Clip& c) const {
        for (const Segment& s : c.segments)
            if (const Source* so = sourceOf(s.sourceId))
                if (so->hasVideo && so->width > 0 && so->height > 0) return (double)so->width / so->height;
        return 16.0 / 9.0;
    }
    // Why a clip can't be shown, if it can't: a file missing or unreadable. Empty if fine.
    std::wstring clipProblem(const Clip& c) const {
        for (const Segment& s : c.segments) {
            const SourceMedia* m = mediaOf(s.sourceId);
            if (m && m->state == SourceMedia::State::Failed) {
                const Source* so = sourceOf(s.sourceId);
                return (so ? std::wstring(PathFindFileNameW(so->path.c_str())) + L": " : std::wstring()) + m->error;
            }
        }
        return L"";
    }
    bool clipLoading(const Clip& c) const {
        for (const Segment& s : c.segments) {
            const SourceMedia* m = mediaOf(s.sourceId);
            if (!m || m->state == SourceMedia::State::Loading) return true;
        }
        return false;
    }

    // A clip's frames [c0, c1) drawn across `r`: its pictures as a strip of thumbnails
    // along the top, its sound as a waveform below -- or only the waveform, for a clip
    // with no pictures. Each segment's part is drawn from its own file. Returns the y
    // where the waveform begins.
    int paintMedia(HDC h, const RECT& r, const Clip& c, int64_t c0, int64_t c1, COLORREF waveCol) {
        const int W = r.right - r.left, H = r.bottom - r.top;
        if (W <= 0 || H <= 0 || c1 <= c0) return r.top;
        const bool film = clipHasVideo(c);
        const int filmH = film ? std::max(S(10), H * 58 / 100) : 0;
        RECT fr = { r.left, r.top, r.right, r.top + filmH };
        RECT wr = { r.left, r.top + filmH, r.right, r.bottom };
        RECT clip; GetClipBox(h, &clip);
        const int visL = std::max(r.left, clip.left), visR = std::min(r.right, clip.right);
        const double perPx = (double)(c1 - c0) / W;
        if (film) {
            fill(h, fr, col::film);
            const int tileH = std::max(1, filmH - S(2));
            const int tileW = std::max(S(10), (int)(tileH * clipAspect(c) + 0.5));
            const int first = std::max(0, (int)((visL - r.left) / tileW));
            for (int k = first; ; ++k) {
                const int x = r.left + k * tileW;
                if (x >= visR || x >= r.right) break;
                const int64_t t = c0 + (int64_t)((x - r.left + tileW / 2) * perPx);
                int i = 0; int64_t off = 0;
                if (!segs::locate(c.segments, std::min(t, c1 - 1), i, off)) break;
                const Segment& s = c.segments[(size_t)i];
                const Source* so = sourceOf(s.sourceId);
                if (!so || !so->hasVideo) continue;
                const SourceMedia* m = mediaOf(s.sourceId);
                const media::Frame* th = m ? m->thumbAt(s.srcStart + off) : nullptr;
                if (!th) continue;
                RECT tile = { x, fr.top + S(1), std::min(x + tileW, (int)r.right), fr.top + S(1) + tileH };
                // Clipped at the right end rather than squashed: the last tile shows
                // the part of the picture that fits.
                RECT full = { x, tile.top, x + tileW, tile.bottom };
                SaveDC(h);
                IntersectClipRect(h, tile.left, tile.top, tile.right, tile.bottom);
                drawFrame(h, *th, fitRect(th->w, th->h, full), true);
                RestoreDC(h, -1);
            }
        }
        // The waveform, segment by segment; a muted one in grey.
        fill(h, wr, col::waveBg);
        int64_t at = 0;
        for (const Segment& s : c.segments) {
            const int64_t s0 = at, s1 = at + s.length;
            at = s1;
            const int64_t a = std::max(s0, c0), b = std::min(s1, c1);
            if (b <= a) continue;
            const int xa = r.left + (int)((a - c0) / perPx), xb = r.left + (int)((b - c0) / perPx);
            if (xb <= xa || xb < visL || xa > visR) continue;
            const SourceMedia* m = mediaOf(s.sourceId);
            RECT sub = { xa, wr.top, xb, wr.bottom };
            const Source* so = sourceOf(s.sourceId);
            if (m && so && so->hasAudio && !m->soundError.empty()) {   // it has sound, but it can't be played: say why
                textOut(h, sub, L"Sound can't be read: " + m->soundError, col::warn, fSmall,
                        DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
                continue;
            }
            if (!m || !m->audio || !m->peaks) continue;
            wf::draw(h, sub, *m->audio, *m->peaks, s.srcStart + (a - s0), s.srcStart + (b - s0),
                     s.muted ? col::waveMuted : waveCol);
        }
        return wr.top;
    }

    // A selection [s0, s1) over a clip's media drawn across `r` (whose left edge is clip
    // frame `c0`, `perPx` frames a pixel): the rest dimmed, the edges marked.
    void paintSelection(HDC h, const RECT& r, int64_t c0, double perPx, int64_t s0, int64_t s1) {
        int x0 = r.left + (int)((s0 - c0) / perPx), x1 = r.left + (int)((s1 - c0) / perPx);
        if (x1 <= x0) x1 = x0 + 1;   // a sub-pixel selection must still show
        dim(h, { r.left, r.top, std::max((int)r.left, std::min(x0, (int)r.right)), r.bottom }, 120);
        dim(h, { std::min((int)r.right, std::max(x1, (int)r.left)), r.top, r.right, r.bottom }, 120);
        RECT band = { x0, r.top, x1, r.top + S(3) };
        fill(h, band, col::waveSel);
        band = { x0, r.bottom - S(3), x1, r.bottom };
        fill(h, band, col::waveSel);
        drawVLine(h, x0, r.top, r.bottom, col::waveSel);
        drawVLine(h, x1, r.top, r.bottom, col::waveSel);
    }

    // ---- the viewer -----------------------------------------------------------
    // The picture's shape: the clip's, or the project's for the timeline.
    void viewerShape(const ViewerTarget& v, int& w, int& h) const {
        w = 16; h = 9;
        if (!v.timeline) {
            if (const Clip* c = doc.project().findClip(v.clipId))
                for (const Segment& s : c->segments)
                    if (const Source* so = sourceOf(s.sourceId))
                        if (so->hasVideo && so->width > 0) { w = so->width; h = so->height; return; }
            return;
        }
        const VideoFormat f = doc.effectiveFormat();
        if (f.set()) { w = f.width; h = f.height; }
    }
    // The frame rate of what the viewer shows at `t`, for its timecode and frame steps.
    void viewerRate(const ViewerTarget& v, int& num, int& den) const {
        num = den = 0;
        if (!v.timeline) {
            // The nominal rate of the file the clip shows there -- past its last frame too,
            // where its sound runs on: the header doesn't change its count mid-clip.
            int i = 0; int64_t off = 0;
            const Clip* c = doc.project().findClip(v.clipId);
            if (c && segs::locate(c->segments, std::min(v.t, std::max<int64_t>(0, c->frames() - 1)), i, off))
                if (const Source* so = sourceOf(c->segments[(size_t)i].sourceId);
                    so && so->hasVideo && !so->still && so->hasFps()) {
                    num = so->fpsNum; den = so->fpsDen;
                    return;
                }
        }
        const VideoFormat f = doc.effectiveFormat();
        if (f.set()) { num = f.fpsNum; den = f.fpsDen; }
    }
    int64_t viewerLength(const ViewerTarget& v) const {
        if (v.timeline) return doc.project().timelineLengthFrames();
        const Clip* c = doc.project().findClip(v.clipId);
        return c ? c->frames() : 0;
    }

    void paintViewer(HDC h, const RECT& r) {
        fill(h, r, col::panel);
        const ViewerTarget v = viewerTarget();
        int num, den; viewerRate(v, num, den);
        // Header: what it shows, and where.
        fill(h, vHead, col::transport);
        std::wstring what;
        if (v.timeline) what = L"Timeline";
        else if (const Clip* c = doc.project().findClip(v.clipId)) what = L"Clip: " + c->name;
        if (v.playing) what = L"▶ " + what;
        const std::wstring tc = tb::timecode(v.t, num, den) + L"  /  " + tb::timecode(viewerLength(v), num, den);
        RECT hl = { vHead.left + S(8), vHead.top, vHead.right - S(8), vHead.bottom };
        textOut(h, hl, tc, col::text, fBold, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
        HGDIOBJ of = SelectObject(h, fBold);
        SIZE tcs{}; GetTextExtentPoint32W(h, tc.c_str(), (int)tc.size(), &tcs);
        SelectObject(h, of);
        hl.right -= tcs.cx + S(12);
        textOut(h, hl, what, col::dim, fNorm, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

        // The picture, in the shape of what is shown, on black.
        if (RectVisible(h, &vPic)) {
            fill(h, vPic, col::panel);
            int sw, sh; viewerShape(v, sw, sh);
            const RECT pic = fitRect(sw, sh, { vPic.left + S(4), vPic.top + S(4), vPic.right - S(4), vPic.bottom - S(4) });
            fill(h, pic, col::picture);
            media::FramePtr f = player.frameFor(v.t);
            paintedFrame = f;
            paintedMessage.clear();
            if (f) drawFrame(h, *f, fitRect(f->w, f->h, pic), f->w > pic.right - pic.left || f->h > pic.bottom - pic.top);
            else {
                const std::wstring why = viewerMessage(v);
                paintedMessage = why;
                if (!why.empty()) {
                    RECT m = { pic.left + S(10), pic.top, pic.right - S(10), pic.bottom };
                    textOut(h, m, why, col::dim, fNorm, DT_CENTER | DT_VCENTER | DT_WORDBREAK);
                }
            }
        }
        // The scrub bar: the whole of what is shown, its selection, the cursor.
        const int64_t len = viewerLength(v);
        RECT trk = { vScrub.left, (vScrub.top + vScrub.bottom) / 2 - S(2), vScrub.right, (vScrub.top + vScrub.bottom) / 2 + S(2) };
        roundFill(h, trk, col::btn, col::cardEdge, S(2));
        if (len > 0) {
            const int W = vScrub.right - vScrub.left;
            if (!v.timeline && selectionCovers(v.clipId)) {
                RECT sr = { vScrub.left + (int)((double)selStart / len * W), trk.top,
                            vScrub.left + (int)((double)selEnd / len * W) + 1, trk.bottom };
                fill(h, sr, col::waveSel);
            }
            const int cx = vScrub.left + (int)((double)std::min(v.t, len) / len * W);
            RECT knob = { cx - S(4), vScrub.top, cx + S(4), vScrub.bottom };
            roundFill(h, knob, col::playhead, col::playhead, S(3));
        }
        static const wchar_t* kVb[VB_COUNT] = { L"⏮", L"◀❘", L"", L"❘▶", L"⏭" };
        for (int i = 0; i < VB_COUNT; ++i) {
            if (i == VB_PLAY) {
                button(h, vBtn[i], v.playing ? L"❚❚" : L"▶", col::accentDk, col::text, vHot == i, fBold);
                continue;
            }
            button(h, vBtn[i], kVb[i], col::btn, col::text, vHot == i, fNorm);
        }
    }
    // What to say in the viewer when there is no picture to show.
    std::wstring viewerMessage(const ViewerTarget& v) const {
        const VideoPlayer::PicturePtr pic = pictureFor(v);
        if (!pic) return L"";
        if (pic->spans.empty()) {
            if (viewerLength(v) == 0)
                return v.timeline ? L"Drag clips onto a track to build the timeline" : L"";
            return L"No pictures — sound only";
        }
        const plan::VideoSpan* s = plan::at(pic->spans, v.t);
        if (!s) return L"";
        auto path = pic->paths.find(s->sourceId);
        if (path == pic->paths.end()) return L"";
        const std::wstring why = player.problem(s->sourceId, path->second);
        if (!why.empty())
            return std::wstring(PathFindFileNameW(path->second.c_str())) + L" can't be shown: " + why;
        return L"";
    }

    // ---- the full-window clip editor ---------------------------------------------
    void paintEditor(HDC h, const RECT& client) {
        const Clip* c = doc.project().findClip(editClipId);
        if (!c) { closeClipEditor(); return; }
        int64_t cf = std::max<int64_t>(1, c->frames());
        bool sel = hasSel() && selClipId == editClipId;

        RECT top = { 0, 0, client.right, edToolbarH };
        fill(h, top, col::transport);
        bool playing = previewClipId == editClipId && !timelinePlaying && engine.isPlaying();
        bool playingSel = playing && previewIsSel;
        bool playingAll = playing && !previewIsSel;
        button(h, edBtn[EB_PLAY],    playingAll ? L"❚❚ Pause" : L"▶ Play",
               col::accentDk, col::text, edHot == EB_PLAY, fNorm);
        button(h, edBtn[EB_PLAYSEL], playingSel ? L"❚❚ Pause selection"
                                                : L"▶ Play selection",
               sel ? col::accentDk : col::btn,
               sel ? col::text : col::dim, edHot == EB_PLAYSEL, fNorm);
        bool fineOn = editFineNeeded();
        button(h, edBtn[EB_FINE], fineOn ? L"✓ Fine-tune edges" : L"Fine-tune edges",
               fineOn ? col::accentDk : col::btn, col::text, edHot == EB_FINE, fNorm);
        button(h, edBtn[EB_CROP],  L"Crop to selection", col::btn,
               sel ? col::text : col::dim, edHot == EB_CROP, fNorm);
        const SelSound ss = selectionSound(editClipId);
        button(h, edBtn[EB_MUTE], ss.allMuted ? L"Unmute sound in selection" : L"Mute sound in selection", col::btn,
               ss.any ? col::text : col::dim, edHot == EB_MUTE, fNorm);
        button(h, edBtn[EB_DELSEL], L"Delete selection", col::btn,
               sel ? col::text : col::dim, edHot == EB_DELSEL, fNorm);
        button(h, edBtn[EB_SAVE],  L"New clip from selection", col::btn,
               sel ? col::text : col::dim, edHot == EB_SAVE, fNorm);
        button(h, edBtn[EB_CLEAR], L"Clear selection", col::btn,
               sel ? col::text : col::dim, edHot == EB_CLEAR, fNorm);
        button(h, edBtn[EB_DONE],  L"Done", col::btn, col::text, edHot == EB_DONE, fBold);

        paintViewer(h, edViewer);

        // ruler + selection read-out
        fill(h, edRulerText, col::ruler);
        fill(h, edTicks, col::ruler);
        int num = 0, den = 0;
        { const ViewerTarget v = viewerTarget(); viewerRate(v, num, den); }
        std::wstring info = L"Editing: " + c->name + L"    ";
        if (sel) info += L"selection " + tb::timecode(selStart, num, den) + L" – " +
                         tb::timecode(selEnd, num, den) +
                         L"  (" + fmtHMSms((double)(selEnd - selStart) / kRate) + L" s)";
        else info += L"drag across the clip to select";
        RECT infoRc = { edRulerText.left + S(6), edRulerText.top, edRulerText.right - S(6), edRulerText.bottom };
        textOut(h, infoRc, info, col::dim, fSmall, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

        // the main lane: the whole clip
        paintMedia(h, edMain, *c, 0, cf, col::wave);
        if (sel) paintSelection(h, edMain, 0, (double)cf / std::max(1, (int)(edMain.right - edMain.left)), selStart, selEnd);
        if (previewClipId == editClipId) drawVLine(h, edMainX(previewCursor), edMain.top, edMain.bottom, col::playhead);
        if (RectVisible(h, &edTicks)) {
            // The clip's seconds. Filled, not drawn with a pen: a pen wider than a pixel
            // (high DPI) has round caps, which reach out of the band into the text and
            // the lane. One brush for them all; the last kept inside the band.
            const double durSec = (double)cf / kRate;
            const int w = std::max(1, (int)(edMain.right - edMain.left)), tw = S(1);
            const double step = layout::tickSeconds(w / std::max(0.001, durSec), S(60));
            HBRUSH b = CreateSolidBrush(col::cardEdge);
            for (double t = 0; t <= durSec; t += step) {
                const int x = std::min(edMainX((int64_t)(t * kRate)), (int)edTicks.right - tw);
                const RECT tk = { x, edTicks.top, x + tw, edTicks.bottom };
                FillRect(h, &tk, b);
            }
            DeleteObject(b);
            // The cursor's handle, as the timeline's playhead has on its ruler: the
            // ruler is where it is dragged. Kept to the band: at the clip's ends half of
            // it would hang into the margin.
            if (previewClipId == editClipId) {
                SaveDC(h);
                IntersectClipRect(h, edTicks.left, edTicks.top, edTicks.right, edTicks.bottom);
                paintHandle(h, edMainX(previewCursor), edTicks.top, edTicks.bottom);
                RestoreDC(h, -1);
            }
        }

        if (fineOn && (sel || editDrag == 1)) {
            int64_t leftEdge  = (editDrag == 2) ? stripDragFrame : selStart;
            int64_t rightEdge = (editDrag == 3) ? stripDragFrame : selEnd;
            paintFineStrip(h, edLeft,  L"Start edge", leftEdge,  editDrag == 2, *c);
            paintFineStrip(h, edRight, L"End edge",   rightEdge, editDrag == 3, *c);
        }
    }

    void paintFineStrip(HDC h, const RECT& box, const wchar_t* label, int64_t edge, bool dragging, const Clip& c) {
        int64_t cf = std::max<int64_t>(1, c.frames());
        int64_t ws, we;
        if (dragging) { ws = stripAnchorStart; we = ws + std::min<int64_t>(std::max<int64_t>(1, stripSpanFrames), cf); }
        else stripWindow(edge, ws, we);
        int64_t span = std::max<int64_t>(1, we - ws);
        RECT lab = { box.left, box.top, box.right, box.top + S(16) };
        fill(h, lab, col::transport);
        int num = 0, den = 0; int64_t a0, b0;
        clipFrameEdges(c, std::min(edge, cf - 1), a0, b0, &num, &den);
        std::wstring t = std::wstring(label) + L"   " + tb::timecode(edge, num, den) +
                         L"   (±" + fmtHMSms((double)span / kRate / 2) + L" s in view)";
        textOut(h, lab, L"  " + t, col::dim, fSmall, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
        RECT wv = { box.left, lab.bottom, box.right, box.bottom };
        int w = std::max(1, (int)(wv.right - wv.left));
        auto fx = [&](int64_t f) { return wv.left + (int)((double)(f - ws) / span * w); };
        SaveDC(h); IntersectClipRect(h, wv.left, wv.top, wv.right, wv.bottom);
        paintMedia(h, wv, c, ws, we, col::wave);
        // Each frame's start, when they are far enough apart to tell: the places an
        // edge can go (clipFrameEdges: the file's own frame times where known).
        for (int64_t f = ws, guard = 0; f < we && guard < 4000; ++guard) {
            int64_t a, b;
            int num = 0, den = 0;
            if (!clipFrameEdges(c, f, a, b, &num, &den) || b <= f) { f += kRate / 100; continue; }   // sound only here
            // Too dense to tell apart, by the file's nominal frame length -- not by this
            // frame's, which a segment's edge may have cut to a sliver.
            const double frameLen = num > 0 && den > 0 ? (double)kRate * den / num : (double)(b - a);
            if (frameLen / span * w < S(5)) break;
            if (a >= ws) drawVLine(h, fx(a), wv.bottom - S(8), wv.bottom, col::dim);
            f = b;
        }
        if (previewClipId == editClipId && previewCursor >= ws && previewCursor < we)
            drawVLine(h, fx(previewCursor), wv.top, wv.bottom, col::playhead);
        int ex = fx(edge);
        drawVLine(h, ex, wv.top, wv.bottom, col::waveSel);
        RECT knob = { ex - S(5), wv.top, ex + S(5), wv.top + S(10) };
        roundFill(h, knob, col::waveSel, col::waveSel, S(2));
        RestoreDC(h, -1);
        HPEN pen = CreatePen(PS_SOLID, 1, col::cardEdge); HGDIOBJ op = SelectObject(h, pen);
        HGDIOBJ ob = SelectObject(h, GetStockObject(NULL_BRUSH));
        Rectangle(h, box.left, box.top, box.right, box.bottom);
        SelectObject(h, op); SelectObject(h, ob); DeleteObject(pen);
    }

    void drawVLine(HDC h, int x, int y0, int y1, COLORREF c) {
        HPEN pen = CreatePen(PS_SOLID, S(1), c); HGDIOBJ op = SelectObject(h, pen);
        MoveToEx(h, x, y0, nullptr); LineTo(h, x, y1);
        SelectObject(h, op); DeleteObject(pen);
    }
    // A playhead's handle on a ruler: a triangle pointing down at x, from `top` to
    // `bottom`. The timeline's playhead and the editor's cursor.
    void paintHandle(HDC h, int x, int top, int bottom) {
        POINT tri[3] = { { x - S(5), top }, { x + S(5), top }, { x, bottom } };
        HBRUSH b = CreateSolidBrush(col::playhead); HPEN pen = CreatePen(PS_SOLID, 1, col::playhead);
        HGDIOBJ ob = SelectObject(h, b), op = SelectObject(h, pen);
        Polygon(h, tri, 3);
        SelectObject(h, ob); SelectObject(h, op); DeleteObject(b); DeleteObject(pen);
    }

    // Floating ghost of a library clip being dragged toward the timeline. Drawn
    // unclipped so it follows the cursor across panels; once the cursor is over a
    // track lane the in-lane snap preview (in paintTimeline) takes over instead.
    void paintDragOverlay(HDC h) {
        if (mode != Mode::CardDrag || !dragged) return;
        POINT p; GetCursorPos(&p); ScreenToClient(hwnd, &p);
        int tid; if (trackAtPoint(p, tid)) return;
        const Clip* c = doc.project().findClip(dragClipId);
        if (!c) return;
        int w = S(150), ht = S(30);
        RECT g = { p.x - w / 2, p.y - ht / 2, p.x + w / 2, p.y + ht / 2 };
        roundFill(h, g, col::accentDk, col::text, S(6));
        RECT nm = { g.left + S(8), g.top, g.right - S(8), g.bottom };
        textOut(h, nm, c->name, col::text, fSmall, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    }
    // Show a short message for a couple of seconds. Long enough to read a clip name
    // in it, short enough that it never has to be dismissed.
    void toast(const std::wstring& s, const std::wstring& detail = std::wstring()) {
        toastText = s;
        toastDetail = detail;
        toastAvoid.clear();
        toastPromisesReveal = false;
        // A second line is more to read, so it stays up a little longer.
        toastUntil = GetTickCount() + (detail.empty() ? 2600 : 4500);
        refresh();
    }
    bool toastExpired() const {
        // Unsigned wrap-safe: the difference is what matters, not the absolute tick.
        return !toastText.empty() && (int)(GetTickCount() - toastUntil) >= 0;
    }

    // Drawn floating over everything, centred near the top, because the message is
    // about the whole project rather than about any one panel. Below the toolbar,
    // so it never hides the very Undo button that is probably being clicked
    // repeatedly -- and below the *tracks pane* as well, because that pane is only
    // as tall as its tracks: with one track it is a thin strip right under the
    // toolbar, and a toast there covers the ruler and the lane. Most toasts are
    // about the timeline ("won't fit -- hold Shift..."), so landing on top of the
    // clip they are explaining is exactly the wrong place for them. Floating over
    // the top of the library instead costs nothing: it is a scrolling grid, and
    // the toast is gone in a couple of seconds.
    void paintToast(HDC h, const RECT& client) {
        if (toastText.empty()) return;
        // Measured with DrawText, not GetTextExtentPoint32, and with the same flags
        // it will be drawn with: the two disagree by a pixel or two on overhang, and
        // a box sized one pixel short makes DT_END_ELLIPSIS eat the last word --
        // which on "Nothing left to undo" turns the message into a different one.
        auto measure = [&](const std::wstring& txt, HFONT f) {
            HGDIOBJ of = SelectObject(h, f);
            RECT m{ 0, 0, 0, 0 };
            DrawTextW(h, txt.c_str(), -1, &m, DT_CALCRECT | DT_SINGLELINE | DT_NOPREFIX);
            SelectObject(h, of);
            return SIZE{ m.right - m.left + S(2), m.bottom - m.top };
        };
        const SIZE m1 = measure(toastText, fNorm);
        const SIZE m2 = toastDetail.empty() ? SIZE{ 0, 0 } : measure(toastDetail, fSmall);
        const int padX = S(14), padY = S(8), lineGap = toastDetail.empty() ? 0 : S(3);
        const int tw = std::max(m1.cx, m2.cx);
        int w = std::min<int>(tw + padX * 2, std::max<int>(S(120), client.right - S(40)));
        int ht = m1.cy + lineGap + m2.cy + padY * 2;
        int cx = client.right / 2;
        int top = (editorActive() ? edToolbarH : rcTransport.bottom) + S(10);
        RECT box = { cx - w / 2, top, cx + w / 2, top + ht };
        // Not over the cards it announces: those go to the foot of the library instead,
        // unless they are in the way there too.
        if (!editorActive() && !toastAvoid.empty()) {
            auto covers = [&](const RECT& b) {
                for (const CardLayout& cl : cards) {
                    RECT x;
                    if (contains(toastAvoid, cl.clipId) && IntersectRect(&x, &b, &cl.card)) return true;
                }
                return false;
            };
            RECT low = box;
            OffsetRect(&low, 0, (int)rcLibrary.bottom - S(10) - ht - top);
            if (covers(box) && low.top > box.top && !covers(low)) box = low;
        }
        roundFill(h, box, col::transport, col::accent, S(8));
        RECT tr = { box.left + padX, box.top + padY, box.right - padX, box.top + padY + m1.cy };
        textOut(h, tr, toastText, col::text, fNorm,
                DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
        if (!toastDetail.empty()) {
            RECT dr = { tr.left, tr.bottom + lineGap, tr.right, tr.bottom + lineGap + m2.cy };
            textOut(h, dr, toastDetail, col::dim, fSmall,
                    DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
        }
    }

    // The drawing helpers skip what falls outside the DC's clip region: a playback
    // tick repaints a few strips (refreshPlaying), and GDI lays out text and shapes
    // in full before clipping them away.
    static void fill(HDC h, const RECT& r, COLORREF c) {
        if (!RectVisible(h, &r)) return;
        HBRUSH b = CreateSolidBrush(c); FillRect(h, &r, b); DeleteObject(b);
    }
    static void roundFill(HDC h, RECT r, COLORREF c, COLORREF edge, int rad) {
        if (!RectVisible(h, &r)) return;
        HBRUSH b = CreateSolidBrush(c); HPEN p = CreatePen(PS_SOLID, 1, edge);
        HGDIOBJ ob = SelectObject(h, b), op = SelectObject(h, p);
        RoundRect(h, r.left, r.top, r.right, r.bottom, rad, rad);
        SelectObject(h, ob); SelectObject(h, op); DeleteObject(b); DeleteObject(p);
    }
    void textOut(HDC h, const RECT& r, const std::wstring& s, COLORREF c, HFONT f, UINT fmt) {
        if (!RectVisible(h, &r)) return;   // DrawText clips to `r`
        SetTextColor(h, c); HGDIOBJ of = SelectObject(h, f);
        RECT rr = r; DrawTextW(h, s.c_str(), -1, &rr, fmt | DT_NOPREFIX);
        SelectObject(h, of);
    }

    // Hover highlight: lighten the button's own colour so coloured buttons
    // (green Play All, red Stop, accent Crop/Save) stay their colour on hover
    // instead of turning grey.
    static COLORREF lighten(COLORREF c, int amt) {
        int r = std::min(255, GetRValue(c) + amt);
        int g = std::min(255, GetGValue(c) + amt);
        int b = std::min(255, GetBValue(c) + amt);
        return RGB(r, g, b);
    }
    void button(HDC h, const RECT& r, const std::wstring& label, COLORREF bg, COLORREF fg,
                bool hot, HFONT f) {
        roundFill(h, r, hot ? lighten(bg, 22) : bg, col::cardEdge, S(6));
        textOut(h, r, label, fg, f, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    }

    // Volume slider: 100% at the midpoint, up to +24 dB at the right end (see
    // layout::volumeToFrac for the scale).
    static float gainToFrac(float g) { return layout::volumeToFrac(g, kMaxClipGain); }
    float sliderGainAt(const RECT& r, int x) const {
        float f = (float)(x - r.left) / std::max(1, (int)(r.right - r.left));
        f = std::max(0.0f, std::min(1.0f, f));
        if (std::fabs(f - 0.5f) < 0.04f) f = 0.5f;   // snap to 100% (gain 1.0)
        return layout::fracToVolume(f, kMaxClipGain);
    }
    // Slightly expanded hit rect so the thin slider is easy to grab.
    RECT sliderHit(const RECT& r) const { return { r.left - S(6), r.top - S(6), r.right + S(6), r.bottom + S(6) }; }

    void drawSlider(HDC h, const RECT& r, float gain) { drawSliderFrac(h, r, gainToFrac(gain)); }
    void drawSliderFrac(HDC h, const RECT& r, float frac) {
        const RECT reach = { r.left - S(4), std::min<LONG>(r.top, (r.top + r.bottom) / 2 - S(6)),
                             r.right + S(4), std::max<LONG>(r.bottom, (r.top + r.bottom) / 2 + S(6)) };   // the knob overhangs
        if (!RectVisible(h, &reach)) return;
        int cy = (r.top + r.bottom) / 2;
        RECT trk = { r.left, cy - S(2), r.right, cy + S(2) };
        roundFill(h, trk, col::btn, col::cardEdge, S(2));
        frac = std::max(0.0f, std::min(1.0f, frac));
        int kx = r.left + (int)((r.right - r.left) * frac);
        RECT fillr = { r.left, cy - S(2), kx, cy + S(2) };
        HBRUSH b = CreateSolidBrush(col::accent); FillRect(h, &fillr, b); DeleteObject(b);
        RECT knob = { kx - S(4), cy - S(6), kx + S(4), cy + S(6) };
        roundFill(h, knob, col::text, col::accentDk, S(3));
    }

    static std::wstring gainLabel(float g) { return vol::percent(g); }

    void paintPlayIcon(HDC h, const RECT& r, bool playing) {
        if (!RectVisible(h, &r)) return;
        roundFill(h, r, col::accent, col::accentDk, S(4));
        int cx = (r.left + r.right) / 2, cy = (r.top + r.bottom) / 2, s = (r.right - r.left) / 4;
        HBRUSH b = CreateSolidBrush(col::bg); HGDIOBJ ob = SelectObject(h, b);
        HPEN pen = CreatePen(PS_SOLID, 1, col::bg); HGDIOBJ op = SelectObject(h, pen);
        if (playing) {
            RECT a = { cx - s, cy - s, cx - s / 2, cy + s };
            RECT bb = { cx + s / 2, cy - s, cx + s, cy + s };
            FillRect(h, &a, b); FillRect(h, &bb, b);
        } else {
            POINT tri[3] = { {cx - s + 1, cy - s}, {cx - s + 1, cy + s}, {cx + s, cy} };
            Polygon(h, tri, 3);
        }
        SelectObject(h, ob); SelectObject(h, op); DeleteObject(b); DeleteObject(pen);
    }
    // A card's stop button: a square on the play button's green while there is
    // something to stop, and dimmed otherwise, as the toolbar dims Play All when there
    // is nothing to play.
    void paintStopIcon(HDC h, const RECT& r, bool enabled) {
        if (!RectVisible(h, &r)) return;
        roundFill(h, r, enabled ? col::accent : col::btn, enabled ? col::accentDk : col::cardEdge, S(4));
        const int cx = (r.left + r.right) / 2, cy = (r.top + r.bottom) / 2, s = (r.right - r.left) / 4;
        const RECT sq = { cx - s, cy - s, cx + s, cy + s };
        HBRUSH b = CreateSolidBrush(enabled ? col::bg : col::dim);
        FillRect(h, &sq, b);
        DeleteObject(b);
    }

    void paintRulerTicks(HDC h, const RECT& rr) {
        const double secPerTick = layout::tickSeconds(pxPerSec, S(60));
        int laneLeft = rcTimeline.left + trackHeaderW;
        double startSec = tlScrollX / pxPerSec;
        double t = std::floor(startSec / secPerTick) * secPerTick;
        HPEN pen = CreatePen(PS_SOLID, 1, col::cardEdge); HGDIOBJ op = SelectObject(h, pen);
        for (; ; t += secPerTick) {
            int x = laneLeft - tlScrollX + (int)(t * pxPerSec);
            if (x > rr.right) break;
            if (x < laneLeft) continue;
            MoveToEx(h, x, rr.top, nullptr); LineTo(h, x, rr.bottom);
            RECT lab = { x + S(3), rr.top, x + S(60), rr.bottom };
            textOut(h, lab, fmtTime(t), col::dim, fSmall, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        }
        SelectObject(h, op); DeleteObject(pen);
    }

    // --------------------------------------------------------- hit testing
    const CardLayout* cardAt(POINT p) {
        for (auto& c : cards) if (PtInRect(&c.card, p)) return &c;
        return nullptr;
    }
    // The laid-out card frames, in library order — the input to the drop geometry
    // in layout.h. Only built while a drag is live, so the copy is not hot.
    std::vector<RECT> cardRects() const {
        std::vector<RECT> r; r.reserve(cards.size());
        for (auto& c : cards) r.push_back(c.card);
        return r;
    }
    // Reading-order insertion index for a library drag/drop at p (0..cards.size()).
    int libInsertIndex(POINT p) const { return layout::insertIndex(cardRects(), p); }
    // The insertion caret to paint for that drop. See layout::caretAnchor for why the
    // caret can sit *after* a card rather than always before the one it inserts at.
    RECT libDropCaret(POINT p, int idx) const {
        const std::vector<RECT> rects = cardRects();
        const layout::CaretAnchor a = layout::caretAnchor(rects, p, idx);
        if (a.card < 0) return RECT{};
        const RECT& r = rects[a.card];
        const int cx = a.trailing ? r.right + S(6) : r.left - S(6);
        return RECT{ cx - S(1), r.top, cx + S(2), r.bottom };
    }
    const PlacedLayout* placedAt(POINT p) {
        for (auto& pl : placed) if (PtInRect(&pl.rc, p)) return &pl;
        return nullptr;
    }
    bool trackAtPoint(POINT p, int& trackId) {
        for (auto& tl : trackLays)
            if (p.x >= tl.lane.left && p.x < tl.lane.right && p.y >= tl.lane.top && p.y < tl.lane.bottom) {
                trackId = tl.trackId; return true;
            }
        return false;
    }
    int tbAt(POINT p) {
        for (int i = 0; i < TB_COUNT; ++i) if (PtInRect(&tbRects[i], p)) return i;
        return -1;
    }

    // The frames a dragged clip of length `len` is worth landing exactly on in
    // this track: flush after each neighbour, flush before each neighbour, and
    // the start of the timeline. `ignoreIndex` is the clip being dragged, which
    // must not snap to itself; with `ignoreAfter` the clips behind it are skipped
    // too, because a ripple carries them along and a moving clip is not a fixed
    // point to land on.
    std::vector<int64_t> snapTargets(int trackId, int64_t len, int ignoreIndex, bool ignoreAfter) const {
        std::vector<int64_t> out{ 0 };
        const Track* t = nullptr;
        for (auto& tt : doc.project().tracks) if (tt.id == trackId) t = &tt;
        if (!t) return out;
        for (int i = 0; i < (int)t->clips.size(); ++i) {
            if (i == ignoreIndex || (ignoreAfter && ignoreIndex >= 0 && i > ignoreIndex)) continue;
            out.push_back(t->clips[i].endFrame());          // butt up after a clip
            const int64_t before = t->clips[i].startFrame - len;
            if (before > 0) out.push_back(before);          // butt up before a clip
        }                                                   // (a negative "before" is
        return out;                                         //  not a reachable position)
    }
    // How far the mouse may stray from an engaged snap before it lets go.
    int64_t snapTol() const { return (int64_t)(S(10) / pxPerFrame()); }

    // Advance the drag's snapping state to the pointer's current position and
    // remember where the clip would land. Called once per pointer update; the
    // ghost and the drop both read `dragSnapStart`, because re-deriving it would
    // step the state machine again (see snap.h).
    //
    // The drag's kind is passed in rather than read from `mode`, because onLUp
    // clears `mode` before it lands the drop -- a message box during the drop
    // would otherwise pump a repaint and draw a ghost for a drag that is over.
    // Reading `mode` here meant the final update ran as if it were not a clip
    // move at all, so the clip could snap to the edges of its own old position.
    void updateDragSnap(POINT p, Mode m) {
        const Clip* c = doc.project().findClip(dragClipId);
        const int64_t len = c ? c->frames() : 0;
        int tid = (m == Mode::ClipMove) ? moveTrackId : -1;
        // A ripple is defined by one lane's ordering -- "this clip and the ones
        // behind it" -- so it stays on its own lane however far the pointer roams.
        if (!rippleDrag) trackAtPoint(p, tid);
        dragSnapTrackId = tid;
        const int ignore = (m == Mode::ClipMove && tid == moveTrackId) ? moveIndex : -1;
        // On the project's frame grid, so cuts fall between frames; the snap targets
        // (other clips' edges) are exact, and an engaged snap wins.
        const int64_t raw = snapTimeline(xToFrame(p.x) - moveGrabOffset);
        dragSnapStart = std::max(dragMinStart(),
            dragSnap.update(raw, snapTargets(tid, len, ignore, rippleDrag), snapTol()));
    }

    // The furthest left the grabbed clip may go. Normally the start of the
    // timeline: an ordinary move that runs into a neighbour is simply refused,
    // with a red ghost to say so. A ripple can't be refused that way -- it is a
    // continuous adjustment of one gap, and the gap bottoms out at zero -- so it
    // is clamped to sit flush against the clip in front instead.
    int64_t dragMinStart() const {
        if (!rippleDrag) return 0;
        const Track* t = doc.project().findTrack(moveTrackId);
        if (!t || moveIndex <= 0 || moveIndex >= (int)t->clips.size()) return 0;
        return t->clips[moveIndex - 1].endFrame();
    }

    // Which placed clips the drag is carrying: just the grabbed one, or -- during
    // a ripple -- it and everything after it on the same lane.
    bool dragCarries(int trackId, int index) const {
        if (mode != Mode::ClipMove || trackId != moveTrackId) return false;
        return rippleDrag ? index >= moveIndex : index == moveIndex;
    }


    void paintTransport(HDC h) {
        fill(h, rcTransport, col::transport);
        button(h, tbRects[TB_ADD], L"+ Add Media", col::btn, col::text, hotTB == TB_ADD, fNorm);
        button(h, tbRects[TB_TRACK], L"+ Add Track", col::btn, col::text, hotTB == TB_TRACK, fNorm);
        button(h, tbRects[TB_EXPORT], L"⭳ Export", col::btn,
               timelineHasContent() ? col::text : col::dim, hotTB == TB_EXPORT, fNorm);

        bool tlPlaying = timelinePlaying && engine.isPlaying();
        std::wstring pa = tlPlaying ? L"❚❚  Pause" : L"▶  Play All";
        bool canPlayAll = tlPlaying || timelineHasContent();
        if (canPlayAll)
            button(h, tbRects[TB_PLAYALL], pa, col::accentDk, col::text, hotTB == TB_PLAYALL, fBig);
        else   // nothing on the timeline yet -> show disabled rather than a dead green button
            button(h, tbRects[TB_PLAYALL], pa, col::btn, col::dim, false, fBig);
        button(h, tbRects[TB_STOP], L"■ Stop", col::btn, col::text, hotTB == TB_STOP, fNorm);

        double posSec, totSec;
        if (timelinePlaying) { posSec = (double)playheadFrame / kRate; totSec = (double)doc.project().timelineLengthFrames() / kRate; }
        else if (previewClipId >= 0) {
            posSec = (double)previewCursor / kRate;
            const Clip* c = doc.project().findClip(previewClipId);
            totSec = c ? c->durationSec() : 0;
        } else { posSec = (double)playheadFrame / kRate; totSec = (double)doc.project().timelineLengthFrames() / kRate; }
        textOut(h, scaleLabRc, L"Scale", col::dim, fSmall, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
        drawSliderFrac(h, zoomRc, zoomToFrac());
        textOut(h, mixLabRc, L"Mix volume", col::dim, fSmall, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
        drawSlider(h, mixVolRc, doc.project().mixGain);
        textOut(h, mixPctRc, gainLabel(doc.project().mixGain),
                doc.project().mixGain == 1.0f ? col::dim : col::text, fSmall,
                DT_LEFT | DT_VCENTER | DT_SINGLELINE);

        textOut(h, timeRc, fmtTime(posSec) + L"  /  " + fmtTime(totSec), col::text, fBig,
                DT_LEFT | DT_VCENTER | DT_SINGLELINE);

        // A pending selection undo counts: the buttons are the same action as Ctrl+Z.
        COLORREF uf = (doc.canUndo() || canSelUndo()) ? col::text : col::dim;
        COLORREF rf = (doc.canRedo() || canSelRedo()) ? col::text : col::dim;
        button(h, tbRects[TB_UNDO], L"↶ Undo", col::btn, uf, hotTB == TB_UNDO, fNorm);
        button(h, tbRects[TB_REDO], L"↷ Redo", col::btn, rf, hotTB == TB_REDO, fNorm);
        // While the project is behind its latest step, the History button carries how
        // far back: an undone mute or volume changes nothing on screen.
        int steps = 0, undone = 0;
        doc.historyCounts(steps, undone);
        const RECT& hr = tbRects[TB_HISTORY];
        if (undone == 0) {
            button(h, hr, L"≡ History", col::btn,
                   steps == 0 ? col::dim : col::text, hotTB == TB_HISTORY, fNorm);
        } else {
            button(h, hr, L"", col::btn, col::text, hotTB == TB_HISTORY, fNorm);
            const std::wstring badge = L"↶" + std::to_wstring(undone);
            const int bw = std::max<int>(S(26), (int)badge.size() * S(8) + S(6));
            RECT b = { hr.right - S(6) - bw, hr.top + S(6), hr.right - S(6), hr.bottom - S(6) };
            roundFill(h, b, col::accentDk, col::accent, S(8));
            textOut(h, b, badge, col::text, fSmall, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            RECT lr = { hr.left + S(6), hr.top, b.left - S(2), hr.bottom };
            textOut(h, lr, L"≡ History", col::text, fNorm,
                    DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
        }
    }

    void paintLibrary(HDC h) {
        fill(h, rcLibrary, col::panel);
        SaveDC(h); IntersectClipRect(h, rcLibrary.left, rcLibrary.top, rcLibrary.right, rcLibrary.bottom);

        if (doc.project().library.empty()) {
            RECT r = rcLibrary;
            textOut(h, r, L"Click “+ Add Media” to load videos, sound and pictures,\n"
                          L"or drop files on the app’s icon.\n"
                          L"Drag a clip down onto a track to place it.",
                    col::dim, fNorm, DT_CENTER | DT_VCENTER);
        }

        for (const auto& cl : cards) {
            if (!RectVisible(h, &cl.card)) continue;   // scrolled off, or not being repainted
            const Clip* c = doc.project().findClip(cl.clipId);
            if (!c) continue;
            bool selHere = (selClipId == cl.clipId);
            bool dragThis = (mode == Mode::CardDrag && dragged && cl.clipId == dragClipId);
            roundFill(h, cl.card, selHere ? col::cardSel : col::card,
                      dragThis ? col::accent : col::cardEdge, S(8));

            bool playingThis = (previewClipId == cl.clipId) && engine.isPlaying() && !timelinePlaying;
            paintPlayIcon(h, cl.play, playingThis);
            paintStopIcon(h, cl.stop, canStopClip(cl.clipId));
            textOut(h, cl.name, c->name, col::text, fBold, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
            textOut(h, cl.del, L"✕", col::dim, fSmall, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

            const int64_t nf = std::max<int64_t>(1, c->frames());
            SaveDC(h); IntersectClipRect(h, cl.wave.left, cl.wave.top, cl.wave.right, cl.wave.bottom);
            paintMedia(h, cl.wave, *c, 0, nf, col::wave);
            const double perPx = (double)nf / std::max(1, (int)(cl.wave.right - cl.wave.left));
            if (selectionCovers(cl.clipId)) paintSelection(h, cl.wave, 0, perPx, selStart, selEnd);
            if (previewClipId == cl.clipId) {
                const int cx = cardCursorX(cl, *c);
                paintedCursorX = cx;
                drawVLine(h, cx, cl.wave.top, cl.wave.bottom, col::playhead);
            }
            // What is wrong with it, if anything, over the pictures.
            const std::wstring why = clipProblem(*c);
            if (!why.empty()) {
                RECT m = { cl.wave.left + S(4), cl.wave.top + S(2), cl.wave.right - S(4), cl.wave.bottom - S(2) };
                fill(h, m, col::film);
                textOut(h, m, L"Missing or unreadable — right-click ▸ Locate…\n" + why, col::warn, fSmall,
                        DT_LEFT | DT_TOP | DT_WORDBREAK | DT_END_ELLIPSIS);
            } else if (clipLoading(*c)) {
                RECT m = { cl.wave.left + S(4), cl.wave.top + S(2), cl.wave.right - S(4), cl.wave.top + S(18) };
                textOut(h, m, L"Reading…", col::dim, fSmall, DT_LEFT | DT_TOP | DT_SINGLELINE);
            }
            RestoreDC(h, -1);
            if (hasSel() && selClipId == cl.clipId) {
                button(h, cl.crop, L"Crop", col::accentDk, col::text,
                       hotSelClip == cl.clipId && hotSelBtn == 1, fSmall);
                button(h, cl.savesel, L"New clip", col::accentDk, col::text,
                       hotSelClip == cl.clipId && hotSelBtn == 2, fSmall);
            }
            RECT dr = { cl.wave.left, cl.wave.bottom - S(15), cl.wave.right - S(3), cl.wave.bottom - S(2) };
            textOut(h, dr, fmtTime(c->durationSec()), col::text, fSmall, DT_RIGHT | DT_BOTTOM | DT_SINGLELINE);

            RECT spk = { cl.card.left + S(8), cl.vol.top - S(2), cl.vol.left - S(2), cl.vol.bottom + S(2) };
            textOut(h, spk, L"\U0001F509", col::dim, fSmall, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
            drawSlider(h, cl.vol, c->gain);
            textOut(h, cl.volPct, gainLabel(c->gain), col::dim, fSmall, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
            if (contains(flashIds, cl.clipId)) {
                // Inside the card, so a repaint of the card alone takes all of it away.
                HPEN pen = CreatePen(PS_INSIDEFRAME, S(3), col::accent);
                HGDIOBJ op = SelectObject(h, pen), ob = SelectObject(h, GetStockObject(NULL_BRUSH));
                RoundRect(h, cl.card.left, cl.card.top, cl.card.right, cl.card.bottom, S(8), S(8));
                SelectObject(h, ob); SelectObject(h, op); DeleteObject(pen);
            }
        }
        // insertion caret while reordering a clip within the library
        if (mode == Mode::CardDrag && dragged && !cards.empty()) {
            POINT cp; GetCursorPos(&cp); ScreenToClient(hwnd, &cp);
            if (PtInRect(&rcLibrary, cp)) {
                RECT bar = libDropCaret(cp, libInsertIndex(cp));
                fill(h, bar, col::accent);
            }
        }
        RestoreDC(h, -1);
    }

    // One clip block on a lane: rounded body, name, pictures and waveform. Shared by
    // the clips on a track and the ghosts showing where a drag will drop them.
    void drawClipBlock(HDC h, const RECT& g, const Clip* c, COLORREF body, COLORREF edge) {
        roundFill(h, g, body, edge, S(6));
        RECT nm = { g.left + S(6), g.top + S(1), g.right - S(4), g.top + S(16) };
        textOut(h, nm, c ? c->name : L"", col::text, fSmall, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
        RECT media = { g.left + S(2), g.top + S(17), g.right - S(2), g.bottom - S(2) };
        if (c && media.right > media.left && media.bottom > media.top) {
            SaveDC(h); IntersectClipRect(h, media.left, media.top, media.right, media.bottom);
            // No selection overlay here: on a track a highlighted band would read as
            // "this is the part that plays", and a placement always plays its clip
            // whole. The selection is an editing cursor in the library.
            paintMedia(h, media, *c, 0, std::max<int64_t>(1, c->frames()), RGB(180, 210, 245));
            RestoreDC(h, -1);
        }
    }

    // A track header's toggle: lit while it is doing something (muted, hidden).
    void toggle(HDC h, const RECT& r, const wchar_t* glyph, bool on, bool strike) {
        roundFill(h, r, on ? col::warn : col::btn, col::cardEdge, S(4));
        textOut(h, r, glyph, on ? col::bg : col::text, fSmall, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        if (strike) {
            HPEN pen = CreatePen(PS_SOLID, S(2), col::bg); HGDIOBJ op = SelectObject(h, pen);
            MoveToEx(h, r.left + S(4), r.bottom - S(4), nullptr); LineTo(h, r.right - S(4), r.top + S(4));
            SelectObject(h, op); DeleteObject(pen);
        }
    }

    void paintTimeline(HDC h) {
        fill(h, rcTimeline, col::bg);
        RECT rr = { rcTimeline.left + trackHeaderW, rcTimeline.top, rcTimeline.right, rcTimeline.top + rulerH };
        fill(h, rr, col::ruler);
        RECT rlh = { rcTimeline.left, rcTimeline.top, rcTimeline.left + trackHeaderW, rcTimeline.top + rulerH };
        fill(h, rlh, col::transport);
        textOut(h, rlh, L"Tracks", col::dim, fSmall, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        paintRulerTicks(h, rr);
        // The playhead's handle on the ruler, always: it is where Play All starts.
        {
            int px = frameToX(playheadFrame);
            int laneLeft = rcTimeline.left + trackHeaderW;
            if (px >= laneLeft && px <= rcTimeline.right) paintHandle(h, px, rr.top, rr.bottom);
        }

        SaveDC(h); IntersectClipRect(h, rcTimeline.left, rcTimeline.top + rulerH, rcTimeline.right, laneClipBottom());
        const size_t nTracks = doc.project().tracks.size();
        for (const auto& tl : trackLays) {
            const Track* t = doc.project().findTrack(tl.trackId);
            fill(h, tl.header, col::transport);
            RECT edge = { tl.header.right - 1, tl.header.top, tl.header.right, tl.header.bottom };
            fill(h, edge, col::cardEdge);
            textOut(h, tl.nameRc, t ? t->name : L"", col::text, fBold, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
            toggle(h, tl.hideRc, L"\U0001F441", t && t->hidden, t && t->hidden);
            toggle(h, tl.muteRc, L"\U0001F50A", t && t->muted, t && t->muted);
            const float tg = t ? t->gain : 1.0f;
            textOut(h, tl.volLab, L"Volume", col::dim, fSmall, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
            textOut(h, tl.volLab, gainLabel(tg), tg == 1.0f ? col::dim : col::text, fSmall,
                    DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
            RECT tspk = { tl.header.left + S(8), tl.volRc.top - S(3), tl.volRc.left - S(2), tl.volRc.bottom + S(3) };
            textOut(h, tspk, L"\U0001F509", col::dim, fSmall, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
            drawSlider(h, tl.volRc, tg);
            if (nTracks > 1)
                textOut(h, tl.delRc, L"✕", col::dim, fSmall, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            fill(h, tl.lane, col::panel);
            RECT laneln = { tl.lane.left, tl.lane.bottom - 1, tl.lane.right, tl.lane.bottom };
            fill(h, laneln, col::bg);
        }
        // Lane space: clipped to the right of the fixed track-header column as well, so
        // a clip starting before the scrolled-to time doesn't paint over the headers.
        SaveDC(h);
        IntersectClipRect(h, rcTimeline.left + trackHeaderW, rcTimeline.top + rulerH,
                          rcTimeline.right, laneClipBottom());
        for (const auto& pl : placed) {
            if (!RectVisible(h, &pl.rc)) continue;   // scrolled off, or not being repainted
            const Clip* c = doc.project().findClip(pl.clipId);
            const bool moving = dragCarries(pl.trackId, pl.index);
            if (moving && dragged) { roundFill(h, pl.rc, col::panel, col::cardEdge, S(6)); continue; }
            drawClipBlock(h, pl.rc, c, moving ? col::clipBlkSel : col::clipBlk, col::cardEdge);
            const Track* t = doc.project().findTrack(pl.trackId);
            if (t && (t->hidden || t->muted)) dim(h, pl.rc, 110);   // left out of what plays
        }
        // drag ghost when dropping a library clip
        if (mode == Mode::CardDrag && dragged) {
            POINT p; GetCursorPos(&p); ScreenToClient(hwnd, &p);
            int tid; if (trackAtPoint(p, tid)) {
                const Clip* c = doc.project().findClip(dragClipId);
                if (c) {
                    const int64_t start = dragSnapStart;
                    for (auto& tl : trackLays) if (tl.trackId == tid) {
                        int x0 = frameToX(start), x1 = frameToX(start + c->frames());
                        RECT g = { x0, tl.lane.top + S(4), x1, tl.lane.bottom - S(4) };
                        const Track* tk = doc.project().findTrack(tid);
                        bool ok = tk && !tk->overlaps(start, c->frames());
                        roundFill(h, g, ok ? col::accentDk : col::stop, col::text, S(6));
                    }
                }
            }
        }
        // drag ghost when sliding a placed clip around (shows where it will land)
        if (mode == Mode::ClipMove && dragged) {
            POINT p; GetCursorPos(&p); ScreenToClient(hwnd, &p);
            int tid = moveTrackId; if (!rippleDrag) trackAtPoint(p, tid);
            const Track* home = doc.project().findTrack(moveTrackId);
            if (home && moveIndex >= 0 && moveIndex < (int)home->clips.size()) {
                const int64_t delta = dragSnapStart - home->clips[moveIndex].startFrame;
                const int last = rippleDrag ? (int)home->clips.size() - 1 : moveIndex;
                const int ignore = (tid == moveTrackId) ? moveIndex : -1;
                const Track* tk = doc.project().findTrack(tid);
                for (auto& tl : trackLays) if (tl.trackId == tid) {
                    RECT grabbed{}; bool grabbedOk = true;
                    for (int i = moveIndex; i <= last; ++i) {
                        const PlacedClip& pc = home->clips[i];
                        const int64_t start = pc.startFrame + delta;
                        RECT g = { frameToX(start), tl.lane.top + S(4),
                                   frameToX(start + pc.lengthFrames), tl.lane.bottom - S(4) };
                        const bool ok = rippleDrag || (tk && !tk->overlaps(start, pc.lengthFrames, ignore));
                        drawClipBlock(h, g, doc.project().findClip(pc.clipId),
                                      ok ? col::clipBlkSel : col::stop, col::text);
                        if (i == moveIndex) { grabbed = g; grabbedOk = ok; }
                    }
                    // Say what the gesture is doing: a ripple and a move look alike
                    // until they land.
                    const double sec = (double)delta / kRate;
                    wchar_t buf[160];
                    if (rippleDrag) {
                        const double gap = (double)(home->gapBefore(moveIndex) + delta) / kRate;
                        swprintf(buf, 160, L"ripple • gap %.2f s • carrying %d clip%s",
                                 std::max(0.0, gap), last - moveIndex + 1,
                                 (last - moveIndex + 1) == 1 ? L"" : L"s");
                    } else if (!grabbedOk) {
                        swprintf(buf, 160, tid == moveTrackId
                                 ? L"won’t fit — the next clip is in the way"
                                   L"   •   Shift: carry it and the rest along"
                                 : L"won’t fit — there is already a clip here");
                    } else {
                        swprintf(buf, 160, L"move • %+.2f s%s", sec,
                                 rippleShift ? L"" : L"   •   Shift: carry the later clips too");
                    }
                    RECT br = { grabbed.left + S(6), grabbed.bottom - S(17),
                                std::max(grabbed.right, (LONG)(grabbed.left + S(520))) - S(4),
                                grabbed.bottom - S(3) };
                    fill(h, { br.left - S(2), br.top, std::min(br.right, (LONG)(br.left + S(420))), br.bottom }, col::bg);
                    textOut(h, br, buf, col::text, fSmall, DT_LEFT | DT_BOTTOM | DT_SINGLELINE);
                }
            }
        }
        {
            int px = frameToX(playheadFrame);
            paintedPlayheadX = px;
            if (px >= rcTimeline.left + trackHeaderW && px <= rcTimeline.right) {
                HPEN pen = CreatePen(PS_SOLID, S(1), col::playhead); HGDIOBJ op = SelectObject(h, pen);
                MoveToEx(h, px, rcTimeline.top + rulerH, nullptr); LineTo(h, px, laneClipBottom());
                SelectObject(h, op); DeleteObject(pen);
            }
        }
        RestoreDC(h, -1);   // out of lane space, back to the whole tracks pane
        RestoreDC(h, -1);

        {
            RECT gutter, thumb;
            if (tlVScrollGeom(gutter, thumb)) {
                fill(h, gutter, col::panel);
                roundFill(h, thumb, mode == Mode::TlVScroll ? col::accentDk : col::btn, col::cardEdge, S(4));
            }
            if (tlHScrollGeom(gutter, thumb)) {
                fill(h, gutter, col::panel);
                roundFill(h, thumb, mode == Mode::TlHScroll ? col::accentDk : col::btn, col::cardEdge, S(4));
            }
        }
    }

    // --------------------------------------------------------- actions
    void addFiles() { addMediaPaths(dlg::openMediaFiles(hwnd)); }
    // Add each file to the library as a clip, as Add Media does. A file is looked into
    // here (what it holds, how long it is) but read in the background (MediaStore), so a
    // long video appears at once and fills in. A file that won't open is named: several
    // can arrive at once from a command line, and "unsupported" alone doesn't say which.
    // Returns the line saying what was added ("Added 'x' to the end of the library"),
    // shown as a toast unless `say` is false -- empty when there is nothing to tell.
    std::wstring addMediaPaths(const std::vector<std::wstring>& paths, bool say = true) {
        std::wstring failed;
        std::vector<int> added;
        std::wstring lastName;
        const bool hadClips = !doc.project().library.empty();
        HCURSOR old = SetCursor(LoadCursor(nullptr, IDC_WAIT));
        for (const auto& p : paths) {
            const media::Info in = media::probe(p);
            if (!in.ok) {
                failed += std::wstring(PathFindFileNameW(p.c_str())) + L": " + in.error + L"\n";
                continue;
            }
            Source s;
            s.path = p;
            s.hasVideo = in.hasVideo; s.hasAudio = in.hasAudio; s.still = in.still;
            s.width = in.width; s.height = in.height;
            s.fpsNum = in.fpsNum; s.fpsDen = in.fpsDen;
            s.frames = in.still ? 0 : tb::fromHns(in.durationHns);
            fileStamp(p, s.fileTime, s.fileSize);
            if (!in.still && s.frames <= 0) {
                failed += std::wstring(PathFindFileNameW(p.c_str())) + L": it has no length.\n";
                continue;
            }
            const int id = doc.addSource(s);
            Segment seg; seg.sourceId = id; seg.srcStart = 0;
            seg.length = in.still ? kStillDefaultFrames : s.frames;
            const std::wstring name = stemOf(p);
            const int clipId = doc.addClip(name, { seg }, s.fileTime ? s.fileTime : nowStamp(), L"Add clip '" + name + L"'");
            if (clipId >= 0) {
                added.push_back(clipId);
                lastName = name;
                if (const Source* so = doc.findSource(id)) store.request(*so);
            }
        }
        SetCursor(old);
        clampScroll(); refresh();
        // What failed first: the outline and the toast would run out behind the box.
        if (!failed.empty())
            MessageBoxW(hwnd, failed.c_str(), !added.empty() ? L"Some files could not be added" : L"Could not add",
                        MB_ICONWARNING);
        // New cards go at the end of the library, which in a long one is out of sight --
        // and files can arrive from another copy of the app, unasked for in this window.
        // Into an empty library there is nothing to tell them apart from.
        if (added.empty() || !hadClips) return std::wstring();
        const std::wstring what = added.size() == 1 ? L"‘" + lastName + L"’"
                                                    : std::to_wstring(added.size()) + L" clips";
        const std::wstring line = L"Added " + what + L" to the end of the library";
        const bool shown = revealClips(added);
        if (say) {
            if (shown) { toast(line); toastAvoid = added; }
            else if (editorActive()) {
                toast(line, L"You will see " + std::wstring(added.size() == 1 ? L"it" : L"them") +
                            L" when you close the editor (Done)");
                toastPromisesReveal = true;
            } else toast(line);   // minimized: outlined when the window is restored
        }
        return line;
    }
    static uint64_t nowStamp() {
        FILETIME ft{}; GetSystemTimeAsFileTime(&ft);
        return ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
    }
    // Make sure every file the project's clips use is being read -- after an open, an
    // undo that brings a clip back, a file found again.
    void requestMedia() {
        for (const Clip& c : doc.project().library)
            for (const Segment& s : c.segments)
                if (!store.get(s.sourceId)) if (const Source* so = doc.findSource(s.sourceId)) store.request(*so);
    }

    // Play / pause a clip preview. `useSel` asks for the selection-only audition; it is
    // ignored when the clip has no selection. `ownRangeOnly` marks a control that speaks
    // for one range only (the editor's button pair) as opposed to one that stands for
    // whatever is playing (the card, the Space key). The decision lives in
    // transport::decide; this is the translation to and from the engine.
    void togglePreview(int clipId, bool useSel, bool ownRangeOnly = false) {
        transport::State st;
        st.clipId = previewClipId; st.isSel = previewIsSel;
        st.begin = previewBegin;   st.end = previewEnd;
        st.playing = engine.isPlaying(); st.paused = engine.isPaused();
        // An edit since (afterEdit) leaves nothing armed to resume: play it afresh. So
        // does sound read since it was armed: resumed, it would stay silent.
        const Clip* pc = doc.project().findClip(clipId);
        st.seekPending = previewSeekPending || !armedPreview || armedPreviewClipId != clipId ||
                         (pc && previewSoundFp(*pc) != armedPreviewFp);
        st.timeline = timelinePlaying;

        transport::Press pr;
        pr.clipId = clipId;
        pr.wantSel = useSel && hasSel() && selClipId == clipId;
        pr.ownRangeOnly = ownRangeOnly;
        pr.selBegin = selStart; pr.selEnd = selEnd;

        transport::Plan plan = transport::decide(st, pr);
        switch (plan.act) {
        case transport::Act::Pause:  engine.pause(); viewerJumped = true; refresh(); return;
        case transport::Act::Resume: syncPlaybackGains(); engine.resume(); viewerJumped = true; refresh(); return;
        case transport::Act::Restart: break;
        }
        const int64_t from = plan.from == transport::From::Cursor   ? previewCursor
                           : plan.from == transport::From::SelStart ? selStart
                                                                    : 0;
        startPreview(clipId, from, pr.wantSel);
    }
    // The library card's play button auditions the selection when there is one.
    void togglePlayClip(int clipId) { togglePreview(clipId, true); }
    // Where a stopped clip's cursor rests: the start of its selection, if it has one.
    int64_t clipHome(int clipId) const { return selectionCovers(clipId) ? selStart : 0; }
    bool canStopClip(int clipId) const {
        return previewClipId == clipId && ((engine.hasSource() && !timelinePlaying) || previewCursor != clipHome(clipId));
    }
    // A card's stop button: stop the clip and put its cursor back where the next play
    // starts (clipHome). The clip stays the active one.
    void stopClip(int clipId) {
        if (!canStopClip(clipId)) return;
        engine.stop();
        armedPreview.reset(); armedPreviewClipId = -1;
        previewIsSel = false; previewBegin = previewEnd = 0;
        previewCursor = clipHome(clipId);
        previewSeekPending = true;
        viewerJumped = true;
        refresh();
    }

    // The sound of a clip as the engine plays it: its segments, at the clip's volume,
    // faded at every edge so a cut doesn't click.
    std::vector<TimelineSegment> segmentsFor(const std::vector<plan::AudioSpan>& spans) const {
        std::vector<TimelineSegment> out;
        out.reserve(spans.size());
        for (const plan::AudioSpan& a : spans) {
            TimelineSegment s;
            const SourceMedia* m = mediaOf(a.sourceId);
            s.buf = m ? m->audio : nullptr;   // not read yet: silent, but still counted
            s.bufStart = a.srcAt;
            s.timelineStart = a.start;
            s.length = a.length;
            s.gain = a.gain;
            s.fadeIn = s.fadeOut = (int32_t)std::min<int64_t>(kRate / 500, a.length / 4);   // 2 ms
            out.push_back(s);
        }
        return out;
    }

    // (Re)arm a preview of `clipId` and start it at `startFrame`: the selection [selStart,
    // selEnd) when `useSel`, else the whole clip.
    void startPreview(int clipId, int64_t startFrame, bool useSel) {
        const Clip* c = doc.project().findClip(clipId);
        if (!c) return;
        const bool sel = useSel && hasSel() && selClipId == clipId;
        const int64_t begin = sel ? selStart : 0;
        const int64_t end   = sel ? selEnd   : c->frames();
        if (end <= begin) return;
        if (startFrame < begin || startFrame >= end) startFrame = begin;   // restart if at the end
        timelinePlaying = false;
        previewClipId = clipId; previewIsSel = sel;
        previewBegin = begin; previewEnd = end;
        previewCursor = startFrame; previewSeekPending = false;
        armPreview(*c, startFrame);
        viewerJumped = true;
        refresh();
    }
    // Play clip `c`'s sound from `startFrame` to previewEnd: a source made now, with
    // whatever of its files' sound has been read.
    void armPreview(const Clip& c, int64_t startFrame) {
        armedPreview = std::make_shared<TimelineSource>(segmentsFor(plan::clipAudio(c, doc.lookup(), c.gain)), previewEnd);
        armedPreviewClipId = c.id;
        armedPreviewFp = previewSoundFp(c);
        engine.play(armedPreview, startFrame);
    }
    // Which of clip `c`'s files' sound has been read: a preview armed before some of
    // it was is silent there (segmentsFor), and is made again once it is.
    uint64_t previewSoundFp(const Clip& c) const {
        Fingerprint fp;
        for (const Segment& s : c.segments) {
            const SourceMedia* m = mediaOf(s.sourceId);
            fp.mix(m && m->audio ? (uint64_t)(uintptr_t)m->audio.get() : 0);
        }
        return fp.h;
    }
    // A playing preview armed before its sound was read is heard from where it is
    // once it has been (the timeline's counterpart is syncTimelineSource).
    void syncPreviewSource() {
        if (timelinePlaying || !engine.isPlaying() || !armedPreview || previewClipId != armedPreviewClipId) return;
        const Clip* c = doc.project().findClip(previewClipId);
        if (!c || previewSoundFp(*c) == armedPreviewFp) return;
        armPreview(*c, engine.position());
    }
    void playSelection() { if (hasSel()) startPreview(selClipId, selStart, true); }

    // Move the play cursor. Takes effect immediately while playing; otherwise it is
    // remembered and honoured by the next play/resume. Playing the selection, a frame
    // outside it plays the whole clip from there; `backToSel` (a scrub that began in
    // the selection's playback) plays the selection again once a frame is back in it.
    void seekClip(int clipId, int64_t frame, bool backToSel = false) {
        const Clip* c = doc.project().findClip(clipId);
        if (!c) return;
        frame = std::max<int64_t>(0, std::min(frame, c->frames()));
        if (timelinePlaying || (engine.hasSource() && previewClipId != clipId)) stopAll();
        const bool keepSel = (previewIsSel || backToSel) && previewClipId == clipId && hasSel() &&
                             selClipId == clipId && frame >= selStart && frame < selEnd;
        const bool playing = !timelinePlaying && previewClipId == clipId && engine.isPlaying();
        timelinePlaying = false;
        viewerJumped = true;
        if (playing) {
            // Within the range already armed, the source playing is moved rather than
            // made again: a scrub seeks on every mouse move.
            const int64_t begin = keepSel ? selStart : 0, end = keepSel ? selEnd : c->frames();
            if (armedPreview && armedPreviewClipId == clipId && previewBegin == begin &&
                previewEnd == end && frame >= begin && frame < end) {
                engine.seek(frame);
                previewIsSel = keepSel;
                previewCursor = frame;
                refresh();
                return;
            }
            startPreview(clipId, frame, keepSel);
            return;
        }
        previewClipId = clipId; previewIsSel = keepSel;
        previewCursor = frame; previewSeekPending = true;
        refresh();
    }

    // True when the selection belongs to `clipId` and spans something -- i.e. a
    // "(selection)" command may run on that clip. A selection left over on some
    // *other* clip must never silently narrow an operation.
    bool selectionCovers(int clipId) const {
        return hasSel() && selClipId == clipId && selEnd > selStart;
    }
    // "the selection in 'take 2' (0:12.30 - 0:18.00, 5.70 s)".
    std::wstring selectionScopeLabel(int clipId) const {
        const Clip* c = doc.project().findClip(clipId);
        const std::wstring name = c ? c->name : L"clip";
        const double t0 = (double)selStart / kRate, t1 = (double)selEnd / kRate;
        wchar_t d[160];
        swprintf(d, 160, L" (%s – %s, %.2f s)", fmtTime(t0).c_str(), fmtTime(t1).c_str(), t1 - t0);
        return L"the selection in '" + name + L"'" + d;
    }

    // The selection as a clip of its own, after the one it came from, which is left as it
    // is. The dialog says so, and where the clip goes, because the two commands people
    // look for here are the others: Crop to selection, which trims the clip itself, and
    // an export, which makes a file.
    void saveSelectionAsClip() {
        if (!hasSel()) return;
        const Clip* c = doc.project().findClip(selClipId);
        if (!c) return;
        const std::wstring from = c->name;
        std::wstring name = from + L" (clip)";
        // The export its context menu offers it: a piece with no pictures has only its sound.
        const std::wstring exportCmd = hasVideo(segs::slice(c->segments, selStart, selEnd))
                                           ? L"Export clip to video file…" : L"Export clip sound to audio file…";
        const std::wstring note =
            L"The selection becomes a new clip in the library, after ‘" + from + L"’ and any pieces "
            L"already cut from it. ‘" + from + L"’ itself stays as it is — to trim it to the "
            L"selection instead, use Crop to selection.\n\n"
            L"Nothing is written to disk: the new clip is part of the project, like the others. "
            L"To make a file of it, right-click it ▸ " + exportCmd;
        if (!dlg::promptText(hwnd, L"New clip from selection", L"Name of the new clip:", name, note)) return;
        const int id = doc.addClipFromRange(selClipId, selStart, selEnd, name,
                                            L"New clip '" + name + L"' from selection");
        if (id < 0) return;
        const std::wstring line = L"Added ‘" + name + L"’ to the library, after ‘" + from + L"’";
        if (revealClips({ id })) {
            toast(line, L"Nothing was written to disk — right-click it ▸ " + exportCmd + L" to make a file");
            toastAvoid = { id };
        } else {
            toast(line, L"You will see it when you close the editor (Done)");
            toastPromisesReveal = true;
        }
    }
    // Is the library on screen to show a card in -- not under the full-window editor,
    // nor in a minimized window, whose client area is empty?
    bool libraryShowing() const {
        return !editorActive() && !IsIconic(hwnd) && rcLibrary.bottom > rcLibrary.top;
    }
    // Scroll the library to the cards of `ids` -- all of them if they fit, else from the
    // first -- and outline them for a moment: what a command just added is seen where
    // it landed, rather than looked for. With the library off screen they wait in
    // revealLater for revealPending. True if any of them was shown now; ids with no card
    // (undone since) are skipped.
    bool revealClips(const std::vector<int>& ids) {
        clampScroll();   // lays the cards out as they are now
        if (!libraryShowing()) { revealLater.insert(revealLater.end(), ids.begin(), ids.end()); return false; }
        int top = INT_MAX, bottom = INT_MIN;
        for (const CardLayout& cl : cards)
            if (contains(ids, cl.clipId)) {
                top = std::min(top, (int)cl.card.top);
                bottom = std::max(bottom, (int)cl.card.bottom);
            }
        if (top > bottom) return false;
        const int visH = rcLibrary.bottom - rcLibrary.top;
        const int toContent = cardsScroll - rcLibrary.top;   // the scroll they were laid out at
        libScroll = layout::scrollToReveal(libScroll, visH, top + toContent, bottom + toContent,
                                           layout::cardMetrics(sc).pad, std::max(0, libContentH - visH));
        clampScroll();
        flashIds = ids;
        flashUntil = GetTickCount() + 2500;
        refresh();
        return true;
    }
    // Show what revealClips put off, now the library is back: the editor closed, or the
    // window restored. A toast that promised it goes, the outline saying it instead.
    void revealPending() {
        if (revealLater.empty() || !libraryShowing()) return;
        const std::vector<int> ids = std::move(revealLater);
        revealLater.clear();
        if (revealClips(ids) && toastPromisesReveal) toastText.clear();
    }

    // Crop only trims the clip in the project (undoable). The file on disk is never
    // touched -- to keep a cropped copy as a file, export it.
    void cropSelection() {
        if (!hasSel()) return;
        const Clip* c = doc.project().findClip(selClipId);
        if (!c) return;
        const int id = c->id; const std::wstring nm = c->name;
        if (previewClipId == id) stopAll();
        if (doc.setClipSegments(id, segs::slice(c->segments, selStart, selEnd), L"Crop '" + nm + L"'")) {
            selStart = 0; selEnd = 0; selClipId = -1;
            afterEdit();
        }
    }
    // Cut the selection out of the clip and close the gap.
    void deleteSelection(int clipId) {
        if (!selectionCovers(clipId)) return;
        const Clip* c = doc.project().findClip(clipId);
        if (!c) return;
        if (selStart <= 0 && selEnd >= c->frames()) {
            MessageBoxW(hwnd, L"That is the whole clip — to get rid of it, delete the clip.",
                        L"Delete selection", MB_ICONINFORMATION);
            return;
        }
        const std::wstring nm = c->name;
        if (previewClipId == clipId) stopAll();
        if (doc.setClipSegments(clipId, segs::cut(c->segments, selStart, selEnd), L"Delete selection from '" + nm + L"'")) {
            selStart = selEnd = 0; selClipId = -1;   // what follows the cut has moved
            afterEdit();
        }
    }
    // The selection's sound: whether it has any to mute (a still, or a video without a
    // sound track, has none), and whether all of it is muted already -- judged only where
    // there is sound: a still beside it has none to mute, and stays unmuted.
    struct SelSound { bool any = false, allMuted = false; };
    SelSound selectionSound(int clipId) const {
        SelSound r;
        if (!selectionCovers(clipId)) return r;
        const Clip* c = doc.project().findClip(clipId);
        if (!c) return r;
        bool unmuted = false;
        for (const Segment& s : segs::slice(c->segments, selStart, selEnd))
            if (const Source* so = sourceOf(s.sourceId); so && so->hasAudio) { r.any = true; unmuted = unmuted || !s.muted; }
        r.allMuted = r.any && !unmuted;
        return r;
    }
    // Silence the selection's sound, or bring it back, keeping its length and its
    // pictures: what to do with a cough, a bump, a word that mustn't be heard.
    void muteSelection(int clipId, bool mute) {
        if (!selectionCovers(clipId)) return;
        const Clip* c = doc.project().findClip(clipId);
        if (!c) return;
        const std::wstring nm = c->name;
        if (doc.setClipSegments(clipId, segs::setMuted(c->segments, selStart, selEnd, mute),
                                (mute ? L"Mute sound in selection of '" : L"Unmute sound in selection of '") + nm + L"'"))
            afterEdit();
    }
    // After an edit of a clip's segments: what plays has changed.
    void afterEdit() {
        armedPreview.reset(); armedPreviewClipId = -1; previewSeekPending = true;
        validateSelection();
        viewerJumped = true;
        clampScroll(); refresh();
    }

    void renameClip(int id) {
        const Clip* c = doc.project().findClip(id);
        if (!c) return;
        std::wstring name = c->name;
        if (dlg::promptText(hwnd, L"Rename clip", L"Clip name:", name)) { doc.renameClip(id, name); refresh(); }
    }

    // A still picture lasts as long as its clip says: type that in.
    bool isStillClip(const Clip& c) const {
        if (c.segments.size() != 1) return false;
        const Source* so = sourceOf(c.segments[0].sourceId);
        return so && so->still;
    }
    void editStillLength(int clipId) {
        std::wstring shown;
        {
            const Clip* c = doc.project().findClip(clipId);
            if (!c || !isStillClip(*c)) return;
            wchar_t b[32]; swprintf(b, 32, L"%.2f", c->durationSec()); shown = b;
        }
        std::wstring s = shown;
        if (!dlg::promptText(hwnd, L"Picture length", L"Seconds the picture shows for:", s) || s == shown) return;
        wchar_t* end = nullptr;
        const double secs = wcstod(s.c_str(), &end);
        if (end == s.c_str() || !(secs > 0.0) || secs > 24 * 3600.0) {
            MessageBoxW(hwnd, L"Enter a length in seconds, e.g. 4.5", L"Picture length", MB_ICONINFORMATION);
            return;
        }
        const Clip* c = doc.project().findClip(clipId);
        if (!c) return;
        Segment seg = c->segments[0];
        seg.length = std::max<int64_t>(1, snapTimeline((int64_t)(secs * kRate + 0.5)));
        const std::wstring nm = c->name;
        if (previewClipId == clipId) stopAll();
        if (doc.setClipSegments(clipId, { seg }, L"Set the length of '" + nm + L"' to " + s + L" s")) afterEdit();
    }

    // The sources a clip uses that can't be read.
    std::vector<int> missingSources(const Clip& c) const {
        std::vector<int> out;
        for (const Segment& s : c.segments) {
            const SourceMedia* m = mediaOf(s.sourceId);
            if (m && m->state == SourceMedia::State::Failed &&
                std::find(out.begin(), out.end(), s.sourceId) == out.end())
                out.push_back(s.sourceId);
        }
        return out;
    }
    // Find a file that has moved: pick it, and every clip using it uses the new one.
    void locateSources(int clipId) {
        std::vector<int> ids;
        {
            const Clip* c = doc.project().findClip(clipId);
            if (!c) return;
            ids = missingSources(*c);
        }
        for (int id : ids) {
            std::wstring was;
            if (const Source* so = doc.findSource(id)) was = so->path;
            else continue;
            MessageBoxW(hwnd, (L"Where is “" + std::wstring(PathFindFileNameW(was.c_str())) +
                               L"” now?\n\nIt was at:\n" + was).c_str(), L"Locate media", MB_ICONINFORMATION);
            const std::vector<std::wstring> picked = dlg::openMediaFiles(hwnd);
            if (picked.empty()) break;   // the ones already found still take effect
            const media::Info in = media::probe(picked[0]);
            if (!in.ok) {
                MessageBoxW(hwnd, (picked[0] + L":\n" + in.error).c_str(), L"Locate media", MB_ICONWARNING);
                continue;
            }
            // Found again by id: the dialogs above ran this window's messages, and the
            // sources may have changed under them.
            const Source* so = doc.findSource(id);
            if (!so) continue;
            Source s = *so;
            s.path = picked[0];
            s.hasVideo = in.hasVideo; s.hasAudio = in.hasAudio; s.still = in.still;
            s.width = in.width; s.height = in.height; s.fpsNum = in.fpsNum; s.fpsDen = in.fpsDen;
            if (!in.still) s.frames = tb::fromHns(in.durationHns);
            fileStamp(s.path, s.fileTime, s.fileSize);
            doc.relinkSource(id, s);
            if (const Source* now = doc.findSource(id)) store.request(*now, true);
            player.reload(id);   // even at the path it had: a file put back
        }
        stopAll();
        viewerJumped = true;
        refresh();
    }
    // --------------------------------------------------------- project I/O
    void setTitle() {
        std::wstring t = L"Video Clip Editor";
        if (!projectPath.empty()) t += std::wstring(L" \u2014 ") + PathFindFileNameW(projectPath.c_str());
        if (projectModified()) t += L" *";
        SetWindowTextW(hwnd, t.c_str());
    }
    // Start over with an empty project. There is no separate "close project"
    // because this app has no documentless state -- the library and timeline are
    // the window, and closing a project can only ever mean being left in front of
    // an empty one, which is exactly what this does.
    void newProject() {
        if (!confirmDiscardChanges()) return;
        doc.init();
        setProjectPath(L"");
        resetForAnotherProject();
        setTitle(); clampScroll(); refresh();
    }
    // Everything in App that points into the project just replaced, put back for the
    // new one; shared by New and Open so the two can't drift apart. Each of these
    // refers to the old project, so it has to go with it or it names something that
    // no longer exists -- or, for a clip id, something else, since ids start at 1 in
    // every project (the clip editor, left open, would show whichever new clip had
    // the old one's id). Session *preferences* (effect options, ripple mode)
    // deliberately survive: they are about how the user works, not about this project.
    void resetForAnotherProject() {
        stopAll();
        revealLater.clear();   // before closing the editor, which would show them
        closeClipEditor();
        flashIds.clear();
        toastAvoid.clear();
        // A volume drag still under way was on the old project. Cancelling it would put
        // its starting volume back -- into the new one, whose clip or track of the same
        // id is another, and whose mix volume is its own -- so it is just let go.
        if (isVolumeDrag(mode)) {
            mode = Mode::None;
            if (GetCapture() == hwnd) ReleaseCapture();
        }
        cancelDrag();
        previewClipId = -1; previewIsSel = false; previewSeekPending = false;
        previewCursor = previewBegin = previewEnd = 0;
        timelinePlaying = false; playheadFrame = 0;
        selClipId = -1; selStart = selEnd = 0;
        selSaveClipId = -1; selSaveStart = selSaveEnd = 0;
        hotSelClip = -1; hotSelBtn = 0;
        libScroll = tlScrollX = tlScrollY = 0;
        followPlayhead = true;
        scrubClipId = -1;
        // What was read of the old project's files, and the pictures made from them,
        // are keyed by its source ids -- which start at 1 in every project.
        store.clear();
        player.forgetAll();
        timelinePic.reset(); clipPic.reset(); shownPic.reset();
        timelinePicFp = clipPicFp = 0; clipPicId = -1;
        viewerJumped = true;
        resetSelHistory();
    }
    // `dir` if it exists, else the nearest folder above it that does -- but asked
    // with a time limit, since this runs on the way to a dialog and a folder on a
    // share whose server is gone answers only when the network gives up. Empty if
    // none, or no answer in time: the dialog then starts wherever Windows would.
    static std::wstring startFolder(const std::wstring& dir) {
        return folders::nearestExistingWithin(dir, 1500);
    }
    // The folder of the last project opened or saved -- by this copy or another, in
    // this session or an earlier one (setProjectPath keeps it). Empty if none is known.
    static std::wstring lastProjectFolder() {
        return startFolder(folders::remembered(kRegKey, kLastProjectFolder));
    }
    void openProjectFile() {
        if (!confirmDiscardChanges()) return;
        // Where the last project was: projects are kept together, and the dialog's
        // own default -- the exe's folder -- is nowhere anyone keeps them.
        std::wstring path = dlg::openProject(hwnd, lastProjectFolder());
        if (path.empty()) return;
        openProjectPath(path);
    }
    // Load `path` as the project. The caller has already dealt with unsaved changes.
    bool openProjectPath(const std::wstring& path) {
        std::wstring why;
        if (!doc.loadProject(path, &why)) {
            const bool exists = GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
            MessageBoxW(hwnd, (exists ? L"Could not open project:\n" + path + L"\n\n" + why
                                      : L"There is no project at:\n" + path).c_str(), L"Open", MB_ICONWARNING);
            return false;
        }
        resetForAnotherProject();
        setProjectPath(path);
        restoreViewState();   // selection + playhead saved with the project
        requestMedia();
        setTitle(); clampScroll(); refresh();
        return true;
    }

    // Whether a launch request can replace the project now. Not while a dialog, a
    // message box or a menu is open (wndProcDepth): whoever opened it holds clip ids
    // and state from the project in the window, and replacing the project under it
    // would aim its result at another project's clips -- ids start at 1 in every
    // project. Not during a drag either: every drag holds the mouse capture and state
    // about what is under the pointer, and the "Save changes?" box would take the
    // capture from it. And not once the window is gone: what is still queued then goes
    // to a fresh copy (runApp).
    bool readyForLaunch() const { return IsWindow(hwnd) && wndProcDepth == 0 && GetCapture() != hwnd; }
    // Open the requests in launchQueue, in the order they came, while readyForLaunch.
    // The main message loop calls this after every message (runApp), so a request
    // that has to wait is opened as soon as whatever held it up is over; one that
    // arrives while these ask something is opened after the ones before it.
    void openLaunchRequests() {
        while (!launchQueue.empty() && readyForLaunch()) {
            // Taken, not read: a request is handled once, so a stray repeat of the
            // message can't reopen anything over later work.
            const std::vector<std::wstring> files = std::move(launchQueue.front());
            launchQueue.pop_front();
            openLaunchRequest(files);
        }
    }
    // Open what one command line asked for: projects (double-clicking a .vcep file,
    // "Open with", dropping it on the exe) and media files to add as clips -- to the
    // project just opened, if one was. `files` are absolute paths (launchFiles). It may
    // come from another copy of the app at any time (see handToRunningCopy), so it asks
    // about unsaved changes like any other open.
    void openLaunchRequest(const std::vector<std::wstring>& files) {
        const launch::Request req = launch::parse(files, launch::looksLikeProject);
        // What happened to the projects, said once the media has been added too: one
        // toast for both, the media's line under it, rather than one replacing the other.
        std::wstring projectNote;
        if (!req.projects.empty()) {
            const std::wstring& first = req.projects[0];
            if (!projectPath.empty() &&
                launch::sameFile(first, launch::fileIdentity(first), projectPath, projectIdentity)) {
                // Double-clicking the project that is already open: this window coming
                // forward is the answer, not a reload over the work in it. Reached by
                // another name -- renamed or moved since it was opened, a hard link, the
                // UNC path of a mapped drive -- it is saved under that name from now on:
                // the old one may no longer exist, and Save would make it again beside
                // the file the user moved, two copies drifting apart.
                if (CompareStringOrdinal(first.c_str(), (int)first.size(), projectPath.c_str(),
                                         (int)projectPath.size(), TRUE) != CSTR_EQUAL) {
                    setProjectPath(first);
                    setTitle();
                }
                projectNote = L"'" + std::wstring(PathFindFileNameW(first.c_str())) + L"' is already open";
            } else {
                if (!confirmDiscardChanges()) return;   // kept what they have: nothing else either
                // Tried in turn, so a missing first project doesn't leave the app empty.
                size_t opened = req.projects.size();
                for (size_t i = 0; i < req.projects.size() && opened == req.projects.size(); ++i)
                    if (openProjectPath(req.projects[i])) opened = i;
                const size_t notTried = opened < req.projects.size() ? req.projects.size() - 1 - opened : 0;
                if (notTried > 0)
                    projectNote = L"Only one project can be open at a time \u2014 "
                                  + std::to_wstring(notTried) + (notTried == 1 ? L" other wasn't" : L" others weren't")
                                  + L" opened";
            }
        }
        const std::wstring added = req.media.empty() ? std::wstring() : addMediaPaths(req.media, projectNote.empty());
        if (!projectNote.empty()) {
            toast(projectNote, added);
            toastAvoid = flashIds;   // the media's cards, if they were shown
        }
    }

    // File menu: make double-clicking a .vcep project open it with this copy of the
    // app, or stop doing so. Per user (HKEY_CURRENT_USER), no admin rights, and only
    // on request -- it changes how Windows behaves outside the app. The tick is what a
    // double-click actually does, which is not always what this app registered:
    // Windows puts a choice made with "Always use this app" first, and no program can
    // set that choice for the user, so when it stands in the way the message says how
    // to change it rather than claiming success.
    void toggleProjectAssociation() {
        const wchar_t* title = L"Open projects with this app";
        const std::wstring overridden =
            L"This app is set up to open .vcep projects, but Windows has been told to open "
            L"them with something else (\u201CAlways use this app\u201D), and that comes first."
            L"\n\nTo switch: right-click a .vcep file \u25B8 Open with \u25B8 Choose another app "
            L"\u25B8 Video Clip Editor, and tick \u201CAlways\u201D.";
        const bool wasHere = assoc::projectsOpenHere(exe);
        bool unregister = wasHere;
        if (!wasHere && assoc::projectsOpenWith(assoc::kClassesRoot, exe)) {
            // Registered, but that choice comes first, so the item shows unticked.
            // Registering again would change nothing; this is the way to take the
            // registration back out (before deleting the app, say).
            if (MessageBoxW(hwnd, (overridden + L"\n\nRemove this app's registration instead?").c_str(),
                            title, MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) != IDYES)
                return;
            unregister = true;
        }
        const bool ok = unregister ? assoc::unregisterProjects(assoc::kClassesRoot)
                                   : assoc::registerProjects(assoc::kClassesRoot, exe);
        SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
        const bool here = assoc::projectsOpenHere(exe);
        setAssocCheck(here);
        if (!ok)
            MessageBoxW(hwnd, L"Windows didn't accept the change to how .vcep files open.", title,
                        MB_ICONWARNING);
        else if (!unregister && !here)
            MessageBoxW(hwnd, overridden.c_str(), title, MB_ICONINFORMATION);
        else if (unregister && here)
            MessageBoxW(hwnd,
                L"Removed this app's registration, but Windows still opens .vcep projects here "
                L"because it was chosen with \u201CAlways use this app\u201D. Change that in "
                L"Settings \u25B8 Apps \u25B8 Default apps.", title, MB_ICONINFORMATION);
        else if (unregister && !wasHere)
            toast(L"Removed this app's registration for .vcep projects");
        else
            toast(here ? L"Double-clicking a .vcep project now opens it here"
                       : L"Double-clicking a .vcep project no longer opens it here");
    }
    // The tick shows whether a double-click opens projects here. That can change
    // outside this window (another copy of the app, Windows' own settings), so it is
    // read each time the File menu opens (WM_INITMENUPOPUP), not when the menu is built.
    void setAssocCheck(bool here) {
        CheckMenuItem(fileMenu, IDC_ASSOC, MF_BYCOMMAND | (here ? MF_CHECKED : MF_UNCHECKED));
    }
    // The waveform selection and playhead ride along in the .vcep file; they are
    // UI state, so they live in App and are pushed into Document whenever the
    // saved state matters (never through the undo tree). Always ask through
    // projectModified() rather than doc.isModified() directly, so the live
    // selection is in Document before the comparison happens.
    bool projectModified() { storeViewState(); return doc.isModified(); }
    void storeViewState() {
        ViewState& v = doc.view();
        v.selClipId = hasSel() ? selClipId : -1;
        v.selStart = hasSel() ? selStart : 0;
        v.selEnd = hasSel() ? selEnd : 0;
        v.playheadFrame = playheadFrame;
    }
    void restoreViewState() {
        const ViewState& v = doc.view();   // loadProject already validated it
        selClipId = v.selClipId;
        selStart = v.selStart;
        selEnd = v.selEnd;
        playheadFrame = v.playheadFrame;
    }
    bool saveProjectAs() {
        // Offered under its own name, without the extension the dialog adds back.
        std::wstring suggested = L"Untitled";
        if (!projectPath.empty()) {
            suggested = PathFindFileNameW(projectPath.c_str());
            const size_t dot = suggested.find_last_of(L'.');
            if (dot != std::wstring::npos && dot > 0 && _wcsicmp(suggested.c_str() + dot, L".vcep") == 0)
                suggested.resize(dot);
        }
        // Beside itself when it has been saved before; else where the last project
        // was loaded from, since that is where projects are kept.
        const std::wstring start = projectPath.empty()
            ? lastProjectFolder() : startFolder(folders::parentOf(projectPath));
        std::wstring path = dlg::saveProject(hwnd, suggested, start);
        if (path.empty()) return false;
        storeViewState();
        if (!saveDocument(path)) { MessageBoxW(hwnd, L"Could not save project.", L"Save", MB_ICONWARNING); return false; }
        setProjectPath(path); setTitle(); return true;
    }
    bool saveProjectFile() {
        if (projectPath.empty()) return saveProjectAs();
        storeViewState();
        if (!saveDocument(projectPath)) {
            MessageBoxW(hwnd, L"Could not save project.", L"Save", MB_ICONWARNING);
            return false;
        }
        setProjectPath(projectPath);   // the file has changed
        setTitle();
       
        return true;
    }
    // The file this project is opened from and saved to, and what it is like now
    // (projectIdentity). Called whenever either changes: opened, saved, a new project.
    void setProjectPath(const std::wstring& path) {
        const bool another = CompareStringOrdinal(path.c_str(), (int)path.size(), projectPath.c_str(),
                                                  (int)projectPath.size(), TRUE) != CSTR_EQUAL;
        projectPath = path;
        projectIdentity = path.empty() ? launch::FileIdentity{} : launch::fileIdentity(path);
        // Windows' recent documents: Explorer's Recent files and, while .vcep files are
        // registered to this app (File menu), the Recent list on its taskbar button --
        // clicked, it starts a copy that hands the project to the one running. Windows
        // leaves it out when the user has turned recent items off. When the path
        // changes, not on every save: each call writes a shortcut, on the UI thread.
        if (!path.empty() && another) SHAddToRecentDocs(SHARD_PATHW, path.c_str());
        // Where Open Project starts next time, in any copy, this session or a later
        // one: the folder of the last project opened or saved, however it was opened
        // (Open Project, a double-click, the taskbar's recent list, a hand-off --
        // including the open project's own file reached under a new name).
        if (!path.empty()) folders::remember(kRegKey, kLastProjectFolder, folders::parentOf(path));
    }
    void toggleSaveHistory() {
        saveHistory = !saveHistory;
        CheckMenuItem(GetMenu(hwnd), IDC_SAVEHISTORY,
                      MF_BYCOMMAND | (saveHistory ? MF_CHECKED : MF_UNCHECKED));
        toast(saveHistory
              ? L"Projects will store their edit history \u2014 reopening one keeps every step"
              : L"Projects will be saved without their edit history \u2014 reopening one "
                L"starts from one step");
    }
    // Guard against losing unsaved work before an action that discards the current
    // project (exit, open another project). Returns true if the caller may proceed
    // (saved, or the user chose to discard); false to cancel the action.
    bool confirmDiscardChanges() {
        if (!projectModified()) return true;
        std::wstring name = projectPath.empty() ? L"this project"
                          : std::wstring(L"\u201C") + PathFindFileNameW(projectPath.c_str()) + L"\u201D";
        int r = MessageBoxW(hwnd,
            (L"Save changes to " + name + L" before closing?").c_str(),
            L"Video Clip Editor",
            MB_YESNOCANCEL | MB_ICONWARNING);
        if (r == IDCANCEL) return false;
        if (r == IDNO) return true;      // discard
        return saveProjectFile();         // IDYES: proceed only if the save succeeds
    }

    // --------------------------------------------------------- export
    // Where an export's save dialog starts: beside the clip's file, else beside the
    // project, else the user's Videos folder.
    std::wstring defaultExportDir(const Clip* c) const {
        std::wstring d;
        if (c && !c->segments.empty())
            if (const Source* so = sourceOf(c->segments[0].sourceId)) d = folders::parentOf(so->path);
        if (d.empty()) d = folders::parentOf(projectPath);
        if (d.empty()) {
            wchar_t buf[MAX_PATH]{};
            if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_MYVIDEO, nullptr, SHGFP_TYPE_CURRENT, buf))) d = buf;
        }
        return d;
    }
    std::wstring projectName() const { return projectPath.empty() ? L"Untitled" : stemOf(projectPath); }
    std::map<int, std::wstring> sourcePaths() const {
        std::map<int, std::wstring> m;
        for (const Source& s : doc.sources()) m[s.id] = s.path;
        return m;
    }

    // An export asked to write over a file this project uses -- the default name of a
    // clip's export is its file's, in its folder -- is refused, saying why: it would
    // replace the footage the clips are cut from. True if refused (the caller asks again).
    // The export's scratch file (folders::scratchBeside), which it overwrites first, is
    // held to the same. A source is the file by path, or by identity -- a short name, a
    // link, another name for the same share -- asked with a time limit, so a share that
    // has gone away doesn't hang the window (path alone is compared for what isn't
    // answered in time).
    bool refuseProjectFile(const std::wstring& path, const std::wstring& title) {
        const std::vector<Source>& sources = doc.sources();
        std::vector<std::wstring> asked = { path, mfio::exportScratch(path) };
        // The sources' identities matter only if the export would overwrite a file that
        // is there: asked only then (no wait on a dead share for a new file's name).
        std::vector<launch::FileIdentity> ids = folders::fileIdentitiesWithin(asked, 3000);
        if (ids[0].known || ids[1].known) {
            for (const Source& s : sources) asked.push_back(s.path);
            const std::vector<launch::FileIdentity> theirs =
                folders::fileIdentitiesWithin(std::vector<std::wstring>(asked.begin() + 2, asked.end()), 3000);
            ids.insert(ids.end(), theirs.begin(), theirs.end());
        } else {
            for (const Source& s : sources) asked.push_back(s.path);
            ids.resize(asked.size());   // unknown: compared by path alone
        }
        for (size_t i = 0; i < sources.size(); ++i) {
            const Source& s = sources[i];
            const launch::FileIdentity& si = ids[2 + i];
            for (size_t k = 0; k < 2; ++k) {
                const bool same = folders::samePath(asked[k], s.path) ||
                                  (ids[k].known && si.known && launch::sameFile(asked[k], ids[k], s.path, si));
                if (!same) continue;
                MessageBoxW(hwnd, (L"“" + std::wstring(PathFindFileNameW(asked[k].c_str())) +
                                   (k == 0 ? L"”" : L"”, which the export writes first,") +
                                   L" is a file this project uses: writing over it would replace what its "
                                   L"clips are cut from.\n\nChoose another name.").c_str(),
                            title.c_str(), MB_ICONWARNING);
                return true;
            }
        }
        return false;
    }
    // A name for an export's file in `dir`, from `base`, that no file there has yet
    // with extension `ext` -- "name (2)" and on -- so the default neither replaces an
    // earlier export nor, beside a clip's file, the file itself. With no folder (a
    // project never saved: the dialog opens where it last was, which isn't known
    // here), `base` itself, and the dialog's own overwrite prompt guards it.
    static std::wstring freshName(const std::wstring& dir, const std::wstring& base, const wchar_t* ext) {
        return dir.empty() ? base : stemOf(mfio::uniqueFilePath(dir, base, ext));
    }
    // A path's file name without its extension.
    static std::wstring stemOf(const std::wstring& path) {
        std::wstring n = PathFindFileNameW(path.c_str());
        const size_t dot = n.find_last_of(L'.');
        return dot != std::wstring::npos && dot > 0 ? n.substr(0, dot) : n;
    }

    // What of which files an export uses: the sources whose pictures it shows (the
    // spans' -- not a hidden track's, nor pictures a track in front covers), and those
    // whose sound it plays (not a muted one's; none if it writes no sound).
    struct ExportUses { std::vector<int> pictures, sound; };
    ExportUses usesOf(const std::vector<plan::VideoSpan>& video, const std::vector<plan::AudioSpan>& audio,
                      bool withSound) const {
        return { sourcesOf(video, {}), withSound ? sourcesOf({}, audio) : std::vector<int>() };
    }
    // Wait, with a window that says so, until the sound of the files whose sound the
    // export plays (`uses.sound`) has been read: it takes the sound from what has been
    // read. False if the user gave up waiting.
    bool waitForSound(const ExportUses& uses) {
        auto pending = [&] {
            int n = 0;
            for (int id : uses.sound) {
                const SourceMedia* m = mediaOf(id);
                if (!m || !m->audioDone) ++n;
            }
            return n;
        };
        if (pending() == 0) return true;
        bool gaveUp = false;
        const int total = std::max(1, pending());
        dlg::progress(hwnd, L"Export", L"Reading the media files first…",
                      [&] { store.drain(); return 1.0 - (double)pending() / total; },
                      [&] { return gaveUp || pending() == 0; },
                      [&] { gaveUp = true; });
        return !gaveUp;
    }
    // The pictures `job` shows, each opened as the export will open it
    // (vexport::unreadablePictures) on a thread of its own, with a window that says so:
    // `bad` gets source id -> why, for each that can't be decoded. Exactly what the
    // export would come out black for, said before it is written. False if given up.
    bool checkPictures(const vexport::Job& job, std::map<int, std::wstring>& bad) {
        std::atomic<bool> cancel{ false }, done{ false };
        std::atomic<double> progress{ 0.0 };
        std::thread worker([&] {
            const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            bad = vexport::unreadablePictures(job, &cancel, &progress);
            if (SUCCEEDED(co)) CoUninitialize();
            done = true;
        });
        dlg::progress(hwnd, L"Export", L"Opening the files the export shows…",
                      [&] { return progress.load(); }, [&] { return done.load(); }, [&] { cancel = true; });
        worker.join();
        return !cancel.load();
    }
    // Before an export: name the files whose part it uses can't be read -- pictures in
    // `badPictures` (checkPictures), sound that has none read though the file has sound --
    // and ask whether to export anyway, with black or silence where they would be. Not
    // asking would write a file that looks fine and isn't. Only the parts used count: a
    // video whose pictures can't be decoded is no reason to refuse its sound. `named`
    // gets the sources whose pictures were named. True to go ahead.
    bool confirmUnreadable(const ExportUses& uses, const std::map<int, std::wstring>& badPictures,
                           const std::wstring& title, std::set<int>& named) {
        std::wstring list;
        std::vector<int> ids = uses.pictures;
        for (int id : uses.sound) if (std::find(ids.begin(), ids.end(), id) == ids.end()) ids.push_back(id);
        for (int id : ids) {
            const SourceMedia* m = mediaOf(id);
            const Source* so = sourceOf(id);
            if (!so) continue;
            const std::wstring name = PathFindFileNameW(so->path.c_str());
            auto bp = badPictures.find(id);
            const bool picturesBad = bp != badPictures.end();
            // It has sound, and none was read.
            const bool soundBad = std::find(uses.sound.begin(), uses.sound.end(), id) != uses.sound.end() &&
                                  m && so->hasAudio && m->audioDone && !m->audio;
            // Sound none was read of and none said why: the file has lost its sound track
            // since it was added (replaced by another without one).
            const std::wstring soundWhy = !m || m->soundError.empty() ? std::wstring(L"it has no sound any more")
                                                                      : m->soundError;
            if (picturesBad) named.insert(id);
            if (picturesBad && soundBad && soundWhy == bp->second)   // one cause: the file can't be read at all
                list += L"• " + name + L": " + bp->second + L"\n";
            else {
                if (picturesBad) list += L"• " + name + L" (its pictures): " + bp->second + L"\n";
                if (soundBad) list += L"• " + name + L" (its sound): " + soundWhy + L"\n";
            }
        }
        if (list.empty()) return true;
        return MessageBoxW(hwnd, (L"Some of what this export uses can't be read:\n\n" + list +
                                  L"\nExport anyway? It comes out black, or silent, where they would be.").c_str(),
                           title.c_str(), MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) == IDYES;
    }
    // What a video export makes sure of before writing: the sound it plays read, the
    // pictures it shows opened, and what can't be asked about. `named` gets the sources
    // whose pictures were named (and gone ahead with). True to go ahead.
    bool readyToExport(const vexport::Job& job, const ExportUses& uses, const std::wstring& title,
                       std::set<int>& named) {
        if (!waitForSound(uses)) return false;
        std::map<int, std::wstring> bad;
        if (!job.video.empty() && !checkPictures(job, bad)) return false;
        return confirmUnreadable(uses, bad, title, named);
    }

    // Write `job` in the background, with a window showing how far it has got, then
    // say how it went. `clipId` is the clip exported, or -1 for the timeline (for what
    // clipping says); `named`, the sources whose pictures the user was told couldn't be
    // decoded before it (readyToExport).
    void runExport(vexport::Job job, const std::wstring& title, int clipId, const std::set<int>& named) {
        stopAll();
        const std::wstring path = job.path;
        exporter.start(std::move(job));
        dlg::progress(hwnd, title, L"Writing " + std::wstring(PathFindFileNameW(path.c_str())) + L"…",
                      [&] { return exporter.progress(); },
                      [&] { return !exporter.running(); },
                      [&] { exporter.cancel(); });
        exporter.join();
        if (exporter.ok()) {
            exported(path, exporter.report().keptAs, title);
            warnUndecoded(exporter.report().unreadable, named, title);
            warnClipping(exporter.report().peak, clipId, title);
        } else if (!exporter.cancelled()) {
            MessageBoxW(hwnd, (L"The video couldn't be exported:\n" + exporter.error()).c_str(), title.c_str(),
                        MB_ICONWARNING);
        }
    }
    // Say where an export to `path` went: there, or -- that file being open in another
    // program -- beside it as `keptAs` (mfio::finishExport), which wants saying out loud.
    void exported(const std::wstring& path, const std::wstring& keptAs, const std::wstring& title) {
        const std::wstring& at = keptAs.empty() ? path : keptAs;
        wchar_t shown[80] = {};
        if (!PathCompactPathExW(shown, at.c_str(), 72, 0)) { wcsncpy(shown, at.c_str(), 79); shown[79] = 0; }
        toast(std::wstring(L"Exported → ") + shown);
        if (!keptAs.empty())
            MessageBoxW(hwnd, (L"“" + std::wstring(PathFindFileNameW(path.c_str())) +
                               L"” couldn't be replaced (is it open in another program?), so the export is "
                               L"beside it, as “" + std::wstring(PathFindFileNameW(keptAs.c_str())) + L"”.").c_str(),
                        title.c_str(), MB_ICONINFORMATION);
    }
    // Sources whose pictures the export couldn't decode (`ids`, from its report) that
    // the user wasn't told of before it (`named`) -- a file moved or unplugged meanwhile,
    // say -- named after it: the file is black there.
    void warnUndecoded(const std::vector<int>& ids, const std::set<int>& named, const std::wstring& title) {
        std::wstring list;
        for (int id : ids) {
            if (named.count(id)) continue;
            if (const Source* so = sourceOf(id)) list += L"• " + std::wstring(PathFindFileNameW(so->path.c_str())) + L"\n";
        }
        if (!list.empty())
            MessageBoxW(hwnd, (L"These files' pictures couldn't be decoded, so the exported file is black where "
                               L"they would be:\n\n" + list).c_str(), title.c_str(), MB_ICONWARNING);
    }
    // An export whose sound went past full scale was clipped there in the file, and
    // nothing else says so: say by how much, and which volume brings it back under --
    // the mix volume for the timeline (it scales everything at once), the clip's for a
    // clip, where that is what took it over. `peak` is the sound's loudest sample
    // before the clamp (TimelineSource::peak); `clipId` -1 for the timeline.
    void warnClipping(float peak, int clipId, const std::wstring& title) {
        if (!(peak > 1.0f)) return;
        const std::wstring over = vol::decibels(peak) + L" past full scale";
        std::wstring msg;
        if (clipId < 0) {
            const float mg = doc.project().mixGain;
            msg = L"The mix peaks " + over + L", so those peaks are clipped in the exported file.";
            // Rounded down, so the volume named does fit.
            const float fits = std::floor(mg / peak * 100.0f) / 100.0f;
            if (fits > 0.0f)
                msg += L"\n\nTurn the mix volume down to " + gainLabel(fits) + L" or less (it is at " +
                       gainLabel(mg) + L") and export again for a clean copy.";
        } else {
            const Clip* c = doc.project().findClip(clipId);
            const float g = c ? c->gain : 1.0f;
            const bool volumeDidIt = g > 1.0f && peak / g <= 1.0f;   // at 100% it would have fitted
            msg = L"‘" + (c ? c->name : std::wstring(L"The clip")) + L"’ " +
                  (volumeDidIt ? L"is at " + gainLabel(g) + L" volume, which takes its peaks " : std::wstring(L"peaks ")) +
                  over + L", so they are clipped in the exported file.";
            if (volumeDidIt) msg += L"\n\nTurn the clip's volume down and export again for a clean copy.";
        }
        MessageBoxW(hwnd, msg.c_str(), title.c_str(), MB_ICONWARNING);
    }

    // The export dialog's defaults: the project's picture -- made a size the encoder
    // takes (vexport::fitEncoder) -- and a standard bit rate.
    vexport::Options exportDefaults(const VideoFormat& f) const {
        vexport::Options o;
        if (f.set()) { o.width = f.width; o.height = f.height; o.fpsNum = f.fpsNum; o.fpsDen = f.fpsDen; }
        vexport::fitEncoder(o.width, o.height);
        o.videoKbps = vexport::suggestedKbps(o.width, o.height, o.fpsNum, o.fpsDen, 1);
        return o;
    }
    // Every source a list of video and audio spans uses.
    static std::vector<int> sourcesOf(const std::vector<plan::VideoSpan>& v, const std::vector<plan::AudioSpan>& a) {
        std::vector<int> ids;
        auto add = [&](int id) { if (std::find(ids.begin(), ids.end(), id) == ids.end()) ids.push_back(id); };
        for (const auto& s : v) add(s.sourceId);
        for (const auto& s : a) add(s.sourceId);
        return ids;
    }

    // The export dialog, asked again for as long as the file chosen is one the project
    // uses. False if cancelled.
    bool askVideoExport(dlg::VideoExportContext& ctx) {
        for (;;) {
            if (!dlg::videoExport(hwnd, ctx)) return false;
            if (!refuseProjectFile(ctx.path, ctx.title)) return true;
            ctx.startDir = folders::parentOf(ctx.path);
            ctx.suggestedName = freshName(ctx.startDir, stemOf(ctx.path), L".mp4");
        }
    }
    // File > Export Video: the whole timeline, as Play All shows and plays it.
    void exportTimeline() {
        const int64_t len = doc.project().timelineLengthFrames();
        if (len <= 0) {
            MessageBoxW(hwnd, L"Nothing to export — place some clips on the timeline first.",
                        L"Export video", MB_ICONINFORMATION);
            return;
        }
        dlg::VideoExportContext ctx;
        ctx.title = L"Export video";
        ctx.scopeLabel = L"the timeline (" + fmtTime((double)len / kRate) + L")";
        ctx.startDir = folders::parentOf(projectPath);
        ctx.suggestedName = freshName(ctx.startDir, projectName(), L".mp4");
        ctx.project = doc.effectiveFormat();
        ctx.opts = exportDefaults(ctx.project);
        if (!askVideoExport(ctx)) return;
        vexport::Job job;
        job.opts = ctx.opts;
        job.path = ctx.path;
        job.video = plan::timelineVideo(doc.project(), doc.lookup());
        const std::vector<plan::AudioSpan> audio = plan::timelineAudio(doc.project(), doc.lookup());
        job.paths = sourcePaths();
        job.length = len;
        std::set<int> named;
        if (!readyToExport(job, usesOf(job.video, audio, job.opts.audio), L"Export video", named)) return;
        job.audio = segmentsFor(audio);   // the sound as read, now that it all has been
        runExport(std::move(job), L"Export video", -1, named);
    }
    // A clip, or its selection, as a video file of its own, at the clip's volume.
    void exportClipVideo(int clipId, bool selectionOnly) {
        Clip part;
        {
            const Clip* c = doc.project().findClip(clipId);
            if (!c) return;
            if (selectionOnly && !selectionCovers(clipId)) return;
            part = *c;
            if (selectionOnly) part.segments = segs::slice(c->segments, selStart, selEnd);
        }
        if (part.frames() <= 0) return;
        // The clip's own picture, not the project's: a portrait clip exports portrait.
        VideoFormat f;
        for (const Segment& s : part.segments)
            if (const Source* so = sourceOf(s.sourceId))
                if (so->hasVideo && so->width > 0) {
                    f.width = so->width; f.height = so->height;
                    f.fpsNum = so->hasFps() ? so->fpsNum : doc.effectiveFormat().fpsNum;
                    f.fpsDen = so->hasFps() ? so->fpsDen : doc.effectiveFormat().fpsDen;
                    if (!f.set()) { f.fpsNum = 30; f.fpsDen = 1; }
                    break;
                }
        if (!f.set()) {
            MessageBoxW(hwnd, L"This clip has no pictures — to save its sound, use Export clip sound.",
                        L"Export clip", MB_ICONINFORMATION);
            return;
        }
        dlg::VideoExportContext ctx;
        ctx.title = selectionOnly ? L"Export selection" : L"Export clip";
        ctx.scopeLabel = selectionOnly ? selectionScopeLabel(clipId) : L"'" + part.name + L"'";
        ctx.startDir = defaultExportDir(&part);
        ctx.suggestedName = freshName(ctx.startDir, mfio::safeFileName(part.name) + (selectionOnly ? L" (selection)" : L""),
                                      L".mp4");
        ctx.project = f;
        ctx.opts = exportDefaults(f);
        if (!askVideoExport(ctx)) return;
        vexport::Job job;
        job.opts = ctx.opts;
        job.path = ctx.path;
        job.video = plan::clipVideo(part, doc.lookup());
        const std::vector<plan::AudioSpan> audio = plan::clipAudio(part, doc.lookup(), part.gain);
        job.paths = sourcePaths();
        job.length = part.frames();
        std::set<int> named;
        if (!readyToExport(job, usesOf(job.video, audio, job.opts.audio), ctx.title, named)) return;
        job.audio = segmentsFor(audio);   // the sound as read, now that it all has been
        runExport(std::move(job), ctx.title, clipId, named);
    }

    // The sound of `spans` (lasting `length`), mixed as playback mixes it; `peak` gets
    // its loudest sample before the clamp to full scale (TimelineSource::peak).
    AudioBufferPtr renderSound(const std::vector<plan::AudioSpan>& spans, int64_t length, float& peak) const {
        auto out = std::make_shared<AudioBuffer>();
        out->sampleRate = kRate; out->channels = 2;
        out->samples.assign((size_t)std::max<int64_t>(0, length) * 2, 0.0f);
        TimelineSource mix(segmentsFor(spans), length);
        int64_t at = 0;
        while (at < length) {
            const int n = (int)std::min<int64_t>(65536, length - at);
            const int got = mix.render(out->samples.data() + at * 2, n);
            if (got <= 0) break;
            at += got;
        }
        peak = mix.peak();
        return out;
    }
    // File > Export Sound: the timeline's sound, or a clip's, as an audio file.
    void exportSound(int clipId) {
        std::vector<plan::AudioSpan> spans;
        int64_t len = 0;
        std::wstring name;
        if (clipId < 0) {
            spans = plan::timelineAudio(doc.project(), doc.lookup());
            len = doc.project().timelineLengthFrames();
            name = projectName();
        } else {
            const Clip* c = doc.project().findClip(clipId);
            if (!c) return;
            spans = plan::clipAudio(*c, doc.lookup(), c->gain);
            len = c->frames();
            name = mfio::safeFileName(c->name);
        }
        if (len <= 0 || spans.empty()) {
            MessageBoxW(hwnd, clipId < 0 ? L"There is no sound on the timeline to export."
                                         : L"This clip has no sound to export.",
                        L"Export sound", MB_ICONINFORMATION);
            return;
        }
        const ExportUses uses = usesOf({}, spans, true);
        std::set<int> named;
        if (!waitForSound(uses) || !confirmUnreadable(uses, {}, L"Export sound", named)) return;
        mfio::ExportOptions o; o.sampleRate = kRate; o.channels = 2; o.format = mfio::ExportFormat::WAV;
        o.bitsPerSample = 24; o.bitrateKbps = 192;
        std::wstring outPath;
        for (;;) {   // asked again for as long as the file chosen is one the project uses
            if (!dlg::exportOptions(hwnd, o, outPath, name)) return;
            if (!refuseProjectFile(outPath, L"Export sound")) break;
            name = freshName(folders::parentOf(outPath), stemOf(outPath), PathFindExtensionW(outPath.c_str()));
        }
        HCURSOR old = SetCursor(LoadCursor(nullptr, IDC_WAIT));
        float peak = 0.0f;
        const AudioBufferPtr mix = renderSound(spans, len, peak);
        std::wstring err, keptAs;
        const bool ok = mfio::encodeFile(outPath, *mix, o, &err, &keptAs);
        SetCursor(old);
        if (!ok) { MessageBoxW(hwnd, err.c_str(), L"Could not export", MB_ICONWARNING); return; }
        exported(outPath, keptAs, L"Export sound");
        warnClipping(peak, clipId, L"Export sound");
    }

    void showControls() {
        MessageBoxW(hwnd,
            L"Library clips:\n"
            L"  • ▶ plays a clip in the viewer, ■ stops it and goes back to the start\n"
            L"    (or to the start of its selection)\n"
            L"  • Click a clip's pictures or waveform to move its cursor; drag to select\n"
            L"    a section — edges snap to whole video frames\n"
            L"  • With a selection, the card grows Crop and New clip buttons\n"
            L"  • Double-click a clip (or right-click → Open in editor) for a full-window\n"
            L"    editor with a big viewer and fine-tune strips for the selection's edges\n"
            L"  • Drag a clip down onto a track to place it; right-click for more:\n"
            L"    mute or delete the selection, export the clip, set a picture's length\n"
            L"  • A clip whose file has moved says so: right-click → Locate the file\n\n"
            L"Viewer:\n"
            L"  • Shows the clip you are playing or working on, else the timeline\n"
            L"  • Its buttons go to the start, a frame back, play/pause, a frame on, the end;\n"
            L"    drag along the bar under the picture to scrub\n"
            L"  • Drag the divider between the library and the viewer to resize it\n\n"
            L"Timeline:\n"
            L"  • The top track is in front: where it has pictures, they cover the\n"
            L"    tracks below; sound from every track is mixed\n"
            L"  • \U0001F441 hides a track's pictures, \U0001F50A mutes its sound\n"
            L"  • Drag placed clips to move them; nudge one past a neighbour to snap\n"
            L"    it flush. Shift+drag carries every later clip along (ripple)\n"
            L"  • Right-click a placed clip to set or close the space before it\n"
            L"  • Click a lane or the ruler to move the playhead\n"
            L"  • Wheel scrolls sideways; Ctrl+wheel zooms; Shift+wheel scrolls tracks\n\n"
            L"Keys:  Space = play/pause    , and . = a frame back / on\n"
            L"       Ctrl+Z = undo    Ctrl+Shift+Z = redo    Ctrl+H = history\n"
            L"       Ctrl+O = add media    Ctrl+S = save    Ctrl+E = export video\n"
            L"       ← → scroll the timeline (Ctrl or PgUp/PgDn = page), Home / End",
            L"Controls", MB_ICONINFORMATION);
    }

    // --------------------------------------------------------- playback
    // The engine plays a *snapshot* of the arrangement; this fingerprint says which,
    // so an arrangement changed while it plays is re-armed (syncTimelineSource).
    // Volumes are not in it: they reach a playing source live (syncPlaybackGains). How
    // much of each source has been read is: sound that arrives while the timeline
    // plays is heard from then on.
    uint64_t timelineFingerprint() const {
        Fingerprint fp;
        auto mix = [&fp](uint64_t v) { fp.mix(v); };
        for (const auto& t : doc.project().tracks) {
            mix((uint64_t)t.id); mix(t.muted ? 1 : 0);
            for (const auto& pc : t.clips) {
                mix((uint64_t)pc.clipId); mix((uint64_t)pc.startFrame); mix((uint64_t)pc.lengthFrames);
                if (const Clip* c = doc.project().findClip(pc.clipId))
                    for (const Segment& s : c->segments) {
                        mix((uint64_t)s.sourceId); mix((uint64_t)s.srcStart); mix((uint64_t)s.length);
                        mix(s.muted ? 1 : 0);
                        const SourceMedia* m = mediaOf(s.sourceId);
                        mix(m && m->audio ? (uint64_t)(uintptr_t)m->audio.get() : 0);
                    }
            }
        }
        mix((uint64_t)doc.project().timelineLengthFrames());
        return fp.h;
    }
    void armTimeline(int64_t atFrame) {
        const int64_t total = doc.project().timelineLengthFrames();
        if (total <= 0) { stopAll(); return; }
        armedFingerprint = timelineFingerprint();
        armedTimeline = std::make_shared<TimelineSource>(
            segmentsFor(plan::timelineAudio(doc.project(), doc.lookup())), total);
        engine.play(armedTimeline, std::min(atFrame, total));
        viewerJumped = true;
    }
    // Edits made while the arrangement is running are heard straight away.
    void syncTimelineSource(uint64_t fp) {
        if (!timelinePlaying || !engine.isPlaying()) return;
        if (fp == armedFingerprint) return;
        armTimeline(engine.position());
    }
    // Hand the current volumes to whatever the engine is playing or holding paused.
    void syncPlaybackGains() { syncPlaybackGains(timelinePlaying ? timelineFingerprint() : 0); }
    void syncPlaybackGains(uint64_t fp) {
        if (!engine.hasSource()) return;
        const bool now = !engine.isPlaying();
        if (timelinePlaying) {
            if (!armedTimeline || fp != armedFingerprint) return;
            const std::vector<plan::AudioSpan> spans = plan::timelineAudio(doc.project(), doc.lookup());
            for (size_t i = 0; i < spans.size(); ++i) armedTimeline->setSegmentGain(i, spans[i].gain, now);
        } else if (armedPreview && previewClipId >= 0 && previewClipId == armedPreviewClipId) {
            if (const Clip* c = doc.project().findClip(previewClipId))
                for (size_t i = 0; i < armedPreview->segmentCount(); ++i) armedPreview->setSegmentGain(i, c->gain, now);
        }
    }

    void playAll() {
        // Space must always pause a running arrangement, stale snapshot or not.
        if (timelinePlaying && engine.isPlaying()) { engine.pause(); viewerJumped = true; refresh(); return; }
        const int64_t length = doc.project().timelineLengthFrames();
        if (timelinePlaying && engine.isPaused() && timelineFingerprint() == armedFingerprint &&
            transport::timelineStart(playheadFrame, length) == playheadFrame) {
            syncPlaybackGains(); engine.resume();
            followPlayhead = true; followPlayheadIfPlaying();
            viewerJumped = true;
            refresh(); return;
        }
        if (length <= 0) return;
        previewClipId = -1; previewIsSel = false; timelinePlaying = true;
        followPlayhead = true;
        playheadFrame = transport::timelineStart(playheadFrame, length);
        armTimeline(playheadFrame);
        followPlayheadIfPlaying();
        refresh();
    }
    // The toolbar's Stop: stop whatever is playing and go back to the beginning.
    void stopToStart() {
        const bool clipOnly = !timelinePlaying && previewClipId >= 0;
        stopAll();
        if (clipOnly) return;
        playheadFrame = 0;
        tlScrollX = 0;
        clampScroll();
    }
    // Stop the engine and forget what it was playing, leaving the timeline's playhead
    // where it is.
    void stopAll() {
        engine.stop(); timelinePlaying = false; armedFingerprint = 0;
        armedTimeline.reset(); armedPreview.reset(); armedPreviewClipId = -1;
        // The full-window editor keeps its clip in the viewer, cursor and all.
        if (!editorActive()) { previewClipId = -1; previewCursor = 0; }
        previewIsSel = false; previewSeekPending = true;
        previewBegin = previewEnd = 0;
        viewerJumped = true;
        refresh();
    }

    // --------------------------------------------------------- the viewer
    ViewerTarget viewerTarget() const {
        ViewerTarget v;
        if (scrubClipId >= 0 && doc.project().findClip(scrubClipId)) {
            v.timeline = false; v.clipId = scrubClipId; v.t = scrubFrame; return v;
        }
        if (editorActive()) {
            v.timeline = false; v.clipId = editClipId;
            v.t = previewClipId == editClipId ? previewCursor : 0;
            v.playing = previewClipId == editClipId && !timelinePlaying && engine.isPlaying();
            return v;
        }
        if (timelinePlaying || previewClipId < 0 || !doc.project().findClip(previewClipId)) {
            v.t = playheadFrame;
            v.playing = timelinePlaying && engine.isPlaying();
            return v;
        }
        v.timeline = false; v.clipId = previewClipId; v.t = previewCursor;
        v.playing = engine.isPlaying();
        return v;
    }
    // The picture of what `v` shows, rebuilt when what it is made of has changed.
    VideoPlayer::PicturePtr pictureFor(const ViewerTarget& v) const {
        return v.timeline ? timelinePic : (clipPicId == v.clipId ? clipPic : nullptr);
    }
    uint64_t pictureFingerprint(const Clip* c) const {
        Fingerprint fp;
        auto mix = [&fp](uint64_t v) { fp.mix(v); };
        auto clip = [&](const Clip& k, int64_t at, int64_t len) {
            mix((uint64_t)k.id); mix((uint64_t)at); mix((uint64_t)len);
            for (const Segment& s : k.segments) { mix((uint64_t)s.sourceId); mix((uint64_t)s.srcStart); mix((uint64_t)s.length); }
        };
        if (c) clip(*c, 0, c->frames());
        else {
            for (const Track& t : doc.project().tracks) {
                mix((uint64_t)t.id); mix(t.hidden ? 1 : 0);
                for (const PlacedClip& pc : t.clips)
                    if (const Clip* k = doc.project().findClip(pc.clipId)) clip(*k, pc.startFrame, pc.lengthFrames);
            }
            mix((uint64_t)doc.project().timelineLengthFrames());
        }
        for (const Source& s : doc.sources()) for (wchar_t ch : s.path) mix((uint64_t)ch);
        return fp.h;
    }
    void rebuildPictures(const ViewerTarget& v) {
        const uint64_t tfp = pictureFingerprint(nullptr);
        if (!timelinePic || tfp != timelinePicFp) {
            auto p = std::make_shared<VideoPlayer::Picture>();
            p->spans = plan::timelineVideo(doc.project(), doc.lookup());
            p->paths = sourcePaths();
            p->length = doc.project().timelineLengthFrames();
            timelinePic = p; timelinePicFp = tfp;
        }
        if (!v.timeline) {
            const Clip* c = doc.project().findClip(v.clipId);
            const uint64_t cfp = c ? pictureFingerprint(c) : 0;
            if (c && (!clipPic || clipPicId != v.clipId || cfp != clipPicFp)) {
                auto p = std::make_shared<VideoPlayer::Picture>();
                p->spans = plan::clipVideo(*c, doc.lookup());
                p->paths = sourcePaths();
                p->length = c->frames();
                clipPic = p; clipPicId = v.clipId; clipPicFp = cfp;
            }
        }
    }
    // Tell the player what to show. While playing it decodes ahead by itself; it is
    // only told again when what is shown changes, or the position jumps.
    void updateViewer() {
        const ViewerTarget v = viewerTarget();
        rebuildPictures(v);
        const VideoPlayer::PicturePtr pic = pictureFor(v);
        if (!pic) return;
        const bool changed = pic != shownPic || v.playing != shownPlaying || viewerJumped ||
                             (!v.playing && v.t != shownT);
        if (!changed) return;
        player.show(pic, v.t, v.playing);
        shownPic = pic; shownPlaying = v.playing; shownT = v.t;
        viewerJumped = false;
    }

    // The viewer's buttons and scrub bar. True if `p` hit one.
    bool viewerDown(POINT p, bool /*dbl*/) {
        const RECT& area = editorActive() ? edViewer : rcViewer;
        if (!PtInRect(&area, p)) return false;
        for (int i = 0; i < VB_COUNT; ++i) if (PtInRect(&vBtn[i], p)) { viewerButton(i); return true; }
        RECT sh = { vScrub.left - S(4), vScrub.top - S(4), vScrub.right + S(4), vScrub.bottom + S(4) };
        if (PtInRect(&sh, p)) {
            mode = Mode::ViewerScrub; SetCapture(hwnd);
            viewerScrubTo(p.x);
            return true;
        }
        if (PtInRect(&vPic, p)) { viewerButton(VB_PLAY); return true; }
        return true;   // the viewer's header and margins: nothing, but not anything else either
    }
    bool viewerHover(POINT p) {
        int h = -1;
        for (int i = 0; i < VB_COUNT; ++i) if (PtInRect(&vBtn[i], p)) h = i;
        if (h == vHot) return false;
        vHot = h;
        return true;
    }
    // Put what the viewer shows at `t`: the clip's cursor, or the playhead.
    void viewerSeek(const ViewerTarget& v, int64_t t) {
        t = std::max<int64_t>(0, std::min(t, viewerLength(v)));
        if (v.timeline) {
            if (!timelinePlaying && previewClipId >= 0) stopAll();
            playheadFrame = t;
            if (timelinePlaying) engine.seek(t);
            followPlayhead = true;
            viewerJumped = true;
            followPlayheadIfPlaying();
            refresh();
        } else {
            seekClip(v.clipId, t);
        }
    }
    void viewerScrubTo(int x) {
        const ViewerTarget v = viewerTarget();
        const int64_t len = viewerLength(v);
        const int W = std::max(1, (int)(vScrub.right - vScrub.left));
        const double f = std::max(0.0, std::min(1.0, (double)(x - vScrub.left) / W));
        int64_t t = (int64_t)(f * len);
        if (!v.timeline) t = snapClipId(v.clipId, t); else t = snapTimeline(t);
        viewerSeek(v, t);
    }
    void viewerButton(int i) {
        const ViewerTarget v = viewerTarget();
        switch (i) {
        case VB_PLAY:
            if (v.timeline) playAll();
            else togglePreview(v.clipId, false, editorActive());
            return;
        case VB_START: viewerSeek(v, 0); return;
        case VB_END: viewerSeek(v, viewerLength(v)); return;
        case VB_BACK: case VB_FWD: stepFrame(i == VB_FWD ? 1 : -1); return;
        }
    }
    // One frame back or on, of whatever the viewer shows. Playing, it pauses first.
    void stepFrame(int dir) {
        ViewerTarget v = viewerTarget();
        if (v.playing) {
            if (v.timeline) playAll(); else togglePreview(v.clipId, false, false);
            v = viewerTarget();
        }
        int64_t t = v.t;
        const int64_t len = viewerLength(v);
        if (v.timeline) {
            const VideoFormat f = doc.effectiveFormat();
            const int num = f.set() ? f.fpsNum : 30, den = f.set() ? f.fpsDen : 1;
            const int64_t k = tb::gridIndex(t, num, den) + dir;
            t = tb::gridStart(std::max<int64_t>(0, k), num, den);
        } else if (const Clip* c = doc.project().findClip(v.clipId)) {
            // On: to where the next frame starts. Back: to the start of the frame before
            // -- or of this one, if the cursor is part way into it.
            // Where the clip plays sound alone past its file's last frame, by that
            // file's nominal grid; where it has no pictures at all, by the project's.
            const int64_t at = dir > 0 ? t : std::max<int64_t>(0, t - 1);
            int64_t a, b;
            if (clipFrameEdges(*c, at, a, b) || clipFrameEdges(*c, at, a, b, nullptr, nullptr, false))
                t = dir > 0 ? b : a;
            else {
                const VideoFormat f = doc.effectiveFormat();
                t += dir * (f.set() ? tb::gridStep(t, f.fpsNum, f.fpsDen) : kRate / 30);
            }
        }
        viewerSeek(v, std::max<int64_t>(0, std::min(t, std::max<int64_t>(0, len - 1))));
    }
    // --------------------------------------------------------- undo / redo
    // The document history node doubles as the "are these entries still reachable"
    // token for the selection stack.
    const void* selHistBase() const { return doc.historyNode(); }
    selhist::Sel curSel() const { return { selClipId, selStart, selEnd }; }
    void applySel(const selhist::Sel& s) { selClipId = s.clipId; selStart = s.start; selEnd = s.end; }

    bool canSelUndo() const { return selHist.canUndo(selHistBase()); }
    bool canSelRedo() const { return selHist.canRedo(selHistBase()); }
    void resetSelHistory() { selHist.reset(selHistBase()); }

    // `prev` is normally the snapshot taken on mouse-down (the same one Esc uses),
    // so a gesture that ends where it began records nothing.
    void recordSelChange(const selhist::Sel& prev) { selHist.record(selHistBase(), prev, curSel()); }
    void recordSelChangeFromDrag() { recordSelChange({ selSaveClipId, selSaveStart, selSaveEnd }); }

    // Undo and redo announce what they moved. Most edits show their own result --
    // a clip reappears, a track shifts -- but a volume or a muted stretch changes only
    // what is heard, so undoing one otherwise looks like a key that did nothing. Naming the
    // step covers both cases without having to guess which one it is, and telling
    // the user there is nothing left to undo is worth as much as the undo itself.
    void doUndo() {
        // Mid-drag, the edit to take back is the drag itself: it isn't a step yet, so
        // undoing the one before it would leave a half-made one to land on top.
        if (isVolumeDrag(mode)) { cancelDrag(); toast(L"Undone: the volume being dragged"); return; }
        if (canSelUndo()) {
            applySel(selHist.undo(curSel())); validateSelection(); refresh();
            toast(L"Undone: selection change");
            return;
        }
        if (!doc.canUndo()) { toast(L"Nothing left to undo", historyDetail(false)); return; }
        const std::wstring what = doc.undoDesc();
        doc.undo(); afterHistory();
        toast(L"Undone: " + what, historyDetail(true));
    }
    void doRedo() {
        if (isVolumeDrag(mode)) return;   // nothing to redo while an edit is under way
        if (canSelRedo()) {
            applySel(selHist.redo(curSel())); validateSelection(); refresh();
            toast(L"Redone: selection change");
            return;
        }
        if (!doc.canRedo()) { toast(L"Nothing left to redo", historyDetail(false)); return; }
        int branch = doc.defaultRedoBranch();
        if (doc.redoBranchCount() > 1) {
            HMENU m = CreatePopupMenu();
            for (int i = 0; i < doc.redoBranchCount(); ++i)
                AppendMenuW(m, MF_STRING, IDM_REDO_BASE + i, doc.redoChildDesc(i).c_str());
            POINT p; GetCursorPos(&p);
            int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_LEFTALIGN, p.x, p.y, 0, hwnd, nullptr);
            DestroyMenu(m);
            if (cmd >= IDM_REDO_BASE) branch = cmd - IDM_REDO_BASE; else return;
        }
        const std::wstring what = doc.redoChildDesc(branch);
        doc.redo(branch); afterHistory();
        toast(L"Redone: " + what, historyDetail(false));
    }

    // The second line under "Undone: ..." / "Redone: ...": where that leaves the
    // project in its history and what the next press of each key would do. Naming
    // the step just undone isn't enough on its own -- after a few presses the user
    // has lost count, and for an effect nothing on screen shows what is still in
    // effect. `undid`: the step just taken out is the one redo would bring back.
    std::wstring historyDetail(bool undid) const {
        const Document::HistoryPosition p = doc.historyPosition();
        std::wstring s = p.undone == 0 ? std::wstring(L"At the latest step")
                       : std::to_wstring(p.undone) + L" of " + std::to_wstring(p.steps)
                         + (p.steps == 1 ? L" step" : L" steps") + L" undone";
        const wchar_t* sep = L"   \u00B7   ";
        s += sep + (p.nextUndo.empty() ? std::wstring(L"nothing more to undo")
                                       : L"Ctrl+Z next: " + p.nextUndo);
        if (!p.nextRedo.empty())
            s += sep + (undid ? std::wstring(L"Ctrl+Shift+Z brings it back")
                              : L"Ctrl+Shift+Z next: " + p.nextRedo);
        return s;
    }

    // What the toolbar's Undo / Redo / History buttons would do, for their tooltips.
    std::wstring tooltipFor(int id) const {
        const Document::HistoryPosition p = doc.historyPosition();
        switch (id) {
        case TB_UNDO:
            if (canSelUndo()) return L"Undo: selection change (Ctrl+Z)";
            return p.nextUndo.empty() ? std::wstring(L"Nothing to undo")
                                      : L"Undo: " + p.nextUndo + L" (Ctrl+Z)";
        case TB_REDO:
            if (canSelRedo()) return L"Redo: selection change (Ctrl+Shift+Z)";
            if (p.nextRedo.empty()) return L"Nothing to redo";
            return L"Redo: " + p.nextRedo + L" (Ctrl+Shift+Z)"
                 + (p.redoChoices > 1 ? L"\n" + std::to_wstring(p.redoChoices)
                                        + L" alternatives \u2014 Redo asks which" : std::wstring());
        case TB_HISTORY:
            return L"Everything done to this project, and what is still in effect (Ctrl+H)"
                 + (p.undone > 0 ? L"\nYou are " + std::to_wstring(p.undone)
                                   + (p.undone == 1 ? L" step" : L" steps")
                                   + L" back from the latest" : std::wstring());
        }
        return std::wstring();
    }
    // One tooltip control for the three buttons, each a rectangle of the main window
    // (they are painted, not child windows); the text is asked for when one shows.
    void makeTooltips() {
        tip = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr,
                              WS_POPUP | TTS_NOPREFIX | TTS_ALWAYSTIP,
                              CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT,
                              hwnd, nullptr, GetModuleHandleW(nullptr), nullptr);
        if (!tip) return;
        SendMessageW(tip, TTM_SETMAXTIPWIDTH, 0, S(460));
        for (int id : { (int)TB_UNDO, (int)TB_REDO, (int)TB_HISTORY }) {
            TOOLINFOW ti{}; ti.cbSize = sizeof(ti);
            ti.uFlags = TTF_SUBCLASS; ti.hwnd = hwnd; ti.uId = (UINT_PTR)id;
            ti.rect = tbRects[id]; ti.lpszText = LPSTR_TEXTCALLBACKW;
            SendMessageW(tip, TTM_ADDTOOLW, 0, (LPARAM)&ti);
            tipRects[id] = tbRects[id];
        }
    }
    void updateTooltipRects() {
        if (!tip) return;
        // The full-window editor covers the toolbar these buttons are on; their tips
        // would pop up over the editor's own buttons in the same places.
        const bool on = !editorActive();
        if (on != tipsOn) { SendMessageW(tip, TTM_ACTIVATE, on, 0); tipsOn = on; }
        for (int id : { (int)TB_UNDO, (int)TB_REDO, (int)TB_HISTORY }) {
            if (EqualRect(&tipRects[id], &tbRects[id])) continue;
            TOOLINFOW ti{}; ti.cbSize = sizeof(ti);
            ti.hwnd = hwnd; ti.uId = (UINT_PTR)id; ti.rect = tbRects[id];
            SendMessageW(tip, TTM_NEWTOOLRECTW, 0, (LPARAM)&ti);
            tipRects[id] = tbRects[id];
        }
    }

    // The History window. Jumping is done through the callback rather than by
    // returning a chosen row, so the window stays open while the project moves
    // behind it -- checking "was that undone?" usually means trying a couple of
    // positions and looking or listening, not one decision.
    void showHistory() {
        dlg::HistoryContext ctx;
        for (const auto& e : doc.history())
            ctx.items.push_back({ e.desc, e.applied, e.current, e.saved, e.branches });
        ctx.jump = [this](int index) {
            if (doc.gotoHistory(index)) {
                afterHistory();
                lastTitleDirty = projectModified(); setTitle();
            }
            return doc.historyIndex();
        };
        dlg::history(hwnd, ctx);
    }
    // Called after an edit that may have replaced or removed clips: undo / redo, or
    // deleting a clip, a track, or a clip's placement on a track.
    void afterHistory() {
        stopAll();            // what plays may have changed under playback
        validateSelection();
        requestMedia();       // a clip brought back may use a file not read yet
        armedPreview.reset(); armedPreviewClipId = -1;
        viewerJumped = true;
        // The document has moved, so the selection stack no longer describes
        // reachable states. Dropping it here (rather than only letting the base
        // check ignore it) stops an undo-then-redo from reviving a stale stack.
        resetSelHistory();
        clampScroll(); refresh();
    }

    // Keep the waveform selection across such an edit unless it can no longer be
    // honoured. Most of these edits don't touch the selected clip's audio at all --
    // removing a clip's placement from a track leaves the library clip untouched --
    // and a selection is something the user positioned by hand, so throwing it away
    // as a blanket precaution loses their work for no reason. `clampSelection` is
    // the same rule a loaded project's selection goes through.
    void validateSelection() { clampSelection(doc.project(), selClipId, selStart, selEnd); }

    // --------------------------------------------------------- scroll
    static int scrollBarThickness() { return 12; }   // in unscaled units; S() applied by callers
    int sbT() const { return S(scrollBarThickness()); }

    // How wide the arranged content is, in pixels at the current zoom. The slack
    // past the last clip is deliberate: without it there would be nowhere to drop
    // a clip *after* the end of the arrangement.
    int tlContentW() const {
        return (int)(doc.project().timelineLengthFrames() * pxPerFrame()) + S(200);
    }
    int tlFullLaneW() const { return rcTimeline.right - (rcTimeline.left + trackHeaderW); }
    int tlFullLaneH() const { return rcTimeline.bottom - (rcTimeline.top + rulerH); }

    layout::ScrollBars tlBars() const {
        return layout::scrollBarsNeeded(tlContentW(), tlContentH, tlFullLaneW(), tlFullLaneH(), sbT());
    }
    int tlLaneVisW() const { return tlFullLaneW() - (tlBars().vert ? sbT() : 0); }
    int tlLaneVisH() const { return tlFullLaneH() - (tlBars().horz ? sbT() : 0); }
    // Lane content stops above the horizontal bar rather than running under it.
    int laneClipBottom() const { return rcTimeline.bottom - (tlBars().horz ? sbT() : 0); }
    int maxScrollX() const { return std::max(0, tlContentW() - tlLaneVisW()); }
    int maxScrollY() const { return std::max(0, tlContentH - tlLaneVisH()); }

    // Vertical scrollbar for the tracks pane. Returns false when all tracks fit
    // (nothing to scroll). `gutter` is the full track, `thumb` the draggable knob.
    bool tlVScrollGeom(RECT& gutter, RECT& thumb) const {
        const layout::ScrollBars b = tlBars();
        if (!b.vert) return false;
        gutter = { rcTimeline.right - sbT(), rcTimeline.top + rulerH,
                   rcTimeline.right, rcTimeline.bottom - (b.horz ? sbT() : 0) };
        const layout::ScrollThumb t = layout::scrollThumb(
            tlScrollY, tlContentH, tlLaneVisH(), gutter.bottom - gutter.top, S(28));
        const int top = gutter.top + t.offset;
        thumb = { gutter.left + S(2), top, gutter.right - S(1), top + t.length };
        return true;
    }
    // Map a thumb-top pixel position back to a tlScrollY value.
    void setVScrollFromThumbTop(int thumbTop) {
        RECT gutter, thumb;
        if (!tlVScrollGeom(gutter, thumb)) return;
        tlScrollY = layout::scrollFromThumb(thumbTop - gutter.top, gutter.bottom - gutter.top,
                                            thumb.bottom - thumb.top, maxScrollY());
        clampScroll();
    }

    // Horizontal scrollbar along the bottom of the tracks pane. It starts at the
    // lane edge rather than the pane edge, so it sits under exactly the content
    // it scrolls and not under the fixed track-header column.
    bool tlHScrollGeom(RECT& gutter, RECT& thumb) const {
        const layout::ScrollBars b = tlBars();
        if (!b.horz) return false;
        gutter = { rcTimeline.left + trackHeaderW, rcTimeline.bottom - sbT(),
                   rcTimeline.right - (b.vert ? sbT() : 0), rcTimeline.bottom };
        if (gutter.right <= gutter.left) return false;
        const layout::ScrollThumb t = layout::scrollThumb(
            tlScrollX, tlContentW(), tlLaneVisW(), gutter.right - gutter.left, S(28));
        const int left = gutter.left + t.offset;
        thumb = { left, gutter.top + S(2), left + t.length, gutter.bottom - S(1) };
        return true;
    }
    void setHScrollFromThumbLeft(int thumbLeft) {
        RECT gutter, thumb;
        if (!tlHScrollGeom(gutter, thumb)) return;
        tlScrollX = layout::scrollFromThumb(thumbLeft - gutter.left, gutter.right - gutter.left,
                                            thumb.right - thumb.left, maxScrollX());
        clampScroll();
    }

    // Scroll the lanes horizontally by hand. Doing so during playback means the
    // user wants to look somewhere other than where the audio is, so the view stops
    // chasing the playhead while it is elsewhere (layout::followTick) -- otherwise the
    // next tick would drag the view straight back and manual scrolling would look
    // broken while playing.
    void scrollTimelineBy(int dx) {
        tlScrollX += dx; followPlayhead = false; clampScroll(); refresh();
    }
    void scrollTimelineTo(int x) {
        tlScrollX = x; followPlayhead = false; clampScroll(); refresh();
    }

    // Keep the playhead on screen while the timeline plays. Paging by most of a
    // screen (rather than recentring every tick) keeps the lanes still enough to
    // read: continuous scrolling at playback speed makes the pictures crawl and
    // is much harder to follow than an occasional jump.
    void followPlayheadIfPlaying() {
        if (!timelinePlaying) return;
        if (!tlBars().horz) return;    // it all fits; nothing to chase
        // Not while the view or the playhead is in the hand -- the scrollbar, the
        // Scale slider, a drag along the ruler: a page would pull the view out from
        // under the pointer (on the ruler, the next move would then seek a screen
        // further on, and the next, running away), and a playhead passing through the
        // view would re-arm following mid-drag. It resumes on the next tick after.
        if (mode == Mode::TlHScroll || mode == Mode::ZoomDrag || mode == Mode::TimelineSeek) return;
        const int visW = tlLaneVisW();
        if (visW <= 0) return;
        const int laneLeft = rcTimeline.left + trackHeaderW;
        const int px = frameToX(playheadFrame) - laneLeft + tlScrollX;   // content-space x
        const layout::Follow f = layout::followTick(followPlayhead, px, tlScrollX, visW, S(24));
        followPlayhead = f.following;
        if (f.scrollPos != tlScrollX) { tlScrollX = f.scrollPos; clampScroll(); refresh(); }
    }

    void clampScroll() {
        computeLayout();
        int visH = rcLibrary.bottom - rcLibrary.top;
        int maxS = std::max(0, libContentH - visH);
        libScroll = std::max(0, std::min(libScroll, maxS));
        tlScrollX = std::max(0, std::min(tlScrollX, maxScrollX()));
        tlScrollY = std::max(0, std::min(tlScrollY, maxScrollY()));
    }

    void refresh() { InvalidateRect(hwnd, nullptr, FALSE); }

    // Is Shift down for the purposes of a drag? Two independent sources, because
    // each can miss on its own: `msgFlag` is the mouse message's own MK_SHIFT
    // bit, which is exact for the instant that click or move happened but says
    // nothing about a Shift pressed between messages; GetAsyncKeyState reads the
    // physical key right now, regardless of focus or of what this thread has
    // dequeued. GetKeyState is deliberately not used -- it only reflects the
    // messages already pulled off this thread's queue, so a Shift pressed while
    // the window wasn't focused reads as up, which is exactly how the gesture
    // used to fail.
    static bool shiftHeld(bool msgFlag) {
        return msgFlag || (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
    }


    // --------------------------------------------------------- mouse
    void onLDown(POINT p, bool dbl, bool shift) {
        selSaveClipId = selClipId; selSaveStart = selStart; selSaveEnd = selEnd;
        if (editorActive()) { edDown(p, dbl); return; }
        SetFocus(hwnd);
        downPt = p; dragged = false;
        int tb = tbAt(p);
        if (PtInRect(&rcTransport, p)) {
            RECT zh = sliderHit(zoomRc);
            if (PtInRect(&zh, p)) {
                mode = Mode::ZoomDrag;
                sliderZoom = layout::beginSliderZoom(playheadFrame, tlScrollX, tlLaneVisW(), pxPerFrame());
                zoomFromSlider((float)(p.x - zoomRc.left) / std::max(1, (int)(zoomRc.right - zoomRc.left)));
                SetCapture(hwnd); refresh(); return;
            }
            // The caption and the readout come before the slider, whose grab area they
            // overlap: the first click of the double-click that types a volume in must
            // not move it.
            if (PtInRect(&mixPctRc, p) || PtInRect(&mixLabRc, p)) { if (dbl) editMixVolume(); return; }
            RECT mh = sliderHit(mixVolRc);
            if (PtInRect(&mh, p)) {
                mode = Mode::MixVolume; volDragFrom = doc.project().mixGain;
                doc.project().mixGain = sliderGainAt(mixVolRc, p.x);
                syncPlaybackGains(); SetCapture(hwnd); refresh(); return;
            }
            if (tb >= 0) handleTB(tb);
            return;
        }
        if (PtInRect(&rcSplit, p)) {
            mode = Mode::SplitDrag; splitGrab = p.x - rcSplit.left;
            SetCapture(hwnd); refresh(); return;
        }
        if (viewerDown(p, dbl)) return;

        // library
        if (PtInRect(&rcLibrary, p)) {
            const CardLayout* cl = cardAt(p);
            if (!cl) { return; }
            if (hasSel() && selClipId == cl->clipId) {
                if (PtInRect(&cl->crop, p))    { cropSelection(); return; }
                if (PtInRect(&cl->savesel, p)) { saveSelectionAsClip(); return; }
            }
            if (PtInRect(&cl->play, p)) { togglePlayClip(cl->clipId); return; }
            if (PtInRect(&cl->stop, p)) { stopClip(cl->clipId); return; }
            if (PtInRect(&cl->del, p)) { deleteClipConfirm(cl->clipId); return; }
            if (PtInRect(&cl->volPct, p)) { if (dbl) editClipVolume(cl->clipId); return; }
            { RECT vh = sliderHit(cl->vol);
              if (PtInRect(&vh, p)) {
                if (Clip* c = doc.project().findClip(cl->clipId)) {
                    mode = Mode::ClipVolume; dragClipId = cl->clipId; volDragFrom = c->gain;
                    c->gain = sliderGainAt(cl->vol, p.x);
                    syncPlaybackGains(); SetCapture(hwnd); refresh();
                }
                return;
              } }
            if (PtInRect(&cl->wave, p)) {
                if (dbl) { openClipEditor(cl->clipId); return; }
                mode = Mode::WaveSelect; dragClipId = cl->clipId;
                const Clip* c = doc.project().findClip(cl->clipId);
                int64_t nf = c ? c->frames() : 0;
                int64_t f = snapClipId(cl->clipId, waveFrameAt(*cl, nf, p.x));
                // A selection already on this clip: grab its nearer edge, so one side
                // can be adjusted without redrawing the whole selection.
                waveEdgeDrag = false;
                if (hasSel() && selClipId == cl->clipId && nf > 0) {
                    int ww = std::max(1, (int)(cl->wave.right - cl->wave.left));
                    int sx0 = cl->wave.left + (int)((double)selStart / nf * ww);
                    int sx1 = cl->wave.left + (int)((double)selEnd / nf * ww);
                    int edge = hitSelEdge(p.x, sx0, sx1);
                    if (edge == 1)      { waveAnchor = selEnd;   waveEdgeDrag = true; }
                    else if (edge == 2) { waveAnchor = selStart; waveEdgeDrag = true; }
                }
                if (!waveEdgeDrag) { selClipId = cl->clipId; selStart = selEnd = f; waveAnchor = f; }
                SetCapture(hwnd); refresh(); return;
            }
            if (PtInRect(&cl->top, p)) {
                if (dbl) { openClipEditor(cl->clipId); return; }
                mode = Mode::CardDrag; dragClipId = cl->clipId; moveGrabOffset = 0;
                dragSnap.begin(xToFrame(p.x));
                SetCapture(hwnd); return;
            }
            return;
        }

        // timeline
        if (PtInRect(&rcTimeline, p)) {
            {
                RECT gutter, thumb;
                if (tlVScrollGeom(gutter, thumb) && PtInRect(&gutter, p)) {
                    mode = Mode::TlVScroll;
                    if (PtInRect(&thumb, p)) vscrollGrab = p.y - thumb.top;
                    else { vscrollGrab = (thumb.bottom - thumb.top) / 2; setVScrollFromThumbTop(p.y - vscrollGrab); }
                    SetCapture(hwnd); refresh(); return;
                }
                if (tlHScrollGeom(gutter, thumb) && PtInRect(&gutter, p)) {
                    mode = Mode::TlHScroll; followPlayhead = false;
                    if (PtInRect(&thumb, p)) hscrollGrab = p.x - thumb.left;
                    else { hscrollGrab = (thumb.right - thumb.left) / 2; setHScrollFromThumbLeft(p.x - hscrollGrab); }
                    SetCapture(hwnd); refresh(); return;
                }
            }
            const bool belowRuler = p.y >= rcTimeline.top + rulerH;
            for (auto& tl : trackLays) {
                if (!belowRuler) break;
                if (PtInRect(&tl.delRc, p) && doc.project().tracks.size() > 1) {
                    doc.removeTrack(tl.trackId); afterHistory(); return;
                }
                if (PtInRect(&tl.muteRc, p)) {
                    if (const Track* t = doc.project().findTrack(tl.trackId)) doc.setTrackMuted(tl.trackId, !t->muted);
                    refresh(); return;
                }
                if (PtInRect(&tl.hideRc, p)) {
                    if (const Track* t = doc.project().findTrack(tl.trackId)) doc.setTrackHidden(tl.trackId, !t->hidden);
                    viewerJumped = true; refresh(); return;
                }
                if (PtInRect(&tl.volLab, p)) { if (dbl) editTrackVolume(tl.trackId); return; }
                { RECT vh = sliderHit(tl.volRc);
                  if (PtInRect(&vh, p) && p.x < tl.header.right) {
                    if (Track* t = doc.project().findTrack(tl.trackId)) {
                        mode = Mode::TrackVolume; volTrackId = tl.trackId; volDragFrom = t->gain;
                        t->gain = sliderGainAt(tl.volRc, p.x);
                        syncPlaybackGains(); SetCapture(hwnd); refresh();
                    }
                    return;
                  } }
                if (PtInRect(&tl.nameRc, p) && dbl) { renameTrack(tl.trackId); return; }
            }
            const PlacedLayout* pl = belowRuler ? placedAt(p) : nullptr;
            if (pl) {
                if (dbl) { openClipEditor(pl->clipId); return; }
                mode = Mode::ClipMove; moveTrackId = pl->trackId; moveIndex = pl->index; dragClipId = pl->clipId;
                rippleShift = shiftHeld(shift);
                rippleDrag = rippleMode != rippleShift;
                const Track* t = doc.project().findTrack(pl->trackId);
                int64_t clipStart = t->clips[pl->index].startFrame;
                moveGrabOffset = xToFrame(p.x) - clipStart;
                dragSnap.begin(clipStart);
                dragSnapStart = clipStart; dragSnapTrackId = pl->trackId;
                SetCapture(hwnd); return;
            }
            int tid;
            if (trackAtPoint(p, tid) || (p.y < rcTimeline.top + rulerH && p.x > rcTimeline.left + trackHeaderW)) {
                // Placing the playhead hands the viewer and the transport to the
                // timeline: a library clip's preview is stopped and let go.
                if (!timelinePlaying && previewClipId >= 0) stopAll();
                playheadFrame = snapTimeline(xToFrame(p.x));
                if (timelinePlaying) engine.seek(playheadFrame);
                followPlayhead = true;
                viewerJumped = true;
                mode = Mode::TimelineSeek; SetCapture(hwnd); refresh(); return;
            }
        }
    }

    int64_t waveFrameAt(const CardLayout& cl, int64_t nf, int x) {
        double t = (double)(x - cl.wave.left) / std::max(1, (int)(cl.wave.right - cl.wave.left));
        t = std::max(0.0, std::min(1.0, t));
        return (int64_t)(t * nf);
    }

    // Apply Shift to the clip move already in flight. Called from every pointer move
    // and from Shift's own key-down, so it catches the modifier however late it
    // arrives.
    void latchRippleShift() {
        if (mode != Mode::ClipMove || rippleShift) return;
        rippleShift = true;
        rippleDrag = !rippleMode;
        POINT cp; GetCursorPos(&cp); ScreenToClient(hwnd, &cp);
        updateDragSnap(cp, mode);
        refresh();
    }

    void onMouseMove(POINT p, bool shift) {
        if (editorActive()) { edMove(p); return; }
        if (mode == Mode::ClipMove && shiftHeld(shift)) latchRippleShift();
        int oldHot = hotTB;
        hotTB = PtInRect(&rcTransport, p) ? tbAt(p) : -1;
        bool repaint = hotTB != oldHot;
        if (mode != Mode::ViewerScrub) repaint = viewerHover(p) || repaint;
        if (repaint) refresh();

        if (mode == Mode::None) {
            int hc = -1, hw = 0;
            if (PtInRect(&rcLibrary, p) && hasSel()) {
                for (auto& c : cards) if (c.clipId == selClipId) {
                    if (PtInRect(&c.crop, p))         { hc = c.clipId; hw = 1; }
                    else if (PtInRect(&c.savesel, p)) { hc = c.clipId; hw = 2; }
                }
            }
            if (hc != hotSelClip || hw != hotSelBtn) { hotSelClip = hc; hotSelBtn = hw; refresh(); }
            return;
        }
        if (!dragged) {
            if (std::abs(p.x - downPt.x) > S(4) || std::abs(p.y - downPt.y) > S(4)) dragged = true;
        }
        if (mode == Mode::SplitDrag) {
            RECT rc; GetClientRect(hwnd, &rc);
            const int left = p.x - splitGrab + (rcSplit.right - rcSplit.left);
            viewerFrac = std::max(0.1f, std::min(0.85f, (float)(rc.right - left) / std::max(1, (int)rc.right)));
            clampScroll(); refresh();
        } else if (mode == Mode::ViewerScrub) {
            viewerScrubTo(p.x);
        } else if (mode == Mode::WaveSelect) {
            // Forgiving drag-to-timeline: if the pointer leaves the library and enters
            // the tracks area, treat this as a clip placement drag.
            if (dragged && !PtInRect(&rcLibrary, p) && PtInRect(&rcTimeline, p)) {
                mode = Mode::CardDrag; moveGrabOffset = 0;
                selClipId = -1; selStart = selEnd = 0;
                scrubClipId = -1;
                dragSnap.begin(xToFrame(p.x));
                updateDragSnap(p, Mode::CardDrag);
                refresh();
                return;
            }
            const CardLayout* cl = nullptr; for (auto& c : cards) if (c.clipId == dragClipId) cl = &c;
            if (cl) {
                const Clip* c = doc.project().findClip(dragClipId);
                int64_t f = snapClipId(dragClipId, waveFrameAt(*cl, c ? c->frames() : 0, p.x));
                selStart = std::min(waveAnchor, f);
                selEnd   = std::max(waveAnchor, f);
                if (dragged) scrubTo(dragClipId, f);   // the viewer shows the moving edge
                refresh();
            }
        } else if (mode == Mode::ClipVolume) {
            const CardLayout* cl = nullptr; for (auto& c : cards) if (c.clipId == dragClipId) cl = &c;
            if (cl) if (Clip* c = doc.project().findClip(dragClipId)) {
                c->gain = sliderGainAt(cl->vol, p.x); syncPlaybackGains(); refresh();
            }
        } else if (mode == Mode::TrackVolume) {
            const TrackLayout* tl = nullptr; for (auto& t : trackLays) if (t.trackId == volTrackId) tl = &t;
            if (tl) if (Track* t = doc.project().findTrack(volTrackId)) {
                t->gain = sliderGainAt(tl->volRc, p.x); syncPlaybackGains(); refresh();
            }
        } else if (mode == Mode::MixVolume) {
            doc.project().mixGain = sliderGainAt(mixVolRc, p.x); syncPlaybackGains(); refresh();
        } else if (mode == Mode::ZoomDrag) {
            zoomFromSlider((float)(p.x - zoomRc.left) / std::max(1, (int)(zoomRc.right - zoomRc.left)));
            refresh();
        } else if (mode == Mode::TlVScroll) {
            setVScrollFromThumbTop(p.y - vscrollGrab); refresh();
        } else if (mode == Mode::TlHScroll) {
            setHScrollFromThumbLeft(p.x - hscrollGrab); refresh();
        } else if (mode == Mode::CardDrag || mode == Mode::ClipMove || mode == Mode::TimelineSeek) {
            if (mode == Mode::TimelineSeek) {
                playheadFrame = snapTimeline(xToFrame(p.x));
                if (timelinePlaying) engine.seek(playheadFrame);
                viewerJumped = true;
            }
            else updateDragSnap(p, mode);   // the one place the snap state advances
            refresh();
        }
    }

    void onLUp(POINT p) {
        if (editorActive()) { edUp(p); return; }
        // The gesture is ended before the capture is let go: releasing it sends
        // WM_CAPTURECHANGED, and onCaptureLost must not find it still running.
        Mode m = mode; mode = Mode::None;
        if (GetCapture() == hwnd) ReleaseCapture();

        if (m == Mode::WaveSelect) {
            scrubClipId = -1;
            if (!dragged && !waveEdgeDrag) {
                // plain click (not on an edge) => seek, clear selection
                selClipId = -1; selStart = selEnd = 0;
                const CardLayout* cl = nullptr; for (auto& c : cards) if (c.clipId == dragClipId) cl = &c;
                if (cl) {
                    const Clip* c = doc.project().findClip(dragClipId);
                    seekClip(dragClipId, snapClipId(dragClipId, waveFrameAt(*cl, c ? c->frames() : 0, p.x)));
                }
            }
            waveEdgeDrag = false;
            viewerJumped = true;
            recordSelChangeFromDrag();   // covers the sweep and the click-that-clears
            refresh();
        } else if (m == Mode::CardDrag) {
            if (dragged) {
                int tid;
                if (trackAtPoint(p, tid)) {
                    const Clip* c = doc.project().findClip(dragClipId);
                    if (c) {
                        // Drop where the ghost was, not where a fresh calculation would
                        // put it: with directional snapping those can differ.
                        updateDragSnap(p, Mode::CardDrag);
                        int64_t start = dragSnapStart;
                        if (!doc.placeClip(tid, dragClipId, start, placeDesc(c->name, tid)))
                            MessageBoxW(hwnd, L"Clips can't overlap on a track.", L"Can't place", MB_ICONINFORMATION);
                        else afterPlaceRefresh();
                    }
                } else if (PtInRect(&rcLibrary, p)) {
                    doc.moveClipInLibrary(dragClipId, libInsertIndex(p));
                    clampScroll(); refresh();
                }
            }
        } else if (m == Mode::ClipMove) {
            if (dragged) {
                updateDragSnap(p, Mode::ClipMove);   // land where the ghost was
                const int64_t newStart = dragSnapStart;
                if (rippleDrag) {
                    const Track* t = doc.project().findTrack(moveTrackId);
                    if (t && moveIndex >= 0 && moveIndex < (int)t->clips.size()) {
                        const int64_t delta = newStart - t->clips[moveIndex].startFrame;
                        doc.rippleClips(moveTrackId, moveIndex, delta, L"Move clip and the ones after it");
                    }
                } else {
                    int tid = moveTrackId; trackAtPoint(p, tid);
                    const Track* t = doc.project().findTrack(moveTrackId);
                    const bool same = t && tid == moveTrackId && moveIndex >= 0 && moveIndex < (int)t->clips.size() &&
                                      t->clips[moveIndex].startFrame == newStart;
                    if (!same && !doc.moveClip(moveTrackId, moveIndex, tid, newStart, L"Move clip"))
                        toast(tid == moveTrackId
                              ? L"Won’t fit — hold Shift while dragging to carry the "
                                L"later clips along (Arrange ▸ Ripple drag makes that standing)"
                              : L"Won’t fit — there is already a clip in that spot");
                }
                afterPlaceRefresh();
            }
            rippleDrag = rippleShift = false;
        } else if (isVolumeDrag(m)) {
            finishVolumeDrag(m, true);
        } else if (m == Mode::ViewerScrub) {
            viewerJumped = true;
        }
        refresh();
    }
    static bool isVolumeDrag(Mode m) {
        return m == Mode::ClipVolume || m == Mode::TrackVolume || m == Mode::MixVolume;
    }
    // A scrub in the full-window editor: along the viewer's bar, or the ruler. (The
    // editor's other drags are editDrag's.)
    static bool isEditorScrub(Mode m) { return m == Mode::ViewerScrub || m == Mode::EdRulerSeek; }
    // The volume a drag of kind `m` is moving, live in the project; null when `m` is
    // no volume drag or its clip or track is gone.
    float* draggedVolume(Mode m) {
        if (m == Mode::ClipVolume) { if (Clip* c = doc.project().findClip(dragClipId)) return &c->gain; }
        else if (m == Mode::TrackVolume) { if (Track* t = doc.project().findTrack(volTrackId)) return &t->gain; }
        else if (m == Mode::MixVolume) return &doc.project().mixGain;
        return nullptr;
    }
    // Save the project as its edits have it. A volume drag under way (Ctrl+S held
    // mid-drag) is live in the project but not an edit yet -- not in the history the
    // file also holds, and Esc can still take it back -- so the file gets the volume
    // the drag started from, and the drag carries on.
    bool saveDocument(const std::wstring& path) {
        float* live = draggedVolume(mode);
        const float now = live ? *live : 0.0f;
        if (live) *live = volDragFrom;
        const bool ok = doc.saveProject(path, saveHistory);
        if (live) *live = now;
        return ok;
    }

    // End a volume slider drag. The drag moves the volume live so it is heard and
    // seen as it goes; this puts the volume it started from back and, when the drag
    // is kept, sets the one it ended on through the Document -- so a drag is one undo
    // step, and a click that leaves the volume where it was is none.
    void finishVolumeDrag(Mode m, bool keep) {
        float* live = draggedVolume(m);
        if (!live) return;
        const float to = *live;
        *live = volDragFrom;
        if (keep) {
            if (m == Mode::ClipVolume) setClipVolume(dragClipId, to);
            else if (m == Mode::TrackVolume) setTrackVolume(volTrackId, to);
            else setMixVolume(to);
        }
        syncPlaybackGains();
    }
    void afterPlaceRefresh() { clampScroll(); refresh(); }

    std::wstring trackNameById(int trackId) const {
        for (const auto& t : doc.project().tracks) if (t.id == trackId) return t.name;
        return L"a track";
    }
    // The history list is read to answer "what have I done to this project", and
    // with several tracks "Add 'ref_10s' to timeline" doesn't answer it -- the
    // whole point of the reworked menu is that the destination is named, so the
    // record of the action names it too.
    std::wstring placeDesc(const std::wstring& clipName, int trackId) const {
        return L"Add '" + clipName + L"' to " + trackNameById(trackId);
    }

    // Scroll the tracks pane so a just-placed clip is actually on screen, in both
    // axes. Placing from the menu appends at the end of the track, which on any
    // arrangement longer than the window is off the right-hand edge -- and a lane
    // several tracks down can be off the bottom edge as well. Without this the
    // command silently does nothing visible, which reads as "adding to the
    // timeline is broken" rather than "the clip is over there".
    //
    // A clip that is already fully visible does not move the view at all: a jump
    // the user didn't need is its own kind of confusing. Dropping a clip by hand
    // therefore doesn't call this -- the drop lands under the cursor, which is on
    // screen by construction.
    void revealPlacement(int trackId, int64_t startFrame, int64_t endFrame) {
        clampScroll();       // re-lays out for the new content size before measuring
        const int wanted = layout::scrollToReveal(
            tlScrollX, tlLaneVisW(), (int)(startFrame * pxPerFrame()),
            (int)(endFrame * pxPerFrame()), S(24), maxScrollX());
        if (wanted != tlScrollX) {
            tlScrollX = wanted;
            // A deliberate view move: the same rule as scrolling by hand.
            followPlayhead = false;
        }

        // Vertically the lane either fits or it doesn't, so no margin: a whole
        // extra lane's worth of slack is not on offer.
        const auto& tracks = doc.project().tracks;
        int ti = -1;
        for (int i = 0; i < (int)tracks.size(); ++i) if (tracks[i].id == trackId) { ti = i; break; }
        if (ti >= 0) {
            const int laneH = trackLaneH(), top = ti * (laneH + trackGap());
            tlScrollY = layout::scrollToReveal(tlScrollY, tlLaneVisH(), top, top + laneH,
                                               0, maxScrollY());
        }
        clampScroll();
        refresh();
    }

    // Add a track and scroll the tracks pane so the new (bottom) track is visible.
    void addTrackAndReveal() { doc.addTrack(); tlScrollY = INT_MAX; clampScroll(); refresh(); }

    // Set the space in front of a placed clip to exactly `frames`, rippling
    // everything after it by the difference so the arrangement downstream keeps
    // its timing. Shrinking past zero isn't possible -- Track::ripple clamps the
    // block flush against the clip in front.
    void setGapBefore(int trackId, int index, int64_t frames, const std::wstring& desc) {
        const Track* t = doc.project().findTrack(trackId);
        if (!t || index < 0 || index >= (int)t->clips.size()) return;
        const int64_t delta = frames - t->gapBefore(index);
        doc.rippleClips(trackId, index, delta, desc);
        afterHistory();
    }

    // Type the gap in exactly. Seconds, because that's the unit the gap is
    // thought about in ("two seconds between takes"); frames would be precise
    // and unreadable.
    void editGapBefore(int trackId, int index) {
        std::wstring shown;
        {   // Scoped so no Track* is held across the modal prompt below.
            const Track* t = doc.project().findTrack(trackId);
            if (!t || index < 0 || index >= (int)t->clips.size()) return;
            wchar_t buf[64]; swprintf(buf, 64, L"%.3f", (double)t->gapBefore(index) / kRate);
            shown = buf;
        }
        std::wstring s = shown;
        if (!dlg::promptText(hwnd, L"Space before clip",
                             L"Seconds of space before this clip (later clips move to match):", s))
            return;
        // The box shows the gap to the millisecond, so a gap finer than that
        // reads back as a different number. Leaving the text alone must mean
        // "no change", not "round me" -- otherwise opening the dialog and
        // pressing OK would silently nudge the arrangement.
        if (s == shown) return;
        wchar_t* end = nullptr;
        const double secs = wcstod(s.c_str(), &end);
        // wcstod returns 0 for text it can't read at all, which is a legal gap --
        // so check that it consumed something rather than trusting the value.
        if (end == s.c_str() || secs < 0.0) {
            MessageBoxW(hwnd, L"Enter the space as a number of seconds, e.g. 1.5",
                        L"Space before clip", MB_ICONINFORMATION);
            return;
        }
        setGapBefore(trackId, index, snapTimeline((int64_t)(secs * kRate + 0.5)), L"Set space before clip");
    }

    // --------------------------------------------------------- volume
    // Set a volume as one undo step, named for the History window with what was set
    // and to what. Nothing is stopped: the new volume reaches playback live
    // (syncPlaybackGains), which is how a volume is judged -- by ear, while it plays.
    void setClipVolume(int clipId, float g) {
        const Clip* c = doc.project().findClip(clipId);
        if (!c) return;
        const std::wstring desc = L"Set the volume of '" + c->name + L"' to " + gainLabel(g);
        if (doc.setClipGain(clipId, g, desc)) refresh();
    }
    void setTrackVolume(int trackId, float g) {
        const Track* t = doc.project().findTrack(trackId);
        if (!t) return;
        const std::wstring desc = L"Set the volume of track '" + t->name + L"' to " + gainLabel(g);
        if (doc.setTrackGain(trackId, g, desc)) refresh();
    }
    void setMixVolume(float g) {
        if (doc.setMixGain(g, L"Set the mix volume to " + gainLabel(g))) refresh();
    }

    // Type a volume in exactly (dlg::volume). Each dialog says what else sets the level
    // that is heard, since three volumes multiply in the mix and only one is being set.
    void editClipVolume(int clipId) {
        dlg::VolumeContext ctx;
        {   // Scoped so no Clip* is held across the modal dialog below.
            const Clip* c = doc.project().findClip(clipId);
            if (!c) return;
            int places = 0;
            for (const Track& t : doc.project().tracks)
                for (const PlacedClip& pc : t.clips) places += pc.clipId == clipId;
            // A clip has one volume, wherever it plays; a placement has none of its own.
            ctx.scopeLabel = L"'" + c->name + L"'" +
                (places == 0 ? std::wstring()
                 : places == 1 ? std::wstring(L", on its card and on the timeline")
                 : L", on its card and in all " + std::to_wstring(places) + L" places it is on the timeline");
            ctx.gain = c->gain;
        }
        ctx.title = L"Clip volume";
        ctx.note = L"In the mix, the track's volume and the mix volume apply on top of this one.";
        if (dlg::volume(hwnd, ctx)) setClipVolume(clipId, ctx.gain);
    }
    void editTrackVolume(int trackId) {
        dlg::VolumeContext ctx;
        {
            const Track* t = doc.project().findTrack(trackId);
            if (!t) return;
            const size_t n = t->clips.size();
            ctx.scopeLabel = L"track '" + t->name + L"' (" + std::to_wstring(n) + (n == 1 ? L" clip)" : L" clips)");
            ctx.gain = t->gain;
        }
        ctx.title = L"Track volume";
        ctx.note = L"Each clip's own volume applies too, and the mix volume on top.";
        if (dlg::volume(hwnd, ctx)) setTrackVolume(trackId, ctx.gain);
    }
    void editMixVolume() {
        dlg::VolumeContext ctx;
        ctx.title = L"Mix volume";
        ctx.scopeLabel = L"the whole mix \u2014 Play All, and Export";
        ctx.note = L"On top of every track's and every clip's own volume. A clip played on its "
                   L"card, or exported on its own, isn't affected.";
        ctx.gain = doc.project().mixGain;
        if (dlg::volume(hwnd, ctx)) setMixVolume(ctx.gain);
    }


    void renameTrack(int trackId) {
        const Track* t = doc.project().findTrack(trackId);
        if (!t) return;
        std::wstring nm = t->name;
        if (dlg::promptText(hwnd, L"Rename track", L"Track name:", nm)) { doc.renameTrack(trackId, nm); refresh(); }
    }

    void onRDown(POINT p) {
        if (editorActive()) return;
        // Not mid-gesture: a menu would take the capture the left button's drag holds.
        if (mode != Mode::None) return;
        if (PtInRect(&rcLibrary, p)) {
            const CardLayout* cl = cardAt(p);
            if (cl) { clipContextMenu(cl->clipId, p); return; }
            libraryContextMenu(p); return;
        }
        if (PtInRect(&rcTimeline, p) && p.y >= rcTimeline.top + rulerH) {
            const PlacedLayout* pl = placedAt(p);
            if (pl) {
                // Read the identity out now: the menu is modal, and acting on it mutates
                // the track, so the layout entry `pl` points into is not safe afterwards.
                const int gTrack = pl->trackId, gIndex = pl->index, gClip = pl->clipId;
                HMENU m = CreatePopupMenu();
                AppendMenuW(m, MF_STRING, IDM_TL_EDIT, L"Open the clip in the editor…");
                AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
                AppendMenuW(m, MF_STRING, IDM_TL_GAP, L"Space before this clip…");
                AppendMenuW(m, MF_STRING, IDM_TL_CLOSEGAP, L"Close the space before this clip");
                AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
                AppendMenuW(m, MF_STRING | (rippleMode ? MF_CHECKED : 0), IDM_TL_RIPPLE,
                            L"Dragging a clip carries the later ones (Shift inverts)");
                AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
                if (const Clip* c = doc.project().findClip(gClip))
                    AppendMenuW(m, MF_STRING, IDM_TL_SETVOL,
                                (L"Set this clip's volume (now " + gainLabel(c->gain) + L")…").c_str());
                AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
                AppendMenuW(m, MF_STRING, IDM_TL_REMOVE, L"Remove from timeline");
                POINT sp = p; ClientToScreen(hwnd, &sp);
                int cmd = TrackPopupMenu(m, TPM_RETURNCMD, sp.x, sp.y, 0, hwnd, nullptr);
                DestroyMenu(m);
                if (cmd == IDM_TL_REMOVE) { doc.removePlaced(gTrack, gIndex, L"Remove clip from track"); afterHistory(); }
                else if (cmd == IDM_TL_EDIT) openClipEditor(gClip);
                else if (cmd == IDM_TL_GAP) editGapBefore(gTrack, gIndex);
                else if (cmd == IDM_TL_CLOSEGAP) setGapBefore(gTrack, gIndex, 0, L"Close space before clip");
                else if (cmd == IDM_TL_RIPPLE) toggleRippleMode();
                else if (cmd == IDM_TL_SETVOL) editClipVolume(gClip);
                return;
            }
            for (auto& tl : trackLays) {
                if (PtInRect(&tl.header, p) || PtInRect(&tl.lane, p)) { trackContextMenu(tl.trackId, p); return; }
            }
        }
    }

    void trackContextMenu(int trackId, POINT p) {
        const Track* t = doc.project().findTrack(trackId);
        if (!t) return;
        const auto& tracks = doc.project().tracks;
        int idx = 0;
        for (int i = 0; i < (int)tracks.size(); ++i) if (tracks[(size_t)i].id == trackId) idx = i;
        HMENU m = CreatePopupMenu();
        AppendMenuW(m, MF_STRING | (t->hidden ? MF_CHECKED : 0), IDM_TRK_HIDE, L"Hide its pictures");
        AppendMenuW(m, MF_STRING | (t->muted ? MF_CHECKED : 0), IDM_TRK_MUTE, L"Mute its sound");
        AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
        // Up is toward the front: the top track's pictures cover the ones below.
        AppendMenuW(m, MF_STRING | (idx > 0 ? 0 : MF_GRAYED), IDM_TRK_UP, L"Move up (in front)");
        AppendMenuW(m, MF_STRING | (idx + 1 < (int)tracks.size() ? 0 : MF_GRAYED), IDM_TRK_DOWN,
                    L"Move down (behind)");
        AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(m, MF_STRING, IDM_TRK_SETVOL,
                    (L"Set track volume (now " + gainLabel(t->gain) + L")…").c_str());
        AppendMenuW(m, MF_STRING, IDM_TRK_MIXVOL,
                    (L"Mix volume — all tracks (now " + gainLabel(doc.project().mixGain) + L")…").c_str());
        AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(m, MF_STRING, IDM_TRK_RENAME, L"Rename track…");
        AppendMenuW(m, MF_STRING | (tracks.size() > 1 ? 0 : MF_GRAYED), IDM_TRK_REMOVE, L"Remove track");
        POINT sp = p; ClientToScreen(hwnd, &sp);
        int cmd = TrackPopupMenu(m, TPM_RETURNCMD, sp.x, sp.y, 0, hwnd, nullptr);
        DestroyMenu(m);
        // Found again: the menu ran this window's messages, and `t` points into a vector.
        t = doc.project().findTrack(trackId);
        if (!t) return;
        const bool hidden = t->hidden, muted = t->muted;   // `t` may dangle past an edit
        if (cmd == IDM_TRK_HIDE) { doc.setTrackHidden(trackId, !hidden); viewerJumped = true; refresh(); }
        else if (cmd == IDM_TRK_MUTE) { doc.setTrackMuted(trackId, !muted); refresh(); }
        else if (cmd == IDM_TRK_UP || cmd == IDM_TRK_DOWN) {
            doc.moveTrack(trackId, cmd == IDM_TRK_UP ? -1 : 1); viewerJumped = true; clampScroll(); refresh();
        }
        else if (cmd == IDM_TRK_SETVOL) editTrackVolume(trackId);
        else if (cmd == IDM_TRK_MIXVOL) editMixVolume();
        else if (cmd == IDM_TRK_RENAME) renameTrack(trackId);
        else if (cmd == IDM_TRK_REMOVE) {
            if (doc.project().tracks.size() > 1) { doc.removeTrack(trackId); afterHistory(); }
        }
    }

    // Right-click on the empty library area: add media, sort the clip grid.
    void libraryContextMenu(POINT p) {
        HMENU m = CreatePopupMenu();
        AppendMenuW(m, MF_STRING, IDM_ADDMEDIA, L"Add media…");
        AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
        UINT flags = doc.project().library.size() > 1 ? MF_STRING : (MF_STRING | MF_GRAYED);
        AppendMenuW(m, flags, IDM_SORT_NAME, L"Sort clips by name (A–Z)");
        AppendMenuW(m, flags, IDM_SORT_TIME, L"Sort clips by time (oldest first)");
        POINT sp = p; ClientToScreen(hwnd, &sp);
        int cmd = TrackPopupMenu(m, TPM_RETURNCMD, sp.x, sp.y, 0, hwnd, nullptr);
        DestroyMenu(m);
        if (cmd == IDM_ADDMEDIA) addFiles();
        else if (cmd == IDM_SORT_NAME) { doc.sortLibrary(true);  clampScroll(); refresh(); }
        else if (cmd == IDM_SORT_TIME) { doc.sortLibrary(false); clampScroll(); refresh(); }
    }

    void clipContextMenu(int clipId, POINT p) {
        const Clip* self = doc.project().findClip(clipId);
        if (!self) return;
        HMENU m = CreatePopupMenu();
        const bool sel = selectionCovers(clipId);
        AppendMenuW(m, MF_STRING, IDM_EDIT, L"Open in editor (full window)…");
        AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(m, MF_STRING, IDM_PLAY, L"Play / Pause");
        AppendMenuW(m, MF_STRING | (canStopClip(clipId) ? 0 : MF_GRAYED), IDM_STOPCLIP, L"Stop");
        AppendMenuW(m, MF_STRING | (sel ? 0 : MF_GRAYED), IDM_PLAYSEL, L"Play selection");
        AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(m, MF_STRING | (sel ? 0 : MF_GRAYED), IDM_SAVESEL, L"New clip from selection");
        AppendMenuW(m, MF_STRING | (sel ? 0 : MF_GRAYED), IDM_CROP, L"Crop to selection");
        // The sound of the selection silenced, keeping its length and its pictures --
        // or brought back, where it was silenced before.
        // Not where the selection has no sound to mute (a still, a silent video).
        const SelSound ss = selectionSound(clipId);
        AppendMenuW(m, MF_STRING | (ss.any && !ss.allMuted ? 0 : MF_GRAYED), IDM_MUTESEL,
                    L"Mute sound in selection (keep pictures)");
        bool anyMuted = false;
        if (sel) for (const Segment& s : segs::slice(self->segments, selStart, selEnd)) anyMuted = anyMuted || s.muted;
        AppendMenuW(m, MF_STRING | (anyMuted ? 0 : MF_GRAYED), IDM_UNMUTESEL, L"Unmute sound in selection");
        AppendMenuW(m, MF_STRING | (sel ? 0 : MF_GRAYED), IDM_DELETESEL, L"Delete selection (close gap)");
        AppendMenuW(m, MF_STRING | (sel ? 0 : MF_GRAYED), IDM_CLEARSEL, L"Clear selection");
        AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
        // Edits live in the project; these are how they leave it as files. The file the
        // clip came from is never written to.
        const bool pictures = clipHasVideo(*self);
        AppendMenuW(m, MF_STRING | (pictures ? 0 : MF_GRAYED), IDM_EXPORTCLIP, L"Export clip to video file…");
        AppendMenuW(m, MF_STRING | (pictures && sel ? 0 : MF_GRAYED), IDM_EXPORTSEL,
                    L"Export selection to video file…");
        AppendMenuW(m, MF_STRING, IDM_EXPORTCLIPAUDIO, L"Export clip sound to audio file…");
        AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
        auto& tracks = doc.project().tracks;
        if (tracks.size() == 1) {
            AppendMenuW(m, MF_STRING, IDM_ADDTL_BASE, (L"Add to “" + tracks[0].name + L"”").c_str());
        } else if (!tracks.empty()) {
            HMENU sub = CreatePopupMenu();
            for (int i = 0; i < (int)tracks.size() && i < 99; ++i)
                AppendMenuW(sub, MF_STRING, IDM_ADDTL_BASE + i, tracks[(size_t)i].name.c_str());
            AppendMenuW(m, MF_POPUP, (UINT_PTR)sub, L"Add to track");
        }
        AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
        if (isStillClip(*self))
            AppendMenuW(m, MF_STRING, IDM_STILLLEN,
                        (L"Picture length (now " + fmtTime(self->durationSec()) + L")…").c_str());
        AppendMenuW(m, MF_STRING, IDM_SETVOL, (L"Set volume (now " + gainLabel(self->gain) + L")…").c_str());
        if (!missingSources(*self).empty())
            AppendMenuW(m, MF_STRING, IDM_LOCATE, L"Locate the missing file…");
        AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(m, MF_STRING, IDM_RENAME, L"Rename…");
        AppendMenuW(m, MF_STRING, IDM_DELETE, L"Delete clip");

        POINT sp = p; ClientToScreen(hwnd, &sp);
        int cmd = TrackPopupMenu(m, TPM_RETURNCMD, sp.x, sp.y, 0, hwnd, nullptr);
        DestroyMenu(m);
        if (cmd == 0) return;
        if (cmd == IDM_EDIT) openClipEditor(clipId);
        else if (cmd == IDM_PLAY) togglePlayClip(clipId);
        else if (cmd == IDM_STOPCLIP) stopClip(clipId);
        else if (cmd == IDM_PLAYSEL) playSelection();
        else if (cmd == IDM_SAVESEL) saveSelectionAsClip();
        else if (cmd == IDM_CROP) cropSelection();
        else if (cmd == IDM_MUTESEL) muteSelection(clipId, true);
        else if (cmd == IDM_UNMUTESEL) muteSelection(clipId, false);
        else if (cmd == IDM_DELETESEL) deleteSelection(clipId);
        else if (cmd == IDM_CLEARSEL) {
            selhist::Sel prev = curSel();
            selClipId = -1; selStart = selEnd = 0;
            recordSelChange(prev); refresh();      // undoable, like the editor's Clear selection
        }
        else if (cmd == IDM_EXPORTCLIP) exportClipVideo(clipId, false);
        else if (cmd == IDM_EXPORTSEL) exportClipVideo(clipId, true);
        else if (cmd == IDM_EXPORTCLIPAUDIO) exportSound(clipId);
        else if (cmd == IDM_STILLLEN) editStillLength(clipId);
        else if (cmd == IDM_SETVOL) editClipVolume(clipId);
        else if (cmd == IDM_LOCATE) locateSources(clipId);
        else if (cmd == IDM_RENAME) renameClip(clipId);
        else if (cmd == IDM_DELETE) deleteClipConfirm(clipId);
        else if (cmd >= IDM_ADDTL_BASE && cmd < IDM_TL_REMOVE) addToTrack(clipId, cmd - IDM_ADDTL_BASE);
    }
    // Place a clip at the end of track `idx`, show where it went and say so.
    void addToTrack(int clipId, int idx) {
        const auto& tracks = doc.project().tracks;
        const Clip* c = doc.project().findClip(clipId);
        if (!c || idx < 0 || idx >= (int)tracks.size()) return;
        int64_t start = 0;
        for (auto& pc : tracks[(size_t)idx].clips) start = std::max(start, pc.endFrame());
        // Everything needed after the edit is copied out first: placing writes through
        // the tracks vector, and the Clip lives in the library vector.
        const int trackId = tracks[(size_t)idx].id;
        const std::wstring trackName = tracks[(size_t)idx].name;
        const std::wstring clipName = c->name;
        const int64_t len = c->frames();
        doc.placeClip(trackId, clipId, start, placeDesc(clipName, trackId));
        revealPlacement(trackId, start, start + len);
        toast(L"Added ‘" + clipName + L"’ to " + trackName + L" at " + fmtTime((double)start / kRate));
    }

    void deleteClipConfirm(int clipId) {
        const Clip* c = doc.project().findClip(clipId);
        if (!c) return;
        if (MessageBoxW(hwnd, (L"Delete clip \"" + c->name + L"\"?\nThis also removes it from any tracks. "
                               L"The file it came from isn't touched.").c_str(),
                        L"Delete clip", MB_YESNO | MB_ICONQUESTION) == IDYES) {
            if (previewClipId == clipId || editClipId == clipId) { closeClipEditor(); stopAll(); }
            doc.removeClip(clipId); afterHistory();
        }
    }

    void handleTB(int id) {
        switch (id) {
        case TB_ADD: addFiles(); break;
        case TB_TRACK: addTrackAndReveal(); break;
        case TB_EXPORT: exportTimeline(); break;
        case TB_PLAYALL: playAll(); break;
        case TB_STOP: stopToStart(); break;
        case TB_UNDO: doUndo(); break;
        case TB_REDO: doRedo(); break;
        case TB_HISTORY: showHistory(); break;
        }
    }

    // --------------------------------------------------------- menu bar
    void buildMenu() {
        HMENU bar = CreateMenu();
        HMENU file = CreatePopupMenu();
        AppendMenuW(file, MF_STRING, IDC_NEWPROJ, L"New Project\tCtrl+N");
        AppendMenuW(file, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(file, MF_STRING, IDC_ADDFILES, L"Add Media…\tCtrl+O");
        AppendMenuW(file, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(file, MF_STRING, IDC_OPENPROJ, L"Open Project…");
        AppendMenuW(file, MF_STRING, IDC_SAVEPROJ, L"Save Project\tCtrl+S");
        AppendMenuW(file, MF_STRING, IDC_SAVEPROJAS, L"Save Project As…");
        AppendMenuW(file, MF_STRING, IDC_ASSOC, L"Open .vcep projects with this app when double-clicked");
        AppendMenuW(file, MF_STRING | (saveHistory ? MF_CHECKED : 0), IDC_SAVEHISTORY,
                    L"Store the edit history in project files");
        AppendMenuW(file, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(file, MF_STRING, IDC_EXPORTVIDEO, L"Export Video…\tCtrl+E");
        AppendMenuW(file, MF_STRING, IDC_EXPORTAUDIO, L"Export Sound…");
        AppendMenuW(file, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(file, MF_STRING, IDC_EXIT, L"Exit");
        AppendMenuW(bar, MF_POPUP, (UINT_PTR)file, L"File");
        fileMenu = file;

        HMENU edit = CreatePopupMenu();
        AppendMenuW(edit, MF_STRING, IDC_UNDO, L"Undo\tCtrl+Z");
        AppendMenuW(edit, MF_STRING, IDC_REDO, L"Redo\tCtrl+Shift+Z");
        AppendMenuW(edit, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(edit, MF_STRING, IDC_HISTORY, L"History…\tCtrl+H");
        AppendMenuW(bar, MF_POPUP, (UINT_PTR)edit, L"Edit");

        HMENU track = CreatePopupMenu();
        AppendMenuW(track, MF_STRING, IDC_ADDTRACK, L"Add Track");
        AppendMenuW(track, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(track, MF_STRING, IDC_MIXVOL, L"Mix volume (all tracks)…");
        AppendMenuW(bar, MF_POPUP, (UINT_PTR)track, L"Track");

        HMENU arrange = CreatePopupMenu();
        AppendMenuW(arrange, MF_STRING | (rippleMode ? MF_CHECKED : 0), IDC_RIPPLEMODE,
                    L"Ripple drag: a clip carries the later ones\tShift");
        AppendMenuW(arrange, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(arrange, MF_STRING, IDC_FORMAT, L"Project picture (size and frame rate)…");
        AppendMenuW(bar, MF_POPUP, (UINT_PTR)arrange, L"Arrange");

        HMENU help = CreatePopupMenu();
        AppendMenuW(help, MF_STRING, IDC_CONTROLS, L"Controls…");
        AppendMenuW(bar, MF_POPUP, (UINT_PTR)help, L"Help");

        SetMenu(hwnd, bar);
    }

    // Reachable from two places (the Arrange menu and a placed clip's right-click
    // menu), so the tick and the toast both live here.
    void toggleRippleMode() {
        rippleMode = !rippleMode;
        CheckMenuItem(GetMenu(hwnd), IDC_RIPPLEMODE, MF_BYCOMMAND | (rippleMode ? MF_CHECKED : MF_UNCHECKED));
        toast(rippleMode ? L"Dragging a clip now carries the later ones — hold Shift for just the one"
                         : L"Dragging a clip now moves just that one — hold Shift to carry the later ones");
        refresh();
    }

    // Arrange > Project picture: the size and frame rate the timeline is made at.
    void editFormat() {
        VideoFormat f = doc.effectiveFormat();
        if (!dlg::videoFormat(hwnd, f,
                L"The timeline is shown and exported at this size and frame rate. A clip of another "
                L"shape is fitted inside it, with black around it."))
            return;
        wchar_t d[96];
        swprintf(d, 96, L"Set the project picture to %d × %d at %s fps", f.width, f.height,
                 tb::fpsText(f.fpsNum, f.fpsDen).c_str());
        if (doc.setFormat(f, d)) { viewerJumped = true; refresh(); }
    }

    void onCommand(int id) {
        switch (id) {
        case IDC_ADDFILES: addFiles(); break;
        case IDC_NEWPROJ: newProject(); break;
        case IDC_OPENPROJ: openProjectFile(); break;
        case IDC_SAVEPROJ: saveProjectFile(); break;
        case IDC_SAVEPROJAS: saveProjectAs(); break;
        case IDC_EXPORTVIDEO: exportTimeline(); break;
        case IDC_EXPORTAUDIO: exportSound(-1); break;
        case IDC_EXIT: SendMessageW(hwnd, WM_CLOSE, 0, 0); break;
        case IDC_UNDO: doUndo(); break;
        case IDC_REDO: doRedo(); break;
        case IDC_HISTORY: showHistory(); break;
        case IDC_ADDTRACK: addTrackAndReveal(); break;
        case IDC_MIXVOL: editMixVolume(); break;
        case IDC_CONTROLS: showControls(); break;
        case IDC_RIPPLEMODE: toggleRippleMode(); break;
        case IDC_SAVEHISTORY: toggleSaveHistory(); break;
        case IDC_ASSOC: toggleProjectAssociation(); break;
        case IDC_FORMAT: editFormat(); break;
        }
    }

    // The mouse capture went elsewhere while a gesture held it: the button's release
    // will never reach us, so the gesture is cancelled as Esc would cancel it, and
    // one that can't be (zoom, scrolling) just ends.
    void onCaptureLost(HWND to) {
        if (to == hwnd) return;
        scrubClipId = -1;
        if (editorActive()) {
            if (isEditorScrub(mode)) { mode = Mode::None; refresh(); return; }
            if (editDrag != 0) cancelDrag();
            return;
        }
        if (mode == Mode::None) return;
        if (!cancelDrag()) { mode = Mode::None; dragged = false; refresh(); }
    }

    // --------------------------------------------------------- keyboard
    // Esc abandons the gesture in progress and puts things back as they were when it
    // started. Returns false when no such drag was running.
    bool cancelDrag() {
        scrubClipId = -1;
        if (editorActive()) {
            // A scrub along the viewer's bar or the ruler just ends where it is (a seek
            // has nothing to put back), rather than Esc closing the editor under a held
            // button, which would leave the scrub running in the main window.
            if (isEditorScrub(mode)) {
                mode = Mode::None;
                if (GetCapture() == hwnd) ReleaseCapture();
                refresh();
                return true;
            }
            if (editDrag == 0) return false;    // main sweep, or either fine-tune strip
            editDrag = 0; mainEdgeDrag = false;
        } else {
            if (isVolumeDrag(mode)) {
                const Mode m = mode;
                mode = Mode::None;
                finishVolumeDrag(m, false);
                if (GetCapture() == hwnd) ReleaseCapture();
                dragged = false;
                refresh();
                return true;
            }
            if (mode != Mode::WaveSelect && mode != Mode::CardDrag && mode != Mode::ClipMove)
                return false;
            mode = Mode::None; waveEdgeDrag = false; rippleDrag = rippleShift = false;
        }
        selClipId = selSaveClipId; selStart = selSaveStart; selEnd = selSaveEnd;
        if (GetCapture() == hwnd) ReleaseCapture();
        dragged = false;
        viewerJumped = true;
        refresh();
        return true;
    }

    void onKey(WPARAM k) {
        bool ctrl = GetKeyState(VK_CONTROL) & 0x8000;
        bool shift = GetKeyState(VK_SHIFT) & 0x8000;
        // A frame back or on, in whatever the viewer shows.
        if (!ctrl && (k == VK_OEM_COMMA || k == VK_OEM_PERIOD)) { stepFrame(k == VK_OEM_PERIOD ? 1 : -1); return; }
        if (editorActive()) {
            if (k == VK_ESCAPE) { if (!cancelDrag()) closeClipEditor(); return; }
            if (k == VK_SPACE) {
                togglePreview(editClipId, previewClipId == editClipId && previewIsSel, false);
                return;
            }
            if (k == VK_LEFT || k == VK_RIGHT) { stepFrame(k == VK_RIGHT ? 1 : -1); return; }
            if (ctrl && (k == 'Z')) { if (shift) doRedo(); else doUndo(); return; }
            if (ctrl && (k == 'Y')) { doRedo(); return; }
            return;
        }
        if (k == VK_ESCAPE) { cancelDrag(); return; }
        if (ctrl && (k == 'Z')) { if (shift) doRedo(); else doUndo(); return; }
        if (ctrl && (k == 'Y')) { doRedo(); return; }
        if (ctrl && (k == 'S')) { saveProjectFile(); return; }
        if (ctrl && (k == 'O')) { addFiles(); return; }
        if (ctrl && (k == 'N')) { newProject(); return; }
        if (ctrl && (k == 'H')) { showHistory(); return; }
        if (ctrl && (k == 'E')) { exportTimeline(); return; }
        if (k == VK_SPACE) {
            if (previewClipId >= 0 && !timelinePlaying) togglePlayClip(previewClipId);
            else playAll();
            return;
        }
        const int step = std::max(S(24), tlLaneVisW() / 12);
        const int page = std::max(step, tlLaneVisW() - S(40));
        if (k == VK_LEFT)  { scrollTimelineBy(-(ctrl ? page : step)); return; }
        if (k == VK_RIGHT) { scrollTimelineBy(  ctrl ? page : step);  return; }
        if (k == VK_PRIOR) { scrollTimelineBy(-page); return; }
        if (k == VK_NEXT)  { scrollTimelineBy( page); return; }
        if (k == VK_HOME)  { scrollTimelineTo(0); return; }
        if (k == VK_END)   { scrollTimelineTo(INT_MAX); return; }
    }

    void onWheel(POINT p, int delta, bool ctrl, bool shift) {
        ScreenToClient(hwnd, &p);
        if (editorActive()) { edWheel(p, delta); return; }
        if (PtInRect(&rcLibrary, p)) {
            libScroll -= delta / 2; clampScroll(); refresh(); return;
        }
        if (PtInRect(&rcTimeline, p)) {
            bool overHeader = p.x < rcTimeline.left + trackHeaderW;
            if (ctrl) {
                const int ax = std::max(0, std::min(tlLaneVisW(), (int)p.x - (int)(rcTimeline.left + trackHeaderW)));
                zoomAbout(pxPerSec * (delta > 0 ? 1.15 : 1 / 1.15), layout::anchorAtPixel(tlScrollX, ax, pxPerFrame()));
                followPlayhead = false;
            } else if (shift || overHeader) {
                tlScrollY -= delta / 2;
            } else {
                tlScrollX -= delta; followPlayhead = false;
            }
            clampScroll(); refresh();
        }
    }

    // --------------------------------------------------------- timer / events
    // The playhead and the picture animate, so the timer runs fast enough for them to
    // look continuous while something plays and drops back to the idle rate when
    // nothing does. 15 ms, not 16: WM_TIMER rounds a period up to whole system ticks
    // (~15.6 ms), so 16 would wait two of them.
    void setTimerRate(bool playing) {
        if (playing == timerFast) return;
        timerFast = playing;
        SetTimer(hwnd, 1, playing ? 15 : 33, nullptr);
    }

    void onTimer() {
        if (projectModified() != lastTitleDirty) { lastTitleDirty = projectModified(); setTitle(); }
        if (toastExpired()) { toastText.clear(); refresh(); }
        if (!flashIds.empty() && (int)(GetTickCount() - flashUntil) >= 0) { flashIds.clear(); refresh(); }
        const bool playing = engine.isPlaying();
        // Starting or stopping -- reaching the end included -- changes the play buttons
        // and the viewer's header, which refreshPlaying leaves alone.
        if (playing != timerFast) refresh();
        setTimerRate(playing);   // without a device it plays on a silent clock: still moving
        if (playing) {
            const uint64_t fp = timelinePlaying ? timelineFingerprint() : 0;
            syncTimelineSource(fp);
            syncPreviewSource();
            syncPlaybackGains(fp);
            if (timelinePlaying) { playheadFrame = engine.position(); followPlayheadIfPlaying(); }
            else if (previewClipId >= 0) previewCursor = engine.position();
            refreshPlaying();
        }
        updateViewer();
        if (playing) pollViewerFrame();
    }
    // More of a file has been read: draw it, and use its sound if it is playing.
    void onMedia() {
        if (store.drain()) { viewerJumped = true; refresh(); }
    }
    PlaybackEngine::DeviceStatus outputShown;
    bool outputTold = false;
    void onDeviceChanged(bool atStartup = false) {
        const PlaybackEngine::DeviceStatus s = engine.deviceStatus();
        const bool same = outputTold && s.open == outputShown.open && s.name == outputShown.name &&
                          s.none == outputShown.none && s.problem == outputShown.problem;
        outputTold = true;
        outputShown = s;
        if (same || (atStartup && s.open)) return;
        if (s.open)
            toast(L"Audio output: " + (s.name.empty() ? std::wstring(L"the default device") : s.name));
        else if (s.none)
            toast(L"No audio output device", L"Playing in silence until one is connected");
        else
            toast(L"Audio output unavailable", s.problem);
    }
    void onPlayEnd() {
        // Source drained -- unless the engine has been set going again since.
        if (engine.isPlaying()) return;
        if (timelinePlaying) {
            timelinePlaying = false;
            playheadFrame = transport::timelineRestAtEnd(doc.project().timelineLengthFrames());
        }
        else if (previewClipId >= 0) previewCursor = previewEnd;
        viewerJumped = true;
        refresh();
    }
};
// ----------------------------------------------------------------- window plumbing
static App* g_app = nullptr;
static void saveWindowPlacement(HWND hwnd);   // defined below (registry persistence)

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    App* a = (App*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
    // Counted for App::readyForLaunch, whichever way this call returns.
    struct CallDepth {
        int* depth;
        explicit CallDepth(App* app) : depth(app ? &app->wndProcDepth : nullptr) { if (depth) ++*depth; }
        ~CallDepth() { if (depth) --*depth; }
    } callDepth(a);
    // A command line handed over by a copy that has just started (handToRunningCopy).
    // A registered message, so not a case below. Answered at once, since the sender
    // may be waiting on it, and only queued: opening a project may first ask about
    // unsaved changes. A request of its own rather than added to one waiting, so it is
    // opened as the double-click it was.
    if (a && msg != 0 && msg == handoff::message()) {
        std::optional<std::vector<std::wstring>> files = handoff::claim(wp, lp, hwnd);
        if (!files || files->empty()) return FALSE;   // not ours: already taken, or given up on
        a->launchQueue.push_back(std::move(*files));
        // Wakes the main loop, which a sent message doesn't (GetMessage handles it
        // without returning).
        PostMessageW(hwnd, WM_APP_LAUNCH, 0, 0);
        return TRUE;
    }
    switch (msg) {
    case WM_CREATE: {
        auto* cs = (CREATESTRUCTW*)lp;
        a = (App*)cs->lpCreateParams;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)a);
        a->hwnd = hwnd;
        UINT dpi = GetDpiForWindow(hwnd);
        a->sc = dpi / 96.0f;
        a->makeFonts();
        a->buildMenu();
        a->setTitle();
        a->computeLayout();
        a->makeTooltips();
        setWindowIcons(hwnd);
        SetTimer(hwnd, 1, 33, nullptr);    // idle rate; onTimer speeds it up while playing
        return 0;
    }
    case WM_SIZE:
        a->computeLayout(); a->updateTooltipRects(); a->clampScroll();
        a->revealPending();   // clips added while it was minimized
        a->refresh();
        return 0;
    case WM_NOTIFY:
        if (a && ((NMHDR*)lp)->code == TTN_GETDISPINFOW && ((NMHDR*)lp)->hwndFrom == a->tip) {
            auto* di = (NMTTDISPINFOW*)lp;
            a->tipText = a->tooltipFor((int)di->hdr.idFrom);
            di->lpszText = (LPWSTR)a->tipText.c_str();
            return 0;
        }
        break;
    case WM_GETMINMAXINFO: {
        // Never narrower than one card and the space beside it. A card is never
        // narrower than its controls (layout::cardMetrics), so a narrower library would
        // cut its right side -- its x among it -- off. Both the card and the frame are
        // measured at the window's DPI as it is now: App::sc follows only once
        // WM_DPICHANGED has been handled, which a move between monitors precedes.
        UINT dpi = GetDpiForWindow(hwnd);
        if (dpi == 0) dpi = 96;
        const layout::CardMetrics cm = layout::cardMetrics(dpi / 96.0f);
        // One card beside the narrowest viewer, and the splitter between them.
        RECT r = { 0, 0, cm.minW + 2 * cm.pad + MulDiv(260 + 6, (int)dpi, 96), MulDiv(560, (int)dpi, 96) };
        AdjustWindowRectExForDpi(&r, (DWORD)GetWindowLongPtrW(hwnd, GWL_STYLE), TRUE,
                                 (DWORD)GetWindowLongPtrW(hwnd, GWL_EXSTYLE), dpi);
        auto* mm = (MINMAXINFO*)lp;
        mm->ptMinTrackSize.x = std::max<LONG>(mm->ptMinTrackSize.x, r.right - r.left);
        mm->ptMinTrackSize.y = std::max<LONG>(mm->ptMinTrackSize.y, r.bottom - r.top);
        return 0;
    }
    case WM_DPICHANGED: {
        a->sc = LOWORD(wp) / 96.0f; a->makeFonts();
        setWindowIcons(hwnd);
        RECT* pr = (RECT*)lp;
        SetWindowPos(hwnd, nullptr, pr->left, pr->top, pr->right - pr->left, pr->bottom - pr->top,
            SWP_NOZORDER | SWP_NOACTIVATE);
        a->computeLayout(); a->updateTooltipRects(); a->refresh(); return 0;
    }
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: {
        // The region itself, not just its bounds (ps.rcPaint): a tick invalidates
        // strips in the toolbar, the viewer and the timeline, whose bounds are most
        // of the window. A paint the system asks for without one (a PrintWindow, say)
        // gets the bounds.
        HRGN upd = CreateRectRgn(0, 0, 0, 0);
        const int kind = GetUpdateRgn(hwnd, upd, FALSE);
        PAINTSTRUCT ps; HDC hdc = BeginPaint(hwnd, &ps);
        if (kind == NULLREGION || kind == ERROR) SetRectRgn(upd, ps.rcPaint.left, ps.rcPaint.top, ps.rcPaint.right, ps.rcPaint.bottom);
        RECT rc; GetClientRect(hwnd, &rc);
        a->computeLayout();
        a->updateTooltipRects();
        // What the viewer shows may have changed since the last tick (a click that
        // seeked, a drag): tell the player before drawing what it has.
        a->updateViewer();
        a->paint(hdc, rc, upd, ps.rcPaint);
        DeleteObject(upd);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_SETCURSOR:
        if (a && LOWORD(lp) == HTCLIENT) {
            if (a->draggingSelEdge() || a->mode == Mode::SplitDrag) { SetCursor(LoadCursor(nullptr, IDC_SIZEWE)); return TRUE; }
            if (a->draggingCard())   { SetCursor(LoadCursor(nullptr, IDC_SIZEALL)); return TRUE; }
            POINT cp; GetCursorPos(&cp); ScreenToClient(hwnd, &cp);
            if (a->overSelEdge(cp) || a->overSplitter(cp)) { SetCursor(LoadCursor(nullptr, IDC_SIZEWE)); return TRUE; }
            if (a->overCardDragHandle(cp)) { SetCursor(LoadCursor(nullptr, IDC_SIZEALL)); return TRUE; }
        }
        break;
    // The modifier state comes from the message itself (MK_SHIFT), not from
    // GetKeyState: the latter is only synchronised with the messages this
    // thread has already pulled off its queue, so a Shift held down before the
    // window had focus can read as up.
    case WM_LBUTTONDOWN: a->onLDown({ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) }, false,
                                    (GET_KEYSTATE_WPARAM(wp) & MK_SHIFT) != 0); return 0;
    case WM_LBUTTONDBLCLK: a->onLDown({ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) }, true,
                                      (GET_KEYSTATE_WPARAM(wp) & MK_SHIFT) != 0); return 0;
    case WM_MOUSEMOVE: a->onMouseMove({ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) },
                                      (GET_KEYSTATE_WPARAM(wp) & MK_SHIFT) != 0); return 0;
    case WM_LBUTTONUP: a->onLUp({ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) }); return 0;
    case WM_RBUTTONDOWN: a->onRDown({ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) }); return 0;
    case WM_CAPTURECHANGED: if (a) a->onCaptureLost((HWND)lp); return 0;
    case WM_MOUSEWHEEL:
        a->onWheel({ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) }, GET_WHEEL_DELTA_WPARAM(wp),
                   (GET_KEYSTATE_WPARAM(wp) & MK_CONTROL) != 0,
                   (GET_KEYSTATE_WPARAM(wp) & MK_SHIFT) != 0);
        return 0;
    case WM_KEYDOWN:
        // Shift pressed after the drag started still counts, even if the
        // pointer never moves again.
        if (wp == VK_SHIFT) { a->latchRippleShift(); return 0; }
        a->onKey(wp); return 0;
    case WM_COMMAND: if (HIWORD(wp) == 0 && lp == 0) { a->onCommand(LOWORD(wp)); return 0; } break;
    case WM_TIMER:
        if (wp == kBoxTimer) {
            // The viewer's size has settled: decode to fit it.
            KillTimer(hwnd, kBoxTimer);
            a->player.setBox(a->boxW, a->boxH);
            a->viewerJumped = true;
            a->updateViewer();
            return 0;
        }
        a->onTimer();
        return 0;
    // More of a file has been read, or a frame decoded: draw it.
    case WM_APP_MEDIA: if (a) a->onMedia(); return 0;
    case WM_APP_FRAME:
        if (a) InvalidateRect(hwnd, a->editorActive() ? &a->edViewer : &a->rcViewer, FALSE);
        return 0;
    // Only wakes the main loop, which opens what is queued itself once it can
    // (App::openLaunchRequests). Dispatched by a modal loop, it changes nothing.
    case WM_APP_LAUNCH: return 0;
    // Only for the File menu: every context menu and the system menu come here too,
    // and the shell's association lookup isn't free.
    case WM_INITMENUPOPUP:
        if (a && (HMENU)wp == a->fileMenu && !HIWORD(lp)) a->setAssocCheck(assoc::projectsOpenHere(a->exe));
        break;
    case WM_APP_PLAYEND: a->onPlayEnd(); return 0;
    case WM_APP_DEVICE: if (a) a->onDeviceChanged(); return 0;
    case WM_CLOSE:
        if (a && !a->confirmDiscardChanges()) return 0;  // user cancelled exit
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY: saveWindowPlacement(hwnd); setWindowIcons(hwnd, true); PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// ---- window size/state persistence (HKCU\Software\VideoClipEditor) ----------

static bool loadWindowPlacement(WINDOWPLACEMENT& wp) {
    HKEY k;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRegKey, 0, KEY_READ, &k) != ERROR_SUCCESS) return false;
    WINDOWPLACEMENT tmp{}; DWORD sz = sizeof(tmp), type = 0;
    LONG r = RegQueryValueExW(k, L"WindowPlacement", nullptr, &type, (LPBYTE)&tmp, &sz);
    RegCloseKey(k);
    if (r != ERROR_SUCCESS || type != REG_BINARY || sz != sizeof(WINDOWPLACEMENT)) return false;
    wp = tmp; wp.length = sizeof(wp);   // as saved: startupPlacement decides how to show it
    return true;
}

static void saveWindowPlacement(HWND hwnd) {
    WINDOWPLACEMENT wp{}; wp.length = sizeof(wp);
    if (!GetWindowPlacement(hwnd, &wp)) return;
    HKEY k;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kRegKey, 0, nullptr, 0, KEY_WRITE, nullptr, &k, nullptr) != ERROR_SUCCESS) return;
    RegSetValueExW(k, L"WindowPlacement", 0, REG_BINARY, (const BYTE*)&wp, sizeof(wp));
    RegCloseKey(k);
}

static const wchar_t* kMainClass = L"VideoClipEditorMain";

// Held by every copy from the start of runApp until its main window exists, so that
// whether a copy is running has one answer: a copy started while another is still
// starting (double-clicking again because the first is slow to appear) waits for
// that one's window instead of finding none and opening the same project itself. A
// copy that dies while starting leaves it abandoned, which still passes it on.
class StartupLock {
public:
    StartupLock() : h(CreateMutexW(nullptr, FALSE, L"Local\\VideoClipEditor.Startup")) {}
    ~StartupLock() { release(); if (h) CloseHandle(h); }
    StartupLock(const StartupLock&) = delete;
    StartupLock& operator=(const StartupLock&) = delete;
    // Waits up to `ms` for it. True if it is held now (or there is none to hold).
    bool acquire(DWORD ms) {
        if (!h || held) return true;
        const DWORD w = WaitForSingleObject(h, ms);
        held = w == WAIT_OBJECT_0 || w == WAIT_ABANDONED;
        return held;
    }
    void release() { if (held) { ReleaseMutex(h); held = false; } }
private:
    HANDLE h;
    bool held = false;
};

// Every running copy's main window, frontmost first.
static std::vector<HWND> runningCopies() {
    std::vector<HWND> found;
    EnumWindows([](HWND w, LPARAM out) -> BOOL {
        wchar_t cls[64];
        if (GetClassNameW(w, cls, 64) && wcscmp(cls, kMainClass) == 0)
            ((std::vector<HWND>*)out)->push_back(w);
        return TRUE;
    }, (LPARAM)&found);
    return found;
}

// The files of a request as a message names them: the first, and how many more.
static std::wstring describeFiles(const std::vector<std::wstring>& files) {
    std::wstring s = L"\u201C" + std::wstring(PathFindFileNameW(files[0].c_str())) + L"\u201D";
    if (files.size() > 1)
        s += L" and " + std::to_wstring(files.size() - 1) + (files.size() == 2 ? L" other file" : L" other files");
    return s;
}

static void bringForward(HWND w) {
    if (IsIconic(w)) ShowWindow(w, SW_RESTORE);
    SetForegroundWindow(w);   // allowed: the user just started this process
}

// What a copy started with files did with them.
enum class HandOff {
    Taken,       // another copy has them: exit
    OpenHere,    // no copy could take them, or the user chose a new window: start normally
    Cancelled,   // the user stopped waiting and doesn't want them opened: exit
};

// How long a copy waits without a word before saying what it is waiting for.
static const DWORD kQuietWaitMs = 1500;

// A copy started with files while another is running hands them over and exits.
// Double-clicking a project that is already open has to bring that window forward,
// not open the same file in a second copy -- each would save over the other without
// a word. `files` are absolute paths (launchFiles). Takes `lock`; returns OpenHere
// holding it, unless the user chose to open without waiting for another copy.
//
// A copy still starting is waited for (see StartupLock), and so is one busy with a
// long job (an export, a big project): it answers once it is done, and
// opening here instead would put the project in two windows. After kQuietWaitMs a
// window says what it is waiting for and lets the user stop waiting -- open the files
// in a new window anyway, or not at all. Stopping is safe even with the message on
// its way, because the request carries a ticket (handoff.h) and only one side wins it.
static HandOff handToRunningCopy(const std::vector<std::wstring>& files, StartupLock& lock) {
    // Takes the lock, saying so if it has to wait. Without files there is nothing to
    // hand over, so not for long: holding it only helps a copy with files that starts
    // next to find this one's window.
    auto waitForStartup = [&]() -> std::optional<HandOff> {
        if (lock.acquire(kQuietWaitMs)) return std::nullopt;
        if (files.empty()) return HandOff::OpenHere;
        switch (dlg::waitForOtherCopy(
                    L"Video Clip Editor is still starting in another window. " + describeFiles(files) +
                        L" will open there once it\u2019s ready.",
                    [&] { return lock.acquire(0); })) {
        case dlg::WaitChoice::Done: return std::nullopt;
        case dlg::WaitChoice::OpenHere: return HandOff::OpenHere;
        case dlg::WaitChoice::DontOpen: break;
        }
        return HandOff::Cancelled;
    };
    if (auto stop = waitForStartup()) return *stop;
    if (files.empty()) return HandOff::OpenHere;
    std::vector<HWND> refused;   // copies that won't or can't take them
    for (;;) {
        std::vector<HWND> copies;
        for (HWND w : runningCopies())
            if (std::find(refused.begin(), refused.end(), w) == refused.end()) copies.push_back(w);
        if (copies.empty()) return HandOff::OpenHere;
        const UINT msg = handoff::message();
        handoff::Ticket ticket(files);
        if (!msg || !ticket.valid()) return HandOff::OpenHere;
        lock.release();   // not held while waiting for an answer, which can take a while
        // Every copy is offered them before any is waited for: a busy one in front
        // mustn't keep a free one behind it from taking them at once.
        std::vector<HWND> busy;   // timed out, with the ticket posted to them
        for (HWND other : copies) {
            DWORD_PTR answer = 0;
            SetLastError(ERROR_SUCCESS);
            if (SendMessageTimeoutW(other, msg, ticket.wparam(), ticket.lparam(), SMTO_NORMAL,
                                    kQuietWaitMs, &answer)) {
                if (answer == TRUE) { bringForward(other); return HandOff::Taken; }
                refused.push_back(other);   // an older build, which doesn't know the message
            } else if (GetLastError() != ERROR_TIMEOUT) {   // never reached it: elevated, or closed
                refused.push_back(other);
            } else if (PostMessageW(other, msg, ticket.wparam(), ticket.lparam())) {
                // Busy. Windows drops the sent message now that this has stopped
                // waiting for it, so it is posted too: that one waits in the queue until
                // the copy is free.
                busy.push_back(other);
            } else {
                refused.push_back(other);   // its queue won't take it: nothing to wait for
            }
            // A busy one may have got to it while the next was tried.
            if (HWND by = ticket.claimant()) { bringForward(by); return HandOff::Taken; }
        }
        if (!busy.empty()) {
            auto allGone = [&] {
                for (HWND w : busy) if (IsWindow(w)) return false;
                return true;
            };
            const dlg::WaitChoice c = dlg::waitForOtherCopy(
                L"Video Clip Editor is busy in another window. " + describeFiles(files) +
                    L" will open there as soon as it has finished.\n\nOpening in a new window "
                    L"instead could put a project in two windows, each saving over the other.",
                [&] { return ticket.claimant() != nullptr || allGone(); });
            // Whatever was chosen, one may have taken them in the meantime.
            if (!ticket.abandon()) { bringForward(ticket.claimant()); return HandOff::Taken; }
            if (c == dlg::WaitChoice::DontOpen) return HandOff::Cancelled;
            if (c == dlg::WaitChoice::OpenHere) { lock.acquire(0); return HandOff::OpenHere; }
            // They all closed without taking them.
        }
        // None of these took them. Look again: another copy may be starting, or running.
        if (auto stop = waitForStartup()) return *stop;
    }
}

// Whether process `pid` has a main window of the app.
static bool hasMainWindow(DWORD pid) {
    for (HWND w : runningCopies()) {
        DWORD owner = 0;
        GetWindowThreadProcessId(w, &owner);
        if (owner == pid) return true;
    }
    return false;
}

// Start another copy of the app to open `files`, and wait until it has its window or
// has handed the files to another copy and gone (a minute at most), so that copies
// started one after another hand their files on in that order. Merely ready for
// input isn't enough: a copy waiting for another to finish starting is ready for
// input in its waiting window, before it holds the startup lock, and the next copy
// started would then race it for the lock. False if it couldn't be started.
static bool startCopy(const std::vector<std::wstring>& files) {
    const std::wstring exe = exePath();
    std::wstring cmd = L"\"" + exe + L"\" " + launch::commandLine(files);
    STARTUPINFOW si{}; si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exe.c_str(), &cmd[0], nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi))
        return false;
    for (int waited = 0; waited < 60000; waited += 50)
        if (WaitForSingleObject(pi.hProcess, 50) != WAIT_TIMEOUT || hasMainWindow(pi.dwProcessId)) break;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

int runApp(HINSTANCE hInst, int nCmdShow, const std::vector<std::wstring>& args) {
    // Before any window, the hand-off's waiting window included. Tooltips are a "bar"
    // class; the export's progress window has a progress bar.
    INITCOMMONCONTROLSEX icc{ sizeof(icc), ICC_STANDARD_CLASSES | ICC_BAR_CLASSES | ICC_PROGRESS_CLASS };
    InitCommonControlsEx(&icc);
    const std::vector<std::wstring> files = launchFiles(args);
    StartupLock startup;
    if (handToRunningCopy(files, startup) != HandOff::OpenHere) return 0;
    if (!mfio::startup()) {
        startup.release();   // not held while a message waits for someone to read it
        MessageBoxW(nullptr, L"Media Foundation failed to start.", L"Error", MB_ICONERROR);
        return 1;
    }
    media::startup();

    App app;
    if (!files.empty()) app.launchQueue.push_back(files);
    std::wstring engErr;
    const bool engineOk = app.engine.init(&engErr);
    // Every source's sound is decoded at the project's rate (kRate); the engine
    // resamples to the device's on playback.
    app.engine.setSourceRate(kRate);
    app.doc.init();

    WNDCLASSEXW wc{}; wc.cbSize = sizeof(wc);
    wc.style = CS_DBLCLKS;   // deliver WM_LBUTTONDBLCLK (needed for the clip editor)
    wc.lpfnWndProc = WndProc; wc.hInstance = hInst;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    // A shared icon for anything that asks the class (its small size is taken from the
    // same resource); the window itself carries DPI-sized ones (setWindowIcons).
    wc.hIcon = LoadIconW(hInst, MAKEINTRESOURCEW(IDI_APP));
    wc.lpszClassName = kMainClass;
    RegisterClassExW(&wc);

    // Wide enough for the whole transport toolbar on one row at 150% DPI (the
    // toolbar wraps rather than clipping when it doesn't fit, but the default
    // window shouldn't be the case that needs wrapping).
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"Video Clip Editor",
        WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, 1700, 950,
        nullptr, nullptr, hInst, &app);
    if (!hwnd) {
        MessageBoxW(nullptr, L"The main window could not be created.", L"Error", MB_ICONERROR);
        app.engine.shutdown();
        media::shutdown();
        mfio::shutdown();
        return 1;
    }
    g_app = &app;
    // The workers that read files and decode pictures, reporting to this window.
    app.store.start(hwnd, WM_APP_MEDIA);
    app.player.start(hwnd, WM_APP_FRAME);
    // The window exists, so a copy started from here on finds it and hands over; what
    // it hands over queues behind this copy's own request, queued above.
    startup.release();
    // A registration of .vcep made by an earlier build is brought up to what this one
    // writes (the project icon, say); nothing is written if this copy isn't registered.
    if (assoc::refreshRegistration(assoc::kClassesRoot, app.exe))
        SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);

    // engine end-of-source -> post to UI thread
    app.engine.setEndCallback([hwnd] { PostMessageW(hwnd, WM_APP_PLAYEND, 0, 0); });
    app.engine.setDeviceCallback([hwnd] { PostMessageW(hwnd, WM_APP_DEVICE, 0, 0); });

    // Restore the last window size/position/maximized state if we have one.
    WINDOWPLACEMENT wp{};
    if (loadWindowPlacement(wp)) {
        wp = startupPlacement(wp, nCmdShow);
        SetWindowPlacement(hwnd, &wp);
    } else {
        ShowWindow(hwnd, nCmdShow);
    }
    UpdateWindow(hwnd);
    // Over the window, and after the startup lock is released: a copy started next
    // would otherwise wait on a box the user may not have seen yet.
    if (!engineOk)
        MessageBoxW(hwnd, (L"Audio output unavailable: " + engErr + L"\nPlayback will be silent.").c_str(),
                    L"Audio warning", MB_ICONWARNING);
    else   // the engine waits for a device it doesn't have yet: say so
        app.onDeviceChanged(true);
    // After the window is up, so a project that fails to load is reported over it.
    PostMessageW(hwnd, WM_APP_LAUNCH, 0, 0);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessage(&msg);
        // Whatever this message started has returned. If that was what held a request
        // up -- a dialog, a drag -- it can be opened now.
        app.openLaunchRequests();
    }
    // Requests that came while the window was closing -- its "Save changes?" box is a
    // modal loop, so they waited -- were never opened. They go to a fresh copy rather
    // than the double-click being lost: started in order, so the last one asked for is
    // the one left open, as it would have been here. Their senders have exited, so if
    // that fails, this is the last chance to say so.
    std::wstring lost;
    for (const std::vector<std::wstring>& files : app.launchQueue)
        if (!startCopy(files))
            for (const std::wstring& f : files) lost += L"\n" + f;
    if (!lost.empty())
        MessageBoxW(nullptr, (L"A new window couldn't be started to open:\n" + lost).c_str(),
                    L"Video Clip Editor", MB_ICONWARNING);
    // The workers first: they hold Media Foundation and Direct3D objects, which must
    // go before those libraries do.
    app.exporter.cancel();
    app.exporter.join();
    app.player.stop();
    app.store.stop();
    app.engine.shutdown();
    media::shutdown();
    mfio::shutdown();
    return 0;
}
