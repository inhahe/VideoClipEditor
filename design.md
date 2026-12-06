# Audio Clip Editor — Design

Native-Windows audio clip editor: C++20, Win32 API only (no dialog resources — all
UI is `CreateWindowW` + owner-drawn painting), Media Foundation for decode/encode,
WASAPI for playback. No external audio libraries. Built with CMake + MSVC; the exe
lands in `bin/AudioClipEditor.exe`. `README.md` is the user-facing doc — keep it in
sync with behavior changes.

## Module map

| File | Role |
|---|---|
| `audio_buffer.h` | `AudioBuffer` (interleaved float PCM, `sampleRate`/`channels`/`samples`), `AudioBufferPtr` (`shared_ptr`), `sliceBuffer` (the one range copy that crop, new clip, export and split-out all use), `PeakCache` min/max bucket envelope for waveform drawing |
| `model.h` | `Clip` (id, name, `buffer` = its own audio, `eq` = its timbre EQ curve and `eqBuffer` the audio through it, `heard()`, peaks of what is heard, gain, **timestamp**), `ClipEq`, `Track` (id, name, gain, placed clips, plus the pure lane arithmetic `gapBefore`/`ripple`/`overlaps`), `PlacedClip` (clipId + start frame), `Project` (library order = display order; `mixGain`, the mix volume; `forEachInMix`, the one walk over what the mix plays, and `mixGainOf`, a placement's volume in it — shared by Play All, Export Mixdown and the selftest) |
| `decoder.{h,cpp}` | MF Source Reader → stereo float at the project rate |
| `encoder.{h,cpp}` | WAV writer (manual RIFF; 16/24-bit PCM, 32-bit float) + MF Sink Writer (MP3/AAC/WMA); output-rate resampling |
| `engine.{h,cpp}` | WASAPI shared-mode render thread, which owns the device's COM objects in its own apartment (opens, renders, closes); `BufferSource` (single-clip preview) and `TimelineSource` (all-tracks mix), whose volumes can be changed while they play (`LiveGain`, ramped over 512 frames); linear resample project→device rate on the audio thread; `deviceFormatOf` reads the device's shared-mode format and accepts 32-bit float, or 16-, 24- (packed) or 32-bit integer, with a frame (`nBlockAlign`) of exactly channels × bits/8 — the stride its buffer is sized by — and `writeDeviceFrames` writes only that; any other device is refused when opened, naming it and why, rather than written in a width or stride its buffer doesn't have, and a buffer nothing could be written to is released as silence |
| `undo.h` | Snapshot-based undo **tree**: every edit stores a full `Project` copy; redo with branch picker; `chain()` flattens the walkable line for the History window and `gotoNode()` jumps to any point on it; `allNodes()`/`rebuild()` round-trip the whole tree through the project file, `hasSnapshot` marks steps stored by name only, and `~UndoNode` tears down iteratively so a long history can't overflow the stack |
| `document.{h,cpp}` | Owns `Project` + undo tree + `ViewState`; all mutations go through `commit(desc)`; tracks the last-saved undo node for the unsaved-changes flag (`markSaved`/`isModified`); `history()`/`gotoHistory()` expose the step list |
| `dsp.{h,cpp}` | Radix-2 complex FFT, speech-aware K-weighted loudness, three noise-reduction algorithms, voice isolation, LTAS timbre matching, manual region edits (see below) |
| `match.{h,cpp}` | Making clips alike, shared by the volume and timbre matchers: which clips a command involves (`ClipSet` — a track, all tracks, the library, or one clip to the rest), what they are matched to, and each matcher's compute-and-measure pass (`matchVolume`, `matchTimbre`); pure, so the selftest reaches it |
| `waveform.{h,cpp}` | GDI oscilloscope: per-column min/max envelope (one `PolyPolyline`) zoomed out, per-sample trace zoomed in |
| `dialogs.{h,cpp}` | Manual modal dialogs: text prompt, export options, voice-cleaner, remove-non-voice, match-timbre and match-volume options, a volume typed in (`volume`), history list, file/project pickers |
| `volume.h` | Pure: a volume as text — the readouts' `percent` and `decibels`, and `parse` for what is typed into the volume box (a percentage or dB, refused past 0% … +24 dB, and a "1,600" that could be read two ways asked about rather than guessed) |
| `layout.h` | Pure geometry split out of `ui.cpp` so it is headlessly testable: the reflowing library grid's drop targets (`insertIndex`, `caretAnchor`), toolbar row wrapping (`flowButtons` for the editor toolbar, `flowTransport` for the main transport bar, whose widths are `transportMetrics`), a library card's layout and narrowest width (`cardMetrics`, `cardRects`: one volume slider length on every card and in every track header, and the narrowest card holds it, the selection buttons, and the title row of play, stop, name and x — the window's minimum width holds the narrowest card), scrollbar sizing (`scrollBarsNeeded`, `scrollThumb`, `scrollFromThumb`), `scrollToReveal`, the point a zoom holds still (`anchorAtPixel`, `beginSliderZoom`, `sliderZoomStep`, `scrollKeeping`), the view following the playhead (`followTick`), and the volume slider's scale (`volumeToFrac` / `fracToVolume`: 0–100% linear on the left half, 100% → +24 dB on the right with dB rising as the square of the distance, so every volume a clip or track can have — including what volume matching sets — has a position, and 100–200% keeps half of that side for fine work) |
| `transport.h` | Pure play/pause decision logic, likewise split out to be testable: `decide(State, Press)` → pause / resume / restart-from-where, for both the single combined control and the editor's labelled button pair |
| `selhistory.h` | Pure undo/redo state machine for the waveform selection, kept out of the document's snapshot tree; a `base` token ties the stack to a point in the document history |
| `snap.h` | Pure directional-snapping state machine for dragging clips along a lane: pulls only when moving *away* from a target, so snapping stays convenient without making near-miss positions unreachable |
| `ui.cpp` | The whole main window: `App` struct, layout, painting, hit-testing, menus, drag/drop, full-window clip editor |
| `main.cpp` | `wWinMain`: splits the command line (`CommandLineToArgvW`) → `--selftest`, `--dialogtest N`, or `runApp(args)` |
| `launch.h` | What a command line asks to open — `.acep` files are projects, tried in order, other files are clips to add, `--` switches are skipped — and the helpers around it: whether two paths are the same file (`sameFile`), and a list of files written back out as a command line (`commandLine`) |
| `placement.h` | Pure: how the main window first appears — the placement saved when it last closed, shown the way the launcher's `nCmdShow` asks (`startupPlacement`) |
| `handoff.{h,cpp}` | Handing a command line to the copy already running, exactly once: the ticket (files and a claim-or-abandon flag in a named file mapping) and the registered message that names it |
| `resources.rc`, `resource.h`, `app.ico`, `project.ico` | The manifest and the two icons, the program's first (`IDI_APP`, `IDI_PROJECT`). The `.ico` files are built by `art/make_icon.py` from the Noto Emoji microphone in `art/` (Apache 2.0, `THIRD-PARTY-NOTICES.md`) and committed, so a build needs nothing extra |
| `assoc.{h,cpp}` | The per-user `.acep` file association under `HKEY_CURRENT_USER\Software\Classes`: register / unregister / "is it this copy?" |
| `folders.h` | The folders the project dialogs start in: `parentOf` (a drive's root keeps its backslash; nothing is above a share's root), `nearestExisting` (a remembered folder since deleted falls back to the nearest one above it) and `nearestExistingWithin` (the same, with a time limit, for a share whose server has gone), and `remembered` / `remember`, the folder of the last project opened or saved, kept in `HKCU\Software\AudioClipEditor\LastProjectFolder` |
| `selftest.cpp` | Headless `--selftest`: decode/encode round-trips, DSP checks, writes `bin/selftest.log` |

## Starting with files

`AudioClipEditor.exe "show.acep" "pickup.wav"` — what Explorer runs on a double-click,
"Open with" or a drop onto the exe — opens the project and adds the audio files to it
as clips (`App::openLaunchRequest`, via `launch::parse`). It runs from a message
posted after the window is shown, so a project that fails to load is reported over the
app rather than before it exists, and paths are made absolute as the request arrives
(`launchFiles`): the project path is kept (title, Save, where exports default to), and
a relative one would change meaning with the working directory, which a file dialog
can move before the request is opened. Opening shares `openProjectPath` with
*File ▸ Open Project*, and adding shares `addAudioPaths` with *Add Files*, which names
any file that won't decode — several can arrive at once.

**Where the project dialogs start.** `setProjectPath` — which every project opened or
saved passes through, however it came (Open Project, a double-click, the taskbar's
recent list, a hand-off from another copy, the open project's own file reached under a
new name) — remembers its folder in `HKCU\Software\AudioClipEditor\LastProjectFolder`
(`folders::remember`), so it outlives the session and is shared by every copy. Open
Project starts there (or, if that folder has gone, in the nearest one above it); Save
As starts beside the project, or there for one never saved. Whether the folder is still
there is asked with a time limit (`nearestExistingWithin`, 1.5 s, on a thread of its
own): it is asked on the way to opening the dialog, and a folder on a share whose
server has gone answers each probe only when the network gives up, seconds later. No
answer in time, and the dialog starts wherever Windows would. Both dialogs are the
Vista `IFileDialog`s, started with `SetFolder`: `GetOpenFileName`, given a folder, can
set it aside for its own memory of the last one, and given none it starts in the
current directory — the exe's, from Explorer, which is where Open Project used to open.
They are told to leave the current directory alone (`FOS_NOCHANGEDIR`), where
`GetOpenFileName` moved it.

- **One copy per user session, for files.** A copy started *with files* while another
  is running hands them over and exits (`handToRunningCopy`: every main window of the
  app, frontmost first, by `EnumWindows` on its class; it brings the one that took
  them forward, which a just-launched process is allowed to do). Double-clicking a
  project that is already open must bring it forward, not open the same file in a
  second copy where each would save over the other without a word. Started *without*
  files, a second copy opens normally.
  - **The request is a ticket** (`handoff.h`): a named file mapping holding the files
    (absolute paths, NUL-separated) and a 64-bit flag that the receiver claims and the
    sender may abandon, whichever comes first (`InterlockedCompareExchange64`); only
    the winner opens the files. A claim writes the claimant's window into the flag
    (0 is waiting, −1 abandoned), so a sender that posted the ticket to several busy
    copies knows which one to bring forward. The message — the registered `AudioClipEditor.HandOff`, whose
    `wParam` and `lParam` are the sender's process id and a serial, which together name
    the mapping — carries nothing else. It is *sent* first, so a free copy answers at
    once and one that doesn't know the message (an older build) says no at once, and
    the next window is tried. A copy that never gets it (Windows keeps an unelevated
    copy from sending to an elevated one; allowing that message in would let any
    program make the elevated copy open files) is passed over too. The receiver
    claims the ticket, copies the files out (reading the length once, and believing it
    only as far as the mapping goes), queues them and posts itself `WM_APP_LAUNCH`,
    since a sent message doesn't wake the main loop.
  - **A busy copy is waited for — once every copy has been offered the files.** When
    the send times out (`kQuietWaitMs`, 1.5 s), the message is also *posted*: Windows
    drops a sent message whose sender has stopped waiting for it, so without that the
    busy copy would never see the request (seen live: frozen, then thawed, it never
    opened the project), while a posted one waits in its queue until it is free. If
    both arrive, the second finds the ticket claimed and is refused. A copy whose
    queue won't take the post is passed over: nothing would ever arrive. Only after
    the last copy has been tried does the sender wait, on all the busy ones at once:
    a busy copy in front used to be waited on before a free one behind it was even
    offered the files (seen live: with the front copy frozen, the new copy waited
    while the copy behind sat idle; now that one opens them at once, and the frozen
    one, thawed, finds the ticket taken). Meanwhile a small window (`dlg::waitForOtherCopy`, centred on the
    monitor under the pointer and sized for *that* monitor's DPI — `GetDpiForMonitor`,
    since this copy has no window of its own to take one from, and monitors can differ
    in scale) says what it is waiting for and closes by itself once the ticket is
    claimed, offering *Open in a new window* (not on Enter: it is the choice that can
    put a project in two windows) and *Don't open*. Either abandons the ticket first,
    and if the busy copy won it in the meantime, the files are its and this copy exits.
    Closing the window, or Escape, only puts it away: the wait goes on out of sight,
    since dismissing a box that says "it will open there" isn't asking for it not to.
    A window that can't be created answers *Open in a new window*, not "don't open",
    so the files aren't dropped unasked. The message is a `SS_NOPREFIX` label: a file
    name with an `&` in it is shown as it was measured. If the busy copy closes
    or dies first, the new one looks again and, finding none, opens normally. It used
    to wait with `SendMessageW` and no limit, silently: a hung copy made every later
    double-click a process that waited forever with nothing on screen.
  - **A copy still starting counts.** Every copy holds a named mutex
    (`StartupLock`, `Local\AudioClipEditor.Startup`) from the top of `runApp` until
    its main window exists, and looks for windows only while holding it — so a copy
    started while the first is still starting up (double-clicking again because it
    is slow to appear) waits for that window rather than finding none and opening the
    same project as well. Live, two copies started back to back on one project ended
    as two windows in 2 of 3 tries before this; after, as one in each of 5. A copy that
    dies while starting abandons the mutex, which still passes it on. Waiting for it
    shows the same window after `kQuietWaitMs`. A copy without files waits only that
    long and then starts anyway: holding the mutex only helps a copy with files that
    starts next to find its window. The mutex is not held while a hand-off waits for
    an answer, nor around a message box nobody may have seen yet: the startup failure
    message is shown after releasing it, and the "Audio output unavailable" warning
    over the main window, once it exists.
- **Requests wait in a queue** (`App::launchQueue`, oldest first: this copy's own
  command line, then each one handed over, kept apart so each opens as the double-click
  it was). Each is taken off as it is opened, so a stray repeat of the message can't
  reopen anything over later work, and each **asks about unsaved changes** like any
  other open — one can arrive at any time, not only at startup. If its first project is
  the one already open, the answer is the window coming forward and a toast, not a
  reload. "The one already open" is decided by the file, not by how its path is
  spelled (`launch::sameFile` on two `FileIdentity`s: volume serial and file id, from
  `GetFileInformationByHandleEx(FileIdInfo)`, or the 64-bit index where a file system
  has no 128-bit ids, plus the last write time and the size; the path, compared as
  Windows does — `CompareStringOrdinal`, ignoring case beyond ASCII — when either
  identity is unknown). An 8.3 short name, a mapped drive and its UNC path, a
  junction, a hard link or another case all reach the open project by a different
  string, and a string comparison treated them as another project: a reload that threw
  away the clip editor, the scroll and the selection history, or a *Save changes?* box
  for the very file asked for.
  - **The time and size are part of it** because a shadow copy (*Previous Versions*)
    or a restored image keeps the volume serial and the file id: without them, an
    earlier version of the open project — usually opened precisely to get it back —
    would count as already open. Changed since, it differs in time.
  - **An id of 0 or all ones counts as unknown** (`usableFileId`): some redirectors
    (WebDAV, some cloud and FUSE mounts) report 0 for every file, which would make
    every project on the volume "the one already open".
  - **The open project's identity is read when it is opened or saved**
    (`App::setProjectPath`, `projectIdentity`), not when a request arrives: a project
    on a share that has since gone away (a laptop that left the network) would hold
    the window up for the network's timeout before anything was asked. A file changed
    on disk by something else since then reads as a different file, so the request
    asks about unsaved changes and reloads it, which is what that change calls for.
  - **Reached by another name, it takes that name** (`setProjectPath`). A project
    renamed or moved on its volume since it was opened keeps its id, time and size,
    so it is rightly "already open" — but the app would then have gone on saving to
    the name it no longer has, making that file again beside the moved one, two
    copies drifting apart (seen live: rename, double-click, save, and both names
    existed). The new name is the one the user just used, and for a hard link, an 8.3
    name or a UNC path it is the same file anyway. `fullPath` spells out 8.3 short
    names (`GetLongPathNameW`), so the title never shows `SHOW~1.ACE`.
- **Only the main message loop opens them, and only when nothing holds them up**
  (`openLaunchRequests`, called by `runApp`'s loop after every message;
  `readyForLaunch`). A hand-off can arrive while a dialog, a message box or a context
  menu is open, and the modal loop running it dispatches posted messages too; but
  whoever opened it holds clip ids and state from the project in the window — the
  target clips of *Remove non-voice*, the voice cleaner's noise profile, a matcher's
  reference — and swapping the project under it would aim its result at the new
  project's clips, whose ids also start at 1. Every such loop runs inside a call of the
  window procedure, which counts its own depth (`wndProcDepth`), so "none is open" is
  "the depth is 0". A drag holds the mouse capture and state about what is under the
  pointer, and the *Save changes?* box would take the capture from it, leaving the drag
  stuck when the user cancels; so not while the window holds the capture either. Nor
  once the window is gone. `WM_APP_LAUNCH` only wakes the loop; since the loop checks
  after every message, a request that had to wait opens as soon as the dialog closes
  or the button comes up, and `openLaunchRequests` keeps the rule itself rather than
  trusting its callers. Requests that arrive while one is being opened (its own
  message boxes) are opened after it.
- **One that arrives as the window closes is handed on** (`startCopy`): the *Save
  changes?* box on close is a modal loop too, so the request waited and was never
  opened; after the window is gone, a fresh copy is started with it
  (`launch::commandLine` quotes it so `CommandLineToArgvW` splits it back exactly)
  rather than the double-click being lost. With several, each copy is started only
  once the one before has its window, or has handed its files to another copy and
  gone (`hasMainWindow`, a minute at most), so the next hands its files on after it
  and they open in the order asked, the last one left open, as they would have here.
  Started back to back, they raced for the startup lock. Waiting until the copy was
  ready for input (`WaitForInputIdle`) wasn't enough either: a copy that has to wait
  for yet another one to finish starting is ready for input in its waiting window,
  before it holds the lock (seen live, with the lock held from outside: the first
  request was left open 3 times out of 3; now the last, 4 out of 4). Their senders have
  exited believing the files taken, so a copy that can't be started (the exe moved
  while the app ran) is reported in a message box naming the files.
- **Projects are tried in order** until one opens, so a missing first project doesn't
  leave the app empty; any after the opened one are counted in a toast, since only one
  can be open.
- **A project is told by its contents** (`launch::looksLikeProject`: the extension, or
  else the file's first four bytes, `ACEP`), so one reached by an 8.3 short name
  (`SHOW~1.ACE`) or kept as `show.acep.bak` opens as a project rather than failing as
  audio. `launch::parse` takes the test as a parameter, so the selftest checks the
  rules without files.

`main.cpp` splits the command line with `CommandLineToArgvW` and matches switches
exactly. It used to look for "--selftest" *anywhere* in the raw command line, so a
project whose path merely contained that text would have run the test suite instead.
`--dialogtest` keeps both of its forms: `--dialogtest1sel` and `--dialogtest 1 sel`.
`exepath.h` is the one place that knows where the exe is (long paths included), for
the association and for the selftest's log.

**The association is opt-in** — *File ▸ Open .acep projects with this app when
double-clicked* — because it changes how Windows behaves outside the app.
`assoc::registerProjects` writes a ProgID (`AudioClipEditor.Project`: a description and
`shell\open\command` = `"exe" "%1"`), points `.acep` at it, and lists it under
`.acep\OpenWithProgids`, all under `HKEY_CURRENT_USER`: no administrator rights, no
other user affected. Project files get the project icon, a page with the microphone, so
they don't look like the program (`DefaultIcon` = `"exe",-2`: by resource id, not by
position, so the icons' order in the exe can't change which one is shown). At
startup a copy that finds its own registration out of date — made by an earlier build,
without the icon — writes it again (`assoc::refreshRegistration`; it reads two values,
writes only when something differs, and nothing at all when this copy isn't
registered), since the item shows ticked and nothing else would. It
remembers what `.acep` opened with before (`PreviousDefault` under the ProgID — not
overwritten by registering twice), and it is all or nothing: if any write fails, what
was written is taken out again, so the menu can never show it working next to a
message saying it didn't. `unregisterProjects` removes the ProgID and hands `.acep`
back to what it opened with before (or clears it), but only if `.acep` still names our
ProgID — an app that has claimed it since keeps its claim — and removes keys only once
they are empty. Writes go through `RegSetKeyValueW`, which creates the key as needed.

**The icon** (`resources.rc`): the program's is the first icon resource, which is
what Explorer shows for the exe. The window carries copies sized for its monitor's DPI
(`setWindowIcons`: `LoadIconWithScaleDown` at `GetSystemMetricsForDpi`), set on
creation and again on `WM_DPICHANGED`, since the class icon is one size for the whole
session; `WM_SETICON` doesn't copy an icon, so the ones replaced, and the last ones on
`WM_DESTROY`, are destroyed. The waiting window of a copy handing files over has its
own taskbar button, having no owner, so it gets the same (`appicon.h` holds the one
helper). The `.ico` files
hold 16–256 px, each rendered from the vector artwork (`art/make_icon.py`): 32-bit
bitmaps below 256, PNG at 256. The project icon's microphone takes a larger share of
the page below 32 px, where the page's edges take up more of it. `resources.rc` names the `.ico`
files and the manifest as its dependencies (`OBJECT_DEPENDS`), which a dependency scan
of `#include`s wouldn't find.

**Recent projects** (`SHAddToRecentDocs`, from `App::setProjectPath` whenever the
project's path changes: opened, saved under a new name — not on every save, since each
call writes a shortcut on the UI thread). That one call feeds Explorer's recent files and the *Recent* category of
the taskbar button's jump list; the jump list shows only file types the app is a
registered handler for, which is what the association above makes it (its ProgID in
`.acep\OpenWithProgids`, its command naming this exe), so with the item unticked the
projects appear in Explorer only. A jump-list entry is launched through the
association, so it goes through the hand-off like a double-click. Windows decides what
to keep: it leaves out files in the Temp folder (seen while testing: nothing at all
for a project there, `.txt` included), skips a file already at the top of its list,
and keeps nothing when recent items are turned off. Checked live: opening a project
outside Temp put its shortcut in the Recent folder within half a second.

**The tick is what a double-click actually does** (`assoc::projectsOpenHere`, via
`AssocQueryString`), not what the app registered: Windows puts a choice made with
*Always use this app* (the hash-protected `UserChoice`, which no program can
legitimately set) ahead of any registration. When such a choice stands in the way,
ticking says so and how to change it (*Open with ▸ Choose another app ▸ Audio Clip
Editor*, *Always*) instead of claiming success; unticking while that choice points
here says the same about *Settings ▸ Default apps*. Clicking the item while it shows
unticked *because* such a choice comes first — the app is registered, but overridden —
can't usefully register again, so it says the same and offers to remove the
registration instead (*No* is the default); without that, nothing in the app could
take it back out, say before deleting the app. The tick is read when the File menu
opens (`WM_INITMENUPOPUP` for that menu only — every context menu and the system menu
send it too, and the lookup goes through the shell — and not when the menu is built,
since that message always comes first), because another copy of the app or Windows'
own settings can change it while this window is open. The exe's path is looked up
once (`App::exe`). A copy moved elsewhere shows unticked and can register itself. The
lookup asks for the `open` verb by name: a double-click runs the default verb, but
given no verb `AssocQueryString` finds no command at all (`ERROR_NO_ASSOCIATION`, even
for `.txt`), and wherever our command can be found — our ProgID, or the
`Applications\AudioClipEditor.exe` one Windows makes when the exe is picked under
*Open with* — `open` is the only verb. The selftest drives the registration against a
scratch root (`assoc::kClassesRoot` is a parameter) and deletes it after; the
`UserChoice` path can't be tested without changing the user's own settings.

**Shown the way the launcher asked** (`startupPlacement`, in `placement.h` so the
selftest reaches it). The window opens with the placement saved when it last closed —
size, position and show state — unless the launcher asks for something in particular.
*Run: Minimized* (`SW_SHOWMINIMIZED`, `SW_MINIMIZE`, `SW_SHOWMINNOACTIVE`) minimizes,
restoring to the saved state, maximized included (`WPF_RESTORETOMAXIMIZED`). *Run:
Maximized* (`SW_SHOWMAXIMIZED`) maximizes. A don't-activate request
(`SW_SHOWNOACTIVATE`, `SW_SHOWNA`) shows a saved normal window without taking the
focus, and leaves a saved maximized one maximized, since Windows can't show a window
maximized without activating it. Anything else (`SW_SHOWNORMAL`, `SW_SHOWDEFAULT`)
means "as saved". A window closed while minimized was saved that way, with
`WPF_RESTORETOMAXIMIZED` if it had been maximized; it opens as it would have been
restored — maximized in that case. (The saved state used to be read as normal
whenever it was minimized, flag or not, so a maximized window closed from the taskbar
came back normal-sized.) The saved size and position always apply.

## Core invariants

- **One internal sample rate.** Everything is resampled on load to
  `max(48000, device mix rate)`, stereo interleaved float. DSP and the timeline
  never see mixed rates; export resamples out.
- **Buffers are immutable-by-convention.** Edits produce new `AudioBuffer`s
  (`sliceBuffer`, DSP returns fresh buffers); `Document::commit` snapshots the
  whole project for undo. Never mutate a buffer that a snapshot might share.
- **No dangling pointers into containers.** Clips/tracks are found by id at use
  time (`findClip(id)`), never held as pointers across mutations.
- **An id is never handed out twice in a session.** Undo, redo and History jumps
  restore a whole `Project`, but `Document::restore` carries `nextClipId` /
  `nextTrackId` forward instead of restoring them, and `loadProject` raises them past
  every id the stored history uses. Otherwise undoing an *add clip* and adding another
  reuses the id, and anything still holding it — the remembered matching standard
  (`App::matchRefClipId`) — silently comes to mean an unrelated clip.
- **The UI thread owns all the app's state; the audio thread only the engine's device
  objects and its render loop**, which reads the project only through the engine's
  source objects (swapped under a lock).
- **The UI thread is a single-threaded COM apartment; the audio thread a
  multithreaded one, and it owns every WASAPI object.** `mfio::startup` initialises
  the UI thread as an STA (with `COINIT_DISABLE_OLE1DDE`, as the shell's documentation
  asks; a thread already in the MTA is a mistake it asserts against, and it undoes only
  an initialisation that succeeded), as Windows expects of a thread with windows: the shell calls
  it makes (`GetOpenFileName`/`GetSaveFileName`, `SHAddToRecentDocs`) assume one, and
  OLE drag and drop or the clipboard would need it. Media Foundation's Source Reader and
  Sink Writer, which decode and encode synchronously on that thread, work in either.
  `PlaybackEngine::init` therefore creates nothing: it starts the audio thread, which
  joins the MTA, creates the device enumerator (`openEnumerator`) and opens a stream on
  the default device (`openStream`: device, `IAudioClient`, render client, clock),
  reports through a promise that `init` waits on whether it runs (which also publishes
  the sample rate and format it found), renders until `shutdown`, then stops the stream
  and releases every object itself (`closeStream`, `closeEnumerator`) before leaving the
  apartment. Objects created on the STA and used from the audio thread would have
  crossed apartments unmarshalled. The UI thread used to be in the MTA too, which is how
  that worked before. The selftest checks the UI thread's apartment, and that the
  engine's output reaches Windows' mixer: it plays a 440 Hz tone at −80 dBFS, far below
  hearing, and reads this process's audio-session peak meter.
- **Playback follows the default output device** (`reopenStream`). The audio thread
  keeps the device enumerator for its whole life, with an `IMMNotificationClient`
  registered on it (`DeviceNotifier`), and opens the *stream* (`openStream`: device,
  client, format, clock) per device.
  - **What moves it.** When the device in use goes away (`AUDCLNT_E_DEVICE_INVALIDATED`,
    `AUDCLNT_E_SERVICE_NOT_RUNNING`, from `GetCurrentPadding` or `GetBuffer`) the loop
    finds out itself; it no longer skips a wait that timed out, since a device that has
    gone stops signalling. When the default output changes (headphones plugged in, a
    choice in Settings) the notifier — called on a thread of Windows', which must not
    block — raises `defaultChanged` and wakes the loop, which moves only if the default
    is another device than the one in use (`onDefaultDevice`, comparing `GetId`s):
    unplugging the device in use raises it too, by when the loop may already have moved,
    and moving again would cut a second gap into the sound. `reopenDevice()` (the
    selftest's) sets `reopenAsked`, which always reopens.
  - **Where it carries on from.** Before the old stream goes, the source is put back to
    what had been heard (`keepHeardPosition`: the heard timeline at the device's played
    position), so the audio still queued for the old device — up to a buffer's worth,
    about 50 ms measured — is played on the new one instead of skipped, and the playhead
    doesn't jump ahead by it. The played position is asked of the device fresh while it
    still answers; one that has gone stopped playing when it went, so its last reading is
    taken as it stands — extrapolating past it would overshoot the queued audio and skip
    it after all;
    it holds still while the new one opens (`closeStream` drops the clock, and
    `position()` falls back to the render position, which is now the heard one). The new
    device's clock starts from 0 (`RenderTimeline::restartDevice`), and until its first
    reading there is no clock answer at all (extrapolating from a timestamp of 0 would
    run 100 ms ahead). The rate, resampler ratio and clock frequency — which the UI
    thread reads — are published under the lock, as the new device may run at another
    rate (`sampleRate_` is atomic for that reason).
  - **No device, or one that won't open.** The stream stays closed and the loop tries
    again when it wakes, so a device connected later is used. With none at all
    (`E_NOTFOUND`) Windows' notification wakes it when one appears, so it only checks
    every 5 s besides; one that is there but won't open (another program holding it
    exclusively, say) is tried every second. `init` succeeds either way; it fails only
    when the engine can't run at all (COM, the enumerator). Meanwhile nothing renders,
    so playback waits where it is — `isPlaying()` stays true, the playhead still — and
    carries on from there once a device opens; the window drops to its slow timer
    instead of repainting 66 times a second at a playhead that doesn't move.
  - **Telling the user.** `deviceStatus()` says where the sound goes, in one snapshot:
    open and on what (the endpoint's friendly name), or no device at all, or what went
    wrong with the one there is (each open's outcome is kept: `noteOpen`); `hasDevice()`
    is the cheap part the window asks every tick. The device callback is called when the
    device changes — another one, none, or one again, by comparing endpoint ids before
    and after — not when the same one is reopened (a format change, the audio service
    restarting) nor on each retry. The window turns it into a toast (`WM_APP_DEVICE`,
    `onDeviceChanged`): "Audio output: Speakers (…)", "No audio output device —
    playback waits until one is connected", or "Audio output unavailable" with the
    reason; it remembers what it last said, so two messages handled after the second
    change don't say the same thing twice. At startup only a missing or unusable device
    is worth a word, as a toast; the error box is kept for an engine that can't run.
  - **Checked** in the selftest on the real device, mid-tone, with `reopenDevice`: a new
    stream (its device frames counted from 0); the playhead just after the move no
    further on than the time since allows (measured: 26 ms behind it, with 46 ms queued
    for the old device — without `keepHeardPosition` it stood 20 ms ahead, and the check
    fails); real time once it moves again (measured from that moment, so a device slow
    to open doesn't fail it); the tone at the mixer; and no change told, the device
    being the same (always telling fails it). `noteDefaultChanged` — what the
    notification does — with the default still the device in use moves nothing: the
    stream's frames keep counting (moving on every notice fails it). The engine names
    the device it plays to, and a device that is there but won't open fails the
    selftest with the reason rather than skipping it. An unplugged device, a real change
    of default and a device appearing after startup can't be produced here without
    changing the user's settings or hardware.
- **No device is not a crash**: after a failed `init` (or before one, or after
  `shutdown`) every engine call is a quiet no-op, since the app goes on, silently, and
  its timer asks `isPlaying()` from the start.

## DSP: noise reduction (`dsp.{h,cpp}`)

Three algorithms behind one entry point `dsp::denoise(buf, NROptions)`:

1. **SpectralSubtraction** / 2. **Wiener** — automatic: STFT (1024/hop 256),
   noise floor estimated per-bin from the quietest ~10% of frames (assumes speech
   pauses), strength presets Light/Medium/Aggressive.
3. **Profile** (`NRAlgorithm::Profile`) — **faithful reimplementation of
   Audacity's Noise Reduction effect** (verified line-by-line against
   Audacity 3.7.1 `libraries/lib-builtin-effects/NoiseReductionBase.cpp`, in its
   released configuration). Independent clean-room implementation — no GPL code
   copied.

### Profile algorithm details (parity targets)

- STFT: **window 2048, hop 512** (4 steps/window), **periodic Hann** analysis ×
  Hann synthesis (Audacity's WT_HANN_HANN), spectrum bins 0..1024.
- `computeNoiseProfile(buf)`: per-bin **mean noise power** pooled over all
  channels, complete windows only, **no padding**; `windows == 0` (input
  < 2048 frames) ⇒ invalid ("too short").
- Classification (Audacity DM_SECOND_GREATEST): a time-frequency cell is noise
  iff the **second-greatest power among the 5 windows centred on it** ≤
  `sensitivity · ln(10) · profileMean[bin]`. Out-of-range neighbours count as
  zero power.
- Gains: noise ⇒ `10^(−reductionDb/20)`, signal ⇒ 1. Then **attack/release
  smoothing**: backward pass (attack, 0.02 s) and forward pass (release, 0.10 s)
  take `max(g[k], neighbor·oneBlockFactor)` with
  `nBlocks = 1 + (int)(t·rate/hop)`, `oneBlockFactor = 10^(−dB/(20·nBlocks))`.
  (Offline two-pass over full arrays — proven equivalent to Audacity's streaming
  queue.)
- **Frequency smoothing**: geometric mean (mean of logs) of the gain curve over
  `[k−bands, k+bands]`, applied in *both* Reduce and Residue modes.
- **Residue** mode multiplies the spectrum by `(gain − 1)` — phase-flipped — so
  `reduce − residue == original` exactly (selftest asserts maxDiff < 1e-3).
- Reduction pass zero-pads **lead = trail = window − hop** and overlap-adds with
  a `Σwin²` normalizer; output clamped to [−1, 1].
- Options struct `NRProfileOptions` mirrors Audacity's dialog exactly:
  `reductionDb` 0–48 (default **6**), `sensitivity` 0.01–24 (default **6.00**),
  `freqSmoothingBands` 0–12 (default **6**), `residue` bool
  (Noise: Reduce/Residue). (These are the current 3.x factory defaults;
  pre-3.x was 12/6.00/3.)
- `denoiseWithProfile` returns nullptr when the profile is invalid or
  `profile.sampleRate != buf.sampleRate` (Audacity's rate-match rule). Since the
  whole app runs at one internal rate this only fires if a stale profile
  survives a device-rate change.
- Memory shape: pass A stores per-frame **power spectra** only; the gain array
  reuses that storage; pass B recomputes the forward FFT per frame (3 FFTs per
  frame per channel total).

### Profile workflow in the app

Audacity's "Step 1: select noise, Get Noise Profile; Step 2: select audio,
apply" maps onto this app's clip model:

- The **noise selection is the drag-selection on any clip card** (or in the
  full-window editor). Capture via the **Get noise profile** button inside the
  voice-cleaner dialog, or right-click → *Voice cleaner → Capture noise from
  selection* (`IDM_GETPROFILE`, always enabled — shows guidance when there is no
  selection) → `App::captureNoiseProfileFromSelection()`.
- **Capture from a whole clip** (no selection needed): right-click → *Voice
  cleaner → Capture noise from whole clip* (`IDM_GETPROFILE_CLIP`) →
  `App::captureNoiseProfileFromClip(clipId)`, which runs
  `dsp::computeNoiseProfile` over the entire clip buffer (desc `whole clip 'name'
  (s)`).
- **Capture from inside the full-window editor**: the editor toolbar has a
  **Capture noise** button (`EB_CAPTURE`) → `App::captureNoiseProfileFromEditor()`,
  which uses the active editor selection if present, else falls back to the whole
  clip. The button label reflects which (`Capture noise (sel)` / `(clip)`).
- All three capture paths feed the same `rememberCapture()` recents list.
- Reduction applies per the app's scope model (this clip / the selection in this
  clip / this track / all clips) — see *Applying an effect to the selection only*.
  A selection is otherwise just the *noise sample*, not the target.
- **Session persistence**: `App` holds `nrOpts` (last-used options),
  `noiseProfile`/`noiseProfileDesc` (the *active* capture, e.g. `1.20 s from
  'clip'`), and `noiseCaptures` (recent captures, most-recent first). The active
  profile survives across dialog invocations, like Audacity's session profile.
  `NROptions::noiseProfile` (the pointer) is **bound only at call time**
  (`opts.noiseProfile = &noiseProfile;`) — never persisted — to avoid dangling.

### Recent noise captures (reuse without recompute)

- A **`NoiseCapture`** = the computed `dsp::NoiseProfile` + a description. The
  profile (per-bin noise-power means) is the *only* capture-derived precomputation
  that is shared unchanged across every clip a capture cleans — everything else
  (target STFT, classification, gains) depends on the target audio. So the
  captures list caches exactly that profile; re-selecting a capture from recents
  never recomputes it.
- `App::noiseCaptures` (`std::vector<NoiseCapture>`, cap 8, MRU-ordered).
  `rememberCapture()` inserts at the front (skipping a no-op re-add of the current
  front); both `captureNoiseProfileFromSelection()` and the dialog's Get-Noise-
  Profile button (which sets `VoiceCleanerContext::captured`) feed it.
- **Apply from recents**: clip right-click → *Voice cleaner → Apply noise capture
  ▸* lists the captures (`IDM_APPLYCAP_BASE + index`). `applyCaptureToClip()`
  copies the chosen profile into the stable `noiseProfile` member (never holds a
  pointer into the vector across the MRU reorder), forces `NRAlgorithm::Profile`,
  denoises that one clip with the current `nrOpts.profile` options as a single
  undo step, then promotes the capture to the front. Rejects a sample-rate
  mismatch with a message.
- Captures are **session-scoped** (not written to the `.acep` project), matching
  Audacity's session profile behavior.

## DSP: voice isolation — "remove non-voice" (`dsp.{h,cpp}`)

Complementary to noise reduction: NR removes *steady* noise from the whole
signal, voice isolation removes *non-speech events* (bumps, shuffling, door
slams, keyboard, and the room tone between sentences) by gating on speech
detection. Entry point `dsp::isolateVoice(buf, VoiceIsolateOptions, stats*)`;
the frame-level decision is exposed separately as `dsp::detectVoiceFrames` for
tests / future waveform overlays.

- **Analysis**: mono downmix, window 2048 / hop 512 (≈43 ms / ≈11 ms at 48 kHz),
  periodic Hann. Each frame does **one zero-padded FFT (4096)**, from which both
  the band powers *and* — via the inverse FFT of the power spectrum — the linear
  autocorrelation are derived. Two FFTs per frame total; ≈37× realtime.
- **Features per frame**
  - `harmonicity` — largest **interior local maximum** of the autocorrelation over
    F0 lags (70–400 Hz), normalised by `r[0]` and **de-biased by the analysis
    window's own autocorrelation**. Requiring an interior local max is what stops
    a sub-70 Hz thump from faking a peak at the edge of the lag range.
  - `lowFrac` — energy below 150 Hz as a fraction of the total. A bump / desk
    knock / footstep is almost all sub-150 Hz; speech never is.
  - `spFrac` — energy in the 250–4000 Hz speech band as a fraction of the total.
  - `rms` — frame level against a **95th-percentile loud-frame reference**, so
    room tone and distant rustle fall below the gate.
- **Thresholds slide with `sensitivity` (0…1)**: `harmThr = 0.12 + 0.33·s`,
  `lowThr = 0.85 − 0.10·s`, `spThr = 0.06 + 0.10·s`, level factor
  `0.010 + 0.060·s`. The dialog exposes three presets (Gentle 0.25 / Balanced
  0.50 / Strict 0.75).
- **Segment shaping** (this is what makes it usable on real speech): voiced runs
  shorter than **60 ms** are dropped (transients can ring briefly and look
  pitched); surviving runs are grown by a **120 ms pre-roll** and the user's
  **hold** (default 200 ms) — the growth is what preserves unvoiced consonants
  (`s`, `f`, `t`) that flank voiced speech; then gaps shorter than **150 ms** are
  merged so words aren't chopped mid-utterance.
- **Bump override (applied last, beats the growth)**: a frame that is audible,
  **≥ 90% sub-150 Hz** and carries **≤ half the speech-band threshold** is marked
  as a definite non-voice *event* and forced out of the mask after the growth and
  gap-merging have run. Runs shorter than 40 ms are ignored so a single frame
  can't punch a hole through a word. The override only ever touches frames the
  detector already rejected, so it cannot take a bite out of detected speech.
  Without it the pre-roll / hold / gap-merge protected any thump landing within
  ~120–200 ms of a sentence — the normal place for a bumped desk or a door slam,
  and precisely what a user selects when they want one gone. Such a bump came
  back at **−0.9 dB** while an identical isolated one went to **−60 dB**, which
  made the effect look broken on selections and made a whole-clip run look as
  though it had skipped the selected region. It is an *identification* test, not
  a strength knob, so it is deliberately not tied to `sensitivity`.
- **Application**: the frame mask becomes sample segments, then the output is
  written in one pass with a moving segment index — gain 1 inside a segment,
  `10^(−reductionDb/20)` outside, with a raised-cosine ramp of `fadeMs` on each
  side (no per-sample envelope array, so a long clip costs no extra memory).
  `residue` outputs `1 − gain`, so **reduce + residue == original exactly**
  (selftest asserts maxDiff < 1e-5).
- **Length is never changed** — non-voice is attenuated in place, never cut, so
  timeline placements and selections stay valid. `VoiceIsolateStats` reports
  kept/removed seconds and the segment count for the confirmation message.
- Audio shorter than one window (2048 frames) is treated as all-voice rather than
  failing, so the call never returns nullptr for non-empty input.

### What the detector cannot do (and why the manual edits exist)

The bump override above catches *low-frequency* thumps. There is a second class of
non-speech event it deliberately does not attempt: sounds that are **harmonic,
mid-band and syllable-length** — chair creaks, swallows, a shuffle that happens to
ring. Measured on a real user recording (`bumps.wav`, three events in 0.56 s) these
score `harm` 0.49–0.98, `lowFrac` ≈ 0, `spFrac` 0.46–0.98: every one of the four
core voice tests passes, at **every** sensitivity from 0 to 1, so no setting removes
them. Two candidate discriminators were measured against the same speaker's real
takes and both were rejected:

| Candidate | Result |
| --- | --- |
| Presence of energy above 4 kHz | Refuted — this speaker's *speech* also has 0.0–0.4% above 4 kHz |
| 400–1000 Hz vs 150–400 Hz band balance | Refuted — 15–46% of real speech frames land on the "bump" side |

The conclusion is that these events are not separable from voiced speech by any
per-frame spectral feature. The proper answer is therefore not a cleverer detector
but a **manual route** — `dsp::silenceRange` / `dsp::deleteRange` below — for the
case where the user can hear the problem and the machine cannot.

### Manual region edits

Two operations on the waveform selection, both in `dsp.cpp` so the selftest can
exercise them headlessly, both committed through `Document::replaceClipBuffer` as
one undo step by `App::removeSelectedRange(clipId, keepLength)`:

- **`dsp::silenceRange(src, begin, end, fadeMs = 5)`** — zeroes `[begin, end)`
  with raised-cosine ramps **inside** the range at each edge, so audio outside the
  selection is bit-identical and the clip's length is unchanged. Ramps are capped
  at half the range so a very short selection still reaches zero. This is the one
  to use between sentences: the pause stays the length it was, so nothing
  downstream on the timeline shifts.
- **`dsp::deleteRange(src, begin, end, fadeMs = 5)`** — cuts `[begin, end)` and
  closes the gap with an **equal-power** (sin/cos) crossfade. The overlap is taken
  from the audio being *kept* on either side — never from the removed material,
  which would defeat the point — so the result is `fadeMs` shorter than a plain
  concatenation, and the crossfade shrinks to nothing when the cut touches the
  clip's start or end. Equal-power rather than linear because the two sides are
  unrelated room tone; a linear fade would dip audibly there.

Both return `nullptr` for an empty range, and `deleteRange` also refuses to delete
the entire clip (that is what *Delete clip* is for). Silencing keeps the selection
alive so the result can be auditioned with *Play selection*; deleting clears it,
because everything after the cut has moved.

Reachable from the clip context menu (`IDM_SILENCESEL` / `IDM_DELETESEL`, next to
*Crop to selection*, which is their inverse) and from the full-window editor
toolbar (`EB_SILENCE` / `EB_DELSEL`).

Adding those two buttons pushed the editor toolbar past the window width, so
`computeEditorLayout` now **wraps** it via `layout::flowButtons`: buttons flow
left-to-right and start a new row when the next would collide with the *Done*
button's reserved strip, and the resulting height is published as
`App::edToolbarH` for the painter and the content area below (floored at the
historical `S(56)` so an unwrapped toolbar is laid out exactly as before). The row
already didn't fit at the default 1500 px window above 125% DPI, where the
rightmost buttons ran off the edge and were simply unreachable — that is a
pre-existing bug this fixes. Keeping the flow in `layout.h` means the selftest can
assert the wrapping at both 100% and 150% DPI without a window.

### Voice isolation in the app

`App::viOpts` (session-persisted options) → `removeNonVoiceClip` /
`removeNonVoiceClipSelection` / `removeNonVoiceTrack` / `removeNonVoiceAllClips`
funnel into `removeNonVoiceClips(ids, scopeLabel, selectionOnly)`, mirroring the
voice cleaner's scope model: one options dialog (`dlg::voiceIsolate`), then every
target clip is processed and committed through `Document::replaceClipBuffers` as
**one undo step**. Menu ids `IDM_VOICEISO` / `IDM_VOICEISO_SEL` /
`IDM_VOICEISO_ALL` (clip menu submenu *Remove non-voice*) and `IDM_TRK_VOICEISO`
(track header menu). A summary message box reports how much was silenced across
how many voice segments — counted over the processed range only, so a
selection-scoped run cannot quote whole-clip numbers.

## DSP: timbre matching (`dsp.{h,cpp}`)

Sentences recorded in separate takes drift in tone even when nothing obvious
changed: a few centimetres of mic distance moves the low end (proximity effect),
a few degrees off-axis rolls off the top, a different position in the room
recolours the mids. All of that is one slowly-varying difference in the clip's
**long-term average spectrum** (LTAS), so one gentle static EQ curve per clip
fixes it.

**The model.** Averaging a clip's power spectrum over all of its speech cancels
the *content* — which words happened to be said — and leaves the recording
chain's colouration. The ratio between two clips' LTASs is therefore exactly the
EQ that turns one clip's tone into the other's, and applying it is the whole
algorithm. This is precisely parallel to volume matching, which matches one
number (loudness); this matches the whole curve — and the two share their scopes,
reference and reporting (see *Matching clips to each other* below).

**What it can't fix**, because these are not spectral-average differences:
reverb and early reflections (a room tail is a *time* difference — EQ cannot add
or remove one), differing background noise (that's the voice cleaner's job),
clipping, and differences in delivery. The dialog says so.

| Function | Role |
|---|---|
| `computeTimbreProfile(buf)` | measure one clip's LTAS → `TimbreProfile` (per-bin mean `ln(power)`) |
| `averageTimbre(profiles)` | per-bin mean of the log spectra = **geometric mean of power** |
| `matchTimbre(buf, target, opts, curveDbOut)` | filter a clip onto `target`; reports the applied dB curve |
| `timbreDistanceDb(a, b)` | how far apart two tone colours **measure**, in dB; `-1` if not comparable |
| `timbreBinHz(rate)` | Hz per bin, so a caller can say *where* the biggest correction landed |

Framing is 2048/512 — deliberately identical to the voice detector's, so
`detectVoiceFrames`' per-frame mask lines up frame for frame with the analysis.

### Decisions worth keeping

- **Speech frames only.** Room tone differs between takes too, and a clip with
  longer pauses would otherwise be dragged toward its own noise floor — matching
  noise floors is not what "the same timbre" means. Fallback chain when the
  detector finds under 4 voiced frames: the loudest frames (`speechLoudness`'s
  same "within ~20 dB of peak" rule), then all frames. An unusual clip is still
  matched rather than silently skipped: a slightly worse measurement of it beats
  leaving it as the one clip that still sounds different.
- **Mean of powers, then log** — not mean of logs. The log of an average is
  dominated by the loud frames, which is what a tone colour should be; a mean of
  logs weights a near-silent frame's noise floor as heavily as a vowel.
- **The correction is band-limited to roughly 90 Hz – 11 kHz** (`tmBandWeights`),
  raised-cosine ramps in *log* frequency, upper edge following Nyquist so a
  22.05 kHz or 16 kHz source isn't corrected to the edge of its own bandwidth.
  Outside that band a speech recording is mostly its own noise floor — rumble,
  HVAC, handling and desk thump below, mic/preamp hiss above — so the ratio there
  compares one clip's *noise* to another's, which is the one thing this effect
  exists not to do. (Measuring on speech frames only already refuses to match the
  silence *between* words; this refuses to match the parts of a speech frame that
  are not speech.) Unweighted, those bins run away with the whole curve: a trace
  of DC offset, or a fan in one room and not the other, is a 20 dB difference at
  30 Hz — vastly larger than any real difference in tone — and the filter would
  dutifully apply it, boosting one clip's rumble to match another's while
  changing nothing audible. It also poisoned the reported "largest correction",
  which is a maximum over the curve: a real match that moved the audible spectrum
  by 3 dB would report **23 dB**.
- **The band weight is applied to the smoothing average, not just afterwards.**
  Fading the curve out of band after smoothing is not enough, because the
  smoothing window drags the out-of-band garbage inwards first: with the 60 Hz
  floor, the window at 70 Hz spans about 10–130 Hz, so a fan at 30 Hz still sets
  the correction at 70 and 100 Hz — *inside* the band, where the fade can no
  longer remove it. `tmSmoothOctaves` therefore takes the weights and computes a
  weighted mean, so untrusted bins never enter the average and transition bins
  contribute in proportion to how much they're trusted. Measured on the selftest's
  rumble case: after-the-fact fading alone left **6.2 dB** at 70 Hz; weighting the
  average leaves **1.4 dB**.
- **Fractional-octave smoothing with an absolute `minHz` floor (60 Hz).**
  Constant-Q is the right shape (hearing resolves frequency logarithmically), but
  at 100 Hz half an octave is only a couple of FFT bins — narrow enough to
  resolve a voice's individual **F0 harmonics**. Two takes are never at the same
  pitch, so a curve that fine would try to EQ one take's harmonic comb onto
  another's: a violent, warbling correction with nothing to do with timbre. The
  floor averages the low end across several harmonics, leaving only the envelope.
  Smoothing is arithmetic in dB = geometric in power, so a +6 dB bump and a −6 dB
  dip average to 0.
- **The curve is forced to average 0 dB, weighted by the target's power.** A
  broadband offset is *loudness*, not timbre; leaving it in would make this
  quietly double as a normalizer and undo levels the user had already set. The
  weighting matters: an unweighted mean over linearly-spaced bins is dominated by
  the near-empty top half of the spectrum, where the correction is noise, and
  would bias the whole curve to cancel it.
- **De-mean, fade, then clamp — in that order.** Clamping last means the limit
  applies to the curve actually applied: not to a shape plus an offset about to
  be removed, and not to a value at 30 Hz about to be faded to nothing. The band
  weight also goes into the de-meaning weight (alongside the target's power), so
  bins the correction is about to discard get no say in the offset either.
- **Zero-phase application.** The gain is real and mirrored onto the conjugate
  bins (`k` and `kTMWin-k`) of each STFT frame, so phase is untouched and nothing
  is smeared in time. Overlap-add uses the same lead-padded, `sum(w²)`-normalised
  pattern as `denoiseChannelProfile`, which reconstructs exactly — pinned by the
  selftest that matches a clip to its own profile and asserts the samples come
  back unchanged.
- **Measured on the mono mix**, but the correction is applied identically to
  every channel: timbre is a property of the source, so the stereo image survives.
- **Scale, don't clip**, if a boosted band pushes a peak past full scale. Trading
  a subtle tone difference for audible distortion is a bad bargain.
- **The residual is a separate measurement from the correction.** How far a clip
  was *moved* and how close it *ended up* are different questions, and only the
  second one answers "did this work" — a large correction that landed is a
  success, a small one that was clamped is a failure, and the applied curve
  cannot tell them apart. `timbreDistanceDb` is that second number: the RMS of
  the dB difference between two profiles over 100 Hz – 10 kHz, de-meaned (a
  broadband offset is loudness) and weighted **1/f so every octave counts
  equally**. The weighting is the same argument as the de-meaning weight, from
  the other side: linearly-spaced bins put four fifths of their number above
  3 kHz, so an unweighted figure would be almost entirely a statement about the
  top octave. Returns `-1` for profiles that aren't comparable, which lets the
  caller feed it a whole array including invalid entries without filtering first.

## Matching clips to each other: volume and timbre (`match.{h,cpp}`)

Two commands make separately-recorded clips alike: **Match timbre** (the LTAS EQ
above) and **Match volume** (each clip's speech level, written as its volume). They
differ only in what they measure and what they write back. Everything else is one
question asked twice — which clips are involved, which of them change, what they are
matched to, and how close they ended up — and that part lives in `match.cpp`, out of
`ui.cpp`, so the two cannot come to disagree about what "this track" or "the others"
means, and so the selftest can reach it. `ui.cpp` keeps only the dialogs, the commit
and the wording of the summary box (`matchVolumeClips` / `matchTimbreClips`).

**One setting per clip.** Volume matching writes one gain per clip; timbre matching
bakes in one static EQ curve per clip — the same gain on every STFT frame from the
first sample to the last — plus one loudness scalar. Nothing adapts over the course of
a clip. That is deliberate, and a selftest pins it: a level or tone change *inside* a
take is the performance (or a different problem), and a matcher that followed the clip
along would flatten it, and would create a seam of its own wherever its estimate moved.

### Which clips: `ClipSet`

A `ClipSet` is built before any audio is looked at: the clip ids (display order,
deduplicated, only clips with audio) and two flags per clip — **`change`** (it is
matched) and **`pool`** (it counts toward "the average" and may be picked as the
standard). It has one of two shapes:

| Shape | `change` | `pool` | Built by |
|---|---|---|---|
| a **set** made alike | every clip | every clip | `trackSet` (one track), `timelineSet` (all tracks), `librarySet` (the whole project) |
| **one clip to the rest** | that clip | the others | `clipToTrack` (the rest of its track), `clipToLibrary` (every other clip) |

In the second shape the matched clip is **kept out of its own average**: counting it
would only move it part of the way. `usable()` — two clips for a set, at least one
other for one-to-the-rest — is what greys the menu entries.

`timelineSet` exists beside `librarySet` because "all tracks" is what someone thinking
in tracks means, and the library also holds things that are not takes — the source
recording a clip was cut from, an outtake, a noise sample — which would pull an
average away from the voice. A clip placed twice is one clip with one volume and one
tone colour, so it is counted once rather than given a double say in the average.
**Repeated names are disambiguated** when the set is built (`disambiguate`): a clip
whose name another clip in the set shares carries where it is — its first place on
the timeline, *take (Narration, 0:12.3)*, or else its library position, *take
(library #4)*. Done in the set rather than in each dialog, so the reference list,
the summary and the undo description all name the same clip the same way.

Where each shape is offered:

| Menu | Entries |
|---|---|
| Library card | *Match timbre (EQ) ▸* and *Match volume ▸*, each: *This clip, to match the others…* (`clipToLibrary`), *Clips on the timeline (all tracks)…*, *All clips (whole project)…* |
| Track header | *Match timbre — this track…*, *Match volume — this track…*, and the same two for *all tracks* |
| Placed clip | *Match this clip's timbre / volume to the rest of the track…* (`clipToTrack`) |

Every track-based entry opens its dialog with a **tick-list of the tracks** that have
clips, the ones the entry names ticked; changing the ticks changes the set (see the
dialogs section). "The rest of its track" is offered only from the timeline, where it has one meaning; a
library card can be on several tracks, or on none. Both submenus list the same scopes
in the same order.

Neither matcher has a selection-only variant. A volume is per clip by definition, and
a tone colour is a property of a whole take: EQ'ing half a clip differently from the
other half would create exactly the audible seam this exists to remove, which is why
`blendProcessedRange` is not used here.

### What to match to: the reference

Both dialogs show the same **Match to:** combo (`dlg::MatchReference`, built by
`refCombo` in `dialogs.cpp`): the average of the pool first, then each pool clip —
"Sound like 'take 2'" for timbre, "As loud as 'take 2'" for volume. The average is the
geometric mean in both (of power per bin, of speech level): the target that moves each
clip the least and favours none of them.

**The standard is not touched.** Its volume stays what it is — it is matched *at* its
current volume, as it is heard — and its audio is not run through the timbre filter at
all: an identity filter would cost a pass and could only add rounding to the one clip
the user said was right.

**The remembered choice is `App::matchRefClipId`, one clip id shared by both
matchers.** Shared, because choosing a standard is a statement about a take ("this one
sounds right"), so matching tone and then volume to it shouldn't mean choosing it
twice. An id, because the choice outlives the dialog and the lists differ between
commands: a list position from last time would quietly come to mean another clip, and
a name is ambiguous whenever two clips share one. `ClipSet::referenceFor(id)`
preselects it only when it is in *this* pool, and otherwise the average. Ids are unique
only within a project, so New and Open forget it.

### Volume matching

`match::matchVolume(project, set, reference)` measures each clip's speech level
(`dsp::speechLoudness`, which ignores the pauses and is K-weighted — see below) **at
its current volume**, so a clip
already at the target stays put and the standard keeps its own. Each matched clip's
new volume is `target / level`, held to **−26 … +24 dB** (`kMinMatchGain`,
`kMaxMatchGain`). The top is `kMaxClipGain`, the same constant `Document` clamps every
clip volume to, so "it was held at the limit" is true. The limits **never push a clip
outward**: one the user already set below −26 dB by hand may stay there (or come up
towards the target) but is not raised to −26 dB, which would move it away from the
target it already meets. A change of **under 0.01 dB
counts as none** — it is rounding — so re-running a match that already holds changes
nothing, and `Document::setClipGains` (one undo step for all of them) records nothing
when no volume moved.

It is non-destructive: it moves the clips' volume sliders and leaves their audio alone,
and the dialog says so outright, since that is what makes "I can still adjust it by hand
afterwards" true. (Timbre matching is non-destructive too, in its own way: its EQ is a
setting on the clip — see *The EQ is a setting on the clip*.)

**Loudness is K-weighted** (ITU-R BS.1770's pre-filter: a +4 dB shelf above
~1.5 kHz and a ~38 Hz high-pass, `dsp::kWeighting`, coefficients derived for the
actual rate and checked against the standard's 48 kHz table). Plain RMS counted a
close-miked take's proximity-effect bass, room rumble and DC offset as loudness, so
such a take read louder than it sounds and was turned down too far. Channel *powers*
are averaged rather than the channels summed first, so out-of-phase content can't
cancel out of the measurement. The gate is unchanged — 20 ms windows within ~20 dB of
the loudest — and so is everything that uses the number as a ratio, including timbre
matching's *Keep each clip's loudness*, which now keeps the level the ear hears.

Silent clips (below about −100 dB FS, or turned all the way down) are left out and
counted. When nothing can be matched, `match::Failure` says why, so the box names the
clip that is actually the problem: the one being matched (`Subject`), the chosen
standard (`Reference`), the pool — "none of the other clips has any speech", rather than
blaming the clip that does (`Pool`) — or, for a set, that only one clip could be
measured at all (`Alone`), which used to read as "these clips already match". The summary box reports **before and after**, like timbre's — for a set, the
loudest and the quietest clip, named, and how far apart they are; for one clip to the
rest, its distance from the target — and then warns about the three things that make a
correct match still sound wrong:

- **Held at a limit.** A clip needing more than −26 … +24 dB is usually different in
  some other way too; the box names it and says to check it belongs.
- **Over full scale.** Playback and export clamp at ±1 (the engine, the encoder), so
  raising a quiet but peaky clip can make it distort with nothing on screen to show it. A
  clip is heard two ways — on its own (its card, *Export clip*) at its own volume, and in
  the mix at that times its loudest unmuted track's times the mix volume — so both are checked,
  and the box says which one clips (`OverFullScale::inMix`) and how far over. Only clips
  the match turned **up** are checked: one it left alone or lowered was not made to clip
  by it, and saying "now peaks over" about it would blame the match.
- **Tracks at different volumes.** Track volume multiplies clip volume and matching
  sets only clip volumes, so clips on tracks set differently still differ in the mix by
  exactly that. Muted tracks don't count; 0.1 dB apart is the same volume.

### Timbre matching in the app

`match::matchTimbre(project, set, reference, opts)` measures every clip *before*
filtering anything, because the target may be their average, and a clip that can't be
measured must be left alone rather than filtered by a curve derived from nothing.
Spectra are only comparable bin-for-bin at one rate, so clips of another rate are left
out and counted — a clip missing from the match is exactly the one that will still sound
different. In one-to-the-rest the clip being matched sets the rate (it must not be the
one left out); in a set it is the rate **most** clips share, so one odd clip at the head
of a track can't exclude all the others. A set with fewer than two measurable clips is
refused (`Failure::Alone`) rather than "matching" one clip to its own spectrum, and a
silent clip has no profile (`computeTimbreProfile` returns invalid below −100 dB FS): its
flat noise-floor spectrum averaged into a target would flatten the target's shape. The results are
committed through `Document::applyMatch` as **one undo step**.

### The EQ is a setting on the clip

A match does not rewrite a clip's audio. It gives the clip one EQ curve
(`Clip::eq`, per-bin dB over the timbre analysis's bins, `dsp::timbreBins()`), and the
clip is played through it. So:

- **Matching again replaces the EQ** instead of stacking a second one on the first:
  the curve is designed from the clip's own audio (`Clip::buffer`), not from what it
  sounds like through its current EQ, so re-running a match lands on the same curve.
  (Designing from the heard audio would find almost nothing left to correct and add a
  second, near-flat EQ on top — a selftest tells the two apart.) *Keep each clip's
  loudness* keeps the level it is **heard** at, passed in as `designTimbreEq`'s
  `keepLoudness`.
- **It can come off exactly** — *Remove the EQ* (card: this clip / all clips; track
  header: this track) — because the audio underneath was never touched.
- **Whether a clip has one is visible**: an **EQ** tag on its card and on its blocks in
  the timeline (`paintEqTag`). An EQ changes nothing else on screen, so this is the
  one place that says whether a match, or the undo of one, is in effect.

**The model.** `Clip::buffer` is the clip's own audio: what edits work on (crop,
clean, silence, delete, new clip from a range, split-out) and what the project file
stores. `Clip::eqBuffer` is `buffer` through `eq`, derived; `Clip::heard()` is
`eqBuffer` when there is an EQ, else `buffer`, and is what everything that plays,
draws, measures or exports uses — previews, the timeline mix (and its re-arm hash),
`renderMix`, `exportAudio`, waveforms, and both matchers' measurements. Peaks are of
`heard()`, so the waveform shows what plays.

**Rendering** (`Document::renderClip`) runs wherever a clip's audio or curve changes:
`replaceClipBuffer(s)` keep the EQ and re-render it onto the edited audio;
`addClipFromRange` and `replaceClipWithNew` carry the EQ over, like the volume; and
`applyMatch` takes a match's pre-rendered result rather than filtering twice — but
only when `ClipEq::source` *is* the clip's audio (a `shared_ptr`, so the identity
can't be reused by another buffer in the meantime); a render of other audio, even of
the same length, is refused and the clip is rendered from its own. `dsp::designTimbreEq`
folds the two broadband scalars a match applies (keep loudness, keep peaks under full
scale) into the curve as one dB offset, so the stored curve applied with
`dsp::applyEq` reproduces the match's result exactly (selftest: within 6e-8). With
*Keep each clip's loudness* off, the loudness to keep isn't measured at all.

**Memory.** A clip with an EQ holds its audio twice — its own and the render — which
is the price of playing, drawing and exporting it without filtering on the fly. The
filter itself (`tmFilterChannel`) works in place on the interleaved output: the
overlap-add normaliser depends only on the position within a hop (every sample lies
under the same four windows, by the lead padding at the start and the trailing frames
at the end), so it is a hop-long table rather than two clip-length arrays, and the
only working memory beyond the result is one frame. That matters for the clips it
runs over — whole takes, sometimes an hour-long source recording.

**Undo and history.** Snapshots share curves and rendered audio through `shared_ptr`,
so a step costs a pointer per clip. A state read back from a project file has its
curves but not their renders — rendering every state of a long history at load would
cost far more than rendering the few that are visited — so `Document::restore`
completes them. First it takes the render the state being *left* holds for the same
(audio, curve) pair — a clip unchanged between the two states, which is most of them
in most steps, shares its render instead of being filtered again, so the first undo
after reopening a project costs nothing for clips the step didn't touch. Only clips
that really differ are rendered, and the result is written back into that history
node, making a second visit free. Until then `heard()` would fall back to the un-EQ'd
audio, which is why nothing reads a history snapshot's audio except through `restore`.

**In the project file** the curves are a tagged section (`ACEQ`, version 1) after
everything else: a deduplicated curve pool, a reference per live clip, and per written
history node one per snapshot clip. It is placed last because a reader stops at the
end of what it knows: an older build opens the project and plays it *without* the EQs
rather than failing — the body holds each clip's own audio, complete on its own. It is
written only when some clip, now or in the stored history, has an EQ, so other
projects stay byte-for-byte what earlier versions wrote. It is validated whole before
use: a damaged one costs the EQs, never the project or the history, and a curve of
another analysis size is dropped rather than misapplied. The reader finds it from a
**12-byte footer** — the section's offset and its tag, the file's last bytes — rather
than by reading on from the history trailer: a history that can't be parsed leaves
the position unknown, and that must cost only the history's EQs, not the live
clips'. (Offsets are 64-bit; project files of float audio pass 2 GB.)

There are two such sections now — this one and the mix volume's (`ACMX`, see *Volume:
clip, track and mix*) — and the reader walks their footers back from the end of the
file: the last 12 bytes are the last section's footer, and the 12 bytes before a
section's start are the footer of the one in front of it, if any. A footer whose
offset doesn't hold the same tag, or whose tag isn't four capital letters, ends the
walk; each known tag is taken once, and a whole section with a tag this build doesn't
know (a later build's) is stepped over, so the sections behind it are still found.
`ACMX` is written *before* `ACEQ`, so the EQ footer stays in the last 12 bytes, where
builds from before the walk look for it.

Projects matched before this (0.36.x and earlier) have their EQ baked into the
audio; that audio is simply each clip's own audio now, so it stays as it was.

### Timbre and volume in one step

The timbre dialog's *Also match their volume, in the same step* (`App::tmAlsoVolume`,
session-scoped) runs both matchers on the same set and reference and commits them
with one `Document::applyMatch` — one undo takes back both. The volume half has to
measure the clips **through their new EQs**, since that is what will be heard, but
nothing may be committed until both halves are known; `match::matchVolumeWithEq`
measures on a copy of the project with the timbre match's EQs (and their renders)
put on. Copying a `Project` is cheap — clips share their audio. With *Keep each
clip's loudness* on, the EQ barely moves levels and the order hardly matters; with it
off, volumes measured before the EQ would be off by whatever the EQ did, which the
selftest pins (measured without the EQs, one clip is still left to change). If the
volume half can't be made (no speech to measure), the tone match is still applied
and the summary says why the volumes weren't.

The summary box reports the largest correction applied — **at what frequency and to
which clip**, since "8 dB at 250 Hz" is a mic distance and "8 dB at 40 Hz" is a fan,
and since across two dozen takes the figure is set by a single outlier that the user
can go and look at — and says so explicitly when the clamp bit, so a partial match
doesn't read as a broken one. When the clamp that bit is the effect's own 24 dB ceiling
rather than a lower value the user chose, the message says *that* instead of sending
them back to a field that cannot go any higher.

**Numeric fields snap to their range on `EN_KILLFOCUS`** (`vcSnapEdit`), and the range
is written into the label — *"Maximum change (0–24 dB)"*. This came from a real
report: a user set the limit to 50, then to 100, and got "24 dB, which is the limit you
set" both times. `vcReadDouble` clamps silently, so the typed value vanished with
nothing on screen ever mentioning a ceiling, and raising the number could not possibly
help. Snapping the box makes the cap discoverable by using the dialog, and makes every
"the limit you set" message true. The ceiling itself stays at 24 dB on purpose: beyond
that a static EQ is no longer matching a tone colour, it is lifting one clip's noise
floor into audibility.

**The summary reports the residual, not just the correction.** After filtering, every
result is profiled a second time. For a set, the two clips furthest apart by
`timbreDistanceDb` are named before and after — *"'take3' and 'take5' were 7.2 dB
apart; afterwards the furthest apart are 'take1' and 'take4', 0.9 dB."* The worst pair
rather than an average, because an average hides one stubborn clip among five that
agree and that clip is exactly the one the ear picks out; both ends are **named** so the
number can be checked by ear against the clips it describes. For one clip to the rest it
is that clip's distance from the target, before and after.

This exists because "I matched the timbre and they still sound different" has two
completely different causes and the user cannot tell which they have. A residual still
above 2 dB means the EQ was held back (the box says: raise the clamp, or lower
Smoothing to let the curve follow finer detail). A residual near 0 means the clips now
*measure* alike, so whatever is still audible is not a spectral-average difference at
all — reverb, compression on some clips but not others, or background noise — and the
box says that instead, because re-running the same match with the same settings is
otherwise the obvious next thing to try and it cannot possibly help. The cost is one
extra profiling pass over the audio, which is worth it: without the number,
distinguishing the two cases is guesswork.

## Volume: clip, track and mix

Three volumes, all linear gains held to 0 … `kMaxClipGain` (+24 dB), all
non-destructive settings rather than rewritten audio:

| Volume | Where it is | Applies to |
|---|---|---|
| **Clip** (`Clip::gain`) | the slider and % at the bottom of its card — one length on every card (`layout::cardMetrics`), the track headers' length, though a card is as wide as its clip is long | the clip wherever it plays: its card, *Export clip*, and every placement of it — a placement has no volume of its own |
| **Track** (`Track::gain`) | the slider in its header, under a "Volume 100%" line | its placements, in the mix |
| **Mix** (`Project::mixGain`) | **Mix volume** on the toolbar, by Play All | the whole mix — Play All and *Export Mixdown* — on top of the other two |

In the mix a placement is heard at clip × track × mix (`Project::mixGainOf`, which
playback's segments and `Document::renderMix`'s file both take, over the same walk,
`Project::forEachInMix`).
The mix volume deliberately does **not** reach a clip heard on its own: the card's
play button and *Export clip* play the clip at its own volume, which is what keeps
"the card plays what Export clip writes" true; a mix volume there would be a second,
hidden clip volume.

**Setting one.** Three ways, each reaching the same Document setter
(`setClipGain`, `setTrackGain`, `setMixGain`), which clamps, and records one undo step
named for the History window ("Set the volume of 'take 2' to 150%") — or none, and
returns false, when the volume is already that. That last rule is what lets a click
on a slider that doesn't move it, or OK on a volume typed in unchanged, leave nothing
in the history.

- **Drag the slider.** The drag moves the volume live (so it is heard and seen as it
  goes); `App::finishVolumeDrag` then puts the starting volume back and sets the final
  one through the setter, so a drag is one step. Esc puts it back; Ctrl+Z mid-drag
  does the same, since the drag is the edit to take back and isn't a step yet; so
  does losing the mouse capture to a dialog (`onCaptureLost`, which ends any gesture
  whose button release can no longer arrive), and a right-click mid-gesture is
  ignored rather than opening a menu that would take the capture. The track's
  Volume line and the mix caption overlap a slider's enlarged grab area, and a card's
  readout begins just where it ends; all are hit-tested before the slider, so the
  first click of the double-click that opens the box never moves it. A
  project replaced mid-drag (another copy handing one over) drops the drag *without*
  putting anything back: the clip, track or mix it would write to is the new
  project's. A save mid-drag (Ctrl+S) writes the volume the drag started from
  (`App::saveDocument`): the drag isn't an edit yet — not in the history the file
  also holds, and Esc can still take it back — and it carries on afterwards.
- **Type it in** (`dlg::volume`): right-click a card → *Set volume (now 150%)…*, a
  placed clip → *Set this clip's volume…*, a track header → *Set track volume…* or
  *Mix volume — all tracks…*, or *Track ▸ Mix volume…* — or double-click the % readout
  beside a slider (the track's "Volume" line, the toolbar's %). `vol::parse` reads a
  percentage or decibels — a bare number is a percentage, as the readouts are; a
  signed one is dB, since only a change has a sign — and refuses rather than clamps
  past the limits. The box says beside it what it reads the text as, in both units,
  and OK stays disabled while it can't be read, with the reason where the how-to
  line was. Text left as shown leaves the volume exactly as it was, so opening the
  box on a matched 123.4% and pressing OK doesn't round it to the 123% displayed.
  Each box says what else sets the level heard, since in the mix three volumes
  multiply and only one is being set.
- **Volume matching** sets clip volumes (see *Matching clips to each other*); its
  "peaks over full scale in the mix" check includes the track's and the mix volume.

**Heard while playing.** A volume changed by any of these reaches the playing (or
paused) source within a tick, without re-arming it — see *Timeline playback*.

**Saved** as a tagged section of its own (`ACMX`, version 1: the live mix volume,
then one per history node written, 100% for a node stored by name only), found the
way the EQ section is (see *The EQ is a setting on the clip*). Written only when some
state has a mix volume other than 100%, so such projects stay byte-for-byte what
earlier builds wrote; an earlier build opens a project that has one at 100%. A
section whose length disagrees with its own count is ignored whole: misread, a volume
could be anything, and 0 would silence the project.

**Export Mixdown** warns when the mix goes past full scale, by how much, and what mix
volume would fit (see *Getting audio back out*).

## Applying an effect to the selection only

Both the voice cleaner and remove-non-voice can be limited to the current
waveform selection instead of the whole clip. The two matchers cannot — see
*Matching clips to each other* above.

**The range is chosen in the right-click menu, not in the dialog.** Each effect's
submenu lists its scopes directly:

```
Voice cleaner (reduce noise)  ▸  This clip (selection)…
                                 This clip…
                                 All clips (whole project)…
                                 ─────
                                 Capture noise from selection
                                 …
Remove non-voice (…)          ▸  This clip (selection)…
                                 This clip…
                                 All clips (whole project)…
```

This puts the *what* in front of the user before they commit to opening a dialog,
so "only the selection" is discoverable without having to open one and hope. The
`(selection)` item is **greyed, not hidden**, when nothing is selected on that
clip — same reason. The dialogs then only choose the *how*.

The pieces:

- **`App::selectionCovers(clipId)`** (`ui.cpp`) — gates the `(selection)` items:
  there must be a selection, it must belong to *that* clip, and it must be
  non-empty. A selection left on some *other* clip can never narrow an operation.
- **`App::selectionScopeLabel(clipId)`** (`ui.cpp`) — builds
  `the selection in 'take 2' (0:12.30 – 0:18.00, 5.70 s)`.
- **`VoiceCleanerContext::scopeLabel` / `VoiceIsolateContext::scopeLabel`** — the
  caller-built string both dialogs restate on their **"Applies to:"** line, so the
  menu choice is visible where the settings are chosen.
- **`ScopeLine`** (`dialogs.cpp`) — lays that line out. It is normally the longest
  text in either dialog, so it may widen the frame (up to `ui.S(460)`), then wrap
  onto a second line; anything longer is cut, so what matters most goes first. (No
  `SS_ENDELLIPSIS`: on a static control it forces a single line, whatever else is
  set, so the second line was never used.) `widen()` must be called before anything
  else is measured against `contentW`.
- **`voiceCleanClips(ids, scopeLabel, selectionOnly)` /
  `removeNonVoiceClips(ids, scopeLabel, selectionOnly)`** — `selectionOnly` is
  re-validated inside (single target + `selectionCovers`) rather than trusted.
- **`dsp::blendProcessedRange(original, processed, begin, end, blendMs)`** — does
  the actual restriction. Returns a copy of `original` with `[begin, end)` taken
  from `processed`, raised-cosine crossfaded over ~5 ms at each edge (capped at a
  third of the range) so the join can't click.

Track-header and all-clips scopes are inherently multi-clip, so they have no
selection variant.

**The effect always runs over the whole clip and only the result is narrowed** —
never "slice the selection out, process the slice, paste it back". This is the
important design point: the auto NR algorithms estimate their noise floor from
the quietest frames of whatever they're given, and voice detection needs the
surrounding context, so a short slice analysed in isolation would produce a
different and usually much worse result. Processing whole and keeping part means
the audio inside the selection is exactly what a whole-clip run would have put
there. The cost is that a two-second selection still pays for a whole-clip pass,
which at ≈50× realtime is not worth optimising.

`dsp::isolateVoice` takes optional `statsBegin`/`statsEnd` so its
`VoiceIsolateStats` cover only the kept range — otherwise the confirmation
message would quote whole-clip numbers for a selection-sized edit. The undo
label and the summary message both say "the selection" / "(within the
selection)" when the run was narrowed.

## Transport bar layout (`App::layoutTransport`, `layout::flowTransport`)

The bar is four groups: transport actions from the left (**+ Add Files**,
**+ Add Track**, **▶ Play All**, **■ Stop**), then the **Mix volume** (caption,
slider, readout — by Play All because it is the volume of what Play All plays) and
the position/length readout, and the history group pinned to the right (**Scale**
slider, **Undo**, **Redo**, **≡ History**). Their positions used to be computed independently from
the two edges, which works only as long as they happen not to meet. Adding the
History button broke that: at the old default 1500 px window on a 150% DPI
display the client is 1478 px while the content wants ≈1653, and the readout —
drawn with `DT_LEFT` and no ellipsis — was silently cut off mid-digit
(`0:00.00 / 0:2`). Nothing else on the bar has that failure mode, because
everything else is a button whose label fits its own box.

`layout::flowTransport` assigns each group a **row** greedily: the left group is
always first on row 0; the mix volume and then the readout each stay on the current
row if they fit after what is there and drop to a new row at the left margin if they
don't; the right group is right-aligned on whatever row it lands on, dropping again
if that would collide. The widths are `layout::transportMetrics(scale)`, read by
both `layoutTransport` and the selftest: the test used to keep its own copy of the
numbers, which drifted (History grew 26 px; the test went on checking the old width,
and so went on claiming one row at 150% after the bar had become two).
`layoutTransport` turns those rows into rects and publishes the total height as
`App::transportH`, which `computeLayout()` reads **before** sizing anything else
— the tracks pane and library start under whatever height the bar came to. The
readout stretches to fill its row (up to the *Scale* caption when it shares one),
so a longer arrangement has somewhere to put its digits.

This is the same principle as the editor toolbar's `flowButtons`: a control that
runs off the edge is unreachable, and a number that runs off the edge is
misinformation, so the bar grows downwards instead. It costs pixels; clipping
costs meaning. Keeping the row assignment in `layout.h` lets the selftest sweep
every plausible client width at 100/125/150/200% DPI and assert that the readout
and the mix volume are never clipped, the history group never starts off the left
edge, and a row per group is the worst case.

The **default window is 1700×950** (`WinMain`). At 100% DPI the toolbar is one row
there; at 150% the four groups need about 2050 px, so the history group takes a
second row and everything else keeps the first. (Window size and position are
persisted in `HKCU\Software\AudioClipEditor\WindowPlacement`, so the default only
applies on a first run.)

## Timeline: scrolling a long arrangement

An arrangement longer than the window used to be reachable only by rolling the
mouse wheel over the lanes. That worked, but nothing on screen said so, there was
no indication of how much arrangement lay off-screen or where in it you were, and
during playback the playhead simply left the window and never came back.

Three things address that, all keyed off `tlScrollX` (which already existed):

(Scrolled vertically, a track can sit partly under the ruler, where it isn't drawn:
the lanes are clipped to start below it. Clicks there go to the ruler, not to the
hidden header's ✕, name, volume or lane — `onLDown` and `onRDown` hit-test tracks
only below the ruler.)

- **A horizontal scrollbar** along the bottom of the tracks pane. It spans the
  *lane* area only, starting at `trackHeaderW`, so it sits under exactly the
  content it scrolls rather than under the fixed header column. Clicking the
  gutter beside the thumb jumps there *and* begins a drag, so click and drag are
  one gesture (matching the vertical bar).
- **Keyboard**: `←`/`→` step, `Ctrl`+`←`/`→` and `PgUp`/`PgDn` page,
  `Home`/`End` jump to the start/end. `End` matters most — it is the only quick
  way to find where an arrangement actually stops.
- **Playhead follow** during timeline playback (`followPlayheadIfPlaying`).

**Follow pages rather than recentres.** Scrolling continuously at playback speed
makes the waveforms crawl sideways and is markedly harder to read than an
occasional jump, so the view only moves when the playhead reaches a margin near an
edge, and then jumps by most of a screen.

**Manual scrolling wins — while the playhead is elsewhere.** Any hand scroll —
wheel, scrollbar, or key — and a `Ctrl`+wheel zoom clear `followPlayhead`, because
moving the view during playback means you have deliberately gone to look somewhere
other than where the audio is; without this the next timer tick would haul the view
straight back and manual scrolling would appear broken while playing. It is re-armed
by starting or resuming playback and by clicking to move the playhead (statements
about where you want to be watching), and by the playhead itself being back inside the
view, clear of the paging margins (`layout::followTick`): scrolled a little with the
playhead still in sight, or scrolled ahead for it to play into, you are watching it
again. Until 2026-11 nothing but play or a click re-armed it, so a nudge of the
scrollbar let the playhead walk off the right-hand edge for the rest of the playback.
The cost is that a short look back with the playhead still in sight lasts until the
playhead reaches the margin and the view pages; a longer one is a scroll that takes
the playhead out of view. Following is skipped outright while the view or the
playhead is in the hand (`Mode::TlHScroll`, `ZoomDrag`, `TimelineSeek`): a page would
pull the view from under the pointer — on the ruler, each later move would then seek a
screen further on, running away — and resumes on the tick after the release.

**Zooming holds a point still.** The time scale (`pxPerSec`, the **Scale** slider and
`Ctrl`+wheel) stretches the content about its start, so a scroll position kept in
pixels shows a different stretch of time afterwards: zooming in slid the playhead off
the right-hand edge, and zooming out while scrolled slid it off the left. `zoomAbout`
instead takes a `layout::ZoomAnchor` — a content frame and the viewport x it stays
under — and `layout::scrollKeeping` puts it back there at the new scale, truncating as
`frameToX` does so the playhead lands on its exact pixel. A slider drag decides its
anchor when it begins (`layout::beginSliderZoom`, kept in `sliderZoom`): the playhead
if it is on screen then, read afresh each step (`sliderZoomStep`) so a playing one is
held where it is now — its frame is exact, so that doesn't drift — and otherwise the
middle of the view, captured once: read afresh, each step's rounding to a whole pixel
would carry into the next, and a drag is dozens of steps. `Ctrl`+wheel holds the point
under the pointer, read afresh each notch. An anchor on a pixel takes its centre
(`layout::anchorAtPixel`), so the rounding goes either way rather than always toward
the start — rolling the wheel in and out returns the view exactly, and a step that
leaves the scale as it was (the slider dragged past its end, the wheel at a limit)
leaves the scroll as it was. The scroll is still clamped afterwards, so with the view
at the very start a zoom out moves the playhead left: the arrangement's start can't
come away from the lanes' left edge.

### Two bars, one pane

`layout::scrollBarsNeeded` resolves bar visibility over **two passes**, because
each bar steals space from the other: a horizontal bar shortens the pane and can
be exactly what pushes the tracks over into needing a vertical one, and a vertical
bar narrows the lanes and can force a horizontal one. A single pass silently
clips a strip of content in those cases. Both bars then share
`layout::scrollThumb` / `scrollFromThumb`, which is also what guarantees the thumb
reaches both ends exactly and never shrinks below a grabbable minimum — the case
that matters precisely when the arrangement is longest.

Lane content is clipped to `laneClipBottom()` so it stops above the horizontal
bar instead of running under it, and both bars are painted *after* the lane clip
is released (drawing them inside it would clip the horizontal one away). Hit
testing checks both bars before the lanes, since the lane rects extend underneath
them.

`paintTimeline` uses a **second, nested clip region** for everything that lives in
lane coordinates — placed clips, both kinds of drag ghost, the playhead — set to
start at `trackHeaderW` rather than at the pane's left edge. Scrolling right puts
the start of an already-started clip at a negative lane x, and without the inner
clip that block paints straight across the fixed track-header column, swallowing
the track's name and volume slider. The headers and lane backgrounds are drawn
first, under the outer (whole-pane) clip, and the inner one is released before the
scrollbars.

### Revealing a clip that was added off-screen

`revealPlacement(trackId, startFrame, endFrame)` scrolls the tracks pane in both
axes so a just-placed clip is on screen. The clip context menu's *Add to…*
(below) appends at
the end of the track, which on any arrangement longer than the window is past the
right-hand edge — and on a project with more tracks than fit, the target lane can
be past the bottom edge too. Without this the command looks like it did nothing,
which reads as "adding to the timeline is broken" rather than "the clip is over
there"; a toast naming the track and the time it landed at says the same thing in
words. A clip already fully visible does not move the view at all, since a jump
you did not need is its own kind of confusing, and a clip wider than the lane
lines up its *start* (no scroll position shows all of it). Like any deliberate
view move it clears `followPlayhead`. Dropping a card by hand deliberately does
*not* call it: the drop lands under the cursor, which is on screen by
construction.

### Naming the destination — `IDM_ADDTL_BASE`

The item used to be an unconditional **Add to timeline ▸** submenu, which was
wrong twice over: "timeline" is not a place a clip can go (a *track* is), and
with a single track it made you open a submenu to choose from one entry. The menu
is now built from the track list — one track gives a flat `Add to “Track 1”`,
several give an `Add to track ▸` submenu of names — so the command always says
where the clip is about to land. Command ids stay `IDM_ADDTL_BASE + trackIndex`
either way, so the handler is unchanged.

That handler is also where the dangling-reference rule bites: `tracks` refers
into `doc.project().tracks` and the `Clip` lives in the library vector, both of
which `placeClip` can reallocate, so the track id, track name, clip name and clip
length are copied out *before* the edit and only the copies are used for
`revealPlacement` and the toast.

There is one more coupling, in `computeLayout()`: the tracks pane is sized *to
just fit* its tracks, so introducing a horizontal bar would push the bottom lane
under it and — correctly, per the two-pass rule — summon a vertical bar as well.
Two bars where one would do reads as a bug. So `computeLayout()` adds `sbT()` to
the pane's needed height when the arrangement is wider than the lane area, and
the pane then fits its tracks *plus* its bar. It tests against the full lane
width (i.e. assuming no vertical bar), which is the right assumption for a pane
that fits its tracks; when the pane is instead clamped short to keep the library
visible, `tlBars()` resolves the pair as usual.

## Timeline: moving a placed clip (drag feedback)

`Mode::ClipMove` (started in `onLDown` when `placedAt(p)` hits) drags a placed
clip. During the drag `paintTimeline` draws a **live ghost** of the clip (name +
waveform) at the snapped target position under the cursor — coloured
`clipBlkSel` when the drop is legal, `stop` (red) when it would overlap — while
the clip's home slot is left as a faint outline. The actual `Document::moveClip`
happens on `onLUp`. The ghost mirrors the existing `Mode::CardDrag`
(library-card → track) drop preview and shares the snap result and
`Track::overlaps(start, len, ignore)` check with the commit, so what you see is
where it lands.

### Directional ("sticky") snapping — `snapping::Sticky` (`snap.h`)

Snapping used to be symmetric and stateless: `snapFrame` took the raw position
and returned the nearest interesting frame within ~10 px. Convenient, but it made
a band around every snap point **unreachable** — you could not leave a 3-frame gap
after a neighbour, because getting that close was exactly what triggered the jump
flush against it. The gap you wanted and the snap you wanted were indistinguishable
to the drag, and the snap always won.

So the pull is now applied in one direction only:

- Moving **toward** a target does nothing at all — the clip tracks the mouse, so
  any position, however close to a neighbour, is reachable.
- **Reaching or crossing** a target engages it: the clip parks exactly on it. This
  is how you land flush, and it needs no aim — anywhere past the point will do.
- Moving **away** from an engaged target holds the clip there, resisting, until
  the mouse is more than `tol` away; then it lets go and jumps to the mouse.

Snapping therefore still costs nothing to use (overshoot slightly and you are
flush — the common case), while every position stays reachable by approaching from
the far side. The deliberate cost is that pulling free jumps by `tol`; that pop is
the feedback that you have left the snap, and it introduces no drift because the
clip is back under the mouse afterwards.

**This makes snapping path-dependent, which has one structural consequence:** the
result can no longer be re-derived from the cursor position, because it depends on
how the cursor got there. `Sticky::update` must be called *exactly once per pointer
update*, so it lives in `onMouseMove` alone (`updateDragSnap`) and stores its
answer in `dragSnapStart`; `paintTimeline` and the `onLUp` drop both *read* that
rather than recomputing. Painting used to call `snapFrame` itself — doing that now
would step the state machine on every `WM_PAINT`, including repaints no user action
caused. `update` is idempotent for a repeated position so the final `updateDragSnap`
in `onLUp` (which guarantees the drop matches the ghost) is inert in the normal case.

`snapTargets` supplies the candidates — flush after each neighbour, flush before
each neighbour, and frame 0 — excluding the dragged clip itself via `ignoreIndex`,
and dropping "flush before" candidates that land below 0 since those are not
reachable positions. `dragSnap.begin()` seeds the state at the drag's start with
the clip's **current** position, which is what makes an already-flush clip resist
the first nudge.

`updateDragSnap` takes the drag's `Mode` as an argument instead of reading the
member. `onLUp` clears `mode` *before* landing the drop (a message box during the
drop pumps messages, and a repaint then would draw a ghost for a drag that is
over), so reading the member made the final, drop-deciding update behave as if it
were not a clip move — the clip could snap to the edges of its own old position,
and a ripple lost its lane.

## Timeline: changing the space between clips (ripple)

Moving a clip normally changes **two** gaps: the one in front of it opens or
closes, and the one behind it does the opposite. That is wrong whenever the
arrangement downstream has timing worth keeping — a row of takes, say, where you
only want to widen the pause before take 3 and leave the rest as recorded.

A **ripple** is the fix, and it is deliberately a tiny idea: *rigidly translate
the suffix of a track's clip list starting at index `i`*. Distances inside the
suffix are preserved by construction, so exactly one gap changes — the one in
front of clip `i`. The only free parameter is the delta.

`Track::ripple(index, delta)` (`model.h`) is the whole operation, and
`Track::gapBefore(index)` is how a gap is named (distance from the previous
clip's end, or from frame 0 for the first clip). The delta is clamped to
`-gapBefore(index)`: sliding left stops flush against the clip in front, since
there is nowhere further to go without overlapping. Sliding right is unbounded —
the timeline has no end. Because this translates a whole suffix and the clamp
keeps it behind the prefix, **it cannot reorder or overlap anything**, so unlike
`moveClip` it needs no collision test and no `sortClips()`. `ripple` returns the
delta actually applied; `Document::rippleClips` commits an undo step only when
that is non-zero, so a drag that lands back where it started leaves no history.

Four ways in, all funnelling into `rippleClips`:

| Gesture | Delta |
|---|---|
| **Shift+drag** a placed clip | wherever the drag ends up, minus where the clip started |
| Drag a placed clip with **Timeline ▸ Ripple drag** ticked | same, no modifier needed |
| Right-click → **Space before this clip…** | requested gap (typed in seconds) minus the current one |
| Right-click → **Close the space before this clip** | `-gapBefore(index)` (the clamp does the work) |

A ripple drag reuses the whole `Mode::ClipMove` machinery, with three differences,
all following from what a ripple *is*:

- **It stays on its lane.** A ripple is defined by one track's ordering ("this
  clip and the ones behind it"), so `updateDragSnap` skips `trackAtPoint` and the
  drop never calls `moveClip`. Dragging to another lane while rippling would mean
  "move this clip elsewhere *and* close the gap here" — a different, compound
  operation.
- **The clips it carries are not snap targets.** `snapTargets` takes an
  `ignoreAfter` flag that drops every index past the grabbed one; a clip that is
  moving with you is not a fixed point to land on.
- **It cannot be refused.** An ordinary move that collides is rejected with a red
  ghost; a ripple is a continuous adjustment of one gap that bottoms out at zero,
  so `dragMinStart()` clamps the ghost flush against the clip in front instead,
  matching `Track::ripple`'s own clamp.

**Where the Shift comes from, and when it is read.** `rippleDrag` is set from the
mouse message's own `MK_SHIFT` bit (`GET_KEYSTATE_WPARAM(wp)`), never from
`GetKeyState`. `GetKeyState` reports only the key state *this thread has already
dequeued*, so a Shift that went down while the window did not have focus — the
common case, since you reach for the modifier on the way to clicking — reads as
up, and the gesture silently degrades into an ordinary move that the next clip
blocks with a red ghost. The message's flag is captured by the OS when the click
happened and is always right.

`shiftHeld(msgFlag)` ORs that flag with `GetAsyncKeyState(VK_SHIFT)`, which reads
the physical key *now* irrespective of focus or queue state. The two sources fail
in opposite directions — the message flag is exact for the instant of that click
or move but blind to a Shift pressed between messages; the async state is blind to
a Shift that was down at click time but released before the read — so either one
alone can miss the gesture and the pair does not.

**Shift latches.** Shift at any moment of the drag — the click, any pointer move,
or Shift's own `WM_KEYDOWN` (which matters when the modifier arrives after the
drag started and the pointer then stops moving) — calls `latchRippleShift()`, and
nothing turns it off again until the drag ends. Releasing Shift does *not* revert
the drag. That asymmetry is deliberate: a ripple is chosen on purpose and always
succeeds, while the plain move it would fall back to can be refused by the next
clip on the lane, so a momentary "Shift looks up" — a screenshot hotkey, a focus
change, a swallowed key event, or simply letting go early — would silently turn a
working gesture into a blocked one, which is the one failure the user cannot see
coming. Esc still cancels the whole drag. Latching mid-drag pulls the ghost back
to the home lane, the visible consequence of a ripple being lane-locked.

**Discoverability is the hard part of this feature, not the arithmetic.** The
ripple was reported as broken twice, and both reports turned out to be the same
thing: a modifier is invisible. Nothing on screen said the gesture existed, so
the drag did what a drag does, hit the next clip, and went red — behaviour that
looks exactly like a bug when you don't know the other mode is there. The
arithmetic had been right the whole time. Four answers, all of which put the
gesture somewhere it can be *seen*, and the last two of which put it at the
moment of failure:

- **`Timeline ▸ Ripple drag`** — `rippleMode`, a standing, session-scoped
  preference, with `rippleDrag == rippleMode != rippleShift`, so Shift *inverts*
  the mode rather than forcing ripple on and stays an escape hatch in both
  directions. A menu item is a feature you can find by looking; it is also what
  you want when a whole session is spacing work, and it gives the gesture a route
  that does not depend on the keyboard at all.
- **The same toggle in a placed clip's right-click menu**, next to *Space before
  this clip…* and *Close the space before this clip* — because that is the menu
  someone spacing out an arrangement actually opens, and those two neighbours are
  what brought them there. The menu-bar **Arrange** popup has nothing else in it,
  so it is a menu with no reason to be opened; a feature reachable only from there
  is a feature nobody finds. (It was called *Timeline* until a user opened it
  looking for the edit history — "the timeline of what I've done to this
  project" — which is the History window; see below.) Both routes go through
  `App::toggleRippleMode`, which
  owns the menu-bar tick and a toast naming the direction the toggle just went (a
  menu you dismissed to read its own tick is a poor way to learn what you did).
- **The plain-move badge names the other gesture**: `move • +0.42 s • Shift:
  carry the later clips too`, dropped once Shift has been used in that drag,
  since by then it is known. A hint costs nothing at the one instant the reader
  is certainly looking at the clip and thinking about where it goes — which is
  worth more than any amount of it being written in the Controls dialog.
- **The blocked drag says why, and says the way out.** When the grabbed clip's
  target overlaps, the ghost goes red and the badge stops reporting a distance
  nothing will move by: `won't fit — the next clip is in the way • Shift: carry it
  and the rest along`. And the **drop itself is no longer silent** —
  `Document::moveClip` returns false when it refuses, a return `onLUp` used to
  discard, leaving the clip springing back with no explanation, which is precisely
  what a broken drag looks like. It now raises the undo/redo toast instead. Both
  messages are conditioned on the obstruction being on the clip's **own** lane:
  a ripple is lane-locked, so it is no answer to "that other track is already
  full", and offering it there would be a false lead.

**The ghost says which gesture it is.** A ripple and a move look alike until they
land, so the grabbed clip's ghost carries a one-line badge: `move • +0.42 s`, or
`ripple • gap 1.35 s • carrying 4 clips`. Besides being the readout you want while
setting a gap by eye, it is the only direct evidence that the modifier was
received — the previous bug was invisible except as a colour nobody could explain.

The ghost shows **every** carried clip, not just the grabbed one, since the point
of the gesture is that the tail moves too — `dragCarries(trackId, index)` decides
membership for both the ghosts and the faint home-slot outlines, so the two can't
disagree. `drawClipBlock` draws a clip block for both the real lane and the
ghosts, so a ghost cannot come to look like something the drop won't produce.

## Library ordering (reorder + sort)

The clip library's display order **is** `Project::library`'s vector order
(`layoutCards` walks it in order), so reordering means reordering the vector.

- **Drag-reorder**: dragging a card by its title bar starts `Mode::CardDrag` (the
  same gesture as drag-to-track). Dropping inside `rcLibrary` (rather than on a
  track) calls `Document::moveClipInLibrary(clipId, libInsertIndex(p))`.
  `moveClipInLibrary` erases then re-inserts, adjusting the target for the removal,
  and is a no-op (no undo step) when the drop wouldn't change position.
  `paintLibrary` draws a live accent **insertion caret** at the drop point and
  outlines the dragged card in accent; the cursor shows `IDC_SIZEALL` over a drag
  handle / during a card drag.

  The drop geometry itself lives in **`layout.h`** as pure functions of the
  laid-out card rectangles, so it is regression-tested headlessly rather than only
  by eye:

  - `layout::insertIndex(cards, p)` — the reading-order index (a card precedes the
    cursor if it's on an earlier row, or on the same row with its centre left of
    the cursor; below every row appends).
  - `layout::caretAnchor(cards, p, idx)` — which card the caret hangs off and on
    which side. **A row boundary is one index but two places**: the empty tail of
    one row and the head of the next both mean "insert at *i*". The caret used to
    be drawn unconditionally at `cards[idx].left`, so aiming at the end of a row
    made it jump down to the head of the next one and end-of-row drops looked
    impossible. `caretAnchor` returns `{card, trailing}` and picks the *place* the
    cursor is actually in, so the caret stays under the pointer.

  Note the reflow consequence, which is inherent and not a bug: a clip dropped at
  the tail of a full row lands at that index and therefore *renders* at the head of
  the next row. The order is exactly what the caret promised.
- **Sort**: right-clicking the empty library area (`onRDown` → `libraryContextMenu`)
  offers *Sort by name (A–Z)* and *Sort by time (oldest first)* →
  `Document::sortLibrary(byName)`. Name sort is case-insensitive (`_wcsicmp`) with
  an id tiebreak; time sort uses `Clip::timestamp`. Both `stable_sort` and only
  commit an undo step if the order actually changed.
- **`Clip::timestamp`** (FILETIME ticks) is set in `Document::addClip` from the
  source file's last-write time, or the current time for derived clips (crop /
  save-selection, no source path). It is persisted in the `.acep` file (**format
  v2**); loading a v1 project falls back to the source file's current mtime so
  time-sort still works.

## Getting audio back out (export)

Edits are **non-destructive to the source file**. `Document::replaceClipBuffer(s)`
only swaps the in-memory buffer, rebuilds peaks and re-syncs placement lengths;
`Clip::sourcePath` is never opened for writing (it is read only for the
sort-by-time mtime). The edited audio therefore lives solely in the `.acep`,
which embeds raw float samples — so the only ways out are:

- **`App::exportMix()`** — *File → Export Mixdown*: `Document::renderMix()` of all
  tracks at the mix volume, defaults to the project rate and stereo. `renderMix`
  does not clamp, so the peak the encoder is handed (`encodedPeak`, shared with the
  clip export below) can be measured; past full scale the user is told how far, and
  what mix volume would fit — rounded down to a whole percent so the number named
  really does — since the mix volume is the one control that brings everything back
  under at once, whatever took it over.
- **`App::exportClipAudio(clipId, selectionOnly)`** — clip menu *Export clip to
  file…* / *Export selection to file…* (`IDM_EXPORTCLIP` / `IDM_EXPORTSEL`, the
  latter greyed via the same `sel` flag as the other selection entries). Writes
  `Document::exportAudio(clipId, begin, end)` — the range **at the clip's volume**,
  because the volume is part of the edit (it is what the card plays, and what volume
  matching sets) and a file without it would hand back the clip as it was before
  the match. The buffer is shared, not copied, when there is nothing to change.
  The encoder clamps every format to full scale, 32-bit float included, so a peak
  over it is clipped in the file, and the user is told. The peak is measured on what
  the encoder is handed (a mono export averages the channels, which can bring a
  one-sided peak back under), and the clip's volume is named as the cause only when
  the clip would have fitted at 100%: audio that is over full scale on its own, such
  as an MP3 decode's overshoot, isn't blamed on a volume nobody changed. Defaults
  to the **clip's own** rate and channel count, so a plain export neither resamples
  nor upmixes a mono take.

Both go through `dlg::exportOptions` → `mfio::encodeFile`. The suggested file name
passes through **`mfio::safeFileName`** because a clip name is free text but is
dropped straight into `GetSaveFileNameW`'s buffer: path-illegal characters become
`_`, and leading/trailing spaces and trailing dots are stripped (Windows discards
those silently, so the file would land under a different name than the dialog
showed). A name that sanitises away to nothing falls back to `clip`.

Neither export touches the project: exporting is not a save, and does not clear
the unsaved-changes flag.

### Split selection out to a file (the one-click variant)

`App::splitSelectionOutToFile(clipId)` (`IDM_SPLITOUTSEL`) is *new clip from
selection* + *export* + *delete clip* run back to back. It exists because that
sequence is a single intention — **keep this part of the take, throw the take
away** — that otherwise costs three menu trips and four dialogs (name prompt,
export options, Save As, delete confirmation) whose answers are the same every
time. So the command asks nothing and decides them all:

- **Name:** `<clip> (selection)`, the same convention *Export selection…* already
  suggests.
- **Format:** WAV 24-bit at the clip's own rate and channel count — the same
  "don't resample, don't upmix" defaults `exportClipAudio` uses.
- **Directory** (`App::defaultExportDir`): the folder the clip's `sourcePath` is
  in, else the project's folder, else `CSIDL_MYMUSIC`. Each is a place this
  material already lives; the process's working directory is not (it's wherever
  the `.exe` was launched from).
- **Collisions** (`mfio::uniqueFilePath`): steps to `name (2)`, `name (3)`… With
  no Save As dialog there is no overwrite prompt, so nothing already on disk may
  be written over — the new name gets out of the way instead. After 999 tries it
  falls back to a `GetTickCount` suffix.

Ordering is load-bearing: **the file is written before the project changes**, so a
failed encode leaves the clip exactly where it was and there is nothing half-done
to undo. The project half is `Document::replaceClipWithNew`, which is one undo
step rather than an add followed by a remove — the intermediate state (new clip
present, old clip still there) is one the user never asked for, and stopping there
on undo would be wrong. The new clip takes the old one's **library slot** (so it
appears where the eye already is) and its **gain**, and carries the path just
written as its `sourcePath`, which makes it a normal file-backed clip: a later
*Export clip* defaults to the same folder, and sort-by-time uses the file's own
mtime. The file is the selection **as it sounds, at the clip's own level**: its
timbre EQ applied (as it always was, when matching rewrote the audio), its volume
not — the volume stays a setting of the new clip in the project, which keeps its
own audio with the EQ as a setting on top, so it can still be re-matched or have the
EQ taken off. The file is a copy written alongside, not something the clip is read
back from. *New clip from selection* (`Document::addClipFromRange`) carries the
source clip's volume for the same reason split-out does: a sentence cut from a take
must sound as it did in the take, including a volume set by hand or by a match.

Placements of the replaced clip are removed with it — their audio no longer
exists in the project. That is the one consequence the user might not have
intended, so it is the one thing the command asks about (a Yes/No naming the
count), and only when there are any. Afterwards `afterHistory()` runs, which stops
playback (buffers changed), re-clamps the selection and drops the selection-undo
stack, and a toast reports the written path through `PathCompactPathExW` so the
file name — the part that says whether the collision counter kicked in — survives
the ellipsis.

## Project view state (selection + playhead persistence)

The waveform selection (`selClipId`/`selStart`/`selEnd`) and the playhead are
*UI* state and live in `App`, but they're saved with the project so reopening
puts you back where you left off. `Document` holds a `ViewState` struct
alongside — deliberately **not inside** — `Project`:

- Being outside `Project` keeps it out of the undo snapshots, so dragging a
  selection neither creates an undo step nor gets rewritten by undo/redo.
- It **does** feed `isModified()`. `markSaved()` snapshots the selection along
  with the undo node, and `isModified()` compares `selClipId/selStart/selEnd`
  against it — a selection is deliberate work, so losing one to an unprompted
  exit would be worse than an extra save prompt. The **playhead is excluded from
  the comparison** (though still saved): `onTimer` reassigns it from
  `engine.position()` during timeline playback, so counting it would mark the
  project dirty just for pressing Play.
- `App::storeViewState()` copies the live selection/playhead into `doc.view()`;
  `App::restoreViewState()` reads it back after a load. Because the dirty flag
  now depends on the selection, the UI must never call `doc.isModified()`
  directly — `App::projectModified()` is the single choke point that stores the
  view state first, and the title bar, the timer's `*` refresh and
  `confirmDiscardChanges()` all go through it.
- `.acep` **format v3** appends the block (`selClipId`, `selStart`, `selEnd`,
  `playheadFrame`) **after the tracks**, so the older sections parse identically;
  v1/v2 files simply load with a default (empty) view state. **v4** appends the
  edit history after *that*, on the same principle — see "Persisting the history"
  below. Each version has only ever added a trailer, so every reader understands
  every older file and older readers understand as much of a newer file as they
  have sections for.

### Surviving edits: `clampSelection`

A selection is positioned by hand, so it is only ever **narrowed**, never thrown
away as a blanket precaution. `clampSelection(project, clipId, start, end)`
(`document.{h,cpp}`) is the single rule: clamp the bounds to the clip's current
length, and drop the selection (`clipId = -1`, bounds zeroed) only when nothing
of it survives — the clip is gone, or the range no longer overlaps any audio.

Both places that can invalidate a selection go through it, so the two cannot
drift apart:

- `Document::loadProject` validates on the way in — a selection whose clip is
  gone, or whose bounds fall outside the clip (e.g. it was cropped in another
  session), is dropped rather than restored as a bogus highlight.
- `App::validateSelection()`, called from `App::afterHistory()` — the common tail
  of undo, redo, removing a clip, removing a track and removing a clip's
  *placement* from a track. This used to clear the selection outright, which is
  the bug where removing a clip from the timeline silently wiped the selection on
  the corresponding **library** clip: that edit doesn't touch the clip's audio at
  all, so there was nothing to invalidate.

Validating (rather than restoring from `ViewState`) is the right move after
undo/redo precisely because `ViewState` sits outside the undo tree — there is no
older selection to roll back to, only the live one to check.

## Timeline playback — the arrangement snapshot and its fingerprint

The engine is never handed the live project: the WASAPI render thread would then
be reading model data the UI thread is editing. `playAll` instead builds a
**snapshot** — a `std::vector<TimelineSegment>` of `{buffer, timelineStart,
length, gain}` plus the total length — and `TimelineSource` mixes from that.
Gaps need no representation at all: `render` zero-fills the output block before
mixing the segments that overlap it, so silence between clips is what you get by
construction.

The cost of a snapshot is that it goes stale the instant the arrangement changes,
and a stale snapshot is *inaudibly* wrong — it plays a perfectly plausible
arrangement that simply isn't the one on screen. `App` therefore records
**`armedFingerprint`**: an FNV-1a hash of exactly the inputs the snapshot's
*arrangement* is built from (per track: id, mute; per placed clip: clip id, start,
length, the clip's buffer pointer and frame count; then the total length). It is
derived rather than maintained, so no mutation site has to remember to invalidate
anything — which matters, since the arrangement can change from clip drags,
ripples, mutes, deletions, destructive edits, undo, redo and history jumps.

**Volumes are not in it.** Each segment's gain (clip × track × mix,
`Project::mixGainOf`, which `renderMix` applies too) is a `LiveGain` the UI can set
while the source plays: `syncPlaybackGains` walks the placements in the same order
the segments were built (`Project::forEachInMix`, the one walk both use) and hands
each its volume — from every timer tick while playing, from each step of a slider
drag, and before a resume. A source that isn't sounding (paused) takes it at once
rather than ramping (`LiveGain::set(g, now)`): resumed, a ramp would start from the
volume it was paused at, which the user has since changed. Re-arming for a volume would restart from the
*heard* position on every step of a drag, repeating the audio already queued each
time. A `LiveGain` ramps a change over `kRampFrames` (512) frames, since a step is a
click and a dragged slider is a run of steps. The ramp is counted in frames, not
render calls: when the device's rate differs from the project's (any 44.1 kHz
device, the project rate being floored at 48 kHz) the engine resamples and asks the
source for one frame per call, and a ramp spread across each call would be a step
again. A segment not sounding in a call takes the new volume at once (nothing is
playing that a step could click). The gains are only handed over while the fingerprint still
matches — after an arrangement change segment *i* may no longer be the walk's *i*,
and the re-arm builds them fresh anyway. The preview's `BufferSource` gets its
clip's volume the same way (`armedPreview`, for the clip it was armed for).

Two places consult it:

- **`playAll`** pauses a running arrangement unconditionally (Space must always
  mean pause), but only *resumes* a paused one while the fingerprint still
  matches. Otherwise it falls through and re-arms from the playhead. Without
  this, the sequence "play, Space to stop, drag a clip, click a new play
  position, Space" resumed the pre-drag snapshot, so the drag sounded as though
  it had never happened — the clip's move and the silence it opened were both
  missing. (`engine.resume()` reuses the stored source verbatim, and
  `engine.seek()` merely repositions that same stale source, so the playhead
  landed in the right place inside the wrong arrangement.)
- **`syncTimelineSource`**, called from `onTimer` while playing, re-arms at
  `engine.position()` when the fingerprint moves, so an edit made *during*
  playback is heard immediately rather than at the next Space. Re-arming at the
  heard (not rendered) position keeps the discontinuity to the device buffer.

Where Play All starts (a fresh arm, or a resume) is `transport::timelineStart`: the
playhead, unless it is at or past the end — playback ran out there, or it was clicked
past the last clip — where it starts from the beginning, as a clip's play button does
at the end of its clip; a paused arrangement is resumed only when that is the playhead
itself. (`syncTimelineSource`'s re-arm, mid-playback, starts at the engine's position.)
When playback runs out, `onPlayEnd` parks the playhead at the very end
(`timelineRestAtEnd`): the last timer tick saw it a little short of there — the heard
position never quite reaches it — and left there, the next Play All would replay the
last few milliseconds. `onPlayEnd` ignores an end message for a source the engine has
since been set going again (a ruler click's seek, a re-arm). The toolbar's **■ Stop**
is `stopToStart`: `stopAll()`, and — unless what it stopped was a library clip's
preview, which leaves the timeline as it was — the playhead back to 0, in view.
`stopAll()` by itself leaves the playhead where it is, because every edit that swaps
audio out from under playback calls it, and none of those should send it to the start.

The playhead is **always drawn**, playing or not. It used to be hidden while a library
clip's preview owned the transport — and `previewClipId` outlives the preview itself,
paused or played out — so after auditioning any clip the timeline showed no playhead
until the next Play All, and clicking the ruler moved one nobody could see. Clicking
the ruler or an empty stretch of lane hands the transport to the timeline, as Play
All does: unless the timeline is playing, a clip preview (playing, paused or played
out) is stopped and let go (`stopAll`), so the readout shows the playhead and Space
plays the timeline from the click rather than carrying on with the clip.

`armTimeline(atFrame)` is the one place that builds and hands over a snapshot and
is the only writer of `armedFingerprint`; `stopAll()` clears it back to 0. The
selftest builds snapshots the same way `playAll` does and pins both directions:
after a ripple the gap renders as exact silence with the clips either side still
sounding, and a snapshot captured *before* the ripple renders audio right through
where the gap should be — the failure mode itself, held in place so the reason
for the fingerprint can't be optimised away.

## Clip preview playback (cursor, play/pause, seeking)

Clip auditioning is driven from `App` by a small block of preview state, with
`previewCursor` as the **single authoritative play position** (in clip frames):
it is what the yellow cursor is drawn at, and what play/resume starts from.

- `previewClipId` — the clip the armed source belongs to (`-1` = none).
- `previewBegin` / `previewEnd` — the frame range the armed `BufferSource`
  covers: the whole clip, or `[selStart, selEnd)` for a selection audition.
  `previewIsSel` records which of the two it is.
- `previewSeekPending` — the cursor was moved while stopped/paused, so the next
  play must re-arm the source instead of resuming the engine in place.

Four functions own all of it:

- **`startPreview(clipId, startFrame, useSel)`** arms a `BufferSource` over the
  chosen range and starts it at `startFrame - previewBegin` (the source's
  `seek`/`position` are begin-relative). A start frame outside the range snaps to
  the range start, which is what makes "play again after it finished" restart.
- **`togglePreview(clipId, useSel, ownRangeOnly)`** is the play/pause button for
  both the library card (`togglePlayClip` → `useSel = true`, so the button
  auditions the selection when there is one) and the clip editor (`EB_PLAY` →
  whole clip, `EB_PLAYSEL` → selection). It is a thin translation layer: the
  decision is `transport::decide` (see below), and this just applies the result
  to the engine.
- **`seekClip(clipId, frame)`** moves the cursor. While playing it re-arms
  immediately (staying inside the selection audition only while the target is
  still within it); while stopped or paused it just records `previewCursor` and
  sets `previewSeekPending`, so clicking the waveform decides where the next
  play/resume picks up. Whatever else the engine holds — the timeline, or another
  clip's preview — is stopped first: left going, it went on driving this clip's
  cursor (`onTimer` reads the engine's position as the preview's) with audio that
  wasn't this clip, while the playhead froze and nothing reached it any more.

- **`stopClip(clipId)`** is the card's ■ button (and *Stop* in its menu): it stops
  the engine and puts the cursor back where the next play starts (`clipHome`: the
  selection's head if the clip has one, else 0), with `previewSeekPending` so that play
  arms afresh from there. The clip stays the active one — its cursor shows, and Space
  and its play button start it from there — unlike the toolbar's Stop (`stopToStart`),
  which leaves no clip active. Lit (`canStopClip`) while the clip is playing, paused or
  finished, or its cursor is anywhere else; dimmed otherwise.

`onTimer` tracks the cursor as `previewBegin + engine.position()` and `onPlayEnd`
parks it at `previewEnd` — neither reads the live selection, so editing the
selection mid-playback can't drag the cursor around. `stopAll()` clears the whole
block. The selftest covers the `BufferSource` sub-range arithmetic these rely on
(begin-relative seek/position and stopping at the range end).

### Which control does what — `transport::decide` (`transport.h`)

A clip can be auditioned over two ranges (whole clip / selection) and there are
two *kinds* of control, which is what makes the rule subtle enough to be worth
isolating. `transport.h` is pure logic — no Win32, no engine — so the whole truth
table is regression-tested headlessly. `decide(State, Press)` returns a `Plan`:
`Act::Pause | Resume | Restart`, plus `From::Cursor | SelStart | ClipStart` for
where a restart begins.

- **`ownRangeOnly = false` — a single combined control** (the library card's
  play/pause button, the Space key). It stands for *whatever* is playing, so it
  pauses any running preview of the clip. Without this its pause button would
  restart a selection audition instead of pausing it.
- **`ownRangeOnly = true` — one of a labelled pair** (the editor's **Play** and
  **Play selection**). Each speaks for one range: it pauses only what *it*
  started, and pressing it while the *other* range is playing switches playback
  to itself. The editor's two buttons therefore each show `❚❚ Pause` / `❚❚ Pause
  selection` only while their own range runs.

  This is the fix for a reported bug: both buttons used to share the combined
  rule, so pressing **Play selection** flipped the neighbouring **Play** button to
  Pause — a button the user had not pressed appeared to react. The paint code
  matches: `playingSel`/`playingAll` are derived from `previewIsSel`, and the
  accent colour now marks *a transport that can be started*, so **Play selection**
  is accented whenever a selection exists rather than being permanently grey while
  **Play** was permanently green.

- **Resume happens in place only when the armed source still matches** what was
  asked for (same clip, same range) and no seek is pending — otherwise it re-arms.
  A moved selection edge counts as a different range and re-arms at the new head.

`EB_PLAYSEL`'s width in `computeEditorLayout` is sized for its **widest**
alternate (`Pause selection`), because resizing a button the instant playback
starts would re-flow the whole toolbar under the cursor. Since labels and widths
are declared in different places and `button()` draws with `DT_CENTER` and no
ellipsis (a too-long label is silently clipped at both ends), the selftest
measures every toolbar label — including every alternate a button swaps to — with
the real Segoe UI font at 100% and 150% and asserts each fits with ≥6 px spare.

## Playhead accuracy and smoothness

The play cursor has to answer "which sample am I hearing *right now*", and three
separate things stood between the naive implementation and that answer. All three
had to be fixed for the cursor to look continuous; each on its own left it jumpy.

**1. Heard position, not render position (`engine.{h,cpp}`).**
`IPlaybackSource::position()` is where the *mixer* has read to, which leads what
is audible by the whole WASAPI buffer depth (30 ms here) and advances in
chunk-sized lumps rather than continuously. `RenderTimeline` closes that gap: the
audio thread records, for each chunk it renders, how many device frames had been
written and which source frame that chunk began at, and the UI thread converts
"device frames the hardware has actually played" back into a source frame,
interpolating **within** a chunk so the answer moves continuously. Device frames
played come from `IAudioClock::GetPosition(&pos, &qpcPos)` — a stream position
plus a QPC timestamp in 100 ns units — extrapolated to "now" with
`QueryPerformanceCounter`. The clock is sampled **on the audio thread** and the
result published for the UI thread, so the UI never touches the COM object.
`position()` finally returns `max(0, min(heard.sourceAt(devPlayed), rendered))`,
clamped so it can never run past what has been produced. Measured effect: the
per-timer-tick advance rate went from swinging 0.634x–1.314x of real time to
0.9991x–1.0008x.

**2. The timer really fires at ~31 ms when you ask for 16 (`ui.cpp`).**
`setTimerRate(playing)` switches `SetTimer(hwnd, 1, …)` between a fast rate while
something plays and 33 ms when idle, since the playhead is the only thing in the
window that animates. The fast rate is **15 ms, not 16**: `WM_TIMER` fires on the
system clock tick (~15.6 ms by default) and a requested period is rounded **up**
to a whole number of ticks, so 16 ms waits two ticks. (Measured: with 16 the
playhead stepped every 33–35 ms — no better than idle.) 15 ms is also safe if
something else on the machine has raised the timer resolution: it caps the
repaint rate at ~66 Hz rather than running away.

**3. A repaint cost 29 ms, so the UI ran at 34 fps flat out (`waveform.cpp`).**
This was the dominant cause and it hid the other two. The envelope path used to be
a single `Polygon` tracing the max edge left-to-right and the min edge back again;
GDI has to scan-convert that ~3000-vertex, wildly self-overlapping outline,
intersecting every edge with every scanline. Profiling attributed **11.5 ms** to
the main `wf::draw` and **11.0 ms** to the selection-coloured overlay draw — the
editor issues both every paint. It is now one **`PolyPolyline` of per-column
two-point vertical segments**, which draws the identical picture: ~1.0 ms for the
main draw, 5.4 ms median for the whole paint, and the repaint interval settles at
the intended 15.6 ms median (64 Hz). Because each column is stroked independently
it also cannot produce the tangles the polygon did where the two edges crossed.
Two details matter: `Polyline` does not draw its final point, so a silent column
is forced to `yBot = yTop + 1` rather than vanishing; and the columns come from
the raw samples when `framesPerPx < pc.bucketFrames` (else the cache would look
blocky) and from `PeakCache::rangeMinMax` otherwise.

`paint()` was already double-buffered (`CreateCompatibleDC` + `CreateCompatibleBitmap`
+ `BitBlt`, with `WM_ERASEBKGND` returning 1), so no tearing work was needed.

**The audio driver's clock is not linear for the first ~130 ms.** After
`IAudioClient::Start()`, `IAudioClock` reports exactly one **~12 ms (510–530
frame) downward step**, 60–130 ms in, and thereafter tracks QPC to within 0.1%
for the rest of the stream. It is a property of the *device clock reading
itself* — verified with `PlaybackEngine::posDiag()`, which exposes `devPlayed`
alongside the mapped `heard`/`rendered` values and both clamp flags: at the step,
`devPlayed` dips by the full amount while neither clamp is engaged and the
render lead stays healthy. So the engine has nothing to correct; it is faithfully
reporting what the hardware says, and the step is a one-off that never
accumulates.

This mattered because the selftest's stall check used to skip a fixed **tick
count** (`i < 4`) to clear startup, which made it fail about **one run in six**
at 0.60–0.65×. The transient happens at a fixed time after `Start()`, but a tick
count anchors to whenever the sampling loop began, so the step fell inside the
skip on most runs and just outside it on the rest. The check now skips by
**elapsed time since the stream started** (350 ms), which is the quantity the
transient is actually tied to. Two measurements pinned the cause down and are
worth keeping in mind for anything similar: raising the process priority made the
failure *more* frequent (5/8 rather than 1/8), which rules out CPU starvation
since starvation would go the other way; and the per-tick `dt` stays a uniform
~31 ms straight through the dip, so there is no scheduling gap. `posDiag()` is
retained, and the check dumps the full per-tick series (dt, Δpos, rate,
`devPlayed`, `heard`, `rendered`, clamp flags) whenever it fails — the playhead
maps three independent clocks onto each other, and the reported frame number
alone cannot say which one misbehaved.

**Playhead in the fine-tune strips.** `paintFineStrip` draws the cursor whenever
it falls inside that strip's window:
`if (previewClipId == editClipId && previewCursor >= ws && previewCursor < we)`.
The strips are where accuracy is most visible — at their zoom (a few hundred ms
across half the window) a 33 ms step is over a hundred pixels, which reads as a
stutter however accurate the position underneath it is. End-to-end measurement
after all three fixes: the cursor advances 36–37 px per 16.7 ms sample, i.e.
15.3–15.7 ms of audio per screen refresh, uniformly (it was 66–70 px lumps at
irregular ~33 ms intervals).

## Where the selection is drawn — and where it deliberately isn't

**A selection is an editing cursor, not a trim.** There is one selection in the
whole app (`selClipId` + `selStart`/`selEnd`) and it means "what the next
operation applies to". It is scoped to the *library*: the clip card, the
full-window editor's main view, and the editor's fine-tune strips.

It is **not** drawn on a clip's block in a track lane, and that omission is
load-bearing rather than an oversight. It *was* drawn there for one version, on
the reasoning that a selection belongs to the clip and so belongs on every surface
showing that clip. That reasoning is fine in the abstract and wrong in this UI: on
a track lane a highlighted band inevitably reads as *"this is the part that
plays"* — and it isn't. `TimelineSource::render` maps `src = p - seg.timelineStart`
across the whole placement, and `TimelineSegment` is `{buf, timelineStart, length,
gain}`; there is no trim field anywhere in the playback path. The overlay was
advertising a feature that does not exist, and it did in fact mislead — it
prompted "won't the timing be off, and won't multiple tracks then be visually
misaligned?", which is a real problem, but only for the trim semantics the overlay
implied.

The supported way to put *part* of a clip into an arrangement is **New clip from
selection** → drag the new clip onto the track. That preserves the invariant that a
block's width is its audio, so lanes stay aligned, the playhead stays linear, and
there is no per-placement in/out state to serialise.

If timeline trimming is ever actually wanted, the shape is a per-placement
`srcOffset`/`srcLength` on `PlacedClip` (in/out points — no audio duplication,
re-trimmable later), an `.acep` version bump to 4, and a revisit of the placement
clamp in `document.cpp` (`len = min(pc.lengthFrames, c->frames())`). It is a
separate feature from the selection and should not be spelled by overloading it.

`drawSelOverlay(hdc, wv, clip)` remains the single implementation, now used only
by the library card. It takes a rect across which the clip's **whole** buffer is
spread and paints the tinted band, the waveform redrawn in `col::waveSel` inside
it, and an edge line each side. The frame→x mapping uses the full untrimmed `wv`
so it agrees with the `wf::draw` beneath, and a sub-pixel selection is widened to
one pixel so a very short selection still shows. Callers guard with
`selectionCovers(clipId)` rather than re-deriving "does this clip own the
selection".

## Selection editing (independent edges)

A selection can be adjusted one edge at a time instead of redrawn. All three
selection surfaces use the same anchor-based sweep: the grabbed edge follows the
cursor while the opposite edge is pinned as the anchor, and `selStart/selEnd` are
kept sorted via `min/max` so the highlight never blinks or needs a swap on mouse-up.

- **Card waveform** (`Mode::WaveSelect`): on `onLDown`, if a selection already
  exists on the clicked clip, `hitSelEdge` (grab band `selEdgeGrab() == S(8)` px
  each side, nearer edge wins) decides whether the press grabbed the start edge,
  the end edge, or neither. An edge grab pins the opposite edge in `waveAnchor` and
  sets `waveEdgeDrag`; otherwise a fresh selection starts at the click. A no-move
  edge grab leaves the selection intact (only a non-edge plain click seeks/clears).
- **Editor main view** (`editDrag == 1`): same logic against `edMainX(selStart/End)`,
  pinning `mainDragAnchor` and setting `mainEdgeDrag`.
- **Editor fine-tune strips** (`editDrag == 2/3`): each strip is a dedicated edge
  control — the whole lane is the grab zone (`beginStripDrag`/`updateStripEdge`).
- **Cursor hint**: `WM_SETCURSOR` shows `IDC_SIZEWE` when `overSelEdge(p)` (hover
  near an edge on any surface) or `draggingSelEdge()` (an edge drag in progress).

**Esc cancels a drag in progress** (`cancelDrag`). Every one of these gestures
mutates `selStart`/`selEnd` live as the cursor moves, so abandoning one has to
*restore* the previous selection, not merely stop tracking. `onLDown` therefore
snapshots the selection into `selSaveClipId`/`selSaveStart`/`selSaveEnd` on
**every** button-press, not only on the presses that start a selection drag: a
press cannot yet tell what it will become — a card sweep turns into a
drag-to-timeline the moment the pointer leaves the library, and that conversion
clears the selection. `Mode::CardDrag` and `Mode::ClipMove` are cancellable for
the same reason (and so a mis-aimed drag drops nothing); the continuous drags —
volume, zoom, the scrollbar — are not, because they show their value moving under
the cursor and have no half-finished result to abandon.

`cancelDrag` returns whether it cancelled anything, which is what lets Esc keep
both meanings in the editor: mid-drag it abandons the gesture, and only otherwise
does it close the editor. It clears the drag state, releases capture and restores
the snapshot; the mouse-up that eventually arrives finds `mode == None` /
`editDrag == 0` and so does nothing.

## Selection undo — `selhist::History` (`selhistory.h`)

**Ctrl+Z steps back through selections as well as edits.** A selection is
positioned by hand and one stray click destroys it, so it needs to be undoable —
but it is *not* project state, and putting it in the document's snapshot tree
would copy the whole `Project` per drag and fill the redo-branch picker with
entries that change no audio. So it gets its own stack.

The stack is valid only while the document stays put. Every call carries a
`base` token — the UI passes `doc.historyNode()`, the current undo-tree node,
the same pointer-as-a-bookmark trick `savedNode_` already uses — and when that
changes the entries describe states that are no longer reachable and are
dropped. No hooks into the many `commitEdit` call sites are needed; the check is
self-synchronising. `afterHistory()` additionally calls `resetSelHistory()` so an
undo-then-redo cannot revive a stale stack by landing back on the original node.

That single rule is also what makes the precedence easy to state, and it is the
behaviour to preserve if this is ever revisited: **Ctrl+Z walks back the
selections made since the last edit; once they run out, it undoes the edit
itself.** Undo is never ambiguous about which of the two it is about to do.

Changes are recorded at gesture *end*, reusing the same mouse-down snapshot that
Esc uses (`recordSelChangeFromDrag`), which covers the sweep, the single-edge
nudge, and the plain click that clears — and, because `record` ignores a no-op,
a click that re-picks the same range leaves no dead entry to step through. The
two one-click destroyers, the editor's **Clear selection** button and the card
context menu's *Clear selection*, record explicitly. A drag cancelled with Esc
records nothing: it already put the selection back itself (`edUp` checks
`d != 0`, i.e. that the drag was not already cancelled).

`doUndo`/`doRedo` are the single choke point, so the toolbar buttons and the menu
items behave identically to the keys; the buttons' enabled colour is
`doc.canUndo() || canSelUndo()`, since greying them while Ctrl+Z would still do
something would be a lie. The state machine is Win32- and document-free, so all
of it — including redo-branch invalidation and the base-token rule — is exercised
headlessly in the "selection history" block of `selftest.cpp`.

## Dialog layout scaffolding — `DlgUI` (`dialogs.cpp`)

Every dialog in the app is built in code (no `.rc` resources), so nothing lays
itself out automatically. `DlgUI` is the shared helper that makes those dialogs
**DPI-aware and self-sizing**; all four dialogs (`promptText`, `exportOptions`,
`voiceCleaner`, `voiceIsolate`) go through it and none of them contain hardcoded
pixel coordinates.

Construction (`DlgUI ui(parent)`) captures the parent's DPI via
`GetDpiForWindow`, builds the matching UI font with
`SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, …, dpi)` (owning it and
deleting it in the destructor; falls back to `DEFAULT_GUI_FONT`), measures the
line height, and scales the base metrics `margin`/`gap`/`rowGap`.

- `S(v)` — `MulDiv(v, dpi, 96)`; the only way a literal becomes a pixel value.
- `measure(text, wrapWidth)` — `DT_CALCRECT | DT_NOPREFIX` (plus `DT_WORDBREAK`
  when a wrap width is given) on a screen DC with the dialog font selected.
  Everything else is derived from it: `textW`, `btnW`, `checkW`, `comboW`
  (adds room for the drop-down arrow), `rowH`, `editH`, `btnH`.
- `create(cls, title, parent, clientW, clientH)` takes a **client** size and
  converts it with `AdjustWindowRectExForDpi`, then clamps the result into the
  parent monitor's work area. (Passing the size straight to `CreateWindowExW`
  was the original clipping bug — it treats those as *window* extents, so the
  frame and caption ate into the content.)
- `ctl/label/rowLabel/edit/combo/button/check/radio` create children with the
  dialog font already applied; `rowLabel` vertically centres its text against
  the control on the same row and uses `SS_ENDELLIPSIS` so a long label degrades
  gracefully instead of overflowing.

The layout convention in each dialog: measure the widest label and the widest
control string, derive `labelW`/`ctlW`/`contentW`, walk a running `y` down the
rows, then compute the client height from that `y` and right-align the buttons
at `contentW`. Intro paragraphs are stored as one flowing string and wrapped by
`measure(text, contentW)`, so they can never clip mid-line.

**Checking the layout**: `AudioClipEditor.exe --dialogtest N` (`main.cpp`) brings
up one dialog over a dummy parent so it can be eyeballed / screenshotted at any
DPI without loading a project — 1 = Remove Non-Voice, 2 = Voice Cleaner,
3 = Save As, anything else = the text prompt. Append `sel` (e.g.
`--dialogtest1sel`) for a selection-scoped "Applies to:" label, which is the
widest thing either effect dialog has to fit (see `ScopeLine`).
Because these dialogs size themselves from measured text, this is the only way to
catch a layout regression short of running the real workflow.

Voice Cleaner additionally **resizes per mode**: `VCState` caches `clientW`,
`autoH`/`profH` and `autoBtnY`/`profBtnY`, and `vcUpdateVisibility(st, dlg)`
moves Apply/Cancel and resizes the frame (again via `AdjustWindowRectExForDpi`)
when the algorithm combo switches between the auto algorithms and Profile — so
auto mode has no empty gap where the profile rows would be.

## Voice-cleaner / remove-non-voice dialogs (`dialogs.cpp`)

Manual modal (no resource script), same pattern as the export dialog:
`VoiceCleanerContext` carries `opts`/`profile`/`profileDesc` in/out plus the
current `noiseSelection` slice. Algorithm combo (Spectral subtraction / Wiener
filter / Noise profile (Audacity-style)) drives row visibility: auto algorithms
show the Strength combo; Profile shows Get-profile button + status line +
dB/Sensitivity/Bands edits + Reduce/Residue radios. Apply is blocked (message
box) when Profile is chosen without a captured profile. Numeric edits parse with
`wcstod`, clamp to Audacity's ranges, and fall back to defaults on garbage.

`dlg::voiceIsolate(parent, VoiceIsolateOptions&, scopeLabel)` follows the same
pattern: a Sensitivity preset combo, numeric Attenuation / Hold / Fade edits
(same `vcReadDouble` clamp-and-fallback parsing) and Keep-voice / Preview-removed
radios, with the scope (`'clip name'`, `all clips (N clips)`, `track 'x'`) shown
in the dialog so a project-wide run can't be triggered by accident.

`dlg::timbreMatch(parent, TimbreMatchContext&)` and
`dlg::volumeMatch(parent, VolumeMatchContext&)` are **one dialog**, `matchDialog`, with
timbre's rows (Maximum change, Smoothing, Keep loudness) present only when it is
given options — they ask the same questions, and one implementation is what keeps
them from drifting apart. Two things the other effect dialogs don't have:

- **A reference combo** listing the average first — "The average of them all", or for
  one clip to the rest "The average of the other 7 clips on 'Voice'" — then "Sound
  like '<clip>'" / "As loud as '<clip>'" for each pool clip. `dlg::MatchReference`
  carries the labels and the clip ids in and the chosen index (`-1` = average) back
  out; the caller maps that to a set index. Every item, the average's included (it
  names a track), is clamped to `S(320)` when sizing the combo so a long name can't
  stretch the dialog off the screen.
- **A tick-list of tracks** (`dlg::MatchTracks`, a checkbox ListView) for matches that
  take their clips from tracks — a track, all tracks, or one clip to the rest of its
  track — so a music or effects track can be left out of "all tracks", or a clip
  matched to two tracks' worth of takes. Ticking calls back into the app
  (`App::trackPicker`'s `rebuild`), which rebuilds the `ClipSet` with
  `match::tracksSet` / `match::clipToTracks` and returns the new reference list and
  "Applies to:" text. The combo follows the standard the user *wants*
  (`MDState::wantId` — preselected, or picked since): unticking that clip's track
  drops it from the list, and ticking it again brings it back rather than leaving
  the average the combo fell back to. Apply is disabled while nothing would be
  matched — and the dialog checks that state itself on `IDOK`, because Enter reaches
  `IDOK` through `IsDialogMessage` even while the button is greyed (the window class
  doesn't answer `DM_GETDEFID`); the callers re-check `usable()` as well. The set the
  dialog leaves behind is the one matched. The scope line always has room for two
  lines here, and when there is nothing to match the reason goes first ("not enough
  clips to match yet — …"), since a long label is cut at its end. Library-wide
  matches have no tick-list: they aren't about tracks.

  **Track-based entries are greyed only when no choice of tracks could help**: a
  clip alone on its track, or a track with one clip, still opens the dialog — with
  Apply off until another track is ticked — because the tick-list is exactly how to
  match a pickup to the takes on another track. The track labels count clips the way
  the match does (`trackSet(...).size()`: distinct clips with audio).

## Selftest

`--selftest` (headless, logs to `bin/selftest.log`). Profile-NR coverage:
capture validity + too-short rejection, 20 dB reduction attenuates a noise-only
region by ≈20 dB (measured −20.00 dB) while preserving ≥70% of an embedded tone
(measured 99.5%), reduce−residue==original identity, rate-mismatch rejection,
dispatch through `denoise()` incl. missing-profile rejection. Also covers a
`Document` `.acep` **v3 round-trip** (library order, per-clip timestamps, and the
saved selection + playhead preserved; a stale selection is dropped on load),
library **sort-by-name / sort-by-time / reorder**, the **library drop geometry**
in `layout.h` (insertion index for each region of a reflowed 3-per-row grid, and
the caret anchor for each — including the regression where a row's empty tail and
the next row's head share an index but must draw different carets), the **editor
toolbar wrapping** also in `layout.h` (one row when it fits with the height
unchanged, two rows at 150% DPI on the default window, no button ever past the
window edge, wrapped rows restarting at the left margin, and every button still
placed at an absurd 300 px width), **`layout::scrollToReveal`** (a span already
in view doesn't move the position, one past either edge comes in with its margin,
one too wide to fit lines up its start, both ends clamp to the scroll range, and
a viewport of zero or one smaller than two margins degrades sanely), the
**transport bar wrapping**
(`layout::flowTransport` over `layout::transportMetrics`, the widths the bar is
drawn with: one row at the default window at 100% DPI and only the history group
wrapping at 150%, the readout and then the mix volume wrapping rather than being
cut off and restarting at the left margin — plus a sweep of every client width
from 420 to 2600 px at 100/125/150/200% DPI asserting neither the readout nor the
mix volume is ever clipped, the history group never starts off the left edge, and
a row per group is the worst case — and a text-measurement check that every
transport button label fits its hand-sized box, including *≡ History* beside its
badge and both *Play All* / *Pause* alternates, and the *Mix volume* caption and
its widest readout theirs),
**volumes** (`vol::parse` reads percentages and decibels and refuses what it
can't, a readout typed back in reads as itself; a volume set to what it already is
records no step; the mixdown is at clip × track × mix and unclamped while a clip's
own export ignores the mix volume; the mix volume round-trips through the project
file and its history, beside the EQ section that stays last, is absent from a file
that never needed it, a damaged section costs only it, and an unknown section after
it is stepped over; a playing preview and a playing timeline segment take a new
volume ramped over 512 frames — rendered a frame at a time too, as when resampling —
and a segment not yet sounding takes it at once — each of these was checked to fail
with the fix it guards undone),
**`clampSelection`** (a selection survives removing an unrelated placement or
deleting a different clip — the reported bug — is clamped rather than dropped
when it merely runs past a shortened buffer, and is dropped only when its clip is
gone or it lies entirely past the end), the unsaved-changes flag
(an edit or a selection change dirties the project, saving clears it, moving the
playhead does not dirty it), and the `BufferSource` sub-range behaviour the clip
preview depends on (span, begin-relative seek/position, rendering from the seek
point, stopping and draining at the range end).

**The preview transport** (`transport::decide`) is covered as a truth table: each
editor button pauses only its own range and *switches* playback rather than
pausing when the other range is running (the reported bug), the single combined
control still pauses either range, pressing the same button again resumes in
place instead of jumping to the range start, a pending seek forces a re-arm, a
moved selection edge re-arms at the new head, and an unrelated clip / timeline
playback start fresh.

**Waveform rendering is tested off-screen.** `wf::draw` is GDI, but it draws into
whatever DC it is given, so a `CreateDIBSection` (32bpp `BI_RGB`, negative
`biHeight` for top-down) makes it fully headless: render, `GdiFlush()`, then read
the pixels back as `DWORD` BGRA and count coloured pixels per column. On a buffer
whose left half is a 300 Hz tone and right half is silence the checks are: a loud
column fills most of the height, a **silent column still collapses to a 1-px
centre line** rather than vanishing, **every** pixel column is drawn, the
raw-sample zoom (`10 frames/px`, past the bucket size) still draws an envelope,
the sub-sample zoom (`4 px/frame`) draws a scope trace, and an empty/inverted
range draws nothing rather than asserting. This exists because the envelope path
was rewritten from a `Polygon` to a `PolyPolyline` purely for speed, and the
correctness of that rewrite is entirely about the column geometry.

`mfio::safeFileName` is covered directly (clean names untouched, path-illegal
characters substituted, leading/trailing blanks and trailing dots stripped, and
the fallback for a name that sanitises away to nothing) — it lives in `encoder.h`
rather than `ui.cpp` precisely so it can be. `mfio::uniqueFilePath` sits there for
the same reason and is tested against the real filesystem (the test touches the
files it expects to collide with): plain name when the slot is free, `(2)` then
`(3)` as it fills up, a trailing separator on the directory not doubling up, and
the clip name sanitised on the way in. Its half of *split selection out to a file*
is what stops that command overwriting an earlier export, and it has no dialog to
fall back on. The project half, `Document::replaceClipWithNew`, is checked on a
three-clip library with two placements: the replacement lands in the old clip's
slot, the neighbours don't move, the gain and the written path come across, the
placements of the replaced clip go with it, a nonexistent clip id is not an edit
(it must commit nothing, or the undo check below would land on the wrong state),
and **one** undo restores both the clip and its placement.

Voice isolation is checked against a synthetic take with a bump **150 ms after
the speech** as well as an isolated one: both must be removed (measured −21.0 dB
and −60.0 dB — the adjacent one cannot quite reach the isolated one's figure
because its energy sits in its first few ms and the gate still needs `fadeMs` to
close) while the neighbouring speech is untouched (0.00 dB). That is the
regression the bump override exists for.

The manual region edits are checked on a steady 220 Hz tone, where any level or
length error is unmissable: `silenceRange` keeps the clip length, drives the range
to exact zero, leaves everything outside it **bit-identical**, and ramps rather
than cutting at the boundary; `deleteRange` shortens by the range plus one
crossfade, holds its level across the splice, preserves rate/channels, and needs
no crossfade when the cut touches the clip's start or end. Empty ranges and
"delete the whole clip" are rejected. (The splice-level check allows a wide band:
the two sides of that particular test are the same tone a whole number of cycles
apart, so they add coherently and equal-power weights give up to +3 dB. Real
splices join unrelated room tone, which is the case equal-power is chosen for.)

Selection-scoped processing (`dsp::blendProcessedRange`) is covered on the same
synthetic signal: length / channel count preserved, audio outside the range
**bit-identical** to the original, the processed result kept exactly inside the
range past the crossfade edges, a non-voice event inside the range removed
(−60 dB) while one outside is untouched (0.00 dB), empty and mismatched-buffer
inputs rejected, and `isolateVoice`'s statistics following the requested range
(a voice-free 0.6 s window reports 0 segments and 0.6 s removed).

Voice-isolation coverage builds a synthetic 5.2 s signal — harmonic speech-like
stretch (F0 140 Hz + 12 harmonics), a 60 Hz decaying thump, a broadband shuffle
burst, room tone throughout — and asserts: length preserved, speech kept (100%),
bump / shuffle / room tone each attenuated ≥ 20 dB (measured −60 dB, i.e. the
full requested reduction), exactly one detected voice segment, and
reduce + residue == original. It also logs the throughput (≈37× realtime).

**Timbre and volume in one step** (2 checks): volumes measured through the new EQs
leave the clips matched (measured without them, a clip is left to change), and one
undo takes back both.

**The EQ and the history** (4 checks): visiting a reopened history state reuses the
render a clip already has (the same buffer, not a re-filtered copy); a render made
from other audio of the same length is refused and the clip's own made; with a
history state stored by name only between stored ones, the stored ones keep their
EQs (the section's per-node lists stay aligned); and a curve of the wrong size is
dropped on load while the other clips keep theirs.

**The timbre EQ as a setting** (14 checks): a match yields a curve and the audio
through it, and `applyEq` of the stored curve reproduces that audio (to 6e-8); the
match is one undo step, leaves the clip's own buffer untouched and plays through the
EQ, and exports with it; **matching again lands on the same curve** (0 dB apart —
designing from the heard audio would have stacked a second EQ); an edit keeps the EQ
over the edited audio, and a new clip cut from an EQ'd take keeps it; a saved project
reopens with the same curve, sounding the same, and undo after reopening takes the EQ
off while redo renders it back; removing the EQ returns the clip's own buffer exactly,
and undoing that restores it; and volume matching hears a flat +6 dB EQ as 6 dB.

**Timbre matching** is tested end-to-end on two clips built from the *same*
deterministic noise source, one passed through a known first-order tilt — noise
rather than tones so the long-term average is smooth and the test measures the
matching rather than where harmonics happened to land between bins. The two
profiles start 2.62 dB rms apart (de-meaned, 100 Hz–10 kHz) and matching collapses
that to **0.02 dB**; matching both clips to their *average* converges them on each
other equally well, which is the actual workflow. Matching a clip to **its own**
profile is asserted to be a sample-accurate no-op (worst error 1e-6), which pins
the overlap-add reconstruction as well as the zero-mean logic. Also covered:
loudness preserved to within 1.5 dB (it must not double as a normalizer),
`averageTimbre` equalling the per-bin mean and ignoring a profile of a different
rate, the `maxCorrectionDb` clamp holding exactly, and refusals for an unmeasured
profile / a rate mismatch / a clip shorter than one analysis window, and silence
having no profile at all.

`timbreDistanceDb` — the residual the summary box reports — is checked to agree
with that convergence (2.19 dB → 0.03 dB on the same pair) and then for the
properties that make the number mean anything: zero distance from a profile to
itself, symmetry in its arguments, `-1` for an unmeasured profile or a rate
mismatch, and — the one that matters — **immunity to a broadband level change**.
Scaling a clip by 0.25 must leave the distance at 0, or the report would call two
identically-coloured takes different merely because one is quieter, which is
exactly the confusion the number exists to remove.

**Matching from chosen tracks** (6 checks): with one track holding clips and empty
ones beside it, "all tracks" names that track rather than the empty ones; a place at
59.97 s is written 1:00.0, not 0:60.0; two tracks of three leave the third out and
say so in the label; every track ticked reads as all tracks, in the project's order;
one clip to the rest of two ticked tracks pools both; nothing ticked matches nothing.

**Matching clips to each other** (`match.h`, 42 checks) is tested on `Document`s
built in the test, with deterministic noise whose levels are in known ratios so the
expected volumes are exact. *Sets*: a clip placed twice on a track counts once, a clip
with no audio is skipped, all-tracks leaves out a clip on no track, the library takes
every clip, one-clip-to-the-rest keeps the clip out of its own pool, a remembered
standard is found by id and never resolves to the matched clip or one outside the set,
and a lone clip or a lone track is not `usable()`. *Volume*: levels 0.05 / 0.1 / 0.2
match to gains 2 / 1 / ½ exactly (the geometric mean), the clip already at the target
keeps its gain bit-for-bit, the before-spread names the loudest and quietest (12.04 dB)
and the after-spread is 0; the gains commit as one undo step that one undo reverses,
and re-running the match changes nothing and adds no step; a standard is matched at
its own volume (gain 1.5 → the others to 6 and 3) and keeps it; one clip to the rest
goes to the *others'* average (4×, not the 2.5× that counting itself would give); a
silent clip is left alone and counted; a clip needing +40 dB is held at +24 and the
after-spread says 15.9 dB short, while a clip set below −26 dB by hand and already
level is left there rather than pushed back up to the limit; a spike pushed over full
scale is reported at +5.1 dB, in the mix, and still on its own once its track is turned
down, while a standard that already clipped, which the match didn't turn up, is never
reported; differing track volumes are pointed out and equal ones are not. When nothing
can be matched, the `Failure` names the right clip: silent track-mates (`Pool`), a
silent clip being matched (`Subject`), a silent standard (`Reference`), and a set with
one measurable clip (`Alone`, for both matchers; timbre would otherwise filter it
towards itself). *Timbre*: one clip to the rest filters only that clip and
lands it 0.38 dB from the others' average (from 2.26); the standard is never put
through the filter; a set works at the rate most of its clips share (an odd 44.1 kHz
clip at the head of a track is left out, not the three 48 kHz ones after it), and a
standard at another rate is named as the problem; and **one EQ per clip** — a clip whose second half is brighter
than its first keeps exactly that difference after matching (2.229 dB before and
after), while the control, EQ'ing each half on its own as a time-varying matcher
would, flattens it to 0.55 dB, proving the measure can tell the two apart.

**Clip export** (5 checks): `Document::exportAudio` hands back the clip's own buffer
at 100%, applies a 150% volume sample-exactly (without it the error is 0.25 — the
regression this pins), slices a selection at that volume, gives an empty buffer for
an empty range and nothing for a missing clip, and leaves the clip's own audio alone.

The **band limit** is pinned by a case built to break the old behaviour: `clipA`
against a copy of itself with a loud 30 Hz tone added, i.e. two takes identical
where speech lives and wildly different below it. That must produce essentially
no correction — the assertion is under 3 dB anywhere, and that the largest
correction lands between 60 Hz and 14 kHz. It measured **1.4 dB at 70 Hz**;
before the weights, over 20 dB at 30 Hz. DC and Nyquist are separately asserted
to come out at exactly 0 dB.

**Starting with files** (18 checks): `launch::parse` takes `.acep` files (in any case)
as projects in order and other files as clips, and skips switches; a project is told
by its contents (a `.acep.bak` with the `ACEP` header is one, a `.wav` isn't) or, when
it can't be read, by its extension; and `parse` uses whatever test it is given;
switches and empty arguments are not files; `launch::commandLine` survives a round trip
through `CommandLineToArgvW` with spaces, a drive's root, quotes and backslashes before
one (plain quoting fails it on the last three); `launch::sameFile` finds the open
project through a hard link and through its name in other case (`café` / `CAFÉ`) and
tells another file apart, and compares files it can't open by path, ignoring case
beyond ASCII (the `_wcsicmp` it replaced fails both); a file changed since its identity
was read (appended to, written later) is no longer the one open, while the same file
as it is now still is (an identity of volume and id alone fails it); and ids of 0 or
all ones, 64-bit or 128-bit, are not used (accepting every id fails it). `assoc`, against a scratch
registry root: nothing registered to begin with; registering makes `.acep` open with
this copy and not another; the open command quotes program and file; unregistering
stops it and leaves no empty keys; and with another app's claim on `.acep` made after
ours, unregistering removes our ProgID but leaves its claim; with an earlier handler
in place, unregistering (after registering twice) hands `.acep` back to it; projects
are given the project icon; and that icon's location reads back, the way the shell
reads it (`PathParseIconLocation`, `PathUnquoteSpaces`), as this exe and resource id
−2, and loads from the exe, whose first icon group is the program's (built without
the icons, both checks fail). A registration without the icon gets it on refresh, once, and with nothing
registered a refresh creates nothing (a refresh that does nothing fails it). The main window opened
from a command line was checked by rendering it (`PrintWindow`, launched without
activation): the project's EQ tags, and after an undo the two-line message and the
History badge. The hand-off was checked live, with no other copy running: a second
copy given the open project exits and the first says it is already open; a third given
another project exits and the first opens it, leaving one copy. With *Export Mixdown*'s
file dialog open, a project handed over waits — the title still names the old one —
and opens once the dialog closes (before the fix it replaced the project under the
dialog). Handed over in the middle of a selection sweep on a clip card, it waits for
the button to come up, and only then asks whether to save the changed selection
(before, the *Save changes?* box came up mid-drag and took the capture). Handed over
while the window asks *Save changes?* on close, it opens in a
fresh copy once the window is gone; with two handed over that way, the one copy left
has the second open; with the exe renamed while the app ran, the closing copy says it
couldn't start a new window for them. With the open project renamed on disk and the new
name double-clicked, the window says it is already open and takes the new name, and a
save writes only that file. With the running copy frozen (its process
suspended) for 9 s, a copy given another project waited without a window, and once
the first was thawed it opened the project there and exited — before, it opened the
project itself; with the frozen copy killed instead, the waiting one opened it.

**Handing over** (4 checks, `handoff`, sender and receiver in one process): the
first copy to claim gets the files and is named as the one that took them, a second
message for the same ticket gets nothing, and the sender can then no longer take them
back; once the sender stops waiting, a message
arriving late is refused; a ticket whose sender has gone, or that never existed, gives
nothing, nor does a claim without a window; the message is registered. A claim that ignores the flag fails the first two.
Live, with the running copy frozen: after 1.5 s the new copy shows its waiting window;
thawed, the running copy opens the project and the waiting copy exits (with the
earlier sent-only message it never did); *Open in a new window* opens it in the new
copy and the thawed one doesn't; *Don't open* opens it nowhere; closing the waiting
window leaves the copy waiting out of sight, and the thawed copy then opens it; killing the frozen copy
makes the waiting one open it. With the startup mutex held from outside, the waiting
window says the other copy is still starting, and the copy opens the project once the
mutex is released, or exits on *Don't open*; a file named `ace&demo.acep` is named
with its `&`.

**Window placement** (5 checks, `startupPlacement`): asked for nothing in particular,
the window opens as saved; closed while minimized, it opens as it would have been
restored, maximized included; *Run: Maximized* maximizes a window saved normal; *Run:
Minimized* minimizes and restores to the saved state, also when the saved state is
itself a minimized maximized window; not to be activated, a normal window shows
without the focus and a maximized one stays maximized. The size and place carry
through every case. 0.41.4's logic fails the second and third.

**History position** (5 checks): the cheap counts the toolbar repaints with
(`historyCounts`, pointer hops only) agree with the full position; a new project has no steps; at the latest step undo
names the last edit; two undos back it counts 2 of 3 and names the next undo and redo;
a fork reports that redo will ask which.

**History** (14 checks) is tested for the flags rather than the plumbing, because
a step listed as applied when it has actually been undone is worse than no list
at all: a new project is one current, saved step; three edits list four steps
newest-last with their commit descriptions; undoing twice *keeps the undone steps
listed* (they're still redoable — that is the question being asked) but marks
them not applied; the saved marker sits on the step the file holds and moves with
`markSaved`. Jumping is checked to restore the same state undo/redo would
(including clip gain, which nothing on screen would show), to refuse a jump to
where it already is or off either end, and — the subtle one — to leave a redo
trail that walks *forward the way it came* rather than down an older branch. A
new edit made after undoing is checked to replace the listed tail and to leave
the fork point reporting `branches == 2`.

## Undo / scopes

Voice cleaning (any algorithm) and voice isolation replace clip buffers and commit
**one snapshot per operation** — a track-wide or project-wide clean or isolation is a
single undo step. Timbre matching sets EQ curves rather than replacing audio, through
`Document::applyMatch`, also one step for the whole set. Volume matching changes only clip
volumes, through `Document::setClipGains`, and is likewise one step for the whole set
(none at all when nothing moved).

## History window and undo feedback

The problem this solves: an effect changes only how a clip *sounds*. After
matching the timbre of 23 clips, undoing twice and redoing once, nothing on
screen distinguishes "the match is applied" from "the match is undone" — and the
one command whose whole purpose is to change state, `Ctrl+Z`, looks like a key
that did nothing. Two pieces, both built on descriptions the undo tree was
already storing.

**`UndoTree::chain(int* currentIndex)`** returns the single line the user can
walk with the keyboard: root → … → current (everything applied), then on past
current down the remembered `lastChild` trail to the tip (everything undone but
still redoable). Side branches are *not* listed — they're reachable only through
the redo picker — but a listed node with `children.size() > 1` lets the UI say
how many alternatives it isn't showing, so the old ones don't look lost.

**`UndoTree::gotoNode`** is click-to-jump. It re-points `lastChild` all the way
up the path to the target, because jumping has to be indistinguishable from
pressing undo/redo the right number of times: after jumping back, undoing
further and then redoing must return *the way it came*, not down whichever
branch happened to be last followed.

**`Document::history()`** turns the chain into `HistoryEntry` rows (`desc`,
`applied`, `current`, `saved`, `branches`, `restorable`); `historyIndex()` says where we are;
`gotoHistory(index)` moves there. `gotoHistory` takes an **index**, not a node
pointer, and re-derives the chain: the History window hands back a row number it
was given earlier, and a node pointer held across that boundary would dangle the
moment anything committed in between.

**`dlg::history` (`dialogs.cpp`)** is an owner-drawn listbox (`LBS_OWNERDRAWFIXED`)
because the applied/undone distinction has to be visible at a glance and a plain
listbox can only vary the text: applied rows draw in `COLOR_WINDOWTEXT`, undone
rows in `COLOR_GRAYTEXT`, and a marker column (`▶` current, `✓` applied, `↺`
undone) carries the same information without relying on colour. Rows also call
out the saved state ("the saved file holds this") and fork points. The window
**stays open** while the project moves behind it — jumping goes through a
`std::function<int(int)> jump` callback that returns the new current index rather
than the dialog closing with a choice — because answering "was the timbre match
undone?" usually means trying two positions and *listening*, not making one
decision. Reached from the **≡ History** button in the transport bar
(`TB_HISTORY`), from `Edit ▸ History…`, or with `Ctrl+H`.

**Why there is a toolbar button.** The window is where you go to answer "what
have I done to this project", and the two controls that step through that same
list — Undo and Redo — are on the toolbar, so the list itself belongs beside
them. Before, it lived only under `Edit` and `Ctrl+H`, and a user hunting for it
opened the menu-bar **Timeline** entry instead (that menu is about the track
lanes, but its name reads as "the timeline of what I've done"). That menu is now
called **Arrange** for the same reason. The button is dimmed while
`doc.history()` is empty, and the history *description* for placing a clip names
its destination track (`App::placeDesc`) so the list answers the question the
same way the menu asks it: *Add 'ref_10s' to Track 2*, not "to timeline".

### Persisting the history — `.acep` v4 and the buffer pool

The history used to die with the session: `loadProject` called `undo_.init()` and
you got one step. That is backwards, because a session boundary is exactly when
"did I apply the timbre match?" stops being answerable from memory — the window
was empty precisely when it was most needed.

Writing it is not a plain serialisation chore. Every `UndoNode` holds a whole
`Project`, and Projects share their audio through `shared_ptr`, so a twenty-step
history costs almost nothing in memory and would cost twenty copies of the audio
on disk if written the obvious way. So the format gets a **content-addressed
buffer pool** and snapshots reference it by index:

- **Slots `0 … library-1` are the current library's buffers**, which the v3 body
  has already written inline. Slot numbering is the library *position*, not a
  dedup counter, because that is the only numbering a reader can reproduce
  without being told it. A snapshot referring to audio the project still uses is
  therefore free — which is the common case, since most steps (placements,
  gains, renames, moves) change no audio at all.
- **Only superseded buffers are appended**: earlier versions of clips that a
  destructive edit replaced, and clips that were deleted. Identity is the
  pointer, not the contents — that is exactly the sharing the undo tree creates,
  and hashing every sample on every save to find more would cost more than it saves.
- **Loading rebuilds the sharing**, handing one `shared_ptr` (and one `PeakCache`,
  built once per slot) to every snapshot that wants it. So the round trip is
  lossless in the thing that matters: memory usage after a load is what it was
  before the save, not one copy per step.

**The tree itself** is written flat — `allNodes()` walks it breadth-first, which
guarantees parents come before children, so `rebuild()` can reconstruct it from
one parent index per node. Each node carries `lastChild` (the remembered redo
branch) so a fork comes back pointing the way it was pointing. `rebuild()`
rejects anything malformed outright rather than building half a tree: a corrupt
history must cost the history, never the project, which by then is already parsed
and intact. The current node's snapshot is overwritten with the project as read
from the file's own body, so the two can't disagree.

**The budget** (`g_historyAudioBudget`, 512 MB) caps the *appended* audio only.
Destructive effects rewrite every clip they touch, so a handful of them genuinely
does multiply a project's size, and a save that silently turned 200 MB into 3 GB
would be a worse surprise than a shortened history. Nodes are admitted
**nearest-first** — breadth-first from the current node over parent *and* child
links — which is both the right priority and the cheapest one, since recent steps
are the most likely to be wanted back *and* the most likely to share their audio
with the current project. A node that doesn't fit is still written, by **name
only** (`hasSnapshot = false`): the History window can still say the timbre match
happened, it just can't take you back to before it. Everything that can reach a
node checks the flag — `canUndo` stops at the gap, `defaultRedoBranch` skips over
it, `gotoHistory` refuses, and the row draws with a `·` marker instead of a tick
or a rewind arrow, because either of those would promise a state that isn't there.
`Document::setHistoryBudgetBytes` exists so the trimming path can be tested at a
budget of one byte instead of with a half-gigabyte fixture.

**Compatibility runs both ways.** The trailer is appended after everything a v3
reader knows about, so an older build opens a v4 project and simply doesn't see
the history; and `File ▸ Store the edit history in project files` off writes a
v3 file byte-for-byte, for when the superseded audio isn't worth the disk.

**`~UndoNode` tears the tree down iteratively.** Letting `unique_ptr` do it
recurses once per node, and a history is one long thin chain — one stack frame
per edit the project has ever recorded. That was survivable when a history lasted
only as long as a session; now that it accumulates across reopens it grows
without bound, and the crash would land on whoever had used the app longest. The
selftest builds a 20 000-step history and destroys it; without the iterative
destructor that test kills the process (verified).

**Where you are, said every time.** Naming the step just undone wasn't enough: after a
few presses the user has lost count, and for an effect nothing on screen shows what is
still in effect — "Ctrl+Z on an equalization gives no indication of where exactly you
are in the history, what's left done or undone" was the report. Four pieces, all from
`Document::historyPosition()` (steps on the walkable chain, how many are undone, what
undo and redo would each do next, and whether redo forks):

- **The toast has a second line** (`App::historyDetail`, `toastDetail`, drawn dimmer
  in the small font): *"3 of 12 steps undone · Ctrl+Z next: … · Ctrl+Shift+Z brings
  it back"* — or *"At the latest step"* after the last redo. A two-line toast stays up
  4.5 s instead of 2.6, being more to read.
- **The History button carries a ↶N badge** while the project is behind its latest
  step — the one fact that should outlast the toast. The button is 118 px for it.
- **Undo, Redo and History have tooltips** naming exactly what each would do, with
  the shortcut (`App::tooltipFor`). One tooltip control, one tool per painted button
  rectangle (`TTF_SUBCLASS`, text via `TTN_GETDISPINFO` so it is current whenever it
  shows); the rectangles follow layout (`updateTooltipRects`, after every
  `computeLayout`, skipping unchanged ones), and the control is deactivated while the
  full-window editor covers the toolbar, whose own buttons sit where these were.
- **The badge is cheap to draw**: `Document::historyCounts` (`UndoTree::chainCounts`)
  walks pointers only, because the toolbar repaints ~30 times a second during
  playback and building the whole history list (strings and all) each time would
  scale with the project's age.
- **Clips show whether a timbre EQ is on** (the EQ tag, see *The EQ is a setting on
  the clip*) — the per-clip answer to "is that match still applied?".

**Undo/redo toast** (`App::toast`, `paintToast`, expiry in `onTimer`): a
transient badge, centred under the *tracks pane*, naming what just moved — *"Undone:
Match timbre of 23 clips to their average"*. It fires on **every** undo and redo
rather than trying to classify which edits are visible: a heuristic for "was that
change on screen?" would be wrong sometimes, and always-accurate feedback beats
a badge that sometimes stays silent when it mattered. "Nothing left to undo" is
reported too — that's the case most easily mistaken for a broken key. The
description comes from `undoDesc()` before undoing and `redoChildDesc(branch)`
before redoing; selection-history undo (which short-circuits ahead of document
undo) says *"Undone: selection change"*. The badge is measured with
`DrawText DT_CALCRECT` using the same flags it is drawn with, not
`GetTextExtentPoint32` — the two disagree by a pixel or two on overhang, and a
box one pixel short makes `DT_END_ELLIPSIS` eat the last word, which turns
"Nothing left to undo" into a different message.

**Where it sits.** Below the toolbar, so it never covers the Undo button being
clicked repeatedly — and below the *tracks pane* as well (`rcTimeline.bottom`),
because that pane is only as tall as its tracks: with one track it is a thin strip
directly under the toolbar, and a badge placed at `rcTransport.bottom` covered the
ruler and the whole lane. Most toasts are *about* the timeline ("won't fit — hold
Shift…", "Added 'x' to Track 1 at 0:10.00"), so landing on top of the clip they
are explaining is the one place they must not be. Floating over the top of the
library instead costs nothing: it is a scrolling grid and the badge is gone in a
couple of seconds. In the full-window editor it stays at `edToolbarH`, which is
that view's toolbar.

## Unsaved-changes guard

`Document` remembers the undo node that was current at the last save/load/new
(`savedNode_`) *and* the selection at that moment (`savedView_`), both set by
`markSaved()` in `init`/`saveProject`/`loadProject`. `isModified()` is
`undo_.current() != savedNode_` **or** the selection differing from
`savedView_`, so undoing back to the saved state clears the dirty flag and
redoing away re-sets it — no separate dirty bit to keep in sync with the history
(see *Project view state* for why the playhead is excluded). The UI shows a `*`
in the title bar while
modified (refreshed from `onTimer` when the flag flips) and calls
`App::confirmDiscardChanges()` — a Yes/No/Cancel *"Save changes…?"* box — before
any project-discarding action (`WM_CLOSE`/exit, `newProject`, opening another
project). Cancel aborts the action; Yes proceeds only if the save actually
succeeds.

### New Project (`App::newProject`, `IDC_NEWPROJ`, Ctrl+N)

`Document::init` does the document half — fresh `Project` with one empty track,
`undo_.init` so the old history is unreachable (undoing into the discarded project
would resurrect clips the user just threw away), and `markSaved` so a new project
doesn't start dirty. The UI half is everything in `App` that *pointed into* the
old project and would otherwise name something that no longer exists: preview and
playback state, both selections and the selection-save, the hover ids, scroll
offsets, the clip-editor overlay, any drag in progress, `matchRefClipId` (a clip id,
and ids only mean something within one project), and the noise captures. It is one
routine, `App::resetForAnotherProject`, shared by New and Open: Open used to reset its
own shorter list and skipped closing the full-window editor, which then showed
whichever clip of the opened project had the same id — ids start at 1 in every
project. Open resets after a successful load (a failed one changes nothing) and then
restores the selection and playhead the file saved. Session **preferences**
deliberately survive — effect options, ripple mode — because they describe how the
user works rather than this project.

`rate` is restored from `App::nativeRate` (the device rate, floored at 48 kHz,
captured at startup). `rate` follows whatever project is open, so without that a
new project would silently inherit the sample rate of a 44.1 kHz project loaded
earlier and decode every subsequent import at it.

**There is deliberately no separate "Close Project".** The app has no
documentless state — the library and timeline *are* the window — so closing a
project could only ever mean being left in front of an empty one, which is what
New Project already does. A second menu item doing the same thing would suggest a
difference that doesn't exist.
