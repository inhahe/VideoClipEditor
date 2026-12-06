#pragma once
#include "model.h"
#include "plan.h"
#include "undo.h"
#include <string>
#include <vector>
#include <utility>

// Where the user was working: the active selection and the playhead. This is UI
// state, not project data -- it rides along in the .vcep file (so reopening a project
// puts you back where you left off) and is deliberately *outside* the undo tree
// (dragging a selection must not create an undo step, and undo/redo must not yank
// the selection around). It does count towards the unsaved-changes flag, though: a
// selection you took the trouble to make is work you'd hate to lose. The playhead is
// the exception -- it's saved but excluded from the dirty check, since it advances
// by itself during playback.
struct ViewState {
    int     selClipId = -1;      // clip that owns the selection, -1 = none
    int64_t selStart = 0;        // selection bounds, in frames of that clip
    int64_t selEnd = 0;
    int64_t playheadFrame = 0;   // timeline playhead
};

// Trim a selection to what `project` can actually honour, and drop it (clipId = -1,
// bounds zeroed) when nothing of it survives -- its clip is gone, or the range no
// longer overlaps the clip. Loading a project and every edit that may have replaced
// or removed clips go through here, so the two rules cannot drift apart.
void clampSelection(const Project& project, int& clipId, int64_t& start, int64_t& end);

// Owns the project state, the sources it refers to, and the undo/redo tree. Every
// change to the project goes through a method here that records a snapshot, so
// Ctrl+Z can undo anything.
class Document {
public:
    // An empty project: one track, no clips, no sources.
    void init();

    Project& project() { return project_; }
    const Project& project() const { return project_; }

    // Saved/loaded with the project; see ViewState.
    ViewState& view() { return view_; }
    const ViewState& view() const { return view_; }

    // --- Sources -----------------------------------------------------------
    // The files the project uses. Registered here rather than in the Project, so no
    // undo removes one (a clip brought back by undo finds its file still known), and
    // a file found again under another name is found again in every state at once.
    const std::vector<Source>& sources() const { return sources_; }
    const Source* findSource(int id) const;
    // Register a probed file (`s.id` is ignored) and return its id. The same file
    // added twice is one source: same path, size and time.
    int addSource(const Source& s);
    // The file of source `id` is now `path` (it was moved, or found on another
    // drive), as `probed` describes it. Not an edit: the project is the same, only
    // where its media lives has changed -- but the file must be saved for it to stick.
    void relinkSource(int id, const Source& probed);
    plan::SourceLookup lookup() const {
        return [this](int id) { return findSource(id); };
    }

    // --- Library operations (each commits an undo step) --------------------
    // A clip of `segs` named `name`. When the project has no video format yet and
    // the clip has pictures, the format is taken from its first source (one step).
    int  addClip(const std::wstring& name, std::vector<Segment> segs, uint64_t timestamp,
                 const std::wstring& undoDesc);
    // A new library clip of frames [begin, end) of `srcClipId` (clamped), at the source
    // clip's volume. Returns its id, or -1 if there's no such clip or nothing is left.
    int  addClipFromRange(int srcClipId, int64_t begin, int64_t end,
                          const std::wstring& name, const std::wstring& undoDesc);
    void renameClip(int id, const std::wstring& name);
    void removeClip(int id);
    // Move `clipId` so it lands at `targetIndex` in reading order (as if it hadn't
    // been removed first). One undo step; no-op if the position doesn't change.
    void moveClipInLibrary(int clipId, int targetIndex);
    // Sort the library by clip name (A-Z) or by timestamp (oldest first). One step.
    void sortLibrary(bool byName);
    // Replace a clip's segments -- crop, delete a range, mute a range, a still's new
    // length -- as one undo step. Every placement of it takes its new length; one
    // that would now run into the next clip on its track pushes the later clips on
    // that track along (a ripple), so nothing overlaps. False when nothing changed.
    bool setClipSegments(int id, std::vector<Segment> segs, const std::wstring& desc);

    // --- Volume --------------------------------------------------------------
    // Set a clip's, a track's or the mix's volume (linear; clamped to 0 .. kMaxClipGain)
    // as one undo step. False, recording nothing, when it is already that.
    bool setClipGain(int id, float g, const std::wstring& desc);
    bool setTrackGain(int id, float g, const std::wstring& desc);
    bool setMixGain(float g, const std::wstring& desc);

