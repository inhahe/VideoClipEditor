#pragma once
#include <windows.h>
#include <functional>
#include <string>
#include <vector>
#include "encoder.h"
#include "model.h"
#include "videoexport.h"

namespace dlg {

// Simple modal text prompt (used for naming / renaming clips). Returns true on OK.
bool promptText(HWND parent, const wchar_t* title, const wchar_t* label, std::wstring& text);

// Multi-select open dialog for media files: video, audio and pictures. Returns the
// chosen paths.
std::vector<std::wstring> openMediaFiles(HWND parent);

// Audio export options: choose format / bitrate / channels, then a save-file dialog.
// Fills opts + outPath. Returns true on OK.
bool exportOptions(HWND parent, mfio::ExportOptions& opts, std::wstring& outPath,
                   const std::wstring& suggestedName);

// Type a volume in exactly: a clip's, a track's or the mix's. The box takes a
// percentage or decibels (vol::parse) and says beside it what it reads that as, in
// the other unit too; OK is disabled while it can't be read, and the line says why.
// Returns true on OK with `gain` set -- left exactly as it came in if the text was
// left as shown, so opening the box and pressing OK never rounds a volume that a
// match set to 123.4% down to the 123% it displays.
struct VolumeContext {
    std::wstring title;         // "Clip volume"
    std::wstring scopeLabel;    // what it applies to, for the "Applies to:" line
    std::wstring note;          // a line under the box: what else sets the level heard
    float gain = 1.0f;          // in/out, linear
};
bool volume(HWND parent, VolumeContext& ctx);

// Video export options: the picture's size and frame rate, the quality (a bit
// rate), whether to include sound -- then a save-file dialog for the .mp4. `opts`
// comes in with the defaults (the project's format) and goes out as chosen.
struct VideoExportContext {
    std::wstring title;            // "Export video"
    std::wstring scopeLabel;       // what is exported, for the "Applies to:" line
    std::wstring suggestedName;    // file name offered, without the extension
    std::wstring startDir;         // folder the save dialog opens in (may be empty)
    vexport::Options opts;         // in/out
    VideoFormat project;           // the project's format, offered as the first choice
    std::wstring path;             // out: the file chosen
};
bool videoExport(HWND parent, VideoExportContext& ctx);

// The project's picture: its size and frame rate (what the viewer shows the timeline
// at, the timeline's frame grid, and the export's default). Returns true on OK with
// `f` set.
bool videoFormat(HWND parent, VideoFormat& f, const std::wstring& note);

// A window that says a long job is running and how far it has got, with a Cancel
// button, kept up until `done()` says the job has stopped. `progress()` is asked a
// few times a second (0..1); Cancel (or closing it) calls `cancel()` and keeps
// waiting for the job to stop. Modal: the window behind it takes no input meanwhile.
void progress(HWND parent, const std::wstring& title, const std::wstring& text,
              const std::function<double()>& fraction, const std::function<bool()>& done,
              const std::function<void()>& cancel);

// History window: everything done to the project, oldest first, with the steps
// that are currently in effect distinguished from the ones that were undone. Some
// edits change nothing on screen (a volume, a muted stretch of sound), so after a
// few undos there is otherwise no way to tell whether one is still applied.
// Clicking a row jumps the project to that state, which is the same thing as
// pressing undo or redo the right number of times.
struct HistoryItem {
    std::wstring desc;      // "Crop 'take 2'"
    bool applied = false;   // in effect right now
    bool current = false;   // the state the project is in
    bool saved = false;     // the state the file on disk holds
    int  branches = 0;      // redo children; >1 means there are unlisted alternatives
    bool restorable = true; // false: named but its state was not stored (the project
                            // file's history budget ran out), so it is a record of
                            // what happened rather than a place to go back to
};
struct HistoryContext {
    std::vector<HistoryItem> items;
    // Called when the user picks a row. The caller moves the project to that state
    // and returns the index that is current afterwards (unchanged if it refused).
    std::function<int(int)> jump;
};
void history(HWND parent, HistoryContext& ctx);

// Project open/save file dialogs (.vcep). Each starts in `startDir` when that is a
// folder that exists, and otherwise wherever Windows would. `suggestedName` is the
// file name offered, without its extension. Return the chosen path, or empty on cancel.
std::wstring openProject(HWND parent, const std::wstring& startDir);
std::wstring saveProject(HWND parent, const std::wstring& suggestedName, const std::wstring& startDir);

// Shown by a copy of the app that has just started, has no window of its own, and is
// waiting on another copy: one still starting up, or busy, that is to open the files
// it was given. `message` says what it is waiting for. `done` is asked a few times a
// second whether the wait is over, and when it says so the window closes by itself.
// Closing it (or Escape) only puts it away: the wait goes on out of sight. OpenHere is
// also the answer when the window can't be shown, so the files aren't dropped
// unasked.
enum class WaitChoice { Done, OpenHere, DontOpen };
WaitChoice waitForOtherCopy(const std::wstring& message, const std::function<bool()>& done);

} // namespace dlg
