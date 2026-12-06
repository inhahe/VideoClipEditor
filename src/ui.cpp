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
#include "dsp.h"
#include "launch.h"
#include "layout.h"
#include "match.h"
#include "placement.h"
#include "appicon.h"
#include "resource.h"
#include "transport.h"
#include "selhistory.h"
#include "snap.h"
#include "folders.h"
#include "volume.h"
#include <commctrl.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <windowsx.h>
#include <string>
#include <vector>
#include <deque>
#include <optional>
#include <algorithm>
#include <climits>

#define WM_APP_PLAYEND (WM_APP + 1)
// Posted by the audio thread: playback moved to another output device, or lost the last.
#define WM_APP_DEVICE (WM_APP + 3)
// Wakes the main loop to open what is in App::launchQueue: posted once the window is
// up, and whenever another copy hands a command line over.
#define WM_APP_LAUNCH (WM_APP + 2)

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
static const wchar_t* kRegKey = L"Software\\AudioClipEditor";
static const wchar_t* kLastProjectFolder = L"LastProjectFolder";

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
    const COLORREF waveSel   = RGB(255, 196, 92);
    const COLORREF selRect   = RGB(66, 78, 96);
    const COLORREF accent    = RGB(78, 202, 122);
    const COLORREF accentDk  = RGB(52, 150, 92);
    const COLORREF stop      = RGB(224, 96, 96);
    const COLORREF text      = RGB(232, 232, 238);
    const COLORREF dim       = RGB(158, 160, 172);
    const COLORREF btn       = RGB(62, 64, 74);
    const COLORREF btnHot    = RGB(78, 82, 96);
    const COLORREF playhead  = RGB(255, 240, 120);
    const COLORREF ruler     = RGB(30, 31, 37);
    const COLORREF clipBlk   = RGB(70, 108, 150);
    const COLORREF clipBlkSel= RGB(96, 140, 196);
}

// ----------------------------------------------------------------- transport ids
enum TB { TB_ADD, TB_TRACK, TB_PLAYALL, TB_STOP, TB_UNDO, TB_REDO, TB_HISTORY, TB_COUNT };

// ----------------------------------------------------------------- context menu ids
enum {
    IDM_PLAY = 100, IDM_PLAYSEL, IDM_CLEARSEL, IDM_SAVESEL, IDM_CROP,
    IDM_EDIT, IDM_RENAME, IDM_DELETE,
    IDM_DENOISE, IDM_DENOISE_SEL, IDM_DENOISE_ALL,
    IDM_GETPROFILE, IDM_GETPROFILE_CLIP,
    IDM_VOICEISO, IDM_VOICEISO_SEL, IDM_VOICEISO_ALL,
    // Matching, each as this clip to the others / the timeline / the library.
    IDM_TIMBRE_ONE, IDM_TIMBRE_TL, IDM_TIMBRE_LIB,
    IDM_VOL_ONE, IDM_VOL_TL, IDM_VOL_LIB,
    IDM_EQ_OFF_ONE, IDM_EQ_OFF_LIB,
    IDM_EXPORTCLIP, IDM_EXPORTSEL,
    IDM_SILENCESEL, IDM_DELETESEL, IDM_SPLITOUTSEL,
    IDM_SETVOL,             // type the clip's volume in
    IDM_STOPCLIP,           // stop the clip and take its cursor back to the start
    IDM_ADDTL_BASE = 200,   // + track index
    IDM_TL_REMOVE = 300, IDM_TL_REMOVE_TRACK, IDM_TL_GAP, IDM_TL_CLOSEGAP, IDM_TL_RIPPLE,
    IDM_TL_TIMBRE, IDM_TL_VOLUME, IDM_TL_SETVOL,
    IDM_TRK_DENOISE = 320, IDM_TRK_RENAME, IDM_TRK_REMOVE, IDM_TRK_VOICEISO,
    IDM_TRK_TIMBRE, IDM_TRK_VOLUME, IDM_TRK_TIMBRE_ALL, IDM_TRK_VOLUME_ALL, IDM_TRK_EQ_OFF,
    IDM_TRK_SETVOL, IDM_TRK_MIXVOL,
    IDM_SORT_NAME = 340, IDM_SORT_TIME,
    IDM_REDO_BASE = 400,
    IDM_APPLYCAP_BASE = 500   // + recent-capture index (apply to the clicked clip)
};

// Menu bar command ids
enum {
    IDC_ADDFILES = 1000, IDC_NEWPROJ, IDC_OPENPROJ, IDC_SAVEPROJ, IDC_SAVEPROJAS,
    IDC_EXPORTMIX, IDC_EXIT,
    IDC_UNDO, IDC_REDO, IDC_HISTORY, IDC_ADDTRACK, IDC_CONTROLS, IDC_RIPPLEMODE,
    IDC_SAVEHISTORY, IDC_ASSOC, IDC_MIXVOL
};

// A laid-out card: its clip, its frame, and its parts (layout::cardRects) -- `volPct`
// is the readout beside the volume slider, which a double-click types a volume into.
struct CardLayout : layout::CardRects { int clipId = -1; RECT card{}; };
struct PlacedLayout { int trackId, index, clipId; RECT rc; };
// `volLab` is the "Volume  100%" row above the track's slider.
struct TrackLayout { int trackId; RECT header, lane; RECT nameRc, delRc, volRc, volLab; };

// A remembered background-noise capture. The computed dsp::NoiseProfile is the
// per-capture "processing result" (per-bin noise power means) that is reused
// unchanged for every clip the capture is applied to, so we remember it here
// rather than recomputing when the user picks the capture again from recents.
struct NoiseCapture { dsp::NoiseProfile profile; std::wstring desc; };

enum class Mode { None, WaveSelect, CardDrag, ClipMove, TimelineSeek, ClipVolume, TrackVolume, MixVolume, ZoomDrag, TlVScroll, TlHScroll };

struct App {
    HWND hwnd = nullptr;
    Document doc;
    PlaybackEngine engine;
    int rate = 48000;
    // The rate the project would run at with nothing loaded (device rate, floored
    // at 48 kHz). `rate` follows whatever project is open, so New Project needs
    // this to get back to where startup would have put it.
    int nativeRate = 48000;
    float sc = 1.0f;               // dpi scale
    HFONT fNorm=0, fSmall=0, fBold=0, fBig=0;

    RECT rcTransport{}, rcLibrary{}, rcTimeline{};
    RECT tbRects[TB_COUNT]{};
    RECT zoomRc{};                 // global time-scale slider (transport bar)
    RECT timeRc{}, scaleLabRc{};   // position/length readout and the "Scale" caption
    RECT mixLabRc{}, mixVolRc{}, mixPctRc{};   // the mix volume: caption, slider, readout
    int transportH = 0;            // laid-out toolbar height (grows when it wraps)

    std::wstring projectPath;      // current .acep path (empty = unsaved)
    bool lastTitleDirty = false;   // last unsaved-changes state reflected in the title

    // Transient status badge. Undo and redo are the one pair of commands whose
    // effect is regularly invisible -- undoing a timbre match or a noise reduction
    // changes only how the audio sounds, and nothing on screen moves -- so they say
    // what they just did instead of appearing to do nothing. Expires on the timer.
    std::wstring toastText;
    std::wstring toastDetail;   // a dimmer second line; empty for a one-line toast
    DWORD toastUntil = 0;
    // The toolbar's tooltips (Undo / Redo / History name what they would do), and
    // the text handed to the one being shown.
    HWND tip = nullptr;
    bool tipsOn = true;
    std::wstring tipText;
    RECT tipRects[TB_COUNT]{};

    // scroll / zoom
    int libScroll = 0, libContentH = 0;
    double pxPerSec = 90.0;
    int tlScrollX = 0, tlScrollY = 0, tlContentH = 0;
    int trackHeaderW = 128, rulerH = 22;
    int vscrollGrab = 0;           // grab offset within the timeline scrollbar thumb
    int hscrollGrab = 0;           // ...and within the horizontal one
    layout::SliderZoom sliderZoom{};   // what the Scale slider's current drag holds still
    // Whether the view chases the playhead during timeline playback. Cleared by
    // any manual scroll (you are looking somewhere on purpose); set again when
    // playback starts, when the playhead is clicked somewhere, and when it comes
    // back into the view by itself (layout::followTick).
    bool followPlayhead = true;

    // layout caches (rebuilt each layout())
    std::vector<CardLayout> cards;
    std::vector<PlacedLayout> placed;
    std::vector<TrackLayout> trackLays;

    // playback / preview state.
    // previewCursor is the authoritative play position for the previewed clip: the
    // yellow cursor is drawn there, and play/resume always (re)starts there, so a
    // seek made while stopped or paused is honoured.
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
    // The sources last handed to the engine, kept so a volume changed while they
    // play is heard at once (syncPlaybackGains) instead of at the next Play: the
    // timeline's, and the preview's with the clip it plays.
    std::shared_ptr<TimelineSource> armedTimeline;
    std::shared_ptr<BufferSource> armedPreview;
    int armedPreviewClipId = -1;

    // selection (belongs to selClipId)
    int selClipId = -1;
    int64_t selStart = 0, selEnd = 0;
    int64_t waveAnchor = 0;        // fixed edge while sweeping/edge-dragging a card selection
    bool waveEdgeDrag = false;     // true when a card WaveSelect drag grabbed an existing edge

    // The selection as it stood when the current mouse gesture began, so Esc can
    // put it back (see cancelDrag). Captured on every button-press rather than
    // only on the presses that start a selection drag: a press cannot always tell
    // yet what it will turn into -- a sweep on a card becomes a drag-to-timeline
    // if the pointer leaves the library, and that conversion clears the selection.
    int selSaveClipId = -1;
    int64_t selSaveStart = 0, selSaveEnd = 0;

    // Selection history, so Ctrl+Z steps back through selections as well as edits.
    // The state machine lives in selhistory.h; the document's current undo node is
    // the token that tells it when the document has moved out from under it.
    selhist::History selHist;

    // voice cleaner session state: last-used options + captured noise profile
    // (Audacity-style; profile lives for the session, like Audacity's)
    dsp::NROptions nrOpts;
    dsp::NoiseProfile noiseProfile;        // the "active" capture (used by the dialog)
    std::wstring noiseProfileDesc;
    std::vector<NoiseCapture> noiseCaptures;  // recent captures, most-recent first

    // "Remove non-voice" (voice isolation) options, persisted for the session
    dsp::VoiceIsolateOptions viOpts;

    // Timbre matching options, persisted for the session.
    dsp::TimbreMatchOptions tmOpts;
    // Whether the timbre dialog also matches volume, in the same step. Session-scoped,
    // like the rest of the dialog's settings.
    bool tmAlsoVolume = false;
    // Command lines still to open, oldest first, each as its files' absolute paths
    // (launchFiles): this copy's own, then any that later copies handed over. Opened
    // only from the main message loop -- see openLaunchRequests.
    std::deque<std::vector<std::wstring>> launchQueue;
    // How many calls of the window procedure are on the stack (WndProc). Every dialog,
    // message box and menu runs its modal loop inside one, so 0 means none is open.
    int wndProcDepth = 0;
    // Where this copy of the program is (exepath.h), looked up once: the association
    // names it, and is checked against it each time the File menu opens.
    const std::wstring exe = exePath();
    HMENU fileMenu = nullptr;   // the menu bar's File menu (buildMenu)
    // The project file as it was when last opened or saved here (setProjectPath), so
    // a request can tell whether it names that file without reaching for it: a
    // project on a share that has gone away would hold the window up for the
    // network's timeout.
    launch::FileIdentity projectIdentity;

    // The clip last set as the standard to match to, by either matcher; -1 = the
    // average. Shared, because choosing a standard is a statement about the take
    // ("this one sounds right"), so matching tone and then volume to it shouldn't
    // mean choosing it twice. An id rather than a name or a list position: the
    // choice outlives the dialog that made it, and the lists change between commands
    // (another track, a clip renamed or deleted) -- a position would silently come to
    // mean another clip, and a name is ambiguous whenever two clips share one. Ids
    // are only unique within a project, so this is forgotten on New and Open.
    int matchRefClipId = -1;

    // interaction
    Mode mode = Mode::None;
    POINT downPt{};
    bool dragged = false;
    int dragClipId = -1;           // CardDrag / ClipMove source clip; ClipVolume's clip
    int volTrackId = -1;           // TrackVolume drag target
    float volDragFrom = 1.0f;      // the volume a Clip/Track/MixVolume drag started from
    int moveTrackId = -1, moveIndex = -1;
    int64_t moveGrabOffset = 0;    // frames from clip start to grab point
    // Ripple: the grabbed clip carries every clip after it on the lane, so the
    // gap in front of it changes and none of the gaps behind it do.
    //
    // Two ways to ask for it. `rippleMode` (Arrange menu) is the standing
    // choice — every clip drag ripples until you turn it off — and exists
    // because a gesture that depends on a modifier is unusable if the modifier
    // never arrives: a keyboard remapper or low-level hook that swallows Shift,
    // or an accessibility setting, leaves the user with no way in at all. It is
    // also simply what you want when a whole editing session is spacing work.
    // Shift is the per-drag override, and it *inverts* the mode rather than
    // forcing ripple on, so it is the escape hatch in both directions.
    //
    // Whichever Shift asks for *latches*: seen at the click, at any pointer
    // move, or at Shift's own key-down, it applies for the rest of the gesture
    // and a later "Shift looks up" never takes it back. A momentary dropped key
    // — a screenshot hotkey, a focus change, letting go early — would otherwise
    // silently turn a ripple, which always succeeds, into a plain move, which
    // the next clip on the lane can refuse. Esc still cancels the whole drag.
    // Whether a saved project carries its edit history. On by default: the History
    // window's whole job is answering "did I apply that?", and a session boundary is
    // exactly when that stops being answerable from memory. Off is for when the
    // history's superseded audio is making the file bigger than it's worth.
    bool saveHistory = true;

    bool rippleMode = false;      // standing preference (session-scoped)
    bool rippleShift = false;     // Shift seen during this drag (latched)
    bool rippleDrag = false;      // == rippleMode != rippleShift, for this drag
    // Where a clip being dragged along a lane would land, and the state machine
    // that decides it. Snapping is directional, so it depends on the path the
    // pointer took and not just on where it is now -- which is why the result is
    // computed once per pointer update and stored, rather than recomputed by
    // whoever needs it (paint, drop). See snap.h.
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
    int64_t mainDragAnchor = 0;    // fixed anchor frame while sweeping a selection on the main waveform
    bool mainEdgeDrag = false;     // true when an editor main-view drag grabbed an existing selection edge
    int edHot = 0;                 // hovered editor button (see EB_* below)
    // editor layout rects (rebuilt in computeEditorLayout)
    RECT edMain{}, edRuler{}, edLeft{}, edRight{};
    enum { EB_NONE, EB_PLAY, EB_PLAYSEL, EB_FINE, EB_CROP, EB_SILENCE, EB_DELSEL, EB_SAVE,
           EB_CAPTURE, EB_CLEAR, EB_DONE, EB_COUNT };
    RECT edBtn[EB_COUNT]{};
    int edToolbarH = 0;            // computed in computeEditorLayout; the row wraps when narrow
    bool timerFast = false;        // timer is at playhead-animation rate (see setTimerRate)

    // ------------------------------------------------------------- helpers
    int S(int v) const { return (int)(v * sc + 0.5f); }
    bool hasSel() const { return selClipId >= 0 && selEnd > selStart; }
    // Play All has something to play only when clips are on the timeline.
    bool timelineHasContent() const { return doc.project().timelineLengthFrames() > 0; }

    // How close (px, each side) the cursor must be to a selection edge to grab it.
    // Kept generous so the edge is easy to click without a pixel-perfect aim.
    int selEdgeGrab() const { return S(8); }
    // Which edge of a selection drawn at [sx0, sx1] the cursor at x is grabbing:
    // 0 = neither, 1 = left/start edge, 2 = right/end edge. When both are in range
    // (a tiny selection) the nearer edge wins.
    int hitSelEdge(int x, int sx0, int sx1) const {
        int g = selEdgeGrab();
        int dl = std::abs(x - sx0), dr = std::abs(x - sx1);
        bool nl = dl <= g, nr = dr <= g;
        if (nl && nr) return dl <= dr ? 1 : 2;
        if (nl) return 1;
        if (nr) return 2;
        return 0;
    }
    // Is an edge-drag currently in progress? (used to keep the resize cursor.)
    bool draggingSelEdge() const {
        return editDrag == 2 || editDrag == 3 || mainEdgeDrag ||
               (mode == Mode::WaveSelect && waveEdgeDrag);
    }
    // Would a click at p grab a selection edge (card wave, editor main view, or a
    // fine-tune strip)? Drives the horizontal-resize cursor hint.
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
    // A card is being dragged to reorder / place it.
    bool draggingCard() const { return mode == Mode::CardDrag && dragged; }
    // Is p over a card's title-bar drag handle (the grab area for reordering /
    // dragging to a track), excluding the play, stop and delete buttons that sit in it?
    bool overCardDragHandle(POINT p) const {
        if (editorActive() || !PtInRect(&rcLibrary, p)) return false;
        for (auto& c : cards) if (PtInRect(&c.top, p)) {
            if (PtInRect(&c.play, p) || PtInRect(&c.stop, p) || PtInRect(&c.del, p)) return false;
            return true;
        }
        return false;
    }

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
    static constexpr double kZoomMin = 8.0, kZoomMax = 2000.0;
    float zoomToFrac() const {
        double lo = std::log(kZoomMin), hi = std::log(kZoomMax);
        return (float)((std::log(pxPerSec) - lo) / (hi - lo));
    }
    static double zoomAtFrac(float f) {
        f = std::max(0.0f, std::min(1.0f, f));
        double lo = std::log(kZoomMin), hi = std::log(kZoomMax);
        return std::exp(lo + f * (hi - lo));
    }
    // Change the time scale (clamped to the slider's range), keeping the anchor's
    // content where it is on screen: see layout::beginSliderZoom for why.
    void zoomAbout(double newPxPerSec, const layout::ZoomAnchor& a) {
        pxPerSec = std::max(kZoomMin, std::min(kZoomMax, newPxPerSec));
        tlScrollX = layout::scrollKeeping(a, pxPerFrame());
        clampScroll();
    }
    // The Scale slider, dragged to `frac` of its travel, in the drag `sliderZoom`
    // began (onLDown).
    void zoomFromSlider(float frac) {
        zoomAbout(zoomAtFrac(frac),
                  layout::sliderZoomStep(sliderZoom, playheadFrame, tlScrollX, pxPerFrame()));
    }