    // --- Tracks --------------------------------------------------------------
    int  addTrack();
    void removeTrack(int id);
    void renameTrack(int id, const std::wstring& name);
    // A track's sound left out of the mix / its pictures left out of the picture.
    bool setTrackMuted(int id, bool muted);
    bool setTrackHidden(int id, bool hidden);
    // Move a track one place up (toward the front) or down. False at an end.
    bool moveTrack(int id, int by);
    bool placeClip(int trackId, int clipId, int64_t startFrame, const std::wstring& desc);
    bool moveClip(int fromTrackId, int placedIndex, int toTrackId, int64_t newStart,
                  const std::wstring& desc);
    void removePlaced(int trackId, int placedIndex, const std::wstring& desc);
    // Slide a placed clip and everything after it on the same track by `delta` frames,
    // preserving the spacing between them (see Track::ripple). Returns the delta
    // applied; commits an undo step only if anything moved.
    int64_t rippleClips(int trackId, int placedIndex, int64_t delta, const std::wstring& desc);

    // --- The picture's size and rate -----------------------------------------
    bool setFormat(const VideoFormat& f, const std::wstring& desc);
    // The format the project has, or failing that the one its first video (not a
    // still) would give it -- what the viewer and export use when the project has none
    // set. Unset when it has neither.
    VideoFormat effectiveFormat() const;

    // --- Project I/O -----------------------------------------------------------
    // `withHistory` writes the undo tree into the file so reopening the project can
    // still answer "did I do that?". It costs little: a step stores only the clip and
    // track records it changed, never media.
    bool saveProject(const std::wstring& path, bool withHistory = true);
    // False with the reason in `err` when the file can't be read as a project.
    bool loadProject(const std::wstring& path, std::wstring* err = nullptr);

    // --- Undo / redo -------------------------------------------------------------
    bool canUndo() const { return undo_.canUndo(); }
    bool canRedo() const { return undo_.canRedo(); }
    std::wstring undoDesc() const;
    void undo();

    int  redoBranchCount() const { return undo_.redoBranchCount(); }
    std::wstring redoChildDesc(int i) const { return undo_.redoChildDesc(i); }
    bool redoBranchRestorable(int i) const { return undo_.redoBranchRestorable(i); }
    int  defaultRedoBranch() const { return undo_.defaultRedoBranch(); }
    void redo(int branch);

    // --- History (what the History window lists) ------------------------------
    struct HistoryEntry {
        std::wstring desc;      // what the step did
        bool applied = false;   // in effect right now (at or before the current state)
        bool current = false;   // the state the project is in
        bool saved = false;     // the state the file on disk holds
        int  branches = 0;      // redo children; >1 means alternatives not listed here
        bool restorable = true; // false: named, but its state wasn't stored
    };
    std::vector<HistoryEntry> history() const;
    int historyIndex() const;
    struct HistoryPosition {
        int steps = 0;              // edits on the walkable line (the start isn't one)
        int undone = 0;             // how many of them are undone right now
        std::wstring nextUndo;      // what undo would take out now; empty: nothing
        std::wstring nextRedo;      // what redo would bring back now; empty: nothing
        int redoChoices = 0;        // >1: redo will ask which of several to take
    };
    HistoryPosition historyPosition() const;
    void historyCounts(int& steps, int& undone) const { undo_.chainCounts(&steps, &undone); }
    bool gotoHistory(int index);
    // Where in the history we are, as a token (selection history, see ui.cpp).
    const UndoNode* historyNode() const { return undo_.current(); }

    // --- Unsaved-changes tracking ------------------------------------------------
    // Modified iff the current undo node differs from the one saved (or loaded), the
    // selection has moved since, or a source was found elsewhere since.
    void markSaved() { savedNode_ = undo_.current(); savedView_ = view_; relinked_ = false; }
    bool isModified() const {
        return undo_.current() != savedNode_ || relinked_ ||
               view_.selClipId != savedView_.selClipId ||
               view_.selStart  != savedView_.selStart ||
               view_.selEnd    != savedView_.selEnd;
    }

private:
    void commit(const std::wstring& desc) { undo_.commit(project_, desc); }
    // Make `p` -- a state from the history -- the current project, with the id
    // counters carried forward rather than restored: ids are never handed out twice
    // in a session, or anything still holding an old one would come to mean another.
    void restore(const Project& p);
    // Give every placement of `clipId` the clip's length, and push later clips along
    // any track where that made two overlap.
    void refitPlacements(int clipId);
    // `segs` in the form a clip keeps them (segs::normalize), and with a still's made
    // plain: every frame of a still is the one picture, and it has no sound, so where
    // in it a segment starts and whether it is muted mean nothing -- they are made 0
    // and unmuted, and neighbouring pieces of one still join. Deleting the middle of a
    // still's selection leaves one shorter still, not two pieces (which would lose it
    // its "Picture length…"), and muting it changes nothing.
    std::vector<Segment> canonical(std::vector<Segment> segs) const;

    Project project_;
    ViewState view_;
    UndoTree undo_;
    std::vector<Source> sources_;
    int nextSourceId_ = 1;
    const UndoNode* savedNode_ = nullptr;
    ViewState savedView_;
    bool relinked_ = false;          // a source was found elsewhere since the last save
};