    // frames <-> timeline pixel x (client coords)
    double pxPerFrame() const { return pxPerSec / rate; }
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
        int64_t cf = editClipFrames();
        stripSpanFrames = std::min<int64_t>(std::max<int64_t>(1, cf), (int64_t)(rate * 0.3));
        computeLayout();
        refresh();
    }
    void closeClipEditor() { editClipId = -1; editDrag = 0; refresh(); }

    // Are the fine-tune strips applicable to this clip at all (toggle on, or the
    // main view too coarse to nudge precisely by hand)? Independent of selection.
    bool editFineApplicable() const {
        if (selClipId != editClipId) return false;
        if (editFineToggle) return true;
        int64_t cf = editClipFrames();
        if (cf <= 0) return false;
        double durSec = (double)cf / rate;
        int w = std::max(1, (int)(edMain.right - edMain.left));
        double pxPerSecMain = w / std::max(0.001, durSec);
        return pxPerSecMain < 100.0;
    }
    // does the editor currently need the fine-tune strips?
    bool editFineNeeded() const {
        if (!editFineApplicable()) return false;
        // Keep the strips reserved while dragging a main-waveform edge so they
        // stay put and slide to follow the moving selection instead of vanishing.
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
        case EB_SILENCE: removeSelectedRange(editClipId, true); break;
        case EB_DELSEL: removeSelectedRange(editClipId, false); break;
        case EB_SAVE: if (hasSel() && selClipId == editClipId) saveSelectionAsClip(); break;
        case EB_CAPTURE: captureNoiseProfileFromEditor(); break;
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
        f = std::max<int64_t>(0, std::min<int64_t>(cf, f));
        stripDragFrame = f;
        // Keep a valid (non-collapsing) selection even if the dragged edge crosses
        // the fixed one: the selection is simply the span between the two.
        selStart = std::min(f, stripFixedEdge);
        selEnd   = std::max(f, stripFixedEdge);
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
        bool sel = hasSel() && selClipId == editClipId;
        if (editFineNeeded() && sel) {
            if (PtInRect(&edLeft, p))  { beginStripDrag(2, selStart, edLeft, p.x);  return; }
            if (PtInRect(&edRight, p)) { beginStripDrag(3, selEnd, edRight, p.x);    return; }
        }
        if (PtInRect(&edMain, p)) {
            int64_t f = edMainFrame(p.x);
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
        if (editDrag == 0) { if (edHot != oldHot) refresh(); return; }
        if (!dragged && (std::abs(p.x - downPt.x) > S(3) || std::abs(p.y - downPt.y) > S(3))) dragged = true;
        if (editDrag == 1) {
            // Keep a valid selection even when the cursor sweeps past the anchor,
            // so the highlight (and strips) never blink out mid-drag.
            int64_t f = edMainFrame(p.x);
            selStart = std::min(mainDragAnchor, f);
            selEnd   = std::max(mainDragAnchor, f);
        }
        else if (editDrag == 2) updateStripEdge(edLeft, p.x);
        else if (editDrag == 3) updateStripEdge(edRight, p.x);
        refresh();
    }
    void edUp(POINT p) {
        // Ended before the capture is let go, as in onLUp (see onCaptureLost).
        int d = editDrag; editDrag = 0;
        if (GetCapture() == hwnd) ReleaseCapture();
        if (d == 1) {
            if (!dragged && !mainEdgeDrag) { selClipId = editClipId; selStart = selEnd = 0; seekClip(editClipId, edMainFrame(p.x)); }
            // (selStart/selEnd stay sorted during the sweep, so no swap needed; a
            //  no-move edge grab simply leaves the selection unchanged.)
        }
        mainEdgeDrag = false;
        // d == 0 means the drag was already cancelled with Esc, which put the
        // selection back itself and so must not leave a history entry.
        if (d != 0) recordSelChangeFromDrag();
        refresh();
    }
    void edWheel(POINT p, int delta) {
        if (!PtInRect(&edLeft, p) && !PtInRect(&edRight, p)) return;
        int64_t cf = std::max<int64_t>(1, editClipFrames());
        double f = (delta > 0 ? 1.0 / 1.2 : 1.2);
        stripSpanFrames = (int64_t)(stripSpanFrames * f);
        stripSpanFrames = std::max<int64_t>((int64_t)(rate * 0.02), std::min<int64_t>(cf, stripSpanFrames));
        refresh();
    }

    // --------------------------------------------------------- layout
    int trackLaneH() const { return S(72); }
    int trackGap()   const { return S(6); }

    void computeLayout() {
        RECT rc; GetClientRect(hwnd, &rc);
        // The toolbar sizes itself first: it wraps to a second row on a narrow
        // window, and everything below starts under whatever height that came to.
        layoutTransport(rc.right);
        const int tH = std::max(transportH, S(62));
        rcTransport = { 0, 0, rc.right, tH };
        trackHeaderW = layout::cardMetrics(sc).headerW;   // holds the cards' volume slider
        rulerH = S(22);

        // Tracks view on top, sized to just fit the current number of tracks;
        // the clip library fills the remaining space below it.
        int nTracks = (int)doc.project().tracks.size();
        int laneH = trackLaneH(), gap = trackGap();
        int neededTL = rulerH + nTracks * (laneH + gap) + gap;
        // A horizontal scrollbar eats into the lanes from below, so the pane has
        // to be that much taller to still "just fit" its tracks. Without this, a
        // long arrangement would push the bottom lane under the new bar and
        // summon a vertical scrollbar too -- two bars where one is enough. The
        // width tested against is the full lane width, i.e. assuming no vertical
        // bar, which is right for a pane that fits its tracks; if the pane ends
        // up clamped shorter than that, tlBars() resolves the pair properly.
        if (tlContentW() > rc.right - trackHeaderW) neededTL += sbT();
        int availBelow = rc.bottom - tH;
        int minLib = S(150);
        int tlH = neededTL;
        if (tlH > availBelow - minLib) tlH = availBelow - minLib;   // keep library visible
        int floorTL = rulerH + gap;
        if (tlH < floorTL) tlH = std::min(floorTL, availBelow);     // sanity floor
        rcTimeline = { 0, tH, rc.right, tH + tlH };
        rcLibrary  = { 0, tH + tlH, rc.right, rc.bottom };

        layoutTracks();
        layoutCards();
        if (editorActive()) computeEditorLayout(rc);
    }

    void computeEditorLayout(const RECT& rc) {
        int pad = S(16);
        // Toolbar buttons, left to right, wrapping to a second row when they don't
        // fit. They no longer fit on one row at the default window size above
        // 125% DPI, and a button that runs off the edge is simply unreachable, so
        // the toolbar grows downwards instead and the waveform below starts lower.
        const int by = S(10), bh = S(34), gap = S(8), doneW = S(96);
        // Reserve room for Done, which is pinned to the right of the final row.
        const int avail = std::max(S(200), (int)rc.right - pad - doneW - S(16));
        // Order matches the enum below; the negative entry is the group gap that
        // separates transport from the edit actions.
        static const int order[] = { EB_PLAY, EB_PLAYSEL, EB_FINE, EB_NONE, EB_CROP,
                                     EB_SILENCE, EB_DELSEL, EB_SAVE, EB_CAPTURE, EB_CLEAR };
        // EB_PLAYSEL is sized for its *widest* label, "Pause selection", so the
        // button doesn't have to resize (and re-flow the whole toolbar under the
        // cursor) the moment playback starts.
        const std::vector<int> widths = { S(96), S(140), S(150), -S(16), S(120),
                                          S(130), S(130), S(150), S(150), S(120) };
        auto f = layout::flowButtons(widths, pad, by, bh, gap, avail, S(10));
        for (size_t i = 0; i < widths.size(); ++i)
            if (order[i] != EB_NONE) edBtn[order[i]] = f.rects[i];
        // Done on the far right of the final row, but never overlapping the group:
        // if even that row is too narrow, park it right after the last button.
        int doneLeft = std::max(f.endX, (int)rc.right - pad - doneW);
        edBtn[EB_DONE] = { doneLeft, f.endY, doneLeft + doneW, f.endY + bh };
        // Floor at the original single-row height so an unwrapped toolbar lays
        // out exactly as it did before wrapping existed.
        edToolbarH = std::max(f.height, S(56));

        int topH = edToolbarH;
        int contentTop = topH + pad;
        int contentBot = rc.bottom - pad;
        int rulerH2 = S(18);
        // main waveform spans the full content width (strips stack below it, so the
        // main width is independent of whether strips show) — set it first so
        // editFineNeeded() can measure the main scale.
        edMain = { pad, contentTop + rulerH2, rc.right - pad, contentBot };
        bool strips = editFineNeeded();
        int stripH = strips ? S(150) : 0;
        int mainBot = contentBot - (strips ? stripH + pad : 0);
        edRuler = { pad, contentTop, rc.right - pad, contentTop + rulerH2 };
        edMain  = { pad, contentTop + rulerH2, rc.right - pad, mainBot };
        if (strips) {
            int mid = rc.right / 2;
            edLeft  = { pad, contentBot - stripH, mid - S(8), contentBot };
            edRight = { mid + S(8), contentBot - stripH, rc.right - pad, contentBot };
        } else { edLeft = edRight = RECT{}; }
    }

    // Four groups: transport actions from the left, then the mix volume and the time
    // readout, and the history group (Scale slider, Undo, Redo, History) pinned to
    // the right. They don't *fit* side by side at every window size -- Play All and
    // the readout are both wide -- so layout::flowTransport drops whichever group
    // would collide onto a new row and the toolbar grows to match. Overlapping, or
    // clipping the readout mid-digit (which is what used to happen once the window
    // got narrow), hides information; a taller toolbar merely costs pixels. Row
    // assignment and the widths live in layout.h so they can be checked headlessly --
    // the failure it guards against is invisible until someone happens to drag the
    // window narrow enough.
    //
    // The mix volume sits by Play All and Stop because it is the volume of what they
    // play (and of Export Mixdown), not of a clip's card.
    //
    // Takes the width rather than reading rcTransport, because rcTransport's height
    // is this function's *output*.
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

        // The readout stretches to fill its row, so a longer arrangement still has
        // somewhere to put its digits -- up to the Scale caption when the history
        // group shares the row, and to the window edge when it doesn't.
        const int ty = rowY(f.midRow);
        const int timeRight = (f.midRow == f.rightRow) ? scaleLabRc.left - S(8)
                                                       : width - m.margin;
        timeRc = { f.midX, ty, timeRight, ty + h };

        transportH = rowY(f.rows - 1) + h + S(12);
    }

    void layoutCards() {
        cards.clear();
        const auto& lib = doc.project().library;
        // Card widths are proportional to clip duration at the shared timeline
        // scale (pxPerSec), so a clip is drawn the same length here as it is on a
        // track. Floored so the controls fit (layout::cardMetrics), capped to the
        // viewport -- which the window's minimum size keeps at least that wide.
        const layout::CardMetrics cm = layout::cardMetrics(sc);
        const int pad = cm.pad, cardH = cm.h, minW = cm.minW;
        int maxRight = rcLibrary.right - pad;
        int maxW = std::max(minW, (int)(rcLibrary.right - rcLibrary.left) - 2 * pad);
        int x = rcLibrary.left + pad;
        int y = rcLibrary.top + pad - libScroll;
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
            // Crop and New clip are only drawn and hit-tested while this clip has a
            // selection; the narrowest card is wide enough for both (cardMetrics).
            static_cast<layout::CardRects&>(cl) = layout::cardRects(cm, cl.card);
            cards.push_back(cl);
            x += cardW + pad;
        }
        // content height for scroll clamp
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
            tl.nameRc = { tl.header.left + S(8), y + S(6), tl.header.right - S(8), y + S(24) };
            // The same length and inset as a card's slider (layout::cardMetrics), so a
            // drag is the same change of volume on either.
            tl.volRc = { tl.header.left + cm.volLeft, y + laneH - S(24),
                         tl.header.left + cm.volLeft + cm.volW, y + laneH - S(8) };
            tl.volLab = { tl.header.left + S(8), y + S(27), tl.header.right - S(10), y + laneH - S(25) };
            tl.delRc = { tl.header.right - S(28), y + S(6), tl.header.right - S(8), y + S(24) };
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
    void paint(HDC hdc, const RECT& client) {
        HDC mem = CreateCompatibleDC(hdc);
        HBITMAP bmp = CreateCompatibleBitmap(hdc, client.right, client.bottom);
        HGDIOBJ oldb = SelectObject(mem, bmp);
        SetBkMode(mem, TRANSPARENT);

        fill(mem, client, col::bg);
        if (editorActive()) {
            paintEditor(mem, client);
        } else {
            paintLibrary(mem);
            paintTimeline(mem);
            paintTransport(mem);
            paintDragOverlay(mem);
        }
        paintToast(mem, client);   // above both views: it reports on either

        BitBlt(hdc, 0, 0, client.right, client.bottom, mem, 0, 0, SRCCOPY);
        SelectObject(mem, oldb); DeleteObject(bmp); DeleteDC(mem);
    }

    static std::wstring fmtHMSms(double s) {
        if (s < 0) s = 0;
        int mm = (int)(s / 60); double rem = s - mm * 60;
        wchar_t b[32]; swprintf(b, 32, L"%d:%06.3f", mm, rem);
        return b;
    }

    void paintEditor(HDC h, const RECT& client) {
        const Clip* c = doc.project().findClip(editClipId);
        if (!c) { closeClipEditor(); return; }
        int64_t cf = std::max<int64_t>(1, c->frames());
        bool sel = hasSel() && selClipId == editClipId;

        // toolbar
        RECT top = { 0, 0, client.right, edToolbarH };
        fill(h, top, col::transport);
        // Two independent transports, so each button reports its own state. The
        // one that is running shows Pause; the accent marks a transport that can
        // be started, which for "Play selection" means only when a selection
        // exists. (It used to be Play alone that was accented and Play selection
        // that was always grey, even when both were equally clickable -- and a
        // selection audition flipped *Play* to Pause, i.e. a button the user had
        // not pressed.)
        bool playing = previewClipId == editClipId && !timelinePlaying && engine.isPlaying();
        bool playingSel = playing && previewIsSel;
        bool playingAll = playing && !previewIsSel;
        button(h, edBtn[EB_PLAY],    playingAll ? L"\u275A\u275A Pause" : L"\u25B6 Play",
               col::accentDk, col::text, edHot == EB_PLAY, fNorm);
        button(h, edBtn[EB_PLAYSEL], playingSel ? L"\u275A\u275A Pause selection"
                                                : L"\u25B6 Play selection",
               sel ? col::accentDk : col::btn,
               sel ? col::text : col::dim, edHot == EB_PLAYSEL, fNorm);
        bool fineOn = editFineNeeded();
        button(h, edBtn[EB_FINE], fineOn ? L"\u2713 Fine-tune edges" : L"Fine-tune edges",
               fineOn ? col::accentDk : col::btn, col::text, edHot == EB_FINE, fNorm);
        button(h, edBtn[EB_CROP],  L"Crop to selection\u2026", col::btn,
               sel ? col::text : col::dim, edHot == EB_CROP, fNorm);
        button(h, edBtn[EB_SILENCE], L"Silence selection", col::btn,
               sel ? col::text : col::dim, edHot == EB_SILENCE, fNorm);
        button(h, edBtn[EB_DELSEL], L"Delete selection", col::btn,
               sel ? col::text : col::dim, edHot == EB_DELSEL, fNorm);
        button(h, edBtn[EB_SAVE],  L"New clip from selection", col::btn,
               sel ? col::text : col::dim, edHot == EB_SAVE, fNorm);
        button(h, edBtn[EB_CAPTURE], sel ? L"Capture noise (sel)" : L"Capture noise (clip)",
               col::btn, col::text, edHot == EB_CAPTURE, fNorm);
        button(h, edBtn[EB_CLEAR], L"Clear selection", col::btn,
               sel ? col::text : col::dim, edHot == EB_CLEAR, fNorm);
        button(h, edBtn[EB_DONE],  L"Done", col::btn, col::text, edHot == EB_DONE, fBold);

        // ruler + selection read-out
        fill(h, edRuler, col::ruler);
        std::wstring info = L"Editing: " + c->name + L"    ";
        if (sel) info += L"selection " + fmtHMSms((double)selStart / rate) + L" \u2013 " +
                         fmtHMSms((double)selEnd / rate) +
                         L"  (" + fmtHMSms((double)(selEnd - selStart) / rate) + L")";
        else info += L"drag on the waveform to select";
        RECT infoRc = { edRuler.left + S(6), edRuler.top, edRuler.right - S(6), edRuler.bottom };
        textOut(h, infoRc, info, col::dim, fSmall, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

        // main waveform
        fill(h, edMain, col::waveBg);
        if (c->buffer && c->peaks) wf::draw(h, edMain, *c->heard(), *c->peaks, 0, cf, col::wave);
        if (sel) {
            int sx0 = edMainX(selStart), sx1 = edMainX(selEnd);
            RECT sr = { sx0, edMain.top, sx1, edMain.bottom };
            fill(h, sr, col::selRect);
            SaveDC(h); IntersectClipRect(h, sr.left, sr.top, sr.right, sr.bottom);
            if (c->buffer && c->peaks) wf::draw(h, edMain, *c->heard(), *c->peaks, 0, cf, col::waveSel);
            RestoreDC(h, -1);
            drawVLine(h, sx0, edMain.top, edMain.bottom, col::waveSel);
            drawVLine(h, sx1, edMain.top, edMain.bottom, col::waveSel);
        }
        if (previewClipId == editClipId) {
            int cx = edMainX(previewCursor);
            drawVLine(h, cx, edMain.top, edMain.bottom, col::playhead);
        }
        // light second-mark ticks on the ruler
        {
            double durSec = (double)cf / rate;
            double step = 1.0; int w = (int)(edMain.right - edMain.left);
            while (step / durSec * w < S(60)) step *= 2;
            for (double t = 0; t <= durSec; t += step) {
                int x = edMainX((int64_t)(t * rate));
                drawVLine(h, x, edRuler.bottom - S(6), edRuler.bottom, col::cardEdge);
            }
        }

        // fine-tune strips. During a main-edge drag the selection may momentarily
        // be zero-length; still draw the strips (centred on the moving edges) so
        // they slide with the drag rather than blanking out.
        if (fineOn && (sel || editDrag == 1)) {
            // While a strip is being dragged, keep its knob pinned to the cursor
            // frame so it tracks smoothly even if it crosses the fixed edge.
            int64_t leftEdge  = (editDrag == 2) ? stripDragFrame : selStart;
            int64_t rightEdge = (editDrag == 3) ? stripDragFrame : selEnd;
            paintFineStrip(h, edLeft,  L"Start edge", leftEdge,  editDrag == 2, c);
            paintFineStrip(h, edRight, L"End edge",   rightEdge, editDrag == 3, c);
        }
    }

    void paintFineStrip(HDC h, const RECT& box, const wchar_t* label,
                        int64_t edge, bool dragging, const Clip* c) {
        int64_t cf = std::max<int64_t>(1, c->frames());
        int64_t ws, we;
        if (dragging) { ws = stripAnchorStart; we = ws + std::min<int64_t>(std::max<int64_t>(1, stripSpanFrames), cf); }
        else stripWindow(edge, ws, we);
        int64_t span = std::max<int64_t>(1, we - ws);
        RECT lab = { box.left, box.top, box.right, box.top + S(16) };
        fill(h, lab, col::transport);
        std::wstring t = std::wstring(label) + L"   " + fmtHMSms((double)edge / rate) +
                         L"   (\u00b1" + fmtHMSms((double)span / rate / 2) + L" view)";
        textOut(h, lab, L"  " + t, col::dim, fSmall, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
        RECT wv = { box.left, lab.bottom, box.right, box.bottom };
        fill(h, wv, col::waveBg);
        int w = std::max(1, (int)(wv.right - wv.left));
        auto fx = [&](int64_t f) { return wv.left + (int)((double)(f - ws) / span * w); };
        if (c->buffer && c->peaks) wf::draw(h, wv, *c->heard(), *c->peaks, ws, we, col::wave);
        // shade the selected side (left strip: right of edge is inside selection;
        // right strip: left of edge is inside selection)
        // The playhead, when it is inside this strip's window. These strips are
        // the most zoomed-in view in the app -- a few hundred ms across half the
        // window -- so they are exactly where you want to watch the cursor cross
        // an edge you are placing, and they were the one waveform that never
        // drew it. Drawn under the edge marker so the edge stays readable when
        // the two coincide, which is the moment that matters.
        if (previewClipId == editClipId && previewCursor >= ws && previewCursor < we)
            drawVLine(h, fx(previewCursor), wv.top, wv.bottom, col::playhead);
        int ex = fx(edge);
        drawVLine(h, ex, wv.top, wv.bottom, col::waveSel);
        // draggable handle
        RECT knob = { ex - S(5), wv.top, ex + S(5), wv.top + S(10) };
        roundFill(h, knob, col::waveSel, col::waveSel, S(2));
        // outline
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

    // Floating ghost of a library clip being dragged toward the timeline. Drawn
    // unclipped so it follows the cursor across panels; once the cursor is over a
    // track lane the in-lane snap preview (in paintTimeline) takes over instead.
    void paintDragOverlay(HDC h) {
        if (mode != Mode::CardDrag || !dragged) return;
        POINT p; GetCursorPos(&p); ScreenToClient(hwnd, &p);
        int tid; if (trackAtPoint(p, tid)) return;   // snapping into a lane takes over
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
        int top = (editorActive() ? edToolbarH : rcTimeline.bottom) + S(10);
        RECT box = { cx - w / 2, top, cx + w / 2, top + ht };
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

    static void fill(HDC h, const RECT& r, COLORREF c) {
        HBRUSH b = CreateSolidBrush(c); FillRect(h, &r, b); DeleteObject(b);
    }
    static void roundFill(HDC h, RECT r, COLORREF c, COLORREF edge, int rad) {
        HBRUSH b = CreateSolidBrush(c); HPEN p = CreatePen(PS_SOLID, 1, edge);
        HGDIOBJ ob = SelectObject(h, b), op = SelectObject(h, p);
        RoundRect(h, r.left, r.top, r.right, r.bottom, rad, rad);
        SelectObject(h, ob); SelectObject(h, op); DeleteObject(b); DeleteObject(p);
    }
    void textOut(HDC h, const RECT& r, const std::wstring& s, COLORREF c, HFONT f, UINT fmt) {
        SetTextColor(h, c); HGDIOBJ of = SelectObject(h, f);
        RECT rr = r; DrawTextW(h, s.c_str(), -1, &rr, fmt | DT_NOPREFIX);
        SelectObject(h, of);
    }

    static std::wstring fmtTime(double sec) {
        if (sec < 0) sec = 0;
        int m = (int)(sec / 60); double s = sec - m * 60;
        wchar_t b[32]; swprintf(b, 32, L"%d:%05.2f", m, s); return b;
    }

    // Draw the waveform selection over a rect that shows the clip's *whole*
    // buffer spread across [wv.left, wv.right): a tinted band, the waveform
    // redrawn in the accent colour inside it, and an edge line each side.
    //
    // Used by the library card. Not by the clip's block on a track lane, even
    // though the geometry would work: see the note in paintTimeline for why a
    // selection must not appear on an arrangement.
    //
    // `wv` may extend past the visible area, so callers clip; the frame->x mapping
    // deliberately uses the full untrimmed rect so it agrees with the wf::draw
    // underneath.
    void drawSelOverlay(HDC h, const RECT& wv, const Clip& c) {
        if (!c.buffer || !c.peaks) return;
        const int64_t nf = std::max<int64_t>(1, c.frames());
        const int ww = wv.right - wv.left;
        if (ww <= 0) return;
        int sx0 = wv.left + (int)((double)selStart / nf * ww);
        int sx1 = wv.left + (int)((double)selEnd / nf * ww);
        if (sx1 <= sx0) sx1 = sx0 + 1;   // a sub-pixel selection must still show
        RECT sr = { sx0, wv.top, sx1, wv.bottom };
        fill(h, sr, col::selRect);
        SaveDC(h); IntersectClipRect(h, sr.left, sr.top, sr.right, sr.bottom);
        wf::draw(h, wv, *c.heard(), *c.peaks, 0, c.frames(), col::waveSel);
        RestoreDC(h, -1);
        HPEN pen = CreatePen(PS_SOLID, 1, col::waveSel); HGDIOBJ op = SelectObject(h, pen);
        MoveToEx(h, sx0, wv.top, nullptr); LineTo(h, sx0, wv.bottom);
        MoveToEx(h, sx1, wv.top, nullptr); LineTo(h, sx1, wv.bottom);
        SelectObject(h, op); DeleteObject(pen);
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

    void paintTransport(HDC h) {
        fill(h, rcTransport, col::transport);
        button(h, tbRects[TB_ADD], L"+ Add Files", col::btn, col::text, hotTB == TB_ADD, fNorm);
        button(h, tbRects[TB_TRACK], L"+ Add Track", col::btn, col::text, hotTB == TB_TRACK, fNorm);

        bool tlPlaying = timelinePlaying && engine.isPlaying();
        std::wstring pa = tlPlaying ? L"\u275A\u275A  Pause" : L"\u25B6  Play All";
        bool canPlayAll = tlPlaying || timelineHasContent();
        if (canPlayAll)
            button(h, tbRects[TB_PLAYALL], pa, col::accentDk, col::text, hotTB == TB_PLAYALL, fBig);
        else   // nothing on the timeline yet -> show disabled rather than a dead green button
            button(h, tbRects[TB_PLAYALL], pa, col::btn, col::dim, false, fBig);
        button(h, tbRects[TB_STOP], L"\u25A0 Stop", col::btn, col::text, hotTB == TB_STOP, fNorm);

        // time readout
        double posSec, totSec;
        if (timelinePlaying) { posSec = (double)playheadFrame / rate; totSec = (double)doc.project().timelineLengthFrames() / rate; }
        else if (previewClipId >= 0) {
            posSec = (double)previewCursor / rate;
            const Clip* c = doc.project().findClip(previewClipId);
            totSec = c ? c->durationSec() : 0;
        } else { posSec = (double)playheadFrame / rate; totSec = (double)doc.project().timelineLengthFrames() / rate; }
        // global time-scale slider ("Scale" label + slider)
        textOut(h, scaleLabRc, L"Scale", col::dim, fSmall, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
        drawSliderFrac(h, zoomRc, zoomToFrac());
        // the mix volume: caption, slider, and its value
        textOut(h, mixLabRc, L"Mix volume", col::dim, fSmall, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
        drawSlider(h, mixVolRc, doc.project().mixGain);
        textOut(h, mixPctRc, gainLabel(doc.project().mixGain),
                doc.project().mixGain == 1.0f ? col::dim : col::text, fSmall,
                DT_LEFT | DT_VCENTER | DT_SINGLELINE);

        textOut(h, timeRc, fmtTime(posSec) + L"  /  " + fmtTime(totSec), col::text, fBig,
                DT_LEFT | DT_VCENTER | DT_SINGLELINE);

        // A pending selection undo counts: the buttons are the same action as
        // Ctrl+Z, so greying them while that would still do something would lie.
        COLORREF uf = (doc.canUndo() || canSelUndo()) ? col::text : col::dim;
        COLORREF rf = (doc.canRedo() || canSelRedo()) ? col::text : col::dim;
        button(h, tbRects[TB_UNDO], L"\u21B6 Undo", col::btn, uf, hotTB == TB_UNDO, fNorm);
        button(h, tbRects[TB_REDO], L"\u21B7 Redo", col::btn, rf, hotTB == TB_REDO, fNorm);
        // The list the two buttons above step through. Undo/redo is where you go
        // looking for "what have I done to this project", so that is where the
        // answer belongs -- it was previously only under Edit and Ctrl+H, which is
        // easy to miss entirely (the menu-bar "Timeline" entry got mistaken for it).
        //
        // While the project is behind its latest step, the button carries how far
        // back: the one thing about the history that should stay visible after the
        // undo's toast has gone, since an undone effect changes nothing on screen.
        int steps = 0, undone = 0;
        doc.historyCounts(steps, undone);   // every repaint: counts only, no strings
        const RECT& hr = tbRects[TB_HISTORY];
        if (undone == 0) {
            button(h, hr, L"\u2261 History", col::btn,
                   steps == 0 ? col::dim : col::text, hotTB == TB_HISTORY, fNorm);
        } else {
            button(h, hr, L"", col::btn, col::text, hotTB == TB_HISTORY, fNorm);
            const std::wstring badge = L"\u21B6" + std::to_wstring(undone);
            const int bw = std::max<int>(S(26), (int)badge.size() * S(8) + S(6));
            RECT b = { hr.right - S(6) - bw, hr.top + S(6), hr.right - S(6), hr.bottom - S(6) };
            roundFill(h, b, col::accentDk, col::accent, S(8));
            textOut(h, b, badge, col::text, fSmall, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            RECT lr = { hr.left + S(6), hr.top, b.left - S(2), hr.bottom };
            textOut(h, lr, L"\u2261 History", col::text, fNorm,
                    DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
        }
    }

    void paintLibrary(HDC h) {
        fill(h, rcLibrary, col::panel);
        RECT hdr = rcLibrary; hdr.bottom = hdr.top; // no header bar; draw hint if empty
        SaveDC(h); IntersectClipRect(h, rcLibrary.left, rcLibrary.top, rcLibrary.right, rcLibrary.bottom);

        if (doc.project().library.empty()) {
            RECT r = rcLibrary;
            textOut(h, r, L"Click \u201C+ Add Files\u201D to load audio clips.\n"
                          L"Drag a clip up onto a track to place it.",
                    col::dim, fNorm, DT_CENTER | DT_VCENTER);
        }

        for (const auto& cl : cards) {
            const Clip* c = doc.project().findClip(cl.clipId);
            if (!c) continue;
            bool selHere = (selClipId == cl.clipId);
            bool dragThis = (mode == Mode::CardDrag && dragged && cl.clipId == dragClipId);
            roundFill(h, cl.card, selHere ? col::cardSel : col::card,
                      dragThis ? col::accent : col::cardEdge, S(8));

            // play/pause and stop buttons
            bool playingThis = (previewClipId == cl.clipId) && engine.isPlaying();
            paintPlayIcon(h, cl.play, playingThis);
            paintStopIcon(h, cl.stop, canStopClip(cl.clipId));

            // name + duration
            textOut(h, cl.name, c->name, col::text, fBold, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
            // delete x
            textOut(h, cl.del, L"\u2715", col::dim, fSmall, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

            // waveform
            fill(h, cl.wave, col::waveBg);
            if (c->buffer && c->peaks) {
                int64_t nf = c->frames();
                wf::draw(h, cl.wave, *c->heard(), *c->peaks, 0, nf, col::wave);
                // selection overlay
                if (selectionCovers(cl.clipId)) drawSelOverlay(h, cl.wave, *c);
                // preview cursor line
                if (previewClipId == cl.clipId) {
                    int wl = cl.wave.left, ww = cl.wave.right - cl.wave.left;
                    int cx = wl + (int)((double)previewCursor / std::max<int64_t>(1, nf) * ww);
                    HPEN pen = CreatePen(PS_SOLID, S(1), col::playhead); HGDIOBJ op = SelectObject(h, pen);
                    MoveToEx(h, cx, cl.wave.top, nullptr); LineTo(h, cx, cl.wave.bottom);
                    SelectObject(h, op); DeleteObject(pen);
                }
            }
            // selection-action buttons (crop / save selection as new clip).
            // "New clip" rather than "Save sel": the button makes a clip in the
            // library, and anything starting with "Save"/"Export" reads as writing
            // a file -- which is a different feature sitting in the same menu.
            if (hasSel() && selClipId == cl.clipId) {
                button(h, cl.crop, L"Crop", col::accentDk, col::text,
                       hotSelClip == cl.clipId && hotSelBtn == 1, fSmall);
                button(h, cl.savesel, L"New clip", col::accentDk, col::text,
                       hotSelClip == cl.clipId && hotSelBtn == 2, fSmall);
            }
            // duration inside the wave, bottom-right
            RECT dr = { cl.wave.left, cl.wave.bottom - S(15), cl.wave.right - S(3), cl.wave.bottom - S(2) };
            textOut(h, dr, fmtTime(c->durationSec()), col::dim, fSmall, DT_RIGHT | DT_BOTTOM | DT_SINGLELINE);
            // ...and bottom-left, whether a timbre EQ is on it right now.
            if (c->hasEq()) paintEqTag(h, cl.wave.left + S(3), cl.wave.bottom - S(16));

            // volume slider row
            RECT spk = { cl.card.left + S(8), cl.vol.top - S(2), cl.vol.left - S(2), cl.vol.bottom + S(2) };
            textOut(h, spk, L"\U0001F509", col::dim, fSmall, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
            drawSlider(h, cl.vol, c->gain);
            textOut(h, cl.volPct, gainLabel(c->gain), col::dim, fSmall, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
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

    void paintPlayIcon(HDC h, const RECT& r, bool playing) {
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
        roundFill(h, r, enabled ? col::accent : col::btn, enabled ? col::accentDk : col::cardEdge, S(4));
        const int cx = (r.left + r.right) / 2, cy = (r.top + r.bottom) / 2, s = (r.right - r.left) / 4;
        const RECT sq = { cx - s, cy - s, cx + s, cy + s };
        HBRUSH b = CreateSolidBrush(enabled ? col::bg : col::dim);
        FillRect(h, &sq, b);
        DeleteObject(b);
    }

    // One clip block on a lane: rounded body, waveform, name. Shared by the clips
    // actually sitting on a track and by the ghosts showing where a drag will drop
    // them, so a ghost can never come to look like something the drop won't
    // produce. `body`/`edge` are what distinguish the two.
    void drawClipBlock(HDC h, const RECT& g, const Clip* c, COLORREF body, COLORREF edge) {
        roundFill(h, g, body, edge, S(6));
        RECT wv = { g.left + S(3), g.top + S(18), g.right - S(3), g.bottom - S(4) };
        if (c && c->buffer && c->peaks && wv.right > wv.left) {
            SaveDC(h); IntersectClipRect(h, wv.left, wv.top, wv.right, wv.bottom);
            wf::draw(h, wv, *c->heard(), *c->peaks, 0, c->frames(), RGB(180, 210, 245));
            // Deliberately *no* selection overlay here. It was drawn for a
            // while, on the reasoning that a selection belongs to the clip and
            // so belongs on every surface showing that clip -- but on a track
            // lane a highlighted band reads as "this is the part that plays",
            // and it isn't: timeline playback renders the whole placement
            // (TimelineSegment has no trim, see engine.cpp). The selection is
            // an editing cursor scoped to the library, not an in/out point. To
            // put part of a clip on a track, "New clip from selection" and
            // drag that; that clip's length is then the honest arrangement.
            RestoreDC(h, -1);
        }
        RECT nm = { g.left + S(6), g.top + S(2), g.right - S(4), g.top + S(18) };
        if (c && c->hasEq() && nm.right - nm.left > S(60)) {
            // At the end of the name row, where a long name ellipsises before it.
            const RECT tag = paintEqTag(h, nm.right - eqTagW(), g.top + S(3));
            nm.right = tag.left - S(3);
        }
        textOut(h, nm, c ? c->name : L"", col::text, fSmall, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    }

    // The "EQ" tag on a clip's card and on its blocks on the timeline: this clip has a
    // timbre EQ on it right now. An EQ changes nothing else that is visible, so this
    // is the one place that says whether a match -- or the undo of one -- is in effect.
    int eqTagW() const { return S(22); }
    RECT paintEqTag(HDC h, int x, int y) {
        RECT r = { x, y, x + eqTagW(), y + S(13) };
        roundFill(h, r, col::accentDk, col::accent, S(4));
        textOut(h, r, L"EQ", col::text, fSmall, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        return r;
    }

    void paintTimeline(HDC h) {
        fill(h, rcTimeline, col::bg);
        // ruler
        RECT rr = { rcTimeline.left + trackHeaderW, rcTimeline.top, rcTimeline.right, rcTimeline.top + rulerH };
        fill(h, rr, col::ruler);
        RECT rlh = { rcTimeline.left, rcTimeline.top, rcTimeline.left + trackHeaderW, rcTimeline.top + rulerH };
        fill(h, rlh, col::transport);
        textOut(h, rlh, L"Tracks", col::dim, fSmall, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        paintRulerTicks(h, rr);
        // playhead handle on the ruler (makes the vertical line read as a playhead).
        // Always drawn, playing or not: it is where Play All starts, and where a click
        // on the ruler just put it. A library clip's preview doesn't move it, and
        // hidden then, nothing would show where the timeline will play from.
        {
            int px = frameToX(playheadFrame);
            int laneLeft = rcTimeline.left + trackHeaderW;
            if (px >= laneLeft && px <= rcTimeline.right) {
                POINT tri[3] = { { px - S(5), rr.top }, { px + S(5), rr.top }, { px, rr.bottom } };
                HBRUSH b = CreateSolidBrush(col::playhead); HPEN pen = CreatePen(PS_SOLID, 1, col::playhead);
                HGDIOBJ ob = SelectObject(h, b), op = SelectObject(h, pen);
                Polygon(h, tri, 3);
                SelectObject(h, ob); SelectObject(h, op); DeleteObject(b); DeleteObject(pen);
            }
        }

        SaveDC(h); IntersectClipRect(h, rcTimeline.left, rcTimeline.top + rulerH, rcTimeline.right, laneClipBottom());
        for (const auto& tl : trackLays) {
            const Track* t = nullptr;
            for (auto& tt : doc.project().tracks) if (tt.id == tl.trackId) t = &tt;
            // header
            fill(h, tl.header, col::transport);
            RECT edge = { tl.header.right - 1, tl.header.top, tl.header.right, tl.header.bottom };
            fill(h, edge, col::cardEdge);
            textOut(h, tl.nameRc, t ? t->name : L"", col::text, fBold, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
            // track volume: named, and with its value, over the slider -- the one
            // place a track's volume can be read. Brighter when not at 100%.
            const float tg = t ? t->gain : 1.0f;
            textOut(h, tl.volLab, L"Volume", col::dim, fSmall, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
            textOut(h, tl.volLab, gainLabel(tg), tg == 1.0f ? col::dim : col::text, fSmall,
                    DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
            RECT tspk = { tl.header.left + S(8), tl.volRc.top - S(3), tl.volRc.left - S(2), tl.volRc.bottom + S(3) };
            textOut(h, tspk, L"\U0001F509", col::dim, fSmall, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
            drawSlider(h, tl.volRc, tg);
            if (doc.project().tracks.size() > 1)
                textOut(h, tl.delRc, L"\u2715", col::dim, fSmall, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            // lane bg
            fill(h, tl.lane, col::panel);
            RECT laneln = { tl.lane.left, tl.lane.bottom - 1, tl.lane.right, tl.lane.bottom };
            fill(h, laneln, col::bg);
        }
        // Everything from here to the matching RestoreDC lives in *lane* space, so
        // it is clipped to the right of the fixed track-header column as well. A
        // clip that starts before the scrolled-to time extends off the left of the
        // lane, and without this it paints straight over the header -- swallowing
        // the track's name and volume slider, which are supposed to stay put no
        // matter where the view is scrolled to.
        SaveDC(h);
        IntersectClipRect(h, rcTimeline.left + trackHeaderW, rcTimeline.top + rulerH,
                          rcTimeline.right, laneClipBottom());
        // placed clips
        for (const auto& pl : placed) {
            const Clip* c = doc.project().findClip(pl.clipId);
            const bool moving = dragCarries(pl.trackId, pl.index);
            // While actively dragging, a clip the drag is carrying is drawn as a
            // floating ghost (below); leave just a faint outline in its home slot.
            if (moving && dragged) { roundFill(h, pl.rc, col::panel, col::cardEdge, S(6)); continue; }
            drawClipBlock(h, pl.rc, c, moving ? col::clipBlkSel : col::clipBlk, col::cardEdge);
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
                        const Track* tk = nullptr; for (auto& tt : doc.project().tracks) if (tt.id == tid) tk = &tt;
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
                // Every carried clip shifts by the same amount, which is how far
                // the grabbed one has travelled from where it started.
                const int64_t delta = dragSnapStart - home->clips[moveIndex].startFrame;
                // A ripple carries the whole tail of the lane, and the ghost shows
                // all of it: seeing only the grabbed clip move would hide the fact
                // that everything downstream is going with it.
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
                        // A ripple can't collide -- it is clamped flush against the
                        // clip in front and takes its followers with it -- so only a
                        // plain move can go red.
                        const bool ok = rippleDrag || (tk && !tk->overlaps(start, pc.lengthFrames, ignore));
                        drawClipBlock(h, g, doc.project().findClip(pc.clipId),
                                      ok ? col::clipBlkSel : col::stop, col::text);
                        if (i == moveIndex) { grabbed = g; grabbedOk = ok; }
                    }
                    // Say what the gesture currently is and what it is doing. A
                    // ripple and a move look alike until they land, and the whole
                    // point of the modifier is invisible otherwise -- this is also
                    // the only feedback that says the Shift was actually received.
                    const double sec = (double)delta / (rate > 0 ? rate : 48000);
                    wchar_t buf[128];
                    if (rippleDrag) {
                        const double gap = (double)(home->gapBefore(moveIndex) + delta)
                                         / (rate > 0 ? rate : 48000);
                        swprintf(buf, 128, L"ripple \u2022 gap %.2f s \u2022 carrying %d clip%s",
                                 std::max(0.0, gap), last - moveIndex + 1,
                                 (last - moveIndex + 1) == 1 ? L"" : L"s");
                    } else if (!grabbedOk) {
                        // The red ghost is the moment the feature is needed and the
                        // moment it looks like a bug: the drag has run into the next
                        // clip and will be refused. So this badge stops reporting a
                        // distance nothing will move by and names the way out
                        // instead -- it is the only text on screen at the instant
                        // the reader is asking "why won't it go there?".
                        // ...but only on the clip's own lane. A ripple is lane-locked,
                        // so it is no answer to "that other track is already full".
                        swprintf(buf, 128, tid == moveTrackId
                                 ? L"won\u2019t fit \u2014 the next clip is in the way"
                                   L"   \u2022   Shift: carry it and the rest along"
                                 : L"won\u2019t fit \u2014 there is already a clip here");
                    } else {
                        // The plain move says what the *other* gesture is, because
                        // a modifier nobody mentions is a feature nobody finds --
                        // and this is the one instant the reader is certain to be
                        // looking at the clip and thinking about where it goes.
                        // Dropped once Shift has been used: by then it's known.
                        swprintf(buf, 128, L"move \u2022 %+.2f s%s", sec,
                                 rippleShift ? L"" : L"   \u2022   Shift: carry the later clips too");
                    }
                    // Wide enough for the longest badge even when the clip is a
                    // sliver: the hint is worth more than staying inside the block.
                    RECT br = { grabbed.left + S(6), grabbed.bottom - S(17),
                                std::max(grabbed.right, (LONG)(grabbed.left + S(520))) - S(4),
                                grabbed.bottom - S(3) };
                    textOut(h, br, buf, col::text, fSmall, DT_LEFT | DT_BOTTOM | DT_SINGLELINE);
                }
            }
        }
        // playhead (always: see its handle on the ruler)
        {
            int px = frameToX(playheadFrame);
            if (px >= rcTimeline.left + trackHeaderW && px <= rcTimeline.right) {
                HPEN pen = CreatePen(PS_SOLID, S(1), col::playhead); HGDIOBJ op = SelectObject(h, pen);
                MoveToEx(h, px, rcTimeline.top + rulerH, nullptr); LineTo(h, px, laneClipBottom());
                SelectObject(h, op); DeleteObject(pen);
            }
        }
        RestoreDC(h, -1);   // out of lane space, back to the whole tracks pane
        RestoreDC(h, -1);

        // Scrollbars last and outside the lane clip, which now stops above the
        // horizontal one -- drawing them inside it would clip the bar away.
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

    void paintRulerTicks(HDC h, const RECT& rr) {
        double secPerTick = 1.0;
        while (secPerTick * pxPerSec < S(60)) secPerTick *= 2;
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
        const int64_t raw = xToFrame(p.x) - moveGrabOffset;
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

    // --------------------------------------------------------- actions
    void addFiles() { addAudioPaths(dlg::openAudioFiles(hwnd)); }
    // Decode each file and add it to the library as a clip, as Add Files does. A file
    // that won't decode is named in the message: several can arrive at once from a
    // command line, and "unsupported or missing" alone doesn't say which.
    void addAudioPaths(const std::vector<std::wstring>& paths) {
        for (auto& p : paths) {
            std::wstring err;
            auto buf = mfio::decodeFile(p, rate, &err);
            if (!buf) {
                MessageBoxW(hwnd, (std::wstring(PathFindFileNameW(p.c_str())) + L":\n" + err).c_str(),
                            L"Could not load", MB_ICONWARNING);
                continue;
            }
            std::wstring name = PathFindFileNameW(p.c_str());
            size_t dot = name.find_last_of(L'.'); if (dot != std::wstring::npos) name = name.substr(0, dot);
            doc.addClip(name, buf, p, L"Add clip '" + name + L"'");
        }
        clampScroll(); refresh();
    }

    // Play / pause a clip preview. `useSel` asks for the selection-only audition;
    // it is ignored when the clip has no selection. `ownRangeOnly` marks a control
    // that speaks for one range only (the editor's button pair) as opposed to one
    // that stands for whatever is playing (the card, the Space key).
    //
    // The decision itself lives in transport::decide so it can be tested headlessly;
    // this is just the translation to and from the engine. Play/resume always
    // starts at previewCursor, so clicking the waveform while paused or stopped
    // moves where playback picks up.
    void togglePreview(int clipId, bool useSel, bool ownRangeOnly = false) {
        transport::State st;
        st.clipId = previewClipId; st.isSel = previewIsSel;
        st.begin = previewBegin;   st.end = previewEnd;
        st.playing = engine.isPlaying(); st.paused = engine.isPaused();
        st.seekPending = previewSeekPending; st.timeline = timelinePlaying;

        transport::Press pr;
        pr.clipId = clipId;
        pr.wantSel = useSel && hasSel() && selClipId == clipId;
        pr.ownRangeOnly = ownRangeOnly;
        pr.selBegin = selStart; pr.selEnd = selEnd;

        transport::Plan plan = transport::decide(st, pr);
        switch (plan.act) {
        case transport::Act::Pause:  engine.pause();  refresh(); return;
        case transport::Act::Resume: syncPlaybackGains(); engine.resume(); refresh(); return;
        case transport::Act::Restart: break;
        }
        const int64_t from = plan.from == transport::From::Cursor   ? previewCursor
                           : plan.from == transport::From::SelStart ? selStart
                                                                    : 0;
        startPreview(clipId, from, pr.wantSel);
    }
    // The library card's play button auditions the selection when there is one.
    void togglePlayClip(int clipId) { togglePreview(clipId, true); }
    // Where a stopped clip's cursor rests: the start of its selection, if it has one --
    // the card's play auditions the selection -- else the start of the clip.
    int64_t clipHome(int clipId) const { return selectionCovers(clipId) ? selStart : 0; }
    // Whether a clip's stop button has anything to do: the clip is playing, paused or
    // has finished (the engine holds its preview), or its cursor is somewhere other
    // than where a stop would put it. (A previewed clip is never the timeline's:
    // playAll and the preview paths each clear the other.)
    bool canStopClip(int clipId) const {
        return previewClipId == clipId && (engine.hasSource() || previewCursor != clipHome(clipId));
    }
    // A card's stop button: stop the clip and put its cursor back where the next play
    // starts (clipHome). The clip stays the active one -- its cursor shows, and Space
    // and its play button start it from there -- unlike the toolbar's Stop, which
    // stops whatever is playing and leaves no clip active.
    void stopClip(int clipId) {
        if (!canStopClip(clipId)) return;
        engine.stop();
        armedPreview.reset(); armedPreviewClipId = -1;
        previewIsSel = false; previewBegin = previewEnd = 0;
        previewCursor = clipHome(clipId);
        previewSeekPending = true;   // the next play arms afresh, from the cursor
        refresh();
    }

    // (Re)arm a preview source for `clipId` and start it at `startFrame`.
    void startPreview(int clipId, int64_t startFrame, bool useSel) {
        const Clip* c = doc.project().findClip(clipId);
        if (!c || !c->buffer) return;
        const bool sel = useSel && hasSel() && selClipId == clipId;
        const int64_t begin = sel ? selStart : 0;
        const int64_t end   = sel ? selEnd   : c->frames();
        if (end <= begin) return;
        if (startFrame < begin || startFrame >= end) startFrame = begin;   // restart if at the end
        timelinePlaying = false;
        previewClipId = clipId; previewIsSel = sel;
        previewBegin = begin; previewEnd = end;
        previewCursor = startFrame; previewSeekPending = false;
        armedPreview = std::make_shared<BufferSource>(c->heard(), begin, end, c->gain);
        armedPreviewClipId = clipId;
        engine.play(armedPreview, startFrame - begin);
        refresh();
    }
    void playSelection() { if (hasSel()) startPreview(selClipId, selStart, true); }

    // Move the play cursor. Takes effect immediately while playing; otherwise it is
    // remembered and honoured by the next play/resume.
    void seekClip(int clipId, int64_t frame) {
        const Clip* c = doc.project().findClip(clipId);
        if (!c) return;
        frame = std::max<int64_t>(0, std::min(frame, c->frames()));
        // The cursor moves to this clip, so whatever else the engine holds -- the
        // timeline, or another clip's preview -- stops. Left going, it would drive this
        // clip's cursor (onTimer reads the engine's position as the preview's) with
        // audio that isn't this clip, and nothing would follow it any more: not the
        // playhead, not a volume change.
        if (timelinePlaying || (engine.hasSource() && previewClipId != clipId)) stopAll();
        // Stay inside a selection audition only while the target is still in range.
        const bool keepSel = previewIsSel && previewClipId == clipId && hasSel() &&
                             selClipId == clipId && frame >= selStart && frame < selEnd;
        const bool playing = !timelinePlaying && previewClipId == clipId && engine.isPlaying();
        timelinePlaying = false;
        if (playing) { startPreview(clipId, frame, keepSel); return; }
        previewClipId = clipId; previewIsSel = keepSel;
        previewCursor = frame; previewSeekPending = true;
        refresh();
    }

    // True when the waveform selection belongs to `clipId` and spans something —
    // i.e. a "(selection)" menu item may run on that clip. A selection left over
    // on some *other* clip must never silently narrow an operation.
    bool selectionCovers(int clipId) const {
        return hasSel() && selClipId == clipId && selEnd > selStart;
    }

    // "the selection in 'take 2' (0:12.30 – 0:18.00, 5.70 s)" — the "Applies to:"
    // line of both effect dialogs, so the range chosen in the menu is restated
    // where the settings are chosen.
    std::wstring selectionScopeLabel(int clipId) const {
        const Clip* c = doc.project().findClip(clipId);
        const std::wstring name = c ? c->name : L"clip";
        const double rate = (c && c->buffer && c->buffer->sampleRate > 0) ? c->buffer->sampleRate : 48000.0;
        const double t0 = selStart / rate, t1 = selEnd / rate;
        wchar_t d[160];
        swprintf(d, 160, L" (%s \u2013 %s, %.2f s)", fmtTime(t0).c_str(), fmtTime(t1).c_str(), t1 - t0);
        return L"the selection in '" + name + L"'" + d;
    }

    void saveSelectionAsClip() {
        if (!hasSel()) return;
        const Clip* c = doc.project().findClip(selClipId);
        if (!c || !c->buffer) return;
        std::wstring name = c->name + L" (clip)";
        if (!dlg::promptText(hwnd, L"New clip from selection", L"Clip name:", name)) return;
        doc.addClipFromRange(selClipId, selStart, selEnd, name,
                             L"New clip '" + name + L"' from selection");
        clampScroll(); refresh();
    }

    void cropSelection() {
        if (!hasSel()) return;
        Clip* c = doc.project().findClip(selClipId);
        if (!c || !c->buffer) return;
        int id = c->id; std::wstring nm = c->name;
        auto slice = sliceBuffer(*c->buffer, selStart, selEnd);

        // Crop only trims the clip in-editor (undoable). We never overwrite or
        // delete the original file on disk — to keep a cropped copy, use
        // "New clip from selection" or export.
        doc.replaceClipBuffer(id, slice, L"Crop '" + nm + L"'");
        selStart = 0; selEnd = 0; selClipId = -1;
        refresh();
    }

    // "Crop to selection" keeps the selection and throws away the rest; these
    // two are its opposite, and the manual counterpart to "Remove non-voice".
    // The automatic detector can only remove what it can recognise, and some
    // non-speech events (a creak, a swallow, a shuffle that rings) are harmonic
    // and syllable-length -- indistinguishable from voice at any sensitivity.
    // When the user can hear it but the detector can't, they select it and say
    // so directly.
    //
    // `keepLength` silences the range in place, which is what you want between
    // sentences: the pause stays the length it was, so nothing downstream in the
    // timeline shifts. Otherwise the range is cut out and the gap closed.
    void removeSelectedRange(int clipId, bool keepLength) {
        if (!selectionCovers(clipId)) return;
        Clip* c = doc.project().findClip(clipId);
        if (!c || !c->buffer) return;
        const std::wstring nm = c->name;
        auto edited = keepLength ? dsp::silenceRange(*c->buffer, selStart, selEnd)
                                 : dsp::deleteRange(*c->buffer, selStart, selEnd);
        if (!edited) {
            MessageBoxW(hwnd, L"The selection is empty.", L"Edit selection", MB_ICONINFORMATION);
            return;
        }
        doc.replaceClipBuffer(clipId, edited,
                              (keepLength ? L"Silence selection in '" : L"Delete selection from '") + nm + L"'");
        // Silencing leaves the timeline intact, so the selection still points at
        // the same audio and is worth keeping (the user can audition the result
        // with "Play selection"). Deleting moves everything after the cut, so
        // the old range no longer means anything.
        if (!keepLength) { selStart = selEnd = 0; selClipId = -1; }
        refresh();
    }

    void renameClip(int id) {
        const Clip* c = doc.project().findClip(id);
        if (!c) return;
        std::wstring name = c->name;
        if (dlg::promptText(hwnd, L"Rename clip", L"Clip name:", name)) { doc.renameClip(id, name); refresh(); }
    }

    // Run the voice cleaner over one clip.
    void voiceCleanClip(int clipId) {
        const Clip* c = doc.project().findClip(clipId);
        if (!c) return;
        voiceCleanClips({ clipId }, L"'" + c->name + L"'", false);
    }
    // ...or over just the waveform selection inside it.
    void voiceCleanClipSelection(int clipId) {
        if (!selectionCovers(clipId)) return;
        voiceCleanClips({ clipId }, selectionScopeLabel(clipId), true);
    }
    // Voice-clean every clip in the library (whole project).
    void voiceCleanAllClips() {
        std::vector<int> ids;
        for (auto& c : doc.project().library) ids.push_back(c.id);
        voiceCleanClips(ids, L"all clips", false);
    }
    // Voice-clean the (library) clips referenced by everything placed on a track.
    void voiceCleanTrack(int trackId) {
        const Track* t = doc.project().findTrack(trackId);
        if (!t) return;
        std::vector<int> ids;
        for (auto& pc : t->clips) ids.push_back(pc.clipId);
        voiceCleanClips(ids, L"track '" + t->name + L"'", false);
    }
    // Show the cleaner options once, then denoise the given clips as a single
    // undo step. Duplicate / empty clips are skipped. `selectionOnly` (only ever
    // set for a single-clip scope that the selection covers) keeps just the
    // selected range of the result.
    void voiceCleanClips(const std::vector<int>& ids, const std::wstring& scopeLabel,
                         bool selectionOnly) {
        std::vector<int> targets;
        for (int id : ids) {
            bool dup = false;
            for (int t : targets) if (t == id) { dup = true; break; }
            if (dup) continue;
            const Clip* c = doc.project().findClip(id);
            if (c && c->buffer && c->buffer->frames() > 0) targets.push_back(id);
        }
        if (targets.empty()) {
            MessageBoxW(hwnd, L"No audio to clean here.", L"Voice cleaner", MB_ICONINFORMATION);
            return;
        }
        // The current waveform selection (on any clip) doubles as the noise
        // sample for the Audacity-style profile algorithm's Get Noise Profile.
        AudioBufferPtr noiseSel;
        const bool selOnly = selectionOnly && targets.size() == 1 && selectionCovers(targets[0]);
        std::wstring scope = scopeLabel;
        if (targets.size() > 1) scope += L" (" + std::to_wstring(targets.size()) + L" clips)";
        dlg::VoiceCleanerContext ctx;
        ctx.opts = &nrOpts;
        ctx.profile = &noiseProfile;
        ctx.profileDesc = &noiseProfileDesc;
        ctx.scopeLabel = scope;
        if (hasSel()) {
            const Clip* sc = doc.project().findClip(selClipId);
            if (sc && sc->buffer) {
                noiseSel = sliceBuffer(*sc->buffer, selStart, selEnd);
                ctx.noiseSelection = noiseSel.get();
                ctx.selectionDesc = L"'" + sc->name + L"'";
            }
        }
        bool okDlg = dlg::voiceCleaner(hwnd, ctx);
        if (ctx.captured) rememberCapture(noiseProfile, noiseProfileDesc);
        if (!okDlg) return;
        dsp::NROptions opts = nrOpts;             // nrOpts persists for the session
        opts.noiseProfile = &noiseProfile;        // bind profile only for this call
        HCURSOR old = SetCursor(LoadCursor(nullptr, IDC_WAIT));
        std::vector<std::pair<int, AudioBufferPtr>> updates;
        int failed = 0;
        for (int id : targets) {
            const Clip* c = doc.project().findClip(id);
            if (!c || !c->buffer) continue;
            auto cleaned = dsp::denoise(*c->buffer, opts);
            // "Only the selection": the whole clip is analysed and cleaned (so the
            // noise estimate still sees the quiet gaps), then only the selected
            // range of that result is kept.
            if (cleaned && selOnly)
                cleaned = dsp::blendProcessedRange(*c->buffer, *cleaned, selStart, selEnd);
            if (cleaned) updates.push_back({ id, cleaned });
            else ++failed;
        }
        SetCursor(old);
        if (updates.empty()) {
            MessageBoxW(hwnd, L"Voice cleaner failed.", L"Voice cleaner", MB_ICONWARNING);
            return;
        }
        stopAll();   // buffers are changing under any active playback
        // scopeLabel already says whether this was a clip or a selection within one.
        std::wstring desc = targets.size() == 1
            ? L"Voice cleaner on " + scopeLabel
            : L"Voice cleaner (" + scopeLabel + L", " + std::to_wstring(updates.size()) + L" clips)";
        doc.replaceClipBuffers(updates, desc);
        refresh();
        if (failed)
            MessageBoxW(hwnd, L"Some clips could not be cleaned.", L"Voice cleaner", MB_ICONWARNING);
    }

    // ---- Remove non-voice (voice isolation) ----
    void removeNonVoiceClip(int clipId) {
        const Clip* c = doc.project().findClip(clipId);
        if (!c) return;
        removeNonVoiceClips({ clipId }, L"'" + c->name + L"'", false);
    }
    // ...or over just the waveform selection inside it.
    void removeNonVoiceClipSelection(int clipId) {
        if (!selectionCovers(clipId)) return;
        removeNonVoiceClips({ clipId }, selectionScopeLabel(clipId), true);
    }
    void removeNonVoiceAllClips() {
        std::vector<int> ids;
        for (auto& c : doc.project().library) ids.push_back(c.id);
        removeNonVoiceClips(ids, L"all clips", false);
    }
    void removeNonVoiceTrack(int trackId) {
        const Track* t = doc.project().findTrack(trackId);
        if (!t) return;
        std::vector<int> ids;
        for (auto& pc : t->clips) ids.push_back(pc.clipId);
        removeNonVoiceClips(ids, L"track '" + t->name + L"'", false);
    }
    // Show the isolation options once, then process the given clips as a single
    // undo step. Duplicate / empty clips are skipped. `selectionOnly` (only ever
    // set for a single-clip scope that the selection covers) keeps just the
    // selected range of the result.
    void removeNonVoiceClips(const std::vector<int>& ids, const std::wstring& scopeLabel,
                             bool selectionOnly) {
        std::vector<int> targets;
        for (int id : ids) {
            bool dup = false;
            for (int t : targets) if (t == id) { dup = true; break; }
            if (dup) continue;
            const Clip* c = doc.project().findClip(id);
            if (c && c->buffer && c->buffer->frames() > 0) targets.push_back(id);
        }
        if (targets.empty()) {
            MessageBoxW(hwnd, L"No audio to process here.", L"Remove non-voice", MB_ICONINFORMATION);
            return;
        }
        const bool selOnly = selectionOnly && targets.size() == 1 && selectionCovers(targets[0]);
        std::wstring scope = scopeLabel;
        if (targets.size() > 1) scope += L" (" + std::to_wstring(targets.size()) + L" clips)";
        dlg::VoiceIsolateContext ctx;
        ctx.opts = &viOpts;
        ctx.scopeLabel = scope;
        if (!dlg::voiceIsolate(hwnd, ctx)) return;

        HCURSOR old = SetCursor(LoadCursor(nullptr, IDC_WAIT));
        std::vector<std::pair<int, AudioBufferPtr>> updates;
        double removedSec = 0.0; int segments = 0;
        for (int id : targets) {
            const Clip* c = doc.project().findClip(id);
            if (!c || !c->buffer) continue;
            dsp::VoiceIsolateStats st;
            // "Only the selection": voice detection still runs over the whole clip
            // (it needs the surrounding context), but only the selected range of
            // the result is kept — and only that range is counted in the stats.
            auto processed = selOnly
                ? dsp::isolateVoice(*c->buffer, viOpts, &st, selStart, selEnd)
                : dsp::isolateVoice(*c->buffer, viOpts, &st);
            if (processed && selOnly)
                processed = dsp::blendProcessedRange(*c->buffer, *processed, selStart, selEnd);
            if (!processed) continue;
            removedSec += st.removedSeconds;
            segments += st.segments;
            updates.push_back({ id, processed });
        }
        SetCursor(old);
        if (updates.empty()) {
            MessageBoxW(hwnd, L"Nothing could be processed.", L"Remove non-voice", MB_ICONWARNING);
            return;
        }
        stopAll();   // buffers are changing under any active playback
        // scopeLabel already says whether this was a clip or a selection within one.
        std::wstring desc = (viOpts.residue ? L"Preview removed non-voice in "
                                            : L"Remove non-voice from ") + scopeLabel;
        doc.replaceClipBuffers(updates, desc);
        refresh();
        // The counts cover only what was actually changed, so say which that was.
        const wchar_t* where = selOnly ? L" (within the selection)" : L"";
        wchar_t msg[320];
        swprintf(msg, 320,
                 viOpts.residue
                     ? L"Kept only the non-voice material: %.1f s across %d voice segment(s)%s.\n\n"
                       L"Undo (Ctrl+Z) to go back."
                     : L"Silenced %.1f s of non-voice, keeping %d voice segment(s)%s.\n\n"
                       L"Undo (Ctrl+Z) to go back.",
                 removedSec, segments, where);
        MessageBoxW(hwnd, msg, L"Remove non-voice", MB_ICONINFORMATION);
    }

    // ---- Matching clips to each other: volume and timbre ----
    // Both run the same way (see match.h). The menu picks which clips -- a set made
    // alike, or one clip made like the rest -- and the dialog picks what they are
    // matched to: the average, or one clip set as the standard. Each matched clip
    // then gets one setting for its whole length (a volume, or one EQ curve), and
    // the lot is a single undo step.

    // The dialog's reference list: the pool by name, with the remembered standard
    // preselected when it is one of them.
    dlg::MatchReference matchReferenceFor(const match::ClipSet& s) const {
        dlg::MatchReference r;
        r.averageLabel = s.single() ? L"The average of " + s.others : L"The average of them all";
        const std::vector<int> pool = s.poolIndices();
        const int pre = s.referenceFor(matchRefClipId);
        for (int k = 0; k < (int)pool.size(); ++k) {
            r.clipNames.push_back(s.names[pool[k]]);
            r.clipIds.push_back(s.ids[pool[k]]);
            if (pool[k] == pre) r.choice = k;
        }
        return r;
    }

    // A match that takes its clips from tracks offers them as a tick-list in its
    // dialog, so a music track can be left out of "all tracks" or a clip matched to
    // two tracks' worth of takes. `subject` is the clip matched to the rest (-1: a
    // set); `trackIds` are ticked to begin with. Library-wide matches have none.
    struct TrackPick {
        bool on = false; int subject = -1; std::vector<int> trackIds;
        TrackPick() = default;
        explicit TrackPick(std::vector<int> ids, int subj = -1)
            : on(true), subject(subj), trackIds(std::move(ids)) {}
    };
    std::vector<int> allTrackIds() const {
        std::vector<int> v;
        for (const Track& t : doc.project().tracks) v.push_back(t.id);
        return v;
    }
    // The dialog's tick-list for `pick`, with a rebuild that keeps `*cur` -- the set
    // the dialog's choices refer to, and the one that is matched on Apply -- in step
    // with the ticks.
    dlg::MatchTracks trackPicker(const TrackPick& pick, std::shared_ptr<match::ClipSet> cur) {
        dlg::MatchTracks mt;
        if (!pick.on) return mt;
        std::vector<int> ids;   // the listed tracks, parallel to mt.labels
        for (const Track& t : doc.project().tracks) {
            // Counted the way the match counts: distinct clips that have audio.
            const int n = match::trackSet(doc.project(), t.id).size();
            if (n == 0) continue;   // nothing to take from it
            ids.push_back(t.id);
            mt.labels.push_back(t.name + L" (" + clipCount(n) + L")");
            mt.ticked.push_back(std::find(pick.trackIds.begin(), pick.trackIds.end(), t.id)
                                != pick.trackIds.end() ? 1 : 0);
        }
        mt.rebuild = [this, pick, ids, cur](const std::vector<uint8_t>& ticked,
                                            dlg::MatchReference& ref, std::wstring& scope) {
            std::vector<int> chosen;
            for (size_t i = 0; i < ids.size() && i < ticked.size(); ++i)
                if (ticked[i]) chosen.push_back(ids[i]);
            *cur = pick.subject >= 0 ? match::clipToTracks(doc.project(), pick.subject, chosen)
                                     : match::tracksSet(doc.project(), chosen);
            ref = matchReferenceFor(*cur);
            scope = scopeText(*cur, chosen.empty());
            return cur->usable();
        };
        mt.usable = cur->usable();
        return mt;
    }
    // The dialog's "Applies to:" text. When there is nothing to match, the reason
    // comes first, since a long label is cut at its end.
    static std::wstring scopeText(const match::ClipSet& s, bool noTracks) {
        if (noTracks) return L"nothing \u2014 no tracks are ticked";
        return s.usable() ? s.label : L"not enough clips to match yet \u2014 " + s.label;
    }
    // Back from the dialog: the chosen set index (-1 = the average), remembered.
    int takeReference(const match::ClipSet& s, const dlg::MatchReference& r) {
        const std::vector<int> pool = s.poolIndices();
        const int ref = (r.choice >= 0 && r.choice < (int)pool.size()) ? pool[r.choice] : -1;
        matchRefClipId = ref >= 0 ? s.ids[ref] : -1;
        return ref;
    }
    // What the clips were matched to, for the undo step and the summary:
    // "their average", "the average of the other 7 clips on 'Voice'", "'take 2'".
    static std::wstring matchTargetText(const match::ClipSet& s, int ref) {
        if (ref >= 0) return L"'" + s.names[ref] + L"'";
        return s.single() ? L"the average of " + s.others : std::wstring(L"their average");
    }
    static std::wstring db1(double v) {
        wchar_t b[32]; swprintf(b, 32, L"%.1f", v); return b;
    }
    static std::wstring signedDb(double v) {
        wchar_t b[32]; swprintf(b, 32, L"%+.1f dB", v); return b;
    }
    static std::wstring clipCount(int n) {
        return std::to_wstring(n) + (n == 1 ? L" clip" : L" clips");
    }

    // Why a volume match couldn't be made. Names the clip that is actually the
    // problem: blaming the one being matched when it is the others that are silent
    // sends the user to fix the wrong thing.
    std::wstring volumeFailure(const match::ClipSet& s, const match::VolumeResult& r, int ref) const {
        const int subject = s.single() ? s.firstChanged() : -1;
        const wchar_t* silent = L" \u2014 it is silent, or its volume is all the way down.";
        switch (r.failure) {
        case match::Failure::Subject:
            if (subject < 0) return L"There is nothing to match.";
            return L"'" + s.names[subject] + L"' has no speech to measure" + silent;
        case match::Failure::Reference:
            return L"'" + s.names[ref] + L"' has no speech to measure" + silent;
        case match::Failure::Pool:
            return std::wstring(subject >= 0 ? L"None of the other clips" : L"None of these clips")
                 + L" has any speech to measure \u2014 they are silent, or their volumes are "
                   L"all the way down.";
        default: {   // Alone
            int only = -1;
            for (int i = 0; i < s.size(); ++i) if (r.measured[i]) only = i;
            return (only >= 0 ? L"Only '" + s.names[only] + L"'" : std::wstring(L"Only one clip"))
                 + L" has any speech to measure; the others are silent or turned all the way "
                   L"down, so there is nothing to match it to.";
        }
        }
    }

    // What a volume match did, for its summary box (and the volume half of a
    // timbre-and-volume match). `changed`: whether any volume moved.
    std::wstring volumeSummary(const match::ClipSet& s, const match::VolumeResult& r, int ref,
                               bool changed, const std::wstring& target) const {
        const int subject = s.single() ? s.firstChanged() : -1;
        std::wstring msg;
        if (subject >= 0) {
            const std::wstring who = L"'" + s.names[subject] + L"'";
            const double moved = 20.0 * std::log10(r.newGain[subject] / r.oldGain[subject]);
            if (changed)
                msg = L"Turned " + who + (moved >= 0 ? L" up " : L" down ")
                    + db1(std::fabs(moved)) + L" dB to match " + target + L".";
            // Held at a limit, possibly one it was already sitting at from an earlier
            // match -- in which case nothing moved, but "it already matches" would be
            // false.
            if (!r.held.empty())
                msg += (changed ? L" That is as far as a clip's volume goes, so it is still "
                                : who + L" is already as far as a clip's volume goes, and still ")
                     + db1(r.after.db) + L" dB "
                     + (r.newGain[subject] >= match::kMaxMatchGain ? L"quieter" : L"louder")
                     + L" than " + target + L".";
            else if (!changed)
                msg = who + L" already matches " + target + L".";
        } else {
            int matched = 0;
            for (int i = 0; i < s.size(); ++i)
                if (s.change[i] && r.measured[i] && i != ref) ++matched;
            // As above: nothing moving means "already matched" only if nothing is
            // being held back from matching by a volume limit.
            msg = changed ? L"Matched the volume of " + clipCount(matched) + L" to " + target + L"."
                : r.held.empty() ? L"These clips already match " + target
                                   + L" \u2014 no volume needed to change."
                : L"No volume changed: the clips that still differ from " + target
                  + L" are already as far as a clip's volume goes.";
            if (ref >= 0 && changed) msg += L" '" + s.names[ref] + L"' itself was left as it is.";
            // How far apart they were and are -- the worst pair, named, so it can be
            // checked by ear.
            if (r.before.valid() && changed) {
                msg += L"\n\nBefore, the loudest and quietest were '" + s.names[r.before.a]
                     + L"' and '" + s.names[r.before.b] + L"', " + db1(r.before.db) + L" dB apart. ";
                msg += !r.after.valid() || r.after.db < 0.05
                     ? std::wstring(L"Now their speech all measures the same.")
                     : L"Now the furthest apart are '" + s.names[r.after.a] + L"' and '"
                       + s.names[r.after.b] + L"', " + db1(r.after.db) + L" dB.";
            }
            if (r.biggest >= 0 && r.changed > 1)
                msg += L"\n\nThe biggest change was to '" + s.names[r.biggest] + L"': "
                     + signedDb(r.biggestDb) + L".";
        }
        // A clip that needed more than a volume can give is usually not like the
        // others in some other way too, which is worth a look before trusting it.
        if (!r.held.empty() && subject < 0) {
            const int n = (int)r.held.size();
            msg += L"\n\n'" + s.names[r.held[0]] + L"'"
                 + (n > 1 ? L" and " + std::to_wstring(n - 1) + (n == 2 ? L" other" : L" others")
                          : std::wstring())
                 + L" needed more of a change than a clip's volume allows (it goes from \u221226 to "
                   L"+24 dB), so " + (n > 1 ? L"they stop" : L"it stops") + L" short. A clip that far "
                   L"out is usually different in some other way too \u2014 check it belongs with "
                   L"the rest.";
        }
        // Playback and export clamp at full scale, so a match that pushes a peak over
        // it distorts with nothing on screen to say so.
        if (!r.overFullScale.empty()) {
            const int n = (int)r.overFullScale.size();
            const match::OverFullScale& w = r.overFullScale[0];
            msg += L"\n\n'" + s.names[w.index] + L"' now peaks " + db1(w.db)
                 + L" dB above full scale"
                 + (n > 1 ? L" (and " + std::to_wstring(n - 1) + L" more clip"
                              + (n == 2 ? L" goes" : L"s go") + L" over too)" : std::wstring())
                 + (w.inMix ? L", so it will distort when played and in the exported mix."
                            : L", so it will distort when played on its card or exported on its own.")
                 + L" Match to a quieter clip instead, or turn "
                 + (w.inMix ? L"the track or the mix volume" : L"the clip") + L" down.";
        }
        // Track volume applies on top, and this only sets clip volumes.
        if (!r.trackGains.empty()) {
            msg += L"\n\nThese clips are on tracks set to different volumes (";
            for (size_t k = 0; k < r.trackGains.size() && k < 4; ++k)
                msg += (k ? L", '" : L"'") + r.trackGains[k].first + L"' "
                     + gainLabel(r.trackGains[k].second);
            if (r.trackGains.size() > 4) msg += L", \u2026";
            msg += L"). Track volume applies on top of clip volume, so in the mix they will "
                   L"still differ by that.";
        }
        if (r.unmeasured)
            msg += L"\n\nLeft out " + std::to_wstring(r.unmeasured)
                 + (r.unmeasured == 1 ? L" clip that is" : L" clips that are")
                 + L" silent or turned all the way down.";
        return msg;
    }

    void matchVolumeClips(const match::ClipSet& initial, const TrackPick& pick = {}) {
        // With a tick-list the dialog can still make something of it; without one,
        // there is nothing to offer.
        if (!initial.usable() && !pick.on) {
            MessageBoxW(hwnd,
                L"Matching volume needs at least two clips with audio \u2014 it makes them as "
                L"loud as each other, so there has to be something to match.",
                L"Match volume", MB_ICONINFORMATION);
            return;
        }
        auto cur = std::make_shared<match::ClipSet>(initial);
        dlg::VolumeMatchContext ctx;
        ctx.ref = matchReferenceFor(initial);
        ctx.scopeLabel = scopeText(initial, false);
        ctx.tracks = trackPicker(pick, cur);
        if (!dlg::volumeMatch(hwnd, ctx)) return;
        const match::ClipSet& s = *cur;   // as the dialog's tick-list left it
        if (!s.usable()) return;
        const int ref = takeReference(s, ctx.ref);

        HCURSOR old = SetCursor(LoadCursor(nullptr, IDC_WAIT));
        const match::VolumeResult r = match::matchVolume(doc.project(), s, ref);
        SetCursor(old);
        if (!r.ok()) {
            MessageBoxW(hwnd, volumeFailure(s, r, ref).c_str(), L"Match volume", MB_ICONWARNING);
            return;
        }
        const std::wstring target = matchTargetText(s, ref);
        const bool changed = doc.setClipGains(r.gains, L"Match volume of " + s.what + L" to " + target);
        refresh();
        std::wstring msg = volumeSummary(s, r, ref, changed, target);
        if (changed) msg += L"\n\nUndo (Ctrl+Z) to go back.";
        MessageBoxW(hwnd, msg.c_str(), L"Match volume", MB_ICONINFORMATION);
    }

    // Why a timbre match couldn't be made -- the clip that is actually the problem,
    // and the actual reason: "the clips are too short" is misleading when the rest
    // are fine, and "too short" is wrong when the clip is at another sample rate.
    std::wstring timbreFailure(const match::ClipSet& s, const match::TimbreResult& r, int ref) const {
        const int subject = s.single() ? s.firstChanged() : -1;
        const wchar_t* tooShort = L" \u2014 it is too short (under about 0.05 s) or silent.";
        switch (r.failure) {
        case match::Failure::Subject:
            if (subject < 0) return L"There is nothing to match.";
            return L"Couldn't measure the tone colour of '" + s.names[subject] + L"'" + tooShort;
        case match::Failure::Reference:
            return r.otherRate[ref]
                ? L"'" + s.names[ref] + L"' is at a different sample rate from the clips "
                  L"being matched, so their spectra can't be compared."
                : L"Couldn't measure the tone colour of '" + s.names[ref] + L"'" + tooShort;
        case match::Failure::Pool:
            return std::wstring(L"Couldn't measure a tone colour to match to \u2014 ")
                 + (subject >= 0 ? L"the other clips" : L"the clips")
                 + L" are too short (under about 0.05 s), silent, or at a different sample rate.";
        case match::Failure::Alone: {
            int only = -1;
            for (int i = 0; i < s.size(); ++i) if (r.measured[i]) only = i;
            return (only >= 0 ? L"Only '" + s.names[only] + L"'" : std::wstring(L"Only one clip"))
                 + L" could be measured \u2014 the others are too short, silent, or at a "
                   L"different sample rate \u2014 so there is nothing to match it to.";
        }
        default:
            return L"Nothing could be matched.";
        }
    }

    // What a timbre match did, for its summary box.
    std::wstring timbreSummary(const match::ClipSet& s, const match::TimbreResult& r, int ref,
                               const std::wstring& target) const {
        const int subject = s.single() ? s.firstChanged() : -1;
        wchar_t whereBuf[64];
        swprintf(whereBuf, 64, r.worstHz >= 1000.0 ? L" (at %.1f kHz)" : L" (at %.0f Hz)",
                 r.worstHz >= 1000.0 ? r.worstHz / 1000.0 : r.worstHz);
        // Naming the clip matters most when there are a lot of them: across two dozen
        // takes the figure is set by a single outlier, and "which one" is the only
        // question the user can actually act on.
        const std::wstring worstWho = (subject < 0 && r.worstClip >= 0)
                                    ? L", to '" + s.names[r.worstClip] + L"'" : std::wstring();
        std::wstring msg = (subject >= 0 ? L"Matched the tone of '" + s.names[subject] + L"'"
                                         : L"Matched the tone of " + clipCount((int)r.updates.size()))
                         + L" to " + target + L".";
        if (ref >= 0 && subject < 0) msg += L" '" + s.names[ref] + L"' itself was left as it is.";
        msg += L"\n\nThe largest correction applied was "
             + std::to_wstring((int)(r.worstDb + 0.5)) + L" dB" + whereBuf + worstWho;
        // The clamp having bitten means the clips genuinely are far apart, and a
        // partial match is the honest result -- but the user should know the effect
        // stopped short rather than wonder why they still differ. 24 dB is the
        // ceiling the effect allows, so say that rather than send them back to a
        // field that cannot go any higher.
        if (r.worstDb >= tmOpts.maxCorrectionDb - 0.01)
            msg += tmOpts.maxCorrectionDb >= 23.99f
                 ? L" \u2014 the most this effect will apply. A clip needing that much is "
                   L"not just differently EQ'd; check whether it belongs with the others"
                 : L", which is the limit you set \u2014 raise \u201CMaximum change\u201D "
                   L"to move them closer";
        msg += L".";

        // How close they actually ended up, which is the question the user is really
        // asking. Both ends are named so the number can be checked by ear.
        if (r.before.valid() && r.after.valid()) {
            if (subject >= 0)
                msg += L"\n\nIn tone, '" + s.names[subject] + L"' was " + db1(r.before.db)
                     + L" dB from " + target + L"; afterwards, " + db1(r.after.db) + L" dB.";
            else
                msg += L"\n\nThe two clips furthest apart in tone were '" + s.names[r.before.a]
                     + L"' and '" + s.names[r.before.b] + L"', " + db1(r.before.db)
                     + L" dB apart. Afterwards the furthest apart are '" + s.names[r.after.a]
                     + L"' and '" + s.names[r.after.b] + L"', " + db1(r.after.db) + L" dB.";
            // Two different failures, and the residual is what tells them apart: still
            // far apart means the EQ was held back, already close means the clips now
            // *measure* alike and anything still audible is not a spectral-average
            // difference at all. Saying so beats letting the user re-run the same
            // match with the same settings.
            if (r.after.db > 2.0)
                msg += L" They are still some way apart: raise \u201CMaximum change\u201D, "
                       L"or lower \u201CSmoothing\u201D so the correction can follow finer "
                       L"detail.";
            else
                msg += L" They now measure alike, so anything you can still hear is not a "
                       L"tone-colour difference \u2014 reverb, compression on some clips but "
                       L"not others, or background noise, none of which EQ can reach.";
        }
        if (r.unmeasured || r.mismatched) {
            msg += L"\n\nLeft out ";
            if (r.unmeasured) msg += std::to_wstring(r.unmeasured) + L" clip(s) too short to measure";
            if (r.unmeasured && r.mismatched) msg += L" and ";
            if (r.mismatched) msg += std::to_wstring(r.mismatched) + L" clip(s) of a different sample rate";
            msg += L".";
        }
        return msg;
    }

    void matchTimbreClips(const match::ClipSet& initial, const TrackPick& pick = {}) {
        // With a tick-list the dialog can still make something of it; without one,
        // there is nothing to offer.
        if (!initial.usable() && !pick.on) {
            MessageBoxW(hwnd,
                L"Matching timbre needs at least two clips with audio \u2014 it makes them sound "
                L"like each other, so there has to be something to match.",
                L"Match timbre", MB_ICONINFORMATION);
            return;
        }
        auto cur = std::make_shared<match::ClipSet>(initial);
        dlg::TimbreMatchContext ctx;
        ctx.opts = &tmOpts;
        ctx.alsoVolume = &tmAlsoVolume;
        ctx.ref = matchReferenceFor(initial);
        ctx.scopeLabel = scopeText(initial, false);
        ctx.tracks = trackPicker(pick, cur);
        if (!dlg::timbreMatch(hwnd, ctx)) return;
        const match::ClipSet& s = *cur;   // as the dialog's tick-list left it
        if (!s.usable()) return;
        const int ref = takeReference(s, ctx.ref);

        HCURSOR old = SetCursor(LoadCursor(nullptr, IDC_WAIT));
        const match::TimbreResult r = match::matchTimbre(doc.project(), s, ref, tmOpts);
        // Matching volume too: measured with the new EQs on, since those are what will
        // be heard -- on a copy of the project, so nothing is committed until both
        // halves are known and they go in as one step.
        match::VolumeResult vr;
        if (tmAlsoVolume && r.ok() && !r.updates.empty())
            vr = match::matchVolumeWithEq(doc.project(), s, ref, r.updates);
        SetCursor(old);
        if (!r.ok() || r.updates.empty()) {
            MessageBoxW(hwnd, timbreFailure(s, r, ref).c_str(), L"Match timbre", MB_ICONWARNING);
            return;
        }
        stopAll();   // clips' audio is changing under any active playback
        const std::wstring target = matchTargetText(s, ref);
        const bool both = tmAlsoVolume && vr.ok();
        static const std::vector<std::pair<int, float>> kNoGains;
        doc.applyMatch(r.updates, both ? vr.gains : kNoGains,
                       (both ? L"Match timbre and volume of " : L"Match timbre of ") + s.what
                       + L" to " + target);
        refresh();

        std::wstring msg = timbreSummary(s, r, ref, target);
        if (tmAlsoVolume)
            msg += both ? L"\n\n" + volumeSummary(s, vr, ref, !vr.gains.empty(), target)
                        : L"\n\nThe volumes weren't matched: " + volumeFailure(s, vr, ref);
        msg += both ? L"\n\nUndo (Ctrl+Z) takes back the tone and the volumes together."
                    : L"\n\nUndo (Ctrl+Z) to go back.";
        MessageBoxW(hwnd, msg.c_str(), both ? L"Match timbre and volume" : L"Match timbre",
                    MB_ICONINFORMATION);
    }

    // Take the timbre EQ off clips. Their own audio is untouched underneath, so this
    // is exact -- the clip sounds as it did before it was ever matched -- and it is
    // one undo step for all of them.
    void removeEq(const std::vector<int>& ids, const std::wstring& what) {
        std::vector<ClipEq> off;
        for (int id : ids) {
            const Clip* c = doc.project().findClip(id);
            bool dup = false;
            for (const ClipEq& e : off) dup = dup || e.clipId == id;
            if (c && c->hasEq() && !dup) off.push_back({ id, nullptr, nullptr });
        }
        if (off.empty()) { toast(L"No EQ to remove from " + what); return; }
        stopAll();   // a clip's audio is changing under any active preview
        doc.applyMatch(off, {}, L"Remove the EQ from " + what);
        refresh();
        toast(L"Removed the EQ from " + clipCount((int)off.size()));
    }

    // Capture the Audacity-style noise profile from the current selection
    // (right-click shortcut; the voice cleaner dialog has the same button).
    void captureNoiseProfileFromSelection() {
        if (!hasSel()) {
            MessageBoxW(hwnd,
                L"Select a noise-only region first.\n\n"
                L"Drag across a clip's waveform over a stretch that contains only "
                L"background noise (no speech), then choose \u201CCapture noise from "
                L"selection\u201D again. The capture is then available under "
                L"\u201CApply noise capture\u201D for any clip.",
                L"Capture noise", MB_ICONINFORMATION);
            return;
        }
        const Clip* c = doc.project().findClip(selClipId);
        if (!c || !c->buffer) return;
        auto slice = sliceBuffer(*c->buffer, selStart, selEnd);
        dsp::NoiseProfile p = dsp::computeNoiseProfile(*slice);
        if (!p.valid()) {
            MessageBoxW(hwnd,
                L"Selected noise profile is too short.\n"
                L"Select at least ~50 ms of noise-only audio.",
                L"Voice cleaner", MB_ICONINFORMATION);
            return;
        }
        noiseProfile = std::move(p);
        wchar_t d[160];
        swprintf(d, 160, L"%.2f s from '%s'", noiseProfile.seconds, c->name.c_str());
        noiseProfileDesc = d;
        rememberCapture(noiseProfile, noiseProfileDesc);
        MessageBoxW(hwnd,
            (L"Noise capture saved: " + noiseProfileDesc +
             L"\n\nApply it from any clip's right-click menu \u2192 Voice cleaner "
             L"\u2192 Apply noise capture, or via the voice cleaner dialog.").c_str(),
            L"Voice cleaner", MB_ICONINFORMATION);
    }

    // Capture a noise profile from an entire clip buffer (no selection needed).
    // Useful when the clip is nothing but noise, or as a quick whole-clip
    // estimate. Feeds the same recents list as the selection capture.
    void captureNoiseProfileFromClip(int clipId) {
        const Clip* c = doc.project().findClip(clipId);
        if (!c || !c->buffer || c->buffer->frames() == 0) return;
        dsp::NoiseProfile p = dsp::computeNoiseProfile(*c->buffer);
        if (!p.valid()) {
            MessageBoxW(hwnd,
                L"This clip is too short to build a noise profile.\n"
                L"It needs at least ~50 ms of audio.",
                L"Voice cleaner", MB_ICONINFORMATION);
            return;
        }
        noiseProfile = std::move(p);
        wchar_t d[160];
        swprintf(d, 160, L"whole clip '%s' (%.2f s)", c->name.c_str(), noiseProfile.seconds);
        noiseProfileDesc = d;
        rememberCapture(noiseProfile, noiseProfileDesc);
        MessageBoxW(hwnd,
            (L"Noise capture saved: " + noiseProfileDesc +
             L"\n\nApply it from any clip's right-click menu \u2192 Voice cleaner "
             L"\u2192 Apply noise capture, or via the voice cleaner dialog.").c_str(),
            L"Voice cleaner", MB_ICONINFORMATION);
    }

    // Capture from the full-window editor: use the active selection if one is
    // present, else fall back to the whole clip.
    void captureNoiseProfileFromEditor() {
        if (editClipId < 0) return;
        if (hasSel() && selClipId == editClipId)
            captureNoiseProfileFromSelection();
        else
            captureNoiseProfileFromClip(editClipId);
    }

    // Add the active capture to the front of the recent-captures list (most
    // recently used first, capped, no duplicate of the current front). The
    // profile itself is the cached per-capture processing result.
    void rememberCapture(const dsp::NoiseProfile& prof, const std::wstring& desc) {
        if (!prof.valid()) return;
        // Skip if this is already the most-recent capture (e.g. applying it again
        // through the dialog without recapturing).
        if (!noiseCaptures.empty() && noiseCaptures.front().desc == desc &&
            noiseCaptures.front().profile.windows == prof.windows &&
            noiseCaptures.front().profile.seconds == prof.seconds)
            return;
        noiseCaptures.insert(noiseCaptures.begin(), NoiseCapture{ prof, desc });
        const size_t kMaxCaptures = 8;
        if (noiseCaptures.size() > kMaxCaptures) noiseCaptures.resize(kMaxCaptures);
    }

    // Apply a remembered noise capture to one clip using the current profile
    // options (one undo step). Reuses the capture's cached NoiseProfile; moves
    // it to the front of the recents as most-recently-used.
    void applyCaptureToClip(int clipId, int captureIdx) {
        if (captureIdx < 0 || captureIdx >= (int)noiseCaptures.size()) return;
        const Clip* c = doc.project().findClip(clipId);
        if (!c || !c->buffer || c->buffer->frames() == 0) return;
        // Copy into the stable active-profile member (never hold a pointer into
        // the vector across the reorder below).
        noiseProfile = noiseCaptures[captureIdx].profile;
        noiseProfileDesc = noiseCaptures[captureIdx].desc;
        std::wstring capDesc = noiseProfileDesc;
        if (noiseProfile.sampleRate != c->buffer->sampleRate) {
            MessageBoxW(hwnd,
                L"This noise capture was made at a different sample rate than the clip, "
                L"so it can't be applied. Capture a new profile from this project.",
                L"Voice cleaner", MB_ICONINFORMATION);
            return;
        }
        nrOpts.algorithm = dsp::NRAlgorithm::Profile;
        dsp::NROptions opts = nrOpts;
        opts.noiseProfile = &noiseProfile;
        HCURSOR old = SetCursor(LoadCursor(nullptr, IDC_WAIT));
        auto cleaned = dsp::denoise(*c->buffer, opts);
        SetCursor(old);
        if (!cleaned) {
            MessageBoxW(hwnd, L"Voice cleaner failed for this clip.", L"Voice cleaner", MB_ICONWARNING);
            return;
        }
        stopAll();
        doc.replaceClipBuffers({ { clipId, cleaned } },
            L"Voice cleaner on '" + c->name + L"' (" + capDesc + L")");
        // Promote the used capture to most-recently-used.
        if (captureIdx != 0) {
            NoiseCapture used = noiseCaptures[captureIdx];
            noiseCaptures.erase(noiseCaptures.begin() + captureIdx);
            noiseCaptures.insert(noiseCaptures.begin(), std::move(used));
        }
        refresh();
    }

    // --------------------------------------------------------- project I/O
    void setTitle() {
        std::wstring t = L"Audio Clip Editor";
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
        // Back to the device's rate. A project loaded earlier may have pulled the
        // engine to a rate of its own, and an empty project has no reason to keep
        // it -- the next file added should be decoded at the native rate, as it
        // would have been at startup.
        rate = nativeRate;
        engine.setSourceRate(rate);
        doc.init(rate);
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
        closeClipEditor();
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
        // The reference clip and the noise captures are clips from the old project;
        // keeping them would offer the user a menu of things that are no longer
        // there, or -- for the reference's id -- point at an unrelated clip.
        matchRefClipId = -1;
        noiseProfile = dsp::NoiseProfile{};
        noiseProfileDesc.clear();
        noiseCaptures.clear();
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
        if (!doc.loadProject(path)) {
            const bool exists = GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
            MessageBoxW(hwnd, ((exists ? L"Could not open project:\n" : L"There is no project at:\n")
                               + path).c_str(), L"Open", MB_ICONWARNING);
            return false;
        }
        resetForAnotherProject();
        // Follow the loaded project's internal rate so playback resamples correctly.
        rate = doc.project().sampleRate > 0 ? doc.project().sampleRate : rate;
        engine.setSourceRate(rate);
        setProjectPath(path);
        restoreViewState();   // selection + playhead saved with the project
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
    // Open what one command line asked for: projects (double-clicking a .acep file,
    // "Open with", dropping it on the exe) and audio files to add as clips -- to the
    // project just opened, if one was. `files` are absolute paths (launchFiles). It may
    // come from another copy of the app at any time (see handToRunningCopy), so it asks
    // about unsaved changes like any other open.
    void openLaunchRequest(const std::vector<std::wstring>& files) {
        const launch::Request req = launch::parse(files, launch::looksLikeProject);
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
                toast(L"'" + std::wstring(PathFindFileNameW(first.c_str())) + L"' is already open");
            } else {
                if (!confirmDiscardChanges()) return;   // kept what they have: nothing else either
                // Tried in turn, so a missing first project doesn't leave the app empty.
                size_t opened = req.projects.size();
                for (size_t i = 0; i < req.projects.size() && opened == req.projects.size(); ++i)
                    if (openProjectPath(req.projects[i])) opened = i;
                const size_t notTried = opened < req.projects.size() ? req.projects.size() - 1 - opened : 0;
                if (notTried > 0)
                    toast(L"Only one project can be open at a time \u2014 "
                          + std::to_wstring(notTried) + (notTried == 1 ? L" other wasn't" : L" others weren't")
                          + L" opened");
            }
        }
        if (!req.audio.empty()) addAudioPaths(req.audio);
    }

    // File menu: make double-clicking a .acep project open it with this copy of the
    // app, or stop doing so. Per user (HKEY_CURRENT_USER), no admin rights, and only
    // on request -- it changes how Windows behaves outside the app. The tick is what a
    // double-click actually does, which is not always what this app registered:
    // Windows puts a choice made with "Always use this app" first, and no program can
    // set that choice for the user, so when it stands in the way the message says how
    // to change it rather than claiming success.
    void toggleProjectAssociation() {
        const wchar_t* title = L"Open projects with this app";
        const std::wstring overridden =
            L"This app is set up to open .acep projects, but Windows has been told to open "
            L"them with something else (\u201CAlways use this app\u201D), and that comes first."
            L"\n\nTo switch: right-click a .acep file \u25B8 Open with \u25B8 Choose another app "
            L"\u25B8 Audio Clip Editor, and tick \u201CAlways\u201D.";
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
            MessageBoxW(hwnd, L"Windows didn't accept the change to how .acep files open.", title,
                        MB_ICONWARNING);
        else if (!unregister && !here)
            MessageBoxW(hwnd, overridden.c_str(), title, MB_ICONINFORMATION);
        else if (unregister && here)
            MessageBoxW(hwnd,
                L"Removed this app's registration, but Windows still opens .acep projects here "
                L"because it was chosen with \u201CAlways use this app\u201D. Change that in "
                L"Settings \u25B8 Apps \u25B8 Default apps.", title, MB_ICONINFORMATION);
        else if (unregister && !wasHere)
            toast(L"Removed this app's registration for .acep projects");
        else
            toast(here ? L"Double-clicking a .acep project now opens it here"
                       : L"Double-clicking a .acep project no longer opens it here");
    }
    // The tick shows whether a double-click opens projects here. That can change
    // outside this window (another copy of the app, Windows' own settings), so it is
    // read each time the File menu opens (WM_INITMENUPOPUP), not when the menu is built.
    void setAssocCheck(bool here) {
        CheckMenuItem(fileMenu, IDC_ASSOC, MF_BYCOMMAND | (here ? MF_CHECKED : MF_UNCHECKED));
    }
    // The waveform selection and playhead ride along in the .acep file; they are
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
            if (dot != std::wstring::npos && dot > 0 && _wcsicmp(suggested.c_str() + dot, L".acep") == 0)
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
        setProjectPath(path); setTitle(); reportHistoryCost(); return true;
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
        reportHistoryCost();
        return true;
    }
    // The file this project is opened from and saved to, and what it is like now
    // (projectIdentity). Called whenever either changes: opened, saved, a new project.
    void setProjectPath(const std::wstring& path) {
        const bool another = CompareStringOrdinal(path.c_str(), (int)path.size(), projectPath.c_str(),
                                                  (int)projectPath.size(), TRUE) != CSTR_EQUAL;
        projectPath = path;
        projectIdentity = path.empty() ? launch::FileIdentity{} : launch::fileIdentity(path);
        // Windows' recent documents: Explorer's Recent files and, while .acep files are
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
    // A save that quietly grew the file by a gigabyte, or quietly dropped the steps
    // that answer "did I apply that?", is exactly the kind of thing you only find
    // out about far too late. Both are worth one line in the toast.
    void reportHistoryCost() {
        const int64_t extra = doc.lastSaveHistoryBytes();
        const int dropped = doc.lastSaveHistoryDropped();
        if (dropped > 0) {
            toast(L"Saved \u2014 " + std::to_wstring(dropped) + L" older step" +
                  (dropped == 1 ? L" was" : L"s were") +
                  L" recorded by name only (history storage limit)");
        } else if (extra >= 64ll * 1024 * 1024) {
            wchar_t buf[128];
            swprintf(buf, 128, L"Saved \u2014 the edit history added %.0f MB to the file",
                     (double)extra / (1024.0 * 1024.0));
            toast(buf);
        }
    }
    void toggleSaveHistory() {
        saveHistory = !saveHistory;
        CheckMenuItem(GetMenu(hwnd), IDC_SAVEHISTORY,
                      MF_BYCOMMAND | (saveHistory ? MF_CHECKED : MF_UNCHECKED));
        toast(saveHistory
              ? L"Projects will store their edit history \u2014 reopening one keeps every step"
              : L"Projects will be saved without their edit history \u2014 smaller files, "
                L"but reopening starts from one step");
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
            L"Audio Clip Editor",
            MB_YESNOCANCEL | MB_ICONWARNING);
        if (r == IDCANCEL) return false;
        if (r == IDNO) return true;      // discard
        return saveProjectFile();         // IDYES: proceed only if the save succeeds
    }
    // The highest sample an export of `b` hands the encoder, which writes every format
    // clamped to full scale (32-bit float too): over 1, the file is clipped there,
    // audibly and with nothing else to say so. A mono export averages the two
    // channels, which can bring a one-sided peak back under.
    static float encodedPeak(const AudioBuffer& b, int outChannels) {
        float peak = 0.0f;
        const int ch = b.channels;
        for (int64_t f = 0; f < b.frames(); ++f) {
            const float l = b.samples[(size_t)(f * ch)];
            const float r = ch > 1 ? b.samples[(size_t)(f * ch + 1)] : l;
            peak = std::max(peak, outChannels == 1 ? std::fabs(0.5f * (l + r))
                                                   : std::max(std::fabs(l), std::fabs(r)));
        }
        return peak;
    }

    void exportMix() {
        auto mix = doc.renderMix();
        if (!mix || mix->frames() == 0) {
            MessageBoxW(hwnd, L"Nothing to export \u2014 place some clips on the timeline first.",
                        L"Export mixdown", MB_ICONINFORMATION);
            return;
        }
        mfio::ExportOptions o; o.sampleRate = rate; o.channels = 2; o.format = mfio::ExportFormat::WAV; o.bitrateKbps = 192;
        std::wstring outPath;
        if (!dlg::exportOptions(hwnd, o, outPath, L"Mixdown")) return;
        HCURSOR old = SetCursor(LoadCursor(nullptr, IDC_WAIT));
        std::wstring err; bool ok = mfio::encodeFile(outPath, *mix, o, &err);
        const float peak = ok ? encodedPeak(*mix, o.channels) : 0.0f;
        SetCursor(old);
        if (!ok) { MessageBoxW(hwnd, err.c_str(), L"Could not export", MB_ICONWARNING); return; }
        // Whatever took it over -- clips set loud, tracks, the mix volume, clips
        // overlapping -- the mix volume is the one control that brings it all back
        // under at once, so the warning says how far down it has to go.
        if (peak > 1.0f) {
            const float mg = doc.project().mixGain;
            const float fits = mg / peak;
            std::wstring msg = L"The mix peaks " + db1(20.0 * std::log10(peak)) +
                               L" dB past full scale, so those peaks are clipped in the exported file.";
            // Rounded down, so the volume named does fit.
            const float shown = std::floor(fits * 100.0f) / 100.0f;
            if (shown > 0.0f)
                msg += L"\n\nTurn the mix volume down to " + gainLabel(shown) + L" or less (it is at " +
                       gainLabel(mg) + L") and export again for a clean copy.";
            MessageBoxW(hwnd, msg.c_str(), L"Export mixdown", MB_ICONWARNING);
        }
    }

    // Write one library clip -- or just the waveform selection inside it -- out as
    // a new audio file. This is an *export*, not a save-over: the clip, the
    // project and the original source file are all left untouched, since edits
    // live in the .acep and the source on disk is never written to.
    void exportClipAudio(int clipId, bool selectionOnly) {
        const Clip* c = doc.project().findClip(clipId);
        if (!c || !c->buffer || c->buffer->frames() == 0) {
            MessageBoxW(hwnd, L"This clip has no audio to export.", L"Export clip", MB_ICONINFORMATION);
            return;
        }
        if (selectionOnly && !selectionCovers(clipId)) return;
        // At the clip's volume (see Document::exportAudio): what the card plays is
        // what the file gets, so a volume match survives being exported.
        AudioBufferPtr buf = selectionOnly ? doc.exportAudio(clipId, selStart, selEnd)
                                           : doc.exportAudio(clipId);
        if (!buf || buf->frames() == 0) {
            MessageBoxW(hwnd, L"The selection is empty.", L"Export selection", MB_ICONINFORMATION);
            return;
        }
        const float gain = c->gain;
        const std::wstring clipName = c->name;
        // Default to the clip's own rate and channel count so a plain "export"
        // doesn't quietly resample or upmix a mono take; the dialog can override.
        mfio::ExportOptions o;
        o.sampleRate = buf->sampleRate > 0 ? buf->sampleRate : rate;
        o.channels = buf->channels >= 2 ? 2 : 1;
        o.format = mfio::ExportFormat::WAV;
        o.bitsPerSample = 24;
        o.bitrateKbps = 192;
        std::wstring outPath;
        const std::wstring suggested =
            mfio::safeFileName(c->name) + (selectionOnly ? L" (selection)" : L"");
        if (!dlg::exportOptions(hwnd, o, outPath, suggested)) return;
        HCURSOR old = SetCursor(LoadCursor(nullptr, IDC_WAIT));
        std::wstring err; bool ok = mfio::encodeFile(outPath, *buf, o, &err);
        SetCursor(old);
        if (!ok) { MessageBoxW(hwnd, err.c_str(), L"Could not export", MB_ICONWARNING); return; }
        // A peak past full scale is clipped in the file (see encodedPeak), and the
        // clip's volume is only named as the cause when, at 100%, it would have fitted.
        const float peak = encodedPeak(*buf, o.channels);
        if (peak > 1.0f) {
            const bool volumeDidIt = gain > 1.0f && peak / gain <= 1.0f;
            std::wstring msg = L"'" + clipName + L"' "
                + (volumeDidIt ? L"is at " + gainLabel(gain) + L" volume, which takes its peaks "
                               : std::wstring(L"peaks "))
                + db1(20.0 * std::log10(peak)) + L" dB past full scale, so they are clipped in "
                  L"the exported file.";
            if (volumeDidIt)
                msg += L"\n\nTurn the clip's volume down and export again for a clean copy.";
            MessageBoxW(hwnd, msg.c_str(), L"Export clip", MB_ICONWARNING);
        }
    }

    // Where a no-dialog export puts its file: beside the audio the clip came from,
    // else beside the project, else the user's Music folder. Each is somewhere this
    // material already lives, so the file lands where it will be looked for --
    // unlike the process's working directory, which is wherever the .exe was
    // launched from and means nothing to anyone.
    std::wstring defaultExportDir(const Clip& c) const {
        std::wstring d = folders::parentOf(c.sourcePath);
        if (d.empty()) d = folders::parentOf(projectPath);
        if (d.empty()) {
            wchar_t buf[MAX_PATH]{};
            if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_MYMUSIC, nullptr,
                                           SHGFP_TYPE_CURRENT, buf)))
                d = buf;
        }
        return d;
    }

    // Cut the selection out as its own clip, write it to disk, and retire the clip it
    // came from -- the "keep this part, throw the take away" gesture, which otherwise
    // takes three menu trips and three dialogs (a name prompt, an export-options
    // dialog, a Save As, and a delete confirmation) whose answers are the same every
    // time. So this one asks nothing: the name follows the same convention "Export
    // selection" already suggests, the file is a WAV at the clip's own rate and
    // channel count next to where the clip came from, and a name collision steps to
    // "(2)" rather than prompting -- there is no Save As dialog here to warn about
    // overwriting, so nothing already on disk is written over.
    //
    // The file is written *before* the project changes: a failed encode leaves the
    // clip exactly where it was, so there is nothing half-done to undo.
    void splitSelectionOutToFile(int clipId) {
        if (!selectionCovers(clipId)) return;
        const Clip* c = doc.project().findClip(clipId);
        if (!c || !c->buffer) return;
        // The new clip is the selection of the clip's own audio, keeping the EQ as a
        // setting on top (replaceClipWithNew carries it over). The file is what that
        // sounds like -- the EQ applied -- but at the clip's own level: the volume
        // stays a setting of the clip in the project.
        auto slice = sliceBuffer(*c->buffer, selStart, selEnd);
        auto toWrite = c->hasEq() ? sliceBuffer(*c->heard(), selStart, selEnd) : slice;
        if (!slice || slice->frames() == 0) {
            MessageBoxW(hwnd, L"The selection is empty.", L"Split selection out", MB_ICONINFORMATION);
            return;
        }
        // Everything needed after the edit is copied out now: the Clip lives in the
        // library vector, which replaceClipWithNew writes through.
        const std::wstring srcName = c->name;
        const std::wstring newName = srcName + L" (selection)";
        const std::wstring dir = defaultExportDir(*c);

        // Placements are arrangement work, and they go with the clip. Silent
        // everywhere else, this is the one thing here the user might not have meant,
        // so it is the one thing worth a question.
        int placed = 0;
        for (const auto& t : doc.project().tracks)
            for (const auto& pc : t.clips) if (pc.clipId == clipId) ++placed;
        if (placed > 0) {
            std::wstring q = L"\u201C" + srcName + L"\u201D is on the timeline " +
                             std::to_wstring(placed) + (placed == 1 ? L" time." : L" times.") +
                             L"\nSplitting the selection out removes the clip, and those "
                             L"placements with it.\n\nGo ahead?";
            if (MessageBoxW(hwnd, q.c_str(), L"Split selection out",
                            MB_YESNO | MB_ICONQUESTION) != IDYES) return;
        }

        mfio::ExportOptions o;
        o.sampleRate = slice->sampleRate > 0 ? slice->sampleRate : rate;
        o.channels = slice->channels >= 2 ? 2 : 1;
        o.format = mfio::ExportFormat::WAV;
        o.bitsPerSample = 24;
        const std::wstring path =
            mfio::uniqueFilePath(dir, newName, mfio::extensionFor(o.format));
        HCURSOR old = SetCursor(LoadCursor(nullptr, IDC_WAIT));
        std::wstring err;
        const bool ok = mfio::encodeFile(path, *toWrite, o, &err);
        SetCursor(old);
        if (!ok) {
            MessageBoxW(hwnd, err.c_str(), L"Could not export", MB_ICONWARNING);
            return;
        }

        if (previewClipId == clipId) stopAll();
        // The new clip is backed by the file just written, so it carries that path:
        // a later "Export clip" defaults to the same folder, and sort-by-time uses
        // the file's own timestamp.
        doc.replaceClipWithNew(clipId, newName, slice, path,
                               L"Split selection out of '" + srcName + L"'");
        afterHistory();
        // Compacted from the middle, so the file name -- the part that says whether
        // the collision counter kicked in -- always survives.
        wchar_t shown[80] = {};
        if (!PathCompactPathExW(shown, path.c_str(), 72, 0)) {
            wcsncpy(shown, path.c_str(), 79); shown[79] = 0;
        }
        toast(std::wstring(L"Saved \u2192 ") + shown);
    }

    void showControls() {
        MessageBoxW(hwnd,
            L"Library clips:\n"
            L"  \u2022 Click the \u25B6 button to play/pause a clip, and the \u25A0 beside it\n"
            L"    to stop it and go back to the start (or the selection's)\n"
            L"  \u2022 Click-drag across the waveform to select a section\n"
            L"  \u2022 With a selection, the card grows Crop and New clip buttons;\n"
            L"    New clip slices the selection out as its own library clip\n"
            L"  \u2022 Double-click a clip (or right-click \u2192 Open in editor) for a full-window editor\n"
            L"  \u2022 Drag a clip up onto a track to place it (drops at any offset)\n"
            L"  \u2022 Or right-click \u2192 Add to \u201CTrack 1\u201D (with several tracks,\n"
            L"    Add to track \u25B8 picks one); it goes at the end of that track,\n"
            L"    and the view scrolls to show where it landed\n"
            L"  \u2022 Right-click for save-selection, crop, voice cleaner, matching\u2026\n"
            L"  \u2022 Voice cleaner cleans one clip, or all clips in the project\n"
            L"  \u2022 Remove non-voice silences bumps, shuffling and room tone\n"
            L"  \u2022 Match timbre evens out the tone differences between clips\n"
            L"    recorded separately (mic distance, room, tone controls), and\n"
            L"    Match volume evens out their loudness \u2014 each to the average,\n"
            L"    or to one clip you pick as the standard; one setting per clip\n"
            L"  \u2022 Drag the volume slider at the bottom of a card to change a clip's\n"
            L"    level; to type it in (150%, +3.5 dB), double-click the % beside it\n"
            L"    or right-click \u2192 Set volume\n\n"
            L"Full-window editor:\n"
            L"  \u2022 Drag across the big waveform to select; buttons to play/crop/save\n"
            L"  \u2022 Fine-tune edges: two zoomed strips for the selection's start & end\n"
            L"  \u2022 Drag the strip knobs (or wheel-zoom a strip) to nudge exact points\n"
            L"  \u2022 Esc closes the editor\n\n"
            L"Timeline:\n"
            L"  \u2022 Drag placed clips to move them\n"
            L"  \u2022 Nudge one just past a neighbour to snap it flush; approach\n"
            L"    without crossing to leave a gap of any size\n"
            L"  \u2022 Shift+drag a clip to also carry every clip after it on that\n"
            L"    track, so you change one gap and the rest keep their spacing\n"
            L"    (press Shift after starting the drag and it still counts; the\n"
            L"    dragged clip says whether it will move or ripple)\n"
            L"  \u2022 Right-click a placed clip (or the Arrange menu) \u2192 Dragging a\n"
            L"    clip carries the later ones, to make that the standing behaviour\n"
            L"    \u2014 no modifier needed, and Shift then means \"just this clip\"\n"
            L"  \u2022 Right-click a placed clip to set the space before it exactly,\n"
            L"    or to close it \u2014 later clips move to match, either way\n"
            L"  \u2022 Drag a track's volume slider (in its header) to change the track\n"
            L"    level; double-click its Volume line, or right-click the header \u2192\n"
            L"    Set track volume, to type it in\n"
            L"  \u2022 Mix volume (toolbar, by Play All) sets the whole mix: Play All and\n"
            L"    Export Mixdown, on top of track and clip volumes; double-click its %\n"
            L"    or use Track \u25b8 Mix volume to type it in. Volumes change while\n"
            L"    playing, so you can set them by ear\n"
            L"  \u2022 Right-click a track header to clean/isolate voice, match timbre\n"
            L"    or volume (this track, or all tracks), rename or remove the track\n"
            L"  \u2022 Right-click a placed clip to match its timbre or volume to the\n"
            L"    rest of its track\n"
            L"  \u2022 Click a lane or the ruler to move the playhead\n"
            L"  \u2022 Wheel scrolls sideways; Ctrl+wheel zooms; Shift+wheel scrolls\n"
            L"    vertically. A longer-than-the-window arrangement also gets a\n"
            L"    scrollbar along the bottom, and the view follows the playhead\n"
            L"    while playing (a hand scroll stops it while it's out of view)\n\n"
            L"Keys:  Space = play/pause   Ctrl+Z = undo   Ctrl+Shift+Z = redo\n"
            L"       Ctrl+H = history \u2014 also the History button in the toolbar\n"
            L"                and Edit \u25B8 History. Every step, which are applied,\n"
            L"                jump to any; kept in the project file, so reopening\n"
            L"                keeps the list\n"
            L"       \u2190 \u2192 scroll the timeline (Ctrl or PgUp/PgDn = page)\n"
            L"       Home / End = jump to the start / end of the arrangement",
            L"Controls", MB_ICONINFORMATION);
    }

    // The engine plays a *snapshot* of the arrangement, not the arrangement itself:
    // handing it the live project would mean touching model data from the audio
    // thread. The snapshot therefore goes stale the moment a clip is moved, muted
    // or deleted, and both resuming and continuing it would then play an
    // arrangement that no longer exists. `armedFingerprint` records which
    // arrangement the engine is currently holding so staleness can be detected.
    //
    // Volumes are deliberately not in it: they are handed to the playing source as
    // they change (syncPlaybackGains), so dragging a slider is heard as it moves.
    // Re-arming instead would restart the audio from the heard position on every
    // step of the drag, repeating what was already queued each time.
    uint64_t timelineFingerprint() const {
        uint64_t h = 1469598103934665603ull;                 // FNV-1a, 64-bit
        auto mix = [&h](uint64_t v) {
            for (int i = 0; i < 8; ++i) { h ^= (v >> (i * 8)) & 0xFF; h *= 1099511628211ull; }
        };
        for (const auto& t : doc.project().tracks) {
            mix((uint64_t)t.id); mix(t.muted ? 1 : 0);
            for (const auto& pc : t.clips) {
                mix((uint64_t)pc.clipId); mix((uint64_t)pc.startFrame); mix((uint64_t)pc.lengthFrames);
                const Clip* c = doc.project().findClip(pc.clipId);
                // The buffer pointer covers destructive edits: an edit copies before
                // it writes (undo snapshots share the buffer), so it lands elsewhere.
                mix(c ? (uint64_t)(uintptr_t)c->heard().get() : 0);   // an EQ change re-arms too
                mix(c && c->buffer ? (uint64_t)c->buffer->frames() : 0);
            }
        }
        mix((uint64_t)doc.project().timelineLengthFrames());
        return h;
    }
    // One segment per Project::forEachInMix placement, in its order -- the walk
    // syncPlaybackGains goes through too, so segment i is the same placement in both.
    // Returns false when there is nothing to play at all.
    bool buildTimelineSegments(std::vector<TimelineSegment>& segs, int64_t& total) const {
        const Project& p = doc.project();
        p.forEachInMix([&](const Track& t, const PlacedClip& pc, const Clip& c) {
            TimelineSegment s; s.buf = c.heard(); s.timelineStart = pc.startFrame; s.length = pc.lengthFrames;
            s.gain = p.mixGainOf(t, c);
            segs.push_back(s);
        });
        total = doc.project().timelineLengthFrames();
        return total > 0;
    }
    void armTimeline(int64_t atFrame) {
        std::vector<TimelineSegment> segs; int64_t total = 0;
        if (!buildTimelineSegments(segs, total)) { stopAll(); return; }
        armedFingerprint = timelineFingerprint();
        armedTimeline = std::make_shared<TimelineSource>(std::move(segs), total);
        engine.play(armedTimeline, std::min(atFrame, total));
    }
    // Edits made while the arrangement is running are heard straight away rather
    // than at the next Space. Driven from the timer, so it catches every way the
    // project can change without every mutation site having to remember to call in.
    // `fp` is timelineFingerprint(), computed once per tick for this and the gains.
    void syncTimelineSource(uint64_t fp) {
        if (!timelinePlaying || !engine.isPlaying()) return;
        if (fp == armedFingerprint) return;
        armTimeline(engine.position());
    }
    // Hand the current volumes to whatever the engine is playing, or holding paused:
    // the timeline's segments, or the previewed clip. Called from the timer while
    // playing, as a slider moves, and before a resume. A timeline snapshot whose
    // arrangement has changed since it was armed is left alone -- its segment i may
    // no longer be this walk's i -- until syncTimelineSource or the next Play re-arms
    // it. `fp` is timelineFingerprint(), when the caller has it already.
    //
    // A source that isn't sounding takes its volume at once rather than ramping to it:
    // resumed, a ramp would start from the volume it was paused at, and play the
    // first moments at a level the user has since changed.
    void syncPlaybackGains() { syncPlaybackGains(timelinePlaying ? timelineFingerprint() : 0); }
    void syncPlaybackGains(uint64_t fp) {
        if (!engine.hasSource()) return;
        const bool now = !engine.isPlaying();
        if (timelinePlaying) {
            if (!armedTimeline || fp != armedFingerprint) return;
            size_t i = 0;
            const Project& p = doc.project();
            p.forEachInMix([&](const Track& t, const PlacedClip&, const Clip& c) {
                armedTimeline->setSegmentGain(i++, p.mixGainOf(t, c), now);
            });
        } else if (armedPreview && previewClipId >= 0 && previewClipId == armedPreviewClipId) {
            if (const Clip* c = doc.project().findClip(previewClipId)) armedPreview->setGain(c->gain, now);
        }
    }

    void playAll() {
        // Space must always pause a running arrangement, stale snapshot or not.
        if (timelinePlaying && engine.isPlaying()) { engine.pause(); refresh(); return; }
        const int64_t length = doc.project().timelineLengthFrames();
        // Starting playback, or resuming it, re-arms the view to chase the playhead,
        // so a scroll made while it was stopped or paused doesn't silently stay in force.
        // Resuming is only honest while the engine still holds the arrangement the
        // user can see, and while there is something left to play from the playhead
        // (clicked past the end while paused, it would end at once); otherwise fall
        // through and re-arm, from where timelineStart says.
        if (timelinePlaying && engine.isPaused() && timelineFingerprint() == armedFingerprint &&
            transport::timelineStart(playheadFrame, length) == playheadFrame) {
            syncPlaybackGains(); engine.resume();
            followPlayhead = true; followPlayheadIfPlaying();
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
    // The toolbar's Stop: stop whatever is playing and go back to the beginning. A
    // previewed clip loses its cursor, so its next play starts from the top, and the
    // timeline is left where it is -- it wasn't what was playing. Otherwise (the
    // timeline playing or paused, or nothing at all) the playhead goes back to the
    // start, in view. stopAll alone, which every edit that swaps audio out from under
    // playback uses, leaves the playhead where it was: from here that would be a pause
    // by another name.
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
        previewClipId = -1; previewIsSel = false; previewSeekPending = false;
        previewBegin = previewEnd = 0; previewCursor = 0;
        refresh();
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
    // a clip reappears, a track shifts -- but an effect changes only the audio, so
    // undoing one otherwise looks exactly like a key that did nothing. Naming the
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
            for (int i = 0; i < doc.redoBranchCount(); ++i) {
                // A branch read back from a project file without its state is still
                // named here -- leaving it out would make the alternatives look
                // fewer than they were -- but it cannot be chosen.
                const bool ok = doc.redoBranchRestorable(i);
                AppendMenuW(m, MF_STRING | (ok ? 0 : MF_GRAYED), IDM_REDO_BASE + i,
                            (doc.redoChildDesc(i) +
                             (ok ? L"" : L"   (state not stored)")).c_str());
            }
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
    // behind it -- checking "was the timbre match undone?" usually means trying a
    // couple of positions and listening, not one decision.
    void showHistory() {
        dlg::HistoryContext ctx;
        for (const auto& e : doc.history())
            ctx.items.push_back({ e.desc, e.applied, e.current, e.saved, e.branches, e.restorable });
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
        stopAll();            // playback may reference buffers this edit replaced
        validateSelection();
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
    // read: continuous scrolling at playback speed makes the waveforms crawl and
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

        // library
        if (PtInRect(&rcLibrary, p)) {
            const CardLayout* cl = cardAt(p);
            if (!cl) { return; }
            // selection-action buttons (overlay the top of the waveform)
            if (hasSel() && selClipId == cl->clipId) {
                if (PtInRect(&cl->crop, p))    { cropSelection(); return; }
                if (PtInRect(&cl->savesel, p)) { saveSelectionAsClip(); return; }
            }
            if (PtInRect(&cl->play, p)) { togglePlayClip(cl->clipId); return; }
            if (PtInRect(&cl->stop, p)) { stopClip(cl->clipId); return; }
            if (PtInRect(&cl->del, p)) { deleteClipConfirm(cl->clipId); return; }
            // Before the slider, whose grab area reaches S(6) past its end -- just to
            // where this begins (cardMetrics' pctGap) -- so a click here is never a
            // slider click, should the two ever meet (see the mix volume's).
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
                // begin selection / seek
                mode = Mode::WaveSelect; dragClipId = cl->clipId;
                const Clip* c = doc.project().findClip(cl->clipId);
                int64_t nf = c ? c->frames() : 0;
                int64_t f = waveFrameAt(*cl, nf, p.x);
                // If a selection already exists on this clip, grab its nearer edge
                // so one side can be adjusted without redrawing the whole selection.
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
                // start drag-to-timeline
                mode = Mode::CardDrag; dragClipId = cl->clipId; moveGrabOffset = 0;
                dragSnap.begin(xToFrame(p.x));
                SetCapture(hwnd); return;
            }
            return;
        }

        // timeline
        if (PtInRect(&rcTimeline, p)) {
            // Scrollbars take priority over lane/header hits: the lane rects run
            // underneath them, so testing the lanes first would swallow the click.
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
                    // Clicking the gutter beside the thumb jumps there and then
                    // keeps dragging, so a click and a drag are the same gesture.
                    if (PtInRect(&thumb, p)) hscrollGrab = p.x - thumb.left;
                    else { hscrollGrab = (thumb.right - thumb.left) / 2; setHScrollFromThumbLeft(p.x - hscrollGrab); }
                    SetCapture(hwnd); refresh(); return;
                }
            }
            // A track scrolled up under the ruler isn't drawn there (paintTimeline clips
            // the tracks to start below it), so it takes no clicks there either: the
            // ruler row is the ruler's, and the header corner beside it is nobody's.
            const bool belowRuler = p.y >= rcTimeline.top + rulerH;
            // header hits
            for (auto& tl : trackLays) {
                if (!belowRuler) break;
                if (PtInRect(&tl.delRc, p) && doc.project().tracks.size() > 1) {
                    doc.removeTrack(tl.trackId); afterHistory(); return;
                }
                // Before the slider, whose grab area it overlaps (see the mix volume's).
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
                if (PtInRect(&tl.nameRc, p) && dbl) {
                    const Track* t=nullptr; for(auto&tt:doc.project().tracks) if(tt.id==tl.trackId)t=&tt;
                    std::wstring nm = t?t->name:L""; if (dlg::promptText(hwnd,L"Rename track",L"Track name:",nm)){doc.renameTrack(tl.trackId,nm);refresh();} return;
                }
            }
            const PlacedLayout* pl = belowRuler ? placedAt(p) : nullptr;
            if (pl) {
                mode = Mode::ClipMove; moveTrackId = pl->trackId; moveIndex = pl->index; dragClipId = pl->clipId;
                // Ripple or plain move? See the rippleDrag declaration for the
                // mode/modifier rule and shiftHeld() for how Shift is read.
                rippleShift = shiftHeld(shift);
                rippleDrag = rippleMode != rippleShift;
                const Track* t=nullptr; for(auto&tt:doc.project().tracks) if(tt.id==pl->trackId)t=&tt;
                int64_t clipStart = t->clips[pl->index].startFrame;
                moveGrabOffset = xToFrame(p.x) - clipStart;
                // Seed with where the clip already is, so one that is already
                // flush against a neighbour resists the first nudge.
                dragSnap.begin(clipStart);
                dragSnapStart = clipStart; dragSnapTrackId = pl->trackId;
                SetCapture(hwnd); return;
            }
            // seek playhead by clicking a lane / ruler
            int tid;
            if (trackAtPoint(p, tid) || (p.y < rcTimeline.top + rulerH && p.x > rcTimeline.left + trackHeaderW)) {
                // Placing the playhead hands the transport to the timeline, as Play All
                // does: a library clip's preview -- playing, paused or played out -- is
                // stopped and let go, so the readout shows the playhead and Space plays
                // the timeline from here rather than carrying on with the clip.
                if (!timelinePlaying && previewClipId >= 0) stopAll();
                playheadFrame = xToFrame(p.x);
                if (timelinePlaying) engine.seek(playheadFrame);
                // Putting the playhead somewhere you can see re-arms following:
                // you have just said where you want to be watching.
                followPlayhead = true;
                mode = Mode::TimelineSeek; SetCapture(hwnd); refresh(); return;
            }
        }
    }

    int64_t waveFrameAt(const CardLayout& cl, int64_t nf, int x) {
        double t = (double)(x - cl.wave.left) / std::max(1, (int)(cl.wave.right - cl.wave.left));
        t = std::max(0.0, std::min(1.0, t));
        return (int64_t)(t * nf);
    }

    // Apply Shift to the clip move already in flight. Called from every pointer
    // move and from Shift's own key-down, so it catches the modifier however
    // late it arrives -- including a Shift pressed after the drag was under way,
    // when no mouse message may follow.
    void latchRippleShift() {
        if (mode != Mode::ClipMove || rippleShift) return;
        rippleShift = true;
        rippleDrag = !rippleMode;
        POINT cp; GetCursorPos(&cp); ScreenToClient(hwnd, &cp);
        updateDragSnap(cp, mode);   // a ripple is lane-locked; re-resolve the ghost
        refresh();
    }

    void onMouseMove(POINT p, bool shift) {
        if (editorActive()) { edMove(p); return; }
        if (mode == Mode::ClipMove && shiftHeld(shift)) latchRippleShift();
        int oldHot = hotTB;
        hotTB = PtInRect(&rcTransport, p) ? tbAt(p) : -1;
        if (hotTB != oldHot) refresh();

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
        if (mode == Mode::WaveSelect) {
            // Forgiving drag-to-timeline: if the pointer leaves the library and
            // enters the tracks area, treat this as a clip placement drag.
            if (dragged && !PtInRect(&rcLibrary, p) && PtInRect(&rcTimeline, p)) {
                mode = Mode::CardDrag; moveGrabOffset = 0;
                selClipId = -1; selStart = selEnd = 0;
                dragSnap.begin(xToFrame(p.x));   // the drag only becomes a placement here
                updateDragSnap(p, Mode::CardDrag);
                refresh();
                return;
            }
            const CardLayout* cl = nullptr; for (auto& c : cards) if (c.clipId == dragClipId) cl = &c;
            if (cl) {
                const Clip* c = doc.project().findClip(dragClipId);
                int64_t f = waveFrameAt(*cl, c ? c->frames() : 0, p.x);
                // Anchor-based min/max keeps the selection sorted even when the
                // dragged edge crosses the fixed one (no blink, no swap on up).
                selStart = std::min(waveAnchor, f);
                selEnd   = std::max(waveAnchor, f);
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
            if (mode == Mode::TimelineSeek) { playheadFrame = xToFrame(p.x); if (timelinePlaying) engine.seek(playheadFrame); }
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
            if (!dragged && !waveEdgeDrag) {
                // plain click (not on an edge) => seek, clear selection
                selClipId = -1; selStart = selEnd = 0;
                const CardLayout* cl = nullptr; for (auto& c : cards) if (c.clipId == dragClipId) cl = &c;
                if (cl) {
                    const Clip* c = doc.project().findClip(dragClipId);
                    seekClip(dragClipId, waveFrameAt(*cl, c ? c->frames() : 0, p.x));
                }
            }
            // (anchor-based sweep keeps selStart/selEnd sorted; a no-move edge grab
            //  simply leaves the selection unchanged.)
            waveEdgeDrag = false;
            recordSelChangeFromDrag();   // covers the sweep and the click-that-clears
            refresh();
        } else if (m == Mode::CardDrag) {
            if (dragged) {
                int tid;
                if (trackAtPoint(p, tid)) {
                    const Clip* c = doc.project().findClip(dragClipId);
                    if (c) {
                        // Drop where the ghost was, not where a fresh calculation
                        // would put it: with directional snapping those can differ.
                        updateDragSnap(p, Mode::CardDrag);
                        int64_t start = dragSnapStart;
                        if (!doc.placeClip(tid, dragClipId, start, placeDesc(c->name, tid)))
                            MessageBoxW(hwnd, L"Clips can't overlap on a track.", L"Can't place", MB_ICONINFORMATION);
                        else afterPlaceRefresh();
                    }
                } else if (PtInRect(&rcLibrary, p)) {
                    // dropped back inside the library -> reorder to the drop position
                    doc.moveClipInLibrary(dragClipId, libInsertIndex(p));
                    clampScroll(); refresh();
                }
            }
        } else if (m == Mode::ClipMove) {
            if (dragged) {
                updateDragSnap(p, Mode::ClipMove);   // land where the ghost was (see CardDrag above)
                const int64_t newStart = dragSnapStart;
                if (rippleDrag) {
                    // The drag set where the grabbed clip lands; the ripple is
                    // expressed as how far that is from where it started, since
                    // that same shift is what every clip behind it takes.
                    const Track* t = doc.project().findTrack(moveTrackId);
                    if (t && moveIndex >= 0 && moveIndex < (int)t->clips.size()) {
                        const int64_t delta = newStart - t->clips[moveIndex].startFrame;
                        doc.rippleClips(moveTrackId, moveIndex, delta, L"Move clip and the ones after it");
                    }
                } else {
                    int tid = moveTrackId; trackAtPoint(p, tid);
                    // A refused move used to be silent: the clip sprang back to where
                    // it started and nothing said why, which is exactly what a broken
                    // drag looks like. It is also the one moment the ripple gesture is
                    // wanted, so the refusal names it -- but only when it would help,
                    // i.e. when the obstruction is on the clip's own lane. A ripple is
                    // lane-locked, so it is no answer to "that track is already full".
                    if (!doc.moveClip(moveTrackId, moveIndex, tid, newStart, L"Move clip"))
                        toast(tid == moveTrackId
                              ? L"Won\u2019t fit \u2014 hold Shift while dragging to carry the "
                                L"later clips along (Arrange \u25B8 Ripple drag makes that standing)"
                              : L"Won\u2019t fit \u2014 there is already a clip in that spot");
                }
                afterPlaceRefresh();
            }
            rippleDrag = rippleShift = false;
        } else if (isVolumeDrag(m)) {
            finishVolumeDrag(m, true);
        }
        refresh();
    }

    static bool isVolumeDrag(Mode m) {
        return m == Mode::ClipVolume || m == Mode::TrackVolume || m == Mode::MixVolume;
    }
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

    void onRDown(POINT p) {
        if (editorActive()) return;
        // Not mid-gesture: a menu would take the capture the left button's drag holds.
        if (mode != Mode::None) return;
        if (PtInRect(&rcLibrary, p)) {
            const CardLayout* cl = cardAt(p);
            if (cl) { clipContextMenu(cl->clipId, p); return; }
            libraryContextMenu(p); return;
        }
        // Below the ruler only, as in onLDown: a track scrolled up under it isn't there.
        if (PtInRect(&rcTimeline, p) && p.y >= rcTimeline.top + rulerH) {
            const PlacedLayout* pl = placedAt(p);
            if (pl) {
                // Read the identity out now: the menu is modal, and acting on it
                // mutates the track, so the layout entry `pl` points into is not
                // safe to touch afterwards.
                const int gTrack = pl->trackId, gIndex = pl->index, gClip = pl->clipId;
                HMENU m = CreatePopupMenu();
                AppendMenuW(m, MF_STRING, IDM_TL_GAP, L"Space before this clip\u2026");
                AppendMenuW(m, MF_STRING, IDM_TL_CLOSEGAP, L"Close the space before this clip");
                AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
                // The same toggle as Timeline > Ripple drag, repeated here because
                // this is the menu someone spacing out an arrangement actually opens
                // -- the two gap commands next to it are what brought them. A
                // gesture that lives only behind a modifier and a menu-bar item
                // nobody has reason to open is a gesture nobody finds.
                AppendMenuW(m, MF_STRING | (rippleMode ? MF_CHECKED : 0), IDM_TL_RIPPLE,
                            L"Dragging a clip carries the later ones (Shift inverts)");
                AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
                // Here, unlike on a library card, "the rest" has an obvious meaning:
                // the other clips on the lane this one was right-clicked on.
                // Greyed only if no track at all holds another clip to match it to:
                // alone on its own track, the dialog's tick-list can reach others.
                const UINT rest = match::clipToTracks(doc.project(), gClip, allTrackIds()).usable()
                                ? 0 : MF_GRAYED;
                AppendMenuW(m, MF_STRING | rest, IDM_TL_TIMBRE,
                            L"Match this clip's timbre to the rest of the track\u2026");
                AppendMenuW(m, MF_STRING | rest, IDM_TL_VOLUME,
                            L"Match this clip's volume to the rest of the track\u2026");
                // The clip's own volume -- the one its card's slider sets. A placement
                // has none of its own, which the dialog says.
                if (const Clip* c = doc.project().findClip(gClip))
                    AppendMenuW(m, MF_STRING, IDM_TL_SETVOL,
                                (L"Set this clip's volume (now " + gainLabel(c->gain) + L")\u2026").c_str());
                AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
                AppendMenuW(m, MF_STRING, IDM_TL_REMOVE, L"Remove from timeline");
                POINT sp = p; ClientToScreen(hwnd, &sp);
                int cmd = TrackPopupMenu(m, TPM_RETURNCMD, sp.x, sp.y, 0, hwnd, nullptr);
                DestroyMenu(m);
                if (cmd == IDM_TL_REMOVE) { doc.removePlaced(gTrack, gIndex, L"Remove clip from track"); afterHistory(); }
                else if (cmd == IDM_TL_GAP) editGapBefore(gTrack, gIndex);
                else if (cmd == IDM_TL_CLOSEGAP) setGapBefore(gTrack, gIndex, 0, L"Close space before clip");
                else if (cmd == IDM_TL_RIPPLE) toggleRippleMode();
                else if (cmd == IDM_TL_TIMBRE)
                    matchTimbreClips(match::clipToTrack(doc.project(), gClip, gTrack),
                                     TrackPick({ gTrack }, gClip));
                else if (cmd == IDM_TL_VOLUME)
                    matchVolumeClips(match::clipToTrack(doc.project(), gClip, gTrack),
                                     TrackPick({ gTrack }, gClip));
                else if (cmd == IDM_TL_SETVOL) editClipVolume(gClip);
                return;
            }
            // right-click a track header or empty lane -> track menu
            for (auto& tl : trackLays) {
                bool onHeader = PtInRect(&tl.header, p);
                bool onLane = PtInRect(&tl.lane, p);
                if (onHeader || onLane) { trackContextMenu(tl.trackId, p); return; }
            }
        }
    }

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
            wchar_t buf[64]; swprintf(buf, 64, L"%.3f", (double)t->gapBefore(index) / rate);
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
        setGapBefore(trackId, index, (int64_t)(secs * rate + 0.5), L"Set space before clip");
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
        ctx.scopeLabel = L"the whole mix — Play All, and Export Mixdown";
        ctx.note = L"On top of every track's and every clip's own volume. A clip played on its "
                   L"card, or exported on its own, isn't affected.";
        ctx.gain = doc.project().mixGain;
        if (dlg::volume(hwnd, ctx)) setMixVolume(ctx.gain);
    }

    void trackContextMenu(int trackId, POINT p) {
        const Track* t = doc.project().findTrack(trackId);
        if (!t) return;
        bool hasClips = !t->clips.empty();
        HMENU m = CreatePopupMenu();
        AppendMenuW(m, MF_STRING | (hasClips ? 0 : MF_GRAYED), IDM_TRK_DENOISE,
                    L"Voice cleaner \u2014 this track\u2026");
        AppendMenuW(m, MF_STRING | (hasClips ? 0 : MF_GRAYED), IDM_TRK_VOICEISO,
                    L"Remove non-voice \u2014 this track\u2026");
        // Matching needs two distinct clips to have anything to match. "All tracks"
        // lives here too because this is the menu someone thinking in tracks opens.
        // Greyed only when no choice of tracks could give anything to match: a track
        // with one clip can still open the dialog and tick another track.
        const UINT all = match::timelineSet(doc.project()).usable() ? 0 : MF_GRAYED;
        const UINT trk = t->clips.empty() ? MF_GRAYED : all;
        AppendMenuW(m, MF_STRING | trk, IDM_TRK_TIMBRE, L"Match timbre \u2014 this track\u2026");
        AppendMenuW(m, MF_STRING | trk, IDM_TRK_VOLUME, L"Match volume \u2014 this track\u2026");
        AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(m, MF_STRING | all, IDM_TRK_TIMBRE_ALL, L"Match timbre \u2014 all tracks\u2026");
        AppendMenuW(m, MF_STRING | all, IDM_TRK_VOLUME_ALL, L"Match volume \u2014 all tracks\u2026");
        bool trackEq = false;
        for (const auto& pc : t->clips)
            if (const Clip* c = doc.project().findClip(pc.clipId)) trackEq = trackEq || c->hasEq();
        AppendMenuW(m, MF_STRING | (trackEq ? 0 : MF_GRAYED), IDM_TRK_EQ_OFF,
                    L"Remove the EQ \u2014 this track");
        AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
        // The two volumes a track's level in the mix is set by besides its clips'.
        AppendMenuW(m, MF_STRING, IDM_TRK_SETVOL,
                    (L"Set track volume (now " + gainLabel(t->gain) + L")\u2026").c_str());
        AppendMenuW(m, MF_STRING, IDM_TRK_MIXVOL,
                    (L"Mix volume \u2014 all tracks (now " + gainLabel(doc.project().mixGain) + L")\u2026").c_str());
        AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(m, MF_STRING, IDM_TRK_RENAME, L"Rename track\u2026");
        AppendMenuW(m, MF_STRING | (doc.project().tracks.size() > 1 ? 0 : MF_GRAYED),
                    IDM_TRK_REMOVE, L"Remove track");
        POINT sp = p; ClientToScreen(hwnd, &sp);
        int cmd = TrackPopupMenu(m, TPM_RETURNCMD, sp.x, sp.y, 0, hwnd, nullptr);
        DestroyMenu(m);
        if (cmd == IDM_TRK_DENOISE) voiceCleanTrack(trackId);
        else if (cmd == IDM_TRK_VOICEISO) removeNonVoiceTrack(trackId);
        else if (cmd == IDM_TRK_TIMBRE)
            matchTimbreClips(match::trackSet(doc.project(), trackId), TrackPick({ trackId }));
        else if (cmd == IDM_TRK_VOLUME)
            matchVolumeClips(match::trackSet(doc.project(), trackId), TrackPick({ trackId }));
        else if (cmd == IDM_TRK_TIMBRE_ALL)
            matchTimbreClips(match::timelineSet(doc.project()), TrackPick(allTrackIds()));
        else if (cmd == IDM_TRK_VOLUME_ALL)
            matchVolumeClips(match::timelineSet(doc.project()), TrackPick(allTrackIds()));
        else if (cmd == IDM_TRK_EQ_OFF) {
            std::vector<int> ids;
            for (const auto& pc : t->clips) ids.push_back(pc.clipId);
            removeEq(ids, L"track '" + t->name + L"'");
        }
        else if (cmd == IDM_TRK_SETVOL) editTrackVolume(trackId);
        else if (cmd == IDM_TRK_MIXVOL) editMixVolume();
        else if (cmd == IDM_TRK_RENAME) {
            std::wstring nm = t->name;
            if (dlg::promptText(hwnd, L"Rename track", L"Track name:", nm)) { doc.renameTrack(trackId, nm); refresh(); }
        }
        else if (cmd == IDM_TRK_REMOVE) {
            if (doc.project().tracks.size() > 1) { doc.removeTrack(trackId); afterHistory(); }
        }
    }

    // Right-click on the empty library area: sort the clip grid.
    void libraryContextMenu(POINT p) {
        HMENU m = CreatePopupMenu();
        UINT flags = doc.project().library.size() > 1 ? MF_STRING : (MF_STRING | MF_GRAYED);
        AppendMenuW(m, flags, IDM_SORT_NAME, L"Sort clips by name (A\u2013Z)");
        AppendMenuW(m, flags, IDM_SORT_TIME, L"Sort clips by time (oldest first)");
        POINT sp = p; ClientToScreen(hwnd, &sp);
        int cmd = TrackPopupMenu(m, TPM_RETURNCMD, sp.x, sp.y, 0, hwnd, nullptr);
        DestroyMenu(m);
        if (cmd == IDM_SORT_NAME) { doc.sortLibrary(true);  clampScroll(); refresh(); }
        else if (cmd == IDM_SORT_TIME) { doc.sortLibrary(false); clampScroll(); refresh(); }
    }

    void clipContextMenu(int clipId, POINT p) {
        HMENU m = CreatePopupMenu();
        bool sel = hasSel() && selClipId == clipId;
        AppendMenuW(m, MF_STRING, IDM_EDIT, L"Open in editor (full window)\u2026");
        AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(m, MF_STRING, IDM_PLAY, L"Play / Pause");
        AppendMenuW(m, MF_STRING | (canStopClip(clipId) ? 0 : MF_GRAYED), IDM_STOPCLIP, L"Stop");
        AppendMenuW(m, MF_STRING | (sel ? 0 : MF_GRAYED), IDM_PLAYSEL, L"Play selection");
        AppendMenuW(m, MF_STRING | (sel ? 0 : MF_GRAYED), IDM_SAVESEL, L"New clip from selection");
        AppendMenuW(m, MF_STRING | (sel ? 0 : MF_GRAYED), IDM_CROP, L"Crop to selection\u2026");
        // The manual way to get rid of something "Remove non-voice" won't touch.
        // Silencing keeps the clip's length (so a pause between sentences stays
        // the length it was); deleting closes the gap.
        AppendMenuW(m, MF_STRING | (sel ? 0 : MF_GRAYED), IDM_SILENCESEL,
                    L"Silence selection (keep timing)");
        AppendMenuW(m, MF_STRING | (sel ? 0 : MF_GRAYED), IDM_DELETESEL,
                    L"Delete selection (close gap)");
        AppendMenuW(m, MF_STRING | (sel ? 0 : MF_GRAYED), IDM_CLEARSEL, L"Clear selection");
        AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
        // Writing audio back out. Edits only ever live in the .acep, so this is
        // the one way to get an edited clip out as a file; "New clip from
        // selection" above is its in-project counterpart. Greyed like the other
        // selection entries so the option reads as available before there is one.
        AppendMenuW(m, MF_STRING, IDM_EXPORTCLIP, L"Export clip to file\u2026");
        AppendMenuW(m, MF_STRING | (sel ? 0 : MF_GRAYED), IDM_EXPORTSEL,
                    L"Export selection to file\u2026");
        // The keep-the-good-part gesture in one command: the three entries above and
        // below it (new clip from selection, export, delete clip) done back to back
        // without the three dialogs, since the answers are the same every time. No
        // ellipsis: it asks nothing unless the clip is on the timeline.
        AppendMenuW(m, MF_STRING | (sel ? 0 : MF_GRAYED), IDM_SPLITOUTSEL,
                    L"Split selection out to a WAV file (replaces this clip)");
        AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
        // Where the clip goes when you'd rather not drag it: the end of a track.
        // With a single track that is one destination, and a submenu holding one
        // item is a second click that asks a question with only one answer -- and
        // "Add to timeline ▸" gave no hint that the answer inside was a track at
        // all. So it flattens to a plain item naming the track. With several
        // tracks the submenu lists them by name, which is the only way to tell
        // them apart once they have been renamed.
        auto& tracks = doc.project().tracks;
        if (tracks.size() == 1) {
            AppendMenuW(m, MF_STRING, IDM_ADDTL_BASE,
                        (L"Add to \u201C" + tracks[0].name + L"\u201D").c_str());
        } else if (!tracks.empty()) {
            HMENU sub = CreatePopupMenu();
            for (int i = 0; i < (int)tracks.size(); ++i)
                AppendMenuW(sub, MF_STRING, IDM_ADDTL_BASE + i, tracks[i].name.c_str());
            AppendMenuW(m, MF_POPUP, (UINT_PTR)sub, L"Add to track");
        }
        AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
        // The range an effect runs over is picked here rather than inside the
        // dialog, so it's visible before committing to opening one. The selection
        // entry is greyed (not hidden) so it reads as an available option even
        // when nothing is selected yet.
        HMENU vc = CreatePopupMenu();
        AppendMenuW(vc, MF_STRING | (selectionCovers(clipId) ? 0 : MF_GRAYED), IDM_DENOISE_SEL,
                    L"This clip (selection)\u2026");
        AppendMenuW(vc, MF_STRING, IDM_DENOISE, L"This clip\u2026");
        AppendMenuW(vc, MF_STRING, IDM_DENOISE_ALL, L"All clips (whole project)\u2026");
        AppendMenuW(vc, MF_SEPARATOR, 0, nullptr);
        // Always enabled: capturing uses whatever clip currently holds the
        // drag-selection (not necessarily the one right-clicked). If there is no
        // selection yet, the handler explains how to make one.
        AppendMenuW(vc, MF_STRING, IDM_GETPROFILE,
                    hasSel() ? L"Capture noise from selection"
                             : L"Capture noise from selection\u2026");
        AppendMenuW(vc, MF_STRING, IDM_GETPROFILE_CLIP, L"Capture noise from whole clip");
        // Apply a remembered background-noise capture straight to this clip.
        HMENU rec = CreatePopupMenu();
        if (noiseCaptures.empty()) {
            AppendMenuW(rec, MF_STRING | MF_GRAYED, 0, L"(no captures yet \u2014 capture noise from a selection)");
        } else {
            for (size_t i = 0; i < noiseCaptures.size(); ++i)
                AppendMenuW(rec, MF_STRING, IDM_APPLYCAP_BASE + (int)i, noiseCaptures[i].desc.c_str());
        }
        AppendMenuW(vc, MF_POPUP, (UINT_PTR)rec, L"Apply noise capture \u25B8");
        AppendMenuW(m, MF_POPUP, (UINT_PTR)vc, L"Voice cleaner (reduce noise)");
        HMENU vi = CreatePopupMenu();
        AppendMenuW(vi, MF_STRING | (selectionCovers(clipId) ? 0 : MF_GRAYED), IDM_VOICEISO_SEL,
                    L"This clip (selection)\u2026");
        AppendMenuW(vi, MF_STRING, IDM_VOICEISO, L"This clip\u2026");
        AppendMenuW(vi, MF_STRING, IDM_VOICEISO_ALL, L"All clips (whole project)\u2026");
        AppendMenuW(m, MF_POPUP, (UINT_PTR)vi, L"Remove non-voice (bumps, shuffling)");
        // The two matchers take the same ranges, in the same order, so that what
        // "the others" means can't differ between them: this clip made like the rest
        // of the library, the clips on the timeline made alike, or the whole library.
        // Each entry is greyed when it has nothing to match.
        const UINT one = match::clipToLibrary(doc.project(), clipId).usable() ? 0 : MF_GRAYED;
        const UINT tl  = match::timelineSet(doc.project()).usable() ? 0 : MF_GRAYED;
        const UINT lib = match::librarySet(doc.project()).usable() ? 0 : MF_GRAYED;
        auto matchMenu = [&](int idOne, int idTl, int idLib) {
            HMENU sub = CreatePopupMenu();
            AppendMenuW(sub, MF_STRING | one, idOne, L"This clip, to match the others\u2026");
            AppendMenuW(sub, MF_STRING | tl, idTl, L"Clips on the timeline (all tracks)\u2026");
            AppendMenuW(sub, MF_STRING | lib, idLib, L"All clips (whole project)\u2026");
            return sub;
        };
        HMENU tm = matchMenu(IDM_TIMBRE_ONE, IDM_TIMBRE_TL, IDM_TIMBRE_LIB);
        // A match's EQ is a setting on the clip, so it can come off again exactly.
        {
            const Clip* self = doc.project().findClip(clipId);
            bool anyEq = false;
            for (const Clip& c : doc.project().library) anyEq = anyEq || c.hasEq();
            AppendMenuW(tm, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(tm, MF_STRING | (self && self->hasEq() ? 0 : MF_GRAYED), IDM_EQ_OFF_ONE,
                        L"Remove the EQ \u2014 this clip");
            AppendMenuW(tm, MF_STRING | (anyEq ? 0 : MF_GRAYED), IDM_EQ_OFF_LIB,
                        L"Remove the EQ \u2014 all clips");
        }
        AppendMenuW(m, MF_POPUP, (UINT_PTR)tm, L"Match timbre (EQ)");
        AppendMenuW(m, MF_POPUP, (UINT_PTR)matchMenu(IDM_VOL_ONE, IDM_VOL_TL, IDM_VOL_LIB),
                    L"Match volume");
        if (const Clip* self = doc.project().findClip(clipId))
            AppendMenuW(m, MF_STRING, IDM_SETVOL,
                        (L"Set volume (now " + gainLabel(self->gain) + L")\u2026").c_str());
        AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(m, MF_STRING, IDM_RENAME, L"Rename\u2026");
        AppendMenuW(m, MF_STRING, IDM_DELETE, L"Delete clip");

        POINT sp = p; ClientToScreen(hwnd, &sp);
        int cmd = TrackPopupMenu(m, TPM_RETURNCMD, sp.x, sp.y, 0, hwnd, nullptr);
        DestroyMenu(m);
        if (cmd == 0) return;
        if (cmd == IDM_EDIT) openClipEditor(clipId);
        else if (cmd == IDM_PLAY) togglePlayClip(clipId);
        else if (cmd == IDM_STOPCLIP) stopClip(clipId);
        else if (cmd == IDM_PLAYSEL) { selClipId = clipId; playSelection(); }
        else if (cmd == IDM_SAVESEL) { selClipId = clipId; saveSelectionAsClip(); }
        else if (cmd == IDM_CROP) { selClipId = clipId; cropSelection(); }
        else if (cmd == IDM_SILENCESEL) removeSelectedRange(clipId, true);
        else if (cmd == IDM_DELETESEL) removeSelectedRange(clipId, false);
        else if (cmd == IDM_CLEARSEL) {
            selhist::Sel prev = curSel();
            selClipId = -1; selStart = selEnd = 0;
            recordSelChange(prev); refresh();      // undoable, like the editor's Clear selection
        }
        else if (cmd == IDM_EXPORTCLIP) exportClipAudio(clipId, false);
        else if (cmd == IDM_EXPORTSEL) exportClipAudio(clipId, true);
        else if (cmd == IDM_SPLITOUTSEL) { selClipId = clipId; splitSelectionOutToFile(clipId); }
        else if (cmd == IDM_DENOISE) voiceCleanClip(clipId);
        else if (cmd == IDM_DENOISE_SEL) voiceCleanClipSelection(clipId);
        else if (cmd == IDM_DENOISE_ALL) voiceCleanAllClips();
        else if (cmd == IDM_GETPROFILE) captureNoiseProfileFromSelection();
        else if (cmd == IDM_GETPROFILE_CLIP) captureNoiseProfileFromClip(clipId);
        else if (cmd == IDM_VOICEISO) removeNonVoiceClip(clipId);
        else if (cmd == IDM_VOICEISO_SEL) removeNonVoiceClipSelection(clipId);
        else if (cmd == IDM_VOICEISO_ALL) removeNonVoiceAllClips();
        else if (cmd == IDM_TIMBRE_ONE) matchTimbreClips(match::clipToLibrary(doc.project(), clipId));
        else if (cmd == IDM_TIMBRE_TL)
            matchTimbreClips(match::timelineSet(doc.project()), TrackPick(allTrackIds()));
        else if (cmd == IDM_TIMBRE_LIB) matchTimbreClips(match::librarySet(doc.project()));
        else if (cmd == IDM_VOL_ONE) matchVolumeClips(match::clipToLibrary(doc.project(), clipId));
        else if (cmd == IDM_VOL_TL)
            matchVolumeClips(match::timelineSet(doc.project()), TrackPick(allTrackIds()));
        else if (cmd == IDM_VOL_LIB) matchVolumeClips(match::librarySet(doc.project()));
        else if (cmd == IDM_EQ_OFF_ONE) {
            if (const Clip* c = doc.project().findClip(clipId)) removeEq({ clipId }, L"'" + c->name + L"'");
        }
        else if (cmd == IDM_EQ_OFF_LIB) {
            std::vector<int> ids;
            for (const Clip& c : doc.project().library) ids.push_back(c.id);
            removeEq(ids, L"all clips");
        }
        else if (cmd >= IDM_APPLYCAP_BASE && cmd < IDM_APPLYCAP_BASE + 100)
            applyCaptureToClip(clipId, cmd - IDM_APPLYCAP_BASE);
        else if (cmd == IDM_SETVOL) editClipVolume(clipId);
        else if (cmd == IDM_RENAME) renameClip(clipId);
        else if (cmd == IDM_DELETE) deleteClipConfirm(clipId);
        else if (cmd >= IDM_ADDTL_BASE && cmd < IDM_TL_REMOVE) {
            int idx = cmd - IDM_ADDTL_BASE;
            if (idx < (int)tracks.size()) {
                const Clip* c = doc.project().findClip(clipId);
                // place at end of the track (no overlap)
                int64_t start = 0;
                for (auto& pc : tracks[idx].clips) start = std::max(start, pc.endFrame());
                if (c) {
                    // Everything needed after the edit is copied out first: placing
                    // writes through the tracks vector `tracks` refers to, and the
                    // Clip lives in the library vector, which can reallocate.
                    const int trackId = tracks[idx].id;
                    const std::wstring trackName = tracks[idx].name;
                    const std::wstring clipName = c->name;
                    const int64_t len = c->frames();
                    doc.placeClip(trackId, clipId, start, placeDesc(clipName, trackId));
                    // Scroll it into view and say where it went. Appending puts it
                    // past everything already on the track, which on a long
                    // arrangement is somewhere the user isn't looking; without both
                    // of these the command appears to have done nothing at all.
                    revealPlacement(trackId, start, start + len);
                    toast(L"Added \u2018" + clipName + L"\u2019 to " + trackName +
                          L" at " + fmtTime((double)start / (rate > 0 ? rate : 48000)));
                }
            }
        }
    }

    void deleteClipConfirm(int clipId) {
        const Clip* c = doc.project().findClip(clipId);
        if (!c) return;
        if (MessageBoxW(hwnd, (L"Delete clip \"" + c->name + L"\"?\nThis also removes it from any tracks.").c_str(),
                        L"Delete clip", MB_YESNO | MB_ICONQUESTION) == IDYES) {
            if (previewClipId == clipId) stopAll();
            doc.removeClip(clipId); afterHistory();
        }
    }

    void handleTB(int id) {
        switch (id) {
        case TB_ADD: addFiles(); break;
        case TB_TRACK: addTrackAndReveal(); break;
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
        AppendMenuW(file, MF_STRING, IDC_ADDFILES, L"Add Files\u2026\tCtrl+O");
        AppendMenuW(file, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(file, MF_STRING, IDC_OPENPROJ, L"Open Project\u2026");
        AppendMenuW(file, MF_STRING, IDC_SAVEPROJ, L"Save Project\tCtrl+S");
        AppendMenuW(file, MF_STRING, IDC_SAVEPROJAS, L"Save Project As\u2026");
        // Ticked while double-clicking a .acep file opens it with this copy of the app
        // (setAssocCheck, as the menu opens).
        AppendMenuW(file, MF_STRING, IDC_ASSOC, L"Open .acep projects with this app when double-clicked");
        AppendMenuW(file, MF_STRING | (saveHistory ? MF_CHECKED : 0), IDC_SAVEHISTORY,
                    L"Store the edit history in project files");
        AppendMenuW(file, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(file, MF_STRING, IDC_EXPORTMIX, L"Export Mixdown\u2026");
        AppendMenuW(file, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(file, MF_STRING, IDC_EXIT, L"Exit");
        AppendMenuW(bar, MF_POPUP, (UINT_PTR)file, L"File");
        fileMenu = file;

        HMENU edit = CreatePopupMenu();
        AppendMenuW(edit, MF_STRING, IDC_UNDO, L"Undo\tCtrl+Z");
        AppendMenuW(edit, MF_STRING, IDC_REDO, L"Redo\tCtrl+Shift+Z");
        AppendMenuW(edit, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(edit, MF_STRING, IDC_HISTORY, L"History\u2026\tCtrl+H");
        AppendMenuW(bar, MF_POPUP, (UINT_PTR)edit, L"Edit");

        HMENU track = CreatePopupMenu();
        AppendMenuW(track, MF_STRING, IDC_ADDTRACK, L"Add Track");
        AppendMenuW(track, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(track, MF_STRING, IDC_MIXVOL, L"Mix volume (all tracks)…");
        AppendMenuW(bar, MF_POPUP, (UINT_PTR)track, L"Track");

        // "Arrange", not "Timeline": this menu is about the track lanes, but a
        // menu-bar entry called Timeline reads as "the timeline of what I have
        // done to this project" -- i.e. the edit history, which is Edit ▸ History.
        // One user opened it looking for exactly that. Nothing else in the app is
        // called Arrange, so there is nothing left to confuse it with.
        HMENU arrange = CreatePopupMenu();
        AppendMenuW(arrange, MF_STRING | (rippleMode ? MF_CHECKED : 0), IDC_RIPPLEMODE,
                    L"Ripple drag: a clip carries the later ones\tShift");
        AppendMenuW(bar, MF_POPUP, (UINT_PTR)arrange, L"Arrange");

        HMENU help = CreatePopupMenu();
        AppendMenuW(help, MF_STRING, IDC_CONTROLS, L"Controls\u2026");
        AppendMenuW(bar, MF_POPUP, (UINT_PTR)help, L"Help");

        SetMenu(hwnd, bar);
    }

    // Reachable from two places (the Arrange menu and a placed clip's right-click
    // menu), so the tick on the menu-bar item and the toast both live here rather
    // than at each call site, where they could drift apart. The toast says which way
    // the toggle just went, because a menu that was dismissed to read its own tick
    // is a poor way to find out.
    void toggleRippleMode() {
        rippleMode = !rippleMode;
        CheckMenuItem(GetMenu(hwnd), IDC_RIPPLEMODE,
                      MF_BYCOMMAND | (rippleMode ? MF_CHECKED : MF_UNCHECKED));
        toast(rippleMode ? L"Dragging a clip now carries the later ones \u2014 hold Shift for just the one"
                         : L"Dragging a clip now moves just that one \u2014 hold Shift to carry the later ones");
        refresh();
    }

    void onCommand(int id) {
        switch (id) {
        case IDC_ADDFILES: addFiles(); break;
        case IDC_NEWPROJ: newProject(); break;
        case IDC_OPENPROJ: openProjectFile(); break;
        case IDC_SAVEPROJ: saveProjectFile(); break;
        case IDC_SAVEPROJAS: saveProjectAs(); break;
        case IDC_EXPORTMIX: exportMix(); break;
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
        }
    }

    // The mouse capture went elsewhere (`to`, or nowhere) while a gesture held it: a
    // dialog took it, or the window was disabled under a drag. The button's release
    // will never reach us, so the gesture would otherwise go on following the pointer
    // with no button held -- a volume drag audibly. It is cancelled as Esc would
    // cancel it, and one that can't be (zoom, scrolling: nothing to take back) just ends.
    void onCaptureLost(HWND to) {
        if (to == hwnd) return;
        // The full-window editor keeps its gestures in editDrag, not in `mode`.
        if (editorActive()) { if (editDrag != 0) cancelDrag(); return; }
        if (mode == Mode::None) return;
        if (!cancelDrag()) { mode = Mode::None; dragged = false; refresh(); }
    }

    // --------------------------------------------------------- keyboard
    // Esc abandons the gesture in progress and puts things back as they were when
    // it started: a selection sweep or edge-nudge restores the previous selection,
    // a clip drag drops nothing, a volume drag puts the volume it started from back.
    // Returns false when no such drag was running, so the caller can fall through to
    // Esc's other meaning (closing the editor).
    //
    // Zoom and the scrollbars are not cancellable: they only move the view, which
    // is no edit to take back.
    bool cancelDrag() {
        if (editorActive()) {
            if (editDrag == 0) return false;    // main sweep, or either fine-tune strip
            editDrag = 0; mainEdgeDrag = false;
        } else {
            // A volume drag is put back where it started; the selection was never
            // touched by it.
            if (isVolumeDrag(mode)) {
                const Mode m = mode;
                mode = Mode::None;
                finishVolumeDrag(m, false);
                if (GetCapture() == hwnd) ReleaseCapture();
                dragged = false;
                refresh();
                return true;
            }
            // CardDrag is included because a sweep on a card *becomes* one when the
            // pointer leaves the library, and that conversion clears the selection;
            // cancelling has to undo that too, not just skip the drop.
            if (mode != Mode::WaveSelect && mode != Mode::CardDrag && mode != Mode::ClipMove)
                return false;
            mode = Mode::None; waveEdgeDrag = false; rippleDrag = rippleShift = false;
        }
        selClipId = selSaveClipId; selStart = selSaveStart; selEnd = selSaveEnd;
        if (GetCapture() == hwnd) ReleaseCapture();
        dragged = false;
        refresh();
        return true;
    }

    void onKey(WPARAM k) {
        bool ctrl = GetKeyState(VK_CONTROL) & 0x8000;
        bool shift = GetKeyState(VK_SHIFT) & 0x8000;
        if (editorActive()) {
            // Cancelling a drag takes precedence over closing: mid-gesture, Esc
            // means "undo what I'm doing", not "throw away the whole editor".
            if (k == VK_ESCAPE) { if (!cancelDrag()) closeClipEditor(); return; }
            // Space is the universal play/pause, not a third transport: it acts
            // on whatever is armed (so it resumes a paused selection audition as
            // a selection audition) and pauses anything playing, rather than
            // taking over as a whole-clip play the way the Play button would.
            if (k == VK_SPACE) {
                togglePreview(editClipId, previewClipId == editClipId && previewIsSel, false);
                return;
            }
            if (ctrl && (k == 'Z')) { if (shift) doRedo(); else doUndo(); return; }
            return;
        }
        if (k == VK_ESCAPE) { cancelDrag(); return; }
        if (ctrl && (k == 'Z')) { if (shift) doRedo(); else doUndo(); return; }
        if (ctrl && (k == 'Y')) { doRedo(); return; }
        if (ctrl && (k == 'S')) { saveProjectFile(); return; }
        if (ctrl && (k == 'O')) { addFiles(); return; }
        if (ctrl && (k == 'N')) { newProject(); return; }
        if (ctrl && (k == 'H')) { showHistory(); return; }
        if (k == VK_SPACE) {
            if (previewClipId >= 0 && !timelinePlaying) togglePlayClip(previewClipId);
            else playAll();
            return;
        }
        // Scrolling the arrangement from the keyboard. A long timeline is mostly
        // off-screen, so reaching a distant point by wheel alone is tedious; End
        // in particular is the only quick way to get to where the arrangement
        // actually stops.
        const int step = std::max(S(24), tlLaneVisW() / 12);
        const int page = std::max(step, tlLaneVisW() - S(40));
        if (k == VK_LEFT)  { scrollTimelineBy(-(ctrl ? page : step)); return; }
        if (k == VK_RIGHT) { scrollTimelineBy(  ctrl ? page : step);  return; }
        if (k == VK_PRIOR) { scrollTimelineBy(-page); return; }   // Page Up
        if (k == VK_NEXT)  { scrollTimelineBy( page); return; }   // Page Down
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
                // About the pointer: the point being looked at stays under it. That
                // is a deliberate view move, like a hand scroll, so a playhead the zoom
                // pushes out of view isn't paged back to, undoing it (layout::followTick).
                const int ax = std::max(0, std::min(tlLaneVisW(), (int)p.x - (int)(rcTimeline.left + trackHeaderW)));
                zoomAbout(pxPerSec * (delta > 0 ? 1.15 : 1 / 1.15), layout::anchorAtPixel(tlScrollX, ax, pxPerFrame()));
                followPlayhead = false;
            } else if (shift || overHeader) {
                // Shift+wheel anywhere, or a plain wheel over the track-header
                // column, scrolls the tracks vertically.
                tlScrollY -= delta / 2;
            } else {
                tlScrollX -= delta; followPlayhead = false;
            }
            clampScroll(); refresh();
        }
    }

    // --------------------------------------------------------- timer / playend
    // The playhead is the only thing in the window that animates, so the timer
    // runs fast enough for it to look continuous while something is playing and
    // drops back to the idle housekeeping rate when nothing is. The rate matters
    // most in the fine-tune strips: at their zoom (a few hundred ms across half
    // the window) a 33 ms step is over a hundred pixels, which reads as a
    // stutter however accurate the position underneath it is.
    //
    // The fast period is 15 ms, not 16, on purpose. WM_TIMER fires on the system
    // clock tick, which is ~15.6 ms by default, and a requested period is rounded
    // *up* to a whole number of ticks -- so asking for 16 ms waits two ticks and
    // yields ~31 ms, no better than idle. (Measured: with 16 ms the playhead
    // stepped every 33-35 ms.) Anything at or below one tick fires once per tick,
    // and 15 ms stays sane if some other component has raised the timer
    // resolution: it caps the repaint rate at ~66 Hz instead of running away.
    void setTimerRate(bool playing) {
        if (playing == timerFast) return;
        timerFast = playing;
        SetTimer(hwnd, 1, playing ? 15 : 33, nullptr);
    }

    void onTimer() {
        // Keep the title's unsaved-changes marker (" *") in sync as edits happen.
        if (projectModified() != lastTitleDirty) { lastTitleDirty = projectModified(); setTitle(); }
        if (toastExpired()) { toastText.clear(); refresh(); }
        const bool playing = engine.isPlaying();
        // Without a device playback waits where it is: nothing moves, so no fast ticks.
        setTimerRate(playing && engine.hasDevice());
        if (playing) {
            const uint64_t fp = timelinePlaying ? timelineFingerprint() : 0;
            syncTimelineSource(fp);
            // A volume, however it was changed, is heard within a tick. (A paused
            // source is brought up to date when it resumes.)
            syncPlaybackGains(fp);
            if (timelinePlaying) { playheadFrame = engine.position(); followPlayheadIfPlaying(); }
            else if (previewClipId >= 0) previewCursor = previewBegin + engine.position();
            refresh();
        }
    }
    // Where the sound goes, as last told the user (onDeviceChanged), so each change is
    // told once: two messages handled after the second change say the same thing.
    PlaybackEngine::DeviceStatus outputShown;
    bool outputTold = false;
    // Tell the user where the sound goes now (WM_APP_DEVICE): another device
    // (headphones plugged in or unplugged, a choice in Settings), none -- playback then
    // waits where it is and carries on once one is connected -- or one that won't open.
    // At startup only a missing or unusable device is worth a word.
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
            toast(L"No audio output device", L"Playback waits until one is connected, then carries on");
        else
            toast(L"Audio output unavailable", s.problem);
    }
    void onPlayEnd() {
        // Source drained -- unless, by the time this arrives, the engine has been set
        // going again (a ruler click's seek, a re-arm): the message is then about a
        // source no longer playing, and acting on it would mark playback stopped, and
        // move the playhead, under audio that carries on.
        if (engine.isPlaying()) return;
        // Its playhead or cursor goes to the very end (transport::timelineRestAtEnd),
        // so the next play starts from the beginning rather than replaying the tail.
        if (timelinePlaying) {
            timelinePlaying = false;
            playheadFrame = transport::timelineRestAtEnd(doc.project().timelineLengthFrames());
        }
        else if (previewClipId >= 0) previewCursor = previewEnd;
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
    case WM_SIZE: a->computeLayout(); a->updateTooltipRects(); a->clampScroll(); a->refresh(); return 0;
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
        RECT r = { 0, 0, cm.minW + 2 * cm.pad, 0 };
        AdjustWindowRectExForDpi(&r, (DWORD)GetWindowLongPtrW(hwnd, GWL_STYLE), TRUE,
                                 (DWORD)GetWindowLongPtrW(hwnd, GWL_EXSTYLE), dpi);
        auto* mm = (MINMAXINFO*)lp;
        mm->ptMinTrackSize.x = std::max<LONG>(mm->ptMinTrackSize.x, r.right - r.left);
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
        PAINTSTRUCT ps; HDC hdc = BeginPaint(hwnd, &ps);
        RECT rc; GetClientRect(hwnd, &rc);
        a->computeLayout();
        a->updateTooltipRects();
        a->paint(hdc, rc);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_SETCURSOR:
        if (a && LOWORD(lp) == HTCLIENT) {
            if (a->draggingSelEdge()) { SetCursor(LoadCursor(nullptr, IDC_SIZEWE)); return TRUE; }
            if (a->draggingCard())   { SetCursor(LoadCursor(nullptr, IDC_SIZEALL)); return TRUE; }
            POINT cp; GetCursorPos(&cp); ScreenToClient(hwnd, &cp);
            if (a->overSelEdge(cp))        { SetCursor(LoadCursor(nullptr, IDC_SIZEWE)); return TRUE; }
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
    case WM_TIMER: a->onTimer(); return 0;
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

// ---- window size/state persistence (HKCU\Software\AudioClipEditor) ----------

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

static const wchar_t* kMainClass = L"AudioClipEditorMain";

// Held by every copy from the start of runApp until its main window exists, so that
// whether a copy is running has one answer: a copy started while another is still
// starting (double-clicking again because the first is slow to appear) waits for
// that one's window instead of finding none and opening the same project itself. A
// copy that dies while starting leaves it abandoned, which still passes it on.
class StartupLock {
public:
    StartupLock() : h(CreateMutexW(nullptr, FALSE, L"Local\\AudioClipEditor.Startup")) {}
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
// long job (loading a big project, a denoise): it answers once it is done, and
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
                    L"Audio Clip Editor is still starting in another window. " + describeFiles(files) +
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
                L"Audio Clip Editor is busy in another window. " + describeFiles(files) +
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
    // class; the matching dialogs' track list a list view.
    INITCOMMONCONTROLSEX icc{ sizeof(icc), ICC_STANDARD_CLASSES | ICC_BAR_CLASSES | ICC_LISTVIEW_CLASSES };
    InitCommonControlsEx(&icc);
    const std::vector<std::wstring> files = launchFiles(args);
    StartupLock startup;
    if (handToRunningCopy(files, startup) != HandOff::OpenHere) return 0;
    if (!mfio::startup()) {
        startup.release();   // not held while a message waits for someone to read it
        MessageBoxW(nullptr, L"Media Foundation failed to start.", L"Error", MB_ICONERROR);
        return 1;
    }

    App app;
    if (!files.empty()) app.launchQueue.push_back(files);
    std::wstring engErr;
    const bool engineOk = app.engine.init(&engErr);
    // Project runs at >= 48 kHz internally regardless of the device mix rate; the
    // engine resamples to the device on playback. Source files are decoded to this
    // rate on load, so clips of any rate/bit depth are unified into the project.
    int devRate = app.engine.sampleRate() > 0 ? app.engine.sampleRate() : 48000;
    app.rate = std::max(48000, devRate);
    app.nativeRate = app.rate;
    app.engine.setSourceRate(app.rate);
    app.doc.init(app.rate);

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
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"Audio Clip Editor",
        WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, 1700, 950,
        nullptr, nullptr, hInst, &app);
    if (!hwnd) {
        MessageBoxW(nullptr, L"The main window could not be created.", L"Error", MB_ICONERROR);
        app.engine.shutdown();
        mfio::shutdown();
        return 1;
    }
    g_app = &app;
    // The window exists, so a copy started from here on finds it and hands over; what
    // it hands over queues behind this copy's own request, queued above.
    startup.release();
    // A registration of .acep made by an earlier build is brought up to what this one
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
                    L"Audio Clip Editor", MB_ICONWARNING);
    app.engine.shutdown();
    mfio::shutdown();
    return 0;
}
