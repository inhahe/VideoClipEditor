# Video Clip Editor — Design

Native-Windows video clip editor: C++20, Win32 API only (no dialog resources — all
UI is `CreateWindowW` + owner-drawn painting), Media Foundation to decode and encode,
Direct3D 11 only as a fallback decoder, WIC for still pictures, WASAPI for sound. No
external libraries. Built with CMake + MSVC; the exe lands in `bin/VideoClipEditor.exe`.
`README.md` is the user-facing doc — keep it in sync with behaviour changes.

It began as a fork of Audio Clip Editor (`../audio editor`, at its v0.49.8): the
library of cards, the tracks and their snapping and ripple, the undo tree and History
window, the launch hand-off and the file association all came from there and work as
they did. What is new is everything about pictures, and the model under it: a clip is
no longer audio held in memory but a list of stretches of files on disk.

## Module map

| File | Role |
|---|---|
| `model.h` | `kRate` (the one time base), `Source` (a file the project uses), `Segment` (a stretch of one source; `muted` silences its sound only), `segs::` (normalize, slice, cut, setMuted, locate — every clip edit is made of these), `Clip` (a name, a volume, a segment list), `PlacedClip`, `Track` (clips, `muted`, `hidden`, gain, the lane arithmetic `gapBefore`/`ripple`/`overlaps`), `VideoFormat` (the timeline's picture: size and frame rate), `Project` |
| `timebase.h` | Pure: project frames ↔ Media Foundation's 100 ns ↔ a frame grid (`gridStart`, `gridIndex`, `snapToGrid`, `gridStep`), timecodes, frame rates as text |
| `plan.h` | Pure: what plays — a clip's or the timeline's pictures as `VideoSpan`s (the top track in front, an audio clip transparent, a hidden track skipped) and its sound as `AudioSpan`s (every unmuted track mixed, at clip × track × mix volume) |
| `media.{h,cpp}` | `probe` (what a file holds), `Reader` (frames at a time, scaled, upright, exact; software decoding first and Direct3D 11 for what software can't decode), stills through WIC, `fitSize`/`scaled`/`blitFit` |
| `mp4.h` | Pure: where an MP4/QuickTime file's first audio and video tracks start, from their edit lists, which Media Foundation ignores |
| `decoder.{h,cpp}` | A file's sound decoded whole to stereo float at `kRate`, sample 0 at the file's time 0 |
| `mediastore.{h,cpp}` | The background loader: each source's sound and waveform, and its thumbnails and frame times, read on two worker threads (a lane each) and handed to the UI thread (`SourceMedia`) |
| `videoplayer.{h,cpp}` | The viewer's decoding, on a worker thread: decodes ahead while playing, quick-then-exact while paused or scrubbing |
| `videoexport.{h,cpp}` | `VideoWriter` (H.264 + AAC in MP4 through the Sink Writer), `render` (a timeline or clip, frame by frame, with its mixed sound), `Exporter` (render on a thread) |
| `encoder.{h,cpp}` | Sound files: WAV (manual RIFF; 16/24-bit PCM, 32-bit float) and MP3/AAC/WMA through the Sink Writer |
| `engine.{h,cpp}` | WASAPI playback, unchanged in design from the audio editor; `TimelineSource` mixes `TimelineSegment`s, each now an offset into a source's sound with a fade at each end |
| `undo.h` | Snapshot-based undo **tree**: every edit stores a full `Project` copy (a few KB: no media in it); redo with branch picker; `chain()`/`gotoNode()` for the History window; `allNodes()`/`rebuild()` round-trip it through the project file |
| `document.{h,cpp}` | Owns the `Project`, the source registry (outside the undo tree), the undo tree and `ViewState`; every edit commits a step; the `.vcep` file |
| `waveform.{h,cpp}` | GDI oscilloscope: per-column min/max envelope zoomed out, sample trace zoomed in |
| `dialogs.{h,cpp}` | Built-in-code modal dialogs: text prompt, sound export, video export, the project's picture, progress with Cancel, volume, history, project open/save, the hand-off's waiting window |
| `volume.h`, `layout.h`, `transport.h`, `selhistory.h`, `snap.h`, `placement.h`, `launch.h`, `handoff.{h,cpp}`, `assoc.{h,cpp}`, `folders.h`, `exepath.h`, `appicon.h` | As in the audio editor (pure geometry, decisions and state machines kept out of `ui.cpp` for the selftest; the launch, hand-off and association machinery). `layout.h` gained `editorToolbarWidths`, `editorContent` (the editor under its toolbar: viewer, the ruler's line of text and its tick band under it, the lane, the fine-tune strips — the lane keeps its floor before the viewer keeps its own, and nothing turns inside out in the smallest window), `tickSeconds` (both rulers' tick step) and the toolbar's Export button |
| `ui.cpp` | The main window: `App`, layout (library, viewer, timeline), painting, hit-testing, menus, drags, the full-window clip editor, playback and viewer wiring, exports |
| `main.cpp` | `wWinMain`: `--selftest`, `--dialogtest N`, or `runApp(args)` |
| `selftest.cpp` | Headless `--selftest`; writes `bin/selftest.log` |
| `resources.rc`, `app.ico`, `project.ico` | The manifest and the icons; `art/make_icon.py` builds the icons from the Noto Emoji clapper board in `art/` (Apache 2.0, `THIRD-PARTY-NOTICES.md`) |
| `tools/make_test_media.py` | Test videos (frame-numbered, rotated, 29.97, HEVC, a phone photo) for working by hand; the selftest makes its own and needs none of these |

## Starting with files

`VideoClipEditor.exe "show.vcep" "pickup.wav"` — what Explorer runs on a double-click,
"Open with" or a drop onto the exe — opens the project and adds the media files to it
as clips (`App::openLaunchRequest`, via `launch::parse`). It runs from a message
posted after the window is shown, so a project that fails to load is reported over the
app rather than before it exists, and paths are made absolute as the request arrives
(`launchFiles`): the project path is kept (title, Save, where exports default to), and
a relative one would change meaning with the working directory, which a file dialog
can move before the request is opened. Opening shares `openProjectPath` with
*File ▸ Open Project*, and adding shares `addMediaPaths` with *Add Media*, which names
any file that won't decode — several can arrive at once.

**Where the project dialogs start.** `setProjectPath` — which every project opened or
saved passes through, however it came (Open Project, a double-click, the taskbar's
recent list, a hand-off from another copy, the open project's own file reached under a
new name) — remembers its folder in `HKCU\Software\VideoClipEditor\LastProjectFolder`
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
    copies knows which one to bring forward. The message — the registered `VideoClipEditor.HandOff`, whose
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
    (`StartupLock`, `Local\VideoClipEditor.Startup`) from the top of `runApp` until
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
  clip a dialog edits, an export about to start, the selection a menu was opened on —
  and swapping the project under it would aim its result at the new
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
  else the file's first four bytes, `VCEP`), so one reached by an 8.3 short name
  (`SHOW~1.ACE`) or kept as `show.vcep.bak` opens as a project rather than failing as
  media. `launch::parse` takes the test as a parameter, so the selftest checks the
  rules without files.

`main.cpp` splits the command line with `CommandLineToArgvW` and matches switches
exactly. It used to look for "--selftest" *anywhere* in the raw command line, so a
project whose path merely contained that text would have run the test suite instead.
`--dialogtest` keeps both of its forms: `--dialogtest1sel` and `--dialogtest 1 sel`.
`exepath.h` is the one place that knows where the exe is (long paths included), for
the association and for the selftest's log.

**The association is opt-in** — *File ▸ Open .vcep projects with this app when
double-clicked* — because it changes how Windows behaves outside the app.
`assoc::registerProjects` writes a ProgID (`VideoClipEditor.Project`: a description and
`shell\open\command` = `"exe" "%1"`), points `.vcep` at it, and lists it under
`.vcep\OpenWithProgids`, all under `HKEY_CURRENT_USER`: no administrator rights, no
other user affected. Project files get the project icon, a page with the clapper board, so
they don't look like the program (`DefaultIcon` = `"exe",-2`: by resource id, not by
position, so the icons' order in the exe can't change which one is shown). At
startup a copy that finds its own registration out of date — made by an earlier build,
without the icon — writes it again (`assoc::refreshRegistration`; it reads two values,
writes only when something differs, and nothing at all when this copy isn't
registered), since the item shows ticked and nothing else would. It
remembers what `.vcep` opened with before (`PreviousDefault` under the ProgID — not
overwritten by registering twice), and it is all or nothing: if any write fails, what
was written is taken out again, so the menu can never show it working next to a
message saying it didn't. `unregisterProjects` removes the ProgID and hands `.vcep`
back to what it opened with before (or clears it), but only if `.vcep` still names our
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
bitmaps below 256, PNG at 256. The project icon's clapper board takes a larger share of
the page below 32 px, where the page's edges take up more of it. `resources.rc` names the `.ico`
files and the manifest as its dependencies (`OBJECT_DEPENDS`), which a dependency scan
of `#include`s wouldn't find.

**Recent projects** (`SHAddToRecentDocs`, from `App::setProjectPath` whenever the
project's path changes: opened, saved under a new name — not on every save, since each
call writes a shortcut on the UI thread). That one call feeds Explorer's recent files and the *Recent* category of
the taskbar button's jump list; the jump list shows only file types the app is a
registered handler for, which is what the association above makes it (its ProgID in
`.vcep\OpenWithProgids`, its command naming this exe), so with the item unticked the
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
ticking says so and how to change it (*Open with ▸ Choose another app ▸ Video Clip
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
`Applications\VideoClipEditor.exe` one Windows makes when the exe is picked under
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

- **One time base.** Every position and length — in a clip, on the timeline, into a
  source — is a count of audio frames at `kRate` (48 kHz). Sound edits stay
  sample-accurate and the timeline arithmetic (snapping, ripple, overlap) never mixes
  units. Video frames are found from it (`timebase.h`), never the other way round:
  frame k of a grid starts at `round(k · kRate · den / num)`, and `gridIndex` is the
  exact inverse (checked at eight common rates for 20 000 frames each). Media
  Foundation's 100 ns times convert at the edges (`tb::toHns`/`fromHns`).
- **Sources are read, never written.** A clip is a list of `Segment`s — stretches of
  files — and every edit (crop, delete, mute, a new clip from a range, a still's
  length) rewrites the list (`segs::`), never a file. The only files the app writes
  are the ones the user names: projects and exports.
- **Media is not project data.** What has been read of a file — its sound, waveform,
  thumbnails — lives in `MediaStore`, keyed by source id, outside the undo history and
  the project file; it can always be read again. A `Project` snapshot is ids, names,
  numbers and segment lists, so an undo step costs a few KB and the whole history goes
  into the project file by default.
- **Sources are registered once and kept.** `Document::sources()` is append-only for
  the life of the project: no undo removes one, so a clip brought back by undo finds
  its file still known, and *Locate* (`relinkSource`) fixes a moved file in every state
  of the history at once. The same file added twice (path, size and time) is one source.
- **No dangling pointers into containers.** Clips, tracks and sources are found by id
  at use time, never held as pointers across mutations; a modal menu or dialog copies
  out what it needs first.
- **An id is never handed out twice in a session.** Undo, redo and History jumps
  restore a whole `Project`, but `Document::restore` carries `nextClipId` /
  `nextTrackId` forward, and `loadProject` raises them past every id its history uses.
  The media store and the viewer's pictures key on these ids, so a reused one would
  show another clip's media.
- **Five threads, one owner.** The UI thread owns all the app's state. The audio
  thread owns the engine's device objects; the loader (`MediaStore`), the player
  (`VideoPlayer`) and an export (`Exporter`) each own their own Media Foundation
  readers. None of them touches the `Project`: each is handed immutable inputs (paths,
  a `Picture`, a `Job`) and hands results back through a locked queue and a posted
  message (`WM_APP_MEDIA`, `WM_APP_FRAME`), or an atomic the UI polls. At exit the
  workers stop before the engine, and all of them before `media::shutdown` and
  `MFShutdown`, since they hold Media Foundation and Direct3D objects.
- **The UI thread is a single-threaded COM apartment; the audio thread a
  multithreaded one, and it owns every WASAPI object.** `mfio::startup` initialises
  the UI thread as an STA (with `COINIT_DISABLE_OLE1DDE`, as the shell's documentation
  asks; a thread already in the MTA is a mistake it asserts against, and it undoes only
  an initialisation that succeeded), as Windows expects of a thread with windows: the shell calls
  it makes (`GetOpenFileName`/`GetSaveFileName`, `SHAddToRecentDocs`) assume one, and
  OLE drag and drop or the clipboard would need it. Media Foundation's Source Reader and
  Sink Writer work in either apartment; the workers that use them join the MTA.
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
    when the engine can't run at all (COM, the enumerator). Meanwhile playback runs on
    a **silent clock** (`advanceSilently`): woken every 10 ms while a source plays (and
    at once by `play`/`resume`, which signal the loop's event), the loop moves the
    source on by the time that has passed — rendering it into a scratch buffer, so a
    source's own end is reached and reported as it would be — and `position()`, having
    no device clock, answers the source's position. Closing a stream that had a device
    disarms the silent clock, so when a device goes it starts afresh rather than making up
    the whole time since it last ran; the retries made while none will open leave it
    running. The pictures follow it as they
    follow a device, and the sound is heard from wherever playback has got to once a
    device opens. A stall of more than a second (the machine asleep) moves it on by a
    second, not by the whole gap. (The audio editor waited where it was instead; with
    pictures to show, silence is the better answer.) `init(err, false)` runs the engine
    without ever opening a device, which is how the selftest reaches this path.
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


## Media files (`media.{h,cpp}`, `mp4.h`, `decoder.cpp`)

### What a file holds — `media::probe`

A Source Reader opened plainly (no processing) lists the streams: the first video
stream's size (its minimum display aperture where it has one — 1080p H.264 is stored
1088 high), pixel aspect, frame rate and rotation, whether there is sound, and the
duration (`MF_PD_DURATION`). A video stream with no size is dropped (cover art some
containers expose). What Media Foundation can't open is tried as a picture through
WIC. `Info::width/height` are the picture as shown: square pixels, upright. Adding a
file probes it on the UI thread (fast: no decoding); reading it is the loader's job.

### Upright pictures

`MF_MT_VIDEO_ROTATION` is how far the stored picture turns clockwise to stand upright
(a clip tagged by ffmpeg's `-display_rotation 90`, a quarter turn counter-clockwise,
reads 270). The **advanced video processor** the readers use rotates by itself, and
then takes the frame size it is asked for as the upright one — found by experiment
while writing this, checked corner by corner against ffmpeg's own autorotation. So
`configure` asks for the upright size, and turns frames itself only if the processor
doesn't: asked for no size, a processor that turns quarter turns reports a swapped
size, which is how that is told apart. (A half turn can't be told that way; one that
turns quarter turns turns those.) Stills: the EXIF orientation (`System.Photo.Orientation`,
1–8) through `IWICBitmapFlipRotator`, mirrored ones included.

### Frames at a time — `media::Reader`

A reader decodes one file at one size: frames fitted into a box (shape kept, never
enlarged, both sides even), BGRA, top-down. The Source Reader scales them
(`MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING`), so a thumbnail costs a decode
but not a full-size copy; where it won't, frames come full size and are scaled in
software (`scaled`: area-averaging down, bilinear up).

**`frameAt(t)` is exact**: the frame showing at source time t — the last one starting
at or before it (within 0.5 ms; times converted between clocks land a fraction of a
millisecond off), the first one before the first. It decodes forward when t is just
ahead of where it is (under 1.5 s), and otherwise seeks to the key frame before t and
decodes forward from there, stepping further back when a seek lands after t. Calls at
increasing times — playback, an export — therefore cost one decoded frame each, with no
seek. Past the last frame the last one stays, and asking for it again doesn't seek
again (a cursor resting at the end asks every tick).

**The frame after decides.** Which frame shows at t is only known once the frame after
it has been read: a frame's reported duration is the nominal one, which in a variable-
frame-rate file is not where the next frame starts. So the frame read past the one
returned is kept (`pending`) and settles the next call (`settled`); in steady playback
that costs nothing extra, the frame read ahead being the next one returned, and after a
seek it costs one frame. The same frame says until when the one returned shows
(`shownUntil`: its start, or "to the end" for the last frame), which the player uses
rather than the returned frame's duration — a file that stores none (MKV, WMV) gets the
nominal one, short of the next frame in a variable frame rate, and the player took a
frame that ended before the time asked for to be the file's last and held it to the
span's end, freezing the picture.

**No frame-rate conversion.** The advanced video processor converts frame rates: given
a variable-rate file it re-times the frames onto the file's nominal (average) rate,
dropping and repeating frames to do it — measured on a file of 40 ms then 20 ms frames,
which came out every 26.7 ms. A phone's video would have played and exported with its
frames shuffled by up to a frame. `keepFrameTimes` finds the processor in the reader's
transform chain (`IMFSourceReaderEx::GetTransformForStream`, category
`MFT_CATEGORY_VIDEO_PROCESSOR`) and sets `MF_XVP_DISABLE_FRC` on it after every output
type is set; scaling and rotation are unaffected. The selftest makes a variable-rate
file by re-muxing its own constant-rate one with irregular times (no re-encoding:
Windows' encoder re-times what it is given) and checks every frame comes back at its
own time — 28 of 30 came back wrong without this.

**`keyFrameAt(t)`** is the quick answer: the frame a seek to t lands on, without the
frames between. On long-GOP 4K footage that is ~20 ms against ~2 s for the exact frame,
which is what makes scrubbing and thumbnails usable. Afterwards `frameAt(t)` decodes
on from there with no second seek, however far: `landedFor` remembers the time the
last seek was made for, and up to it forward is the shortest way. **`reachable(t)`**
says whether `frameAt(t)` needs a seek at all, so the player only takes the quick
path when it is quicker.

**Software first; Direct3D 11 for what software can't decode.** Measured while this
was written (Ryzen + NVIDIA, Windows 11): software decoding was faster for playing on
— 4K HEVC at 11 ms a frame against 17 on the GPU, 4K H.264 at 15 against 22, 1080p
about even — because a frame on the GPU has to come back to be drawn and encoded, and
that copy waits for the GPU every frame. The GPU only won HEVC seeks. So `open` tries
software, and tries the shared Direct3D 11 device (`media::startup`, one per process,
multithread-protected) only when software can't open the file or produce a frame —
a codec whose only decoder is hardware, as HEVC is on many PCs. A GPU path that kept
frames on the GPU (a Direct3D viewer) would change that balance; see `known-issues.md`.

### Where a track starts — `mp4.h`

Media Foundation reports each sample's time on its track's own media timeline and
ignores MP4 edit lists. Two edits are near universal: a video track with B-frames
starts a frame or two in (the decoder's reorder delay — 66.7 ms at 30 fps), and an AAC
track starts with the encoder's priming samples (1024 or 2112), which the edit list
skips. Taken as Media Foundation gives them, the first frame showed 67 ms late and the
sound ran 21 ms early, 45 ms apart in all — measured on ffmpeg's output with a beep
placed on frame 30. `mp4::read` finds the `moov` box (wherever it is in the file),
and for the first video and the first sound track takes the first edit's media time,
less any empty edit (a delay) in front of it, in each track's own timescale. Every time
`media` hands out is corrected by it (`Info::videoOffsetHns`, `audioOffsetHns`): the
reader subtracts it from frame times and adds it to seeks, and `decodeFile` places
the sound so sample 0 is time 0 — priming dropped, a late start padded with silence.
Other containers are taken as Media Foundation gives them. The parser is pure and
bounds-checked; the selftest feeds it boxes it builds (v0 and v1 lists, an empty edit,
a damaged size).

### Stills

A picture is a source with pictures, no sound and no length (`Source::frames == 0`):
a clip of it lasts `kStillDefaultFrames` (5 s) to begin with and as long as its
*Picture length…* says after. The reader decodes it once, upright and fitted
(`WICBitmapInterpolationModeFant`), premultiplied so transparency comes out over black,
and answers every time with that one frame.

A still never gives the project its picture: the first *video* does (`formatFrom`,
which `effectiveFormat` uses too) — a camera's 6000 × 4000 is no size to make a video in
(Windows' encoder refuses it) and a photo has no frame rate. A still's segments are kept
plain (`Document::canonical`, wherever a clip's segments are set): start 0, unmuted, and
neighbouring pieces of one still joined, since every frame is the one picture and there
is no sound. Deleting the middle of a still's selection so leaves one shorter still,
which keeps its *Picture length…* (`isStillClip` wants one segment), and muting it
changes nothing (no history step). *Mute sound in selection* — the clip's menu and the
editor's button — is greyed where the selection has no sound, and whether it is already
muted is judged only where it has (`selectionSound`).


## Reading files in the background (`mediastore.{h,cpp}`)

`MediaStore` reads each source the project uses in two lanes, each a worker thread
taking sources in the order asked: the **sound** lane decodes the sound whole at `kRate`
with its waveform (`PeakCache`); the **pictures** lane makes thumbnails and reads the
frame times. Playback and export need the sound of every file they use, and with one
lane a file's sound waited behind every earlier file's thumbnails (on long 4K footage,
seconds each); an export now waits only for the sound (`audioDone`). Results go into a
locked queue and the window is posted `WM_APP_MEDIA`; `drain()` on the UI thread moves
them into the `SourceMedia` records, which only the UI thread reads. A source is
*Ready* once both lanes are done with it; a card shows *Reading…* until then, and fills
in as thumbnails arrive (posted in batches every 250 ms).

**A sound that can't be decoded** (a codec Windows lacks, a damaged stream) is kept as
`soundError`, the reason: the source is otherwise Ready, and its strip says *Sound
can't be read: …* where the waveform would be, rather than an empty strip and silent
playback with nothing said. Both lanes look into the file, so either may find it
unreadable; each marks only its own part done, so the pictures failing (a video codec
that isn't installed) leaves the sound still to come, and an export waits for it.

**Thumbnails are key frames first.** One every half second, or 300 across the file if
that is sparser — each a `keyFrameAt` seek, kept only if it is a new frame (`pts` higher
than the last). Where key frames are further apart than the step, several times land on
one; a `media::KeyProbe` finds where each would land without decoding (a seek and the
stored time of the first compressed sample read after it, from a reader with no
decoder), and a time landing where the last did isn't decoded again — on a 2-minute 4K
screen recording with key frames 10 s apart, 12 decodes instead of 240. That pass is quick whatever the file (on 4K footage an exact decode of
every target would take longer than the footage lasts), and the source is *Ready* once
it is done. A file whose key frames are far apart gets few distinct ones that way; where
fewer than 70% of the targets came out distinct, a second pass decodes forward through
the file once and replaces them with the exact frames (`Result::replaceThumbs`) — only
where it is one pass forward (the step within the reader's forward reach,
`media::kForwardHns`: 7.5 minutes of video at most), where decoding the whole file is
estimated at under 20 s (from the time the key-frame pass's own decodes took, which
overstates it; with none to go by, it is tried), and given up, the key frames kept, if
it runs past 20 s all the same. `thumbAt(f)` picks the nearest by time. 160 × 90 at
most, about 57 KB each.

**Frame times.** Between the two passes the loader reads where every frame starts
(`media::frameTimes`): for an MP4 / QuickTime file, from its sample tables
(`mp4::videoTimes`: `stts` the decode times, `ctts` the offsets to when each shows), in a
moment however long the file; for anything else, the compressed samples' presentation
times, read without decoding but read all the same — the whole video stream from disk,
minutes for an hour of 4K on a hard disk. Sorted (B-frames are stored out of order) and
corrected by the edit list. Tables that don't add up (a count past what is there, or not
covering every sample) give nothing, and the samples are read instead; so is a
fragmented file (an `mvex` box), whose tables hold its first fragment's samples, or none. `SourceMedia::frameEdges(f)` gives the frame
showing at a source frame and where the next one starts.

**Generations.** `clear()` (another project opened) and `stop()` bump a generation;
the workers check it between thumbnails, and between blocks of a sound being decoded
(`mfio::decodeFile`'s `keepGoing` — an hour's sound takes seconds), and abandon their
job; anything finished for an older generation is dropped at `drain()`. A file that
can't be read is `Failed` with the reason, which the card shows with *right-click ▸
Locate…*; `request(s, true)` reads a relinked source again. Each request of a source
has a **serial**, and `drain()` drops results for an earlier one: a reload while the old
path is still being looked into would otherwise take the old path's "isn't there" for
the new one's.

What the store holds is the media of every source the project's clips use —
`App::requestMedia()` asks for any it hasn't (after an open, an undo that brings a clip
back, a relink). Nothing is ever dropped while the project is open, so a project of many
long sources holds all their sound in memory (see `known-issues.md`).


## Clips are lists of segments (`model.h`, `segs::`)

A `Clip` is a name, a volume and a `std::vector<Segment>`; its length is theirs
together. Edits are list operations, each ending in `normalize`, which merges
neighbours that continue each other (same source, contiguous, same mute) and drops empty
ones — so a cut that a later edit put back leaves no join, since a join is where
playback fades the sound out and in:

| Edit | Operation |
|---|---|
| Crop to selection | `slice(segs, b, e)` |
| Delete selection (close gap) | `cut(segs, b, e)` — refused for the whole clip ("delete the clip") |
| Mute / unmute sound in selection | `setMuted(segs, b, e, on)` — length and pictures unchanged |
| New clip from selection | a new clip of `slice(segs, b, e)`, at the source clip's volume, inserted after the source clip and the run of clips right behind it that lie inside it (`afterPieces`) |
| Picture length… (a still) | the one segment's length, snapped to the project's frame grid |

`Document::setClipSegments` commits one of these as one step (none when the list comes
out the same), and `refitPlacements` gives every placement of the clip its new length.
A placement that **grew** (a still made longer) into the next clip on its track pushes
that clip and everything after it along by the overlap, so nothing overlaps and the
later spacing is kept.

**Edges fall between frames.** A selection's edges snap to the frame edges of the file
the clip plays at that point (`App::clipFrameEdges`, `snapClip`): the file's own frame
times once the loader has read them, exact even for a variable frame rate, and its
nominal rate's grid until then (never where the index says there is no frame) — and
never out of the segment the edge is in: `clipFrameEdges` ends a frame at its segment's
edge, so snapping, frame steps and the fine-tune ticks all stop there. So a cut
never splits a frame, and a stretch of sound alone keeps every sample — past a file's
last frame too, where its sound runs on (`frameEdges` says there is no frame there: the
last lasts as long as the one before it). Before pictures that start late, the stretch up
to the first is a frame of its own, so a step on from the start lands on the first
picture. Frame steps (`,` `.`) and the fine-tune strips' frame ticks go by the same edges; in a
sound-only tail a step goes by the file's nominal grid (`clipFrameEdges` with `useIndex`
false), so it keeps the file's rhythm rather than the project's. Timeline positions — drops, moves, the
playhead, a typed gap — snap to the project's grid (`snapTimeline`); a snap onto a
neighbour's edge is exact, and wins.


## What plays (`plan.h`)

Playback and export are both driven from these lists and nothing else, so what is
seen and heard in the app is what an export writes.

- **Pictures.** `clipVideo(clip)` is a clip's segments of sources with pictures, in
  clip time; a sound-only segment leaves a gap — an audio clip is transparent — and a
  mute doesn't split a span. `timelineVideo(project)` composes the timeline top track
  first: each track's spans, less what tracks above it already cover
  (`uncovered`/`cover` over sorted intervals). So a track in front covers the ones
  behind it **only where it has pictures** — a gap in it, an audio clip on it, or a
  hidden track shows what is behind. Between spans the picture is black.
- **Sound.** `timelineAudio(project)` is every placement on every unmuted track,
  segment by segment, unmuted segments of sources with sound only, each at clip × track
  × mix volume; overlapping sound is mixed. `clipAudio(clip, gain)` is a clip's own, at
  its volume — the mix volume reaches only the mix.
- **The engine's form.** `App::segmentsFor` turns `AudioSpan`s into `TimelineSegment`s:
  the source's sound buffer (null while it is still being read: the segment is silent
  but still counted, so segment *i* is span *i* when volumes are handed over), the offset
  into it, and a **2 ms fade at each end**. Every segment begins and ends at a cut —
  a clip's edges, the joins a deleted range leaves — and sound cut off mid-wave clicks;
  2 ms is too short to hear as a fade. Past the end of a source's sound (sound shorter
  than its pictures) a segment is silent.


## The viewer (`videoplayer.{h,cpp}`, `App::updateViewer`)

**What it shows** (`viewerTarget`), first match wins: a selection edge being dragged
(the frame at the edge — where the cut will be); the full-window editor's clip at its
cursor; the timeline while it plays or when no clip is active; else the active clip
(the one last played, stopped or clicked) at its cursor. Its header names it with a
timecode at its frame rate (the clip's file's, or the project's).

**Pictures** (`VideoPlayer::Picture`: spans, the files they come from, a length) are
rebuilt from `plan.h` when a fingerprint of what they are made of changes (the clips'
segments, placements, hidden tracks, the sources' paths). `updateViewer` — from every
timer tick and before every paint — tells the player only when the picture, the
playing state or a jump changes (`viewerJumped`, set by seeks and plays): while playing,
the player follows the clock by itself, through `frameFor(t)`.

**Playing**, the worker decodes ahead of the playhead — six frames, half a second at
most — into a queue of `{start, end, frame}`; `frameFor(t)` drops what has passed and
returns the frame for t. The clock is the engine's *heard* position, the same one the
playhead uses, so the pictures follow what is heard rather than what was rendered.

The newest frame decoded is the newest picture there is, even when its time has
passed, so a decoder slower than the video — 4K at 60 fps in software — drops frames
rather than freezing. Two places keep that rule, and each makes the frame the one shown
(`lastShown_`), until a newer one is out: `frameFor`, for the last of the frames whose
time passed while queued; and the worker, for a frame out after its time (the clock
passed it during the decode), which it never queues — it clears the queue and decodes
the next for where the clock is now. So nothing queued has passed when the worker
looks, and it just follows the queue, or with nothing queued starts at the clock.
Without either rule the picture stays on one frame while the sound plays on. How
*many* frames a slow decoder shows is another matter: on the way to each it decodes
forward through the frames skipped (`known-issues.md`).

The selftest plays at 1000 times the video's speed, where every frame is late, two
ways, 1.5 s each. A frozen picture shows none; a moving one as many as there were to
show, which depends on how busy the machine is, so each run is measured against what
there was — at least a third of the pictures the worker produced
(`producedForTest`), or of the asks: each picture slowed by `slowDecodingForTest(20)`
and asked for every millisecond — about 48, none without the worker's rule — and the
decoder at its own speed asked every 15 ms as the window does — about 95, none without
`frameFor`'s. A picture is a frame pointer other than the last, as the window tells.
The asks are paced by a high-resolution waitable timer and paused between, not spun,
so the pace is the test's own and the decoder keeps its core: the small test video's
own decodes run from well under a millisecond to several.

**Paused or scrubbing**, it decodes the one frame asked for: first the key frame
(`keyFrameAt`, quick) when the exact frame is a seek away, posted at once, then the
exact one — unless the key frame starts at the very time asked for. A key frame's own
duration doesn't say it is the frame there (a stored duration may be the nominal one,
short of the next frame); the frame after it does, and reading that is the exact pass. A newer request in between drops the older one, so scrubbing shows key
frames as fast as they decode and the exact frame where it stops.

Readers are kept per source and path, the six least recently used open. A source id
names a file only within a project — another project's source 1 is another file — and
a located source keeps its id with a new path, so a reader is found by both, and so is
a file that wouldn't open (`problem(id, path)`, the reason, which the viewer says
instead of showing black without a word). Locate also calls `reload(id)`, which closes
the source's reader and forgets its problem: the file may have been put back where it
was. Another project calls `forgetAll()`, which closes every file at once and drops
what is shown (the worker wakes for it even with nothing to show; left the old picture,
it would decode it again and reopen the files), so the old project's files aren't left
open.
Readers decode to fit the viewer's picture area, and a new size reopens them — so the
window tells the player a new size only once a resize has settled (`kBoxTimer`, 300 ms
after the last change). At the very end of what is shown (where
a played-out timeline rests) the last frame stays up.

**Its controls**: a scrub bar under the picture (the whole of what is shown, its
selection marked; dragging seeks, snapped to frames), and buttons for the start, a
frame back, play/pause, a frame on, the end; clicking the picture is play/pause. `,`
and `.` step a frame anywhere, `←`/`→` in the editor. A frame step pauses first.

**Layout.** The library and the viewer share the space above the timeline, the
viewer on the right; the splitter between them (`Mode::SplitDrag`) sets
`viewerFrac`. The window's minimum width holds one card beside the narrowest viewer.
In the full-window editor the viewer takes most of the height above the clip's lane.


## Export (`videoexport.{h,cpp}`)

**`VideoWriter`** is the Sink Writer: H.264 at the chosen bit rate (High profile),
AAC at 96–192 kbps, in MP4. Frames go in as RGB32 with a positive default stride —
top-down, as they are kept; RGB is otherwise taken as bottom-up and the video comes
out upside down — and the Sink Writer converts them for the encoder. It opens with the
graphics card's encoder allowed (`MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS`), then
without, then without the profile, since an encoder that refuses one setting has
refused only that. `abandon()` releases it and deletes the file.

**The default size fits the encoder.** `exportDefaults` makes the project's (or a
clip's) size one Windows' H.264 encoder takes (`vexport::fitEncoder`: 4096 a side and
level 5.2's 36,864 macroblocks — 4096 × 2304 — at most, the shape kept, even). Measured
here: the graphics card's encoder took up to 4096 × 4096 but nothing wider than 4096,
and 5120 × 2880, 4608 × 2592 and 6000 × 4000 were refused outright; Windows' software
encoder, the fallback every PC has, takes level 5.2. A size typed into the dialog is
taken as it is, and the encoder's refusal says why.

**`render(job)`** writes each frame of the job's frame grid: black, then the span's
frame there (`frameAt`, exact, at the output size — decoding forward, one frame each)
fitted and centred (`blitFit`: black bars around another shape), then the sound for
that frame's time, mixed by a `TimelineSource` exactly as playback mixes it. A
`Job` carries everything (spans, paths, `TimelineSegment`s holding the sound buffers),
gathered on the UI thread. Measured in the selftest: 2 s of 480 × 270 in ~200 ms.
Its readers are opened to **enlarge** (`Reader::open`'s `enlarge`; the viewer's and the
thumbnails' never do): a picture smaller than the export comes out of the reader's
video processor at the export's size, scaled as it is decoded, a still once. Without
it `blitFit` scaled every frame in software (`media::scaled`): measured on 720p footage
exported at 1080p, 1.0 ms to decode and 26.2 ms to scale a frame, against 2.6 ms to
decode it straight to 1080p.

**From the window.** *Export Video* (Ctrl+E, the toolbar's Export) is the timeline;
a clip's menu exports the clip or its selection at the clip's volume, defaulting to
the clip's own picture (a portrait clip exports portrait). The dialog
(`dlg::videoExport`) offers the project's size and standard sizes **in the project's
shape** (a portrait project gets portrait sizes), frame rates, and a quality step that
fills in a bit rate (`suggestedKbps`: 0.07 / 0.12 / 0.2 bits per pixel per frame, in
500 kbps steps) or one typed in.

**Before writing** (`readyToExport`) it makes sure of the files it uses — which those
are is the spans' (`ExportUses`, `usesOf`): pictures on a hidden track, or covered by a
track in front, aren't shown; muted sound isn't played, and no sound is if the export
writes none. It waits for the sound it plays to be read (`waitForSound`, a progress
window the user can give up on), the sound coming from what has been read. It opens
the pictures it shows exactly as the export will — at the export's size, enlarging — and
closes them again (`vexport::unreadablePictures`, on a thread of its own behind a
progress window: `checkPictures`): only that tells for certain whether a file decodes (a
photo WIC can size but not decode, a decoder that fails on one file, an uncompressed
format no decoder lists). Then, if any part used can't be read, it names them and asks
before going on (`confirmUnreadable`, No the default): the export would come out black,
or silent, where they are, and otherwise nothing would say so until someone watched the
file. A video whose pictures can't be decoded is no reason to refuse its sound. What
changes after — a file moved, a drive unplugged — the export itself reports
(`Report::unreadable`), and those not named before are named after it
(`warnUndecoded`). The export runs on `Exporter`'s thread behind
`dlg::progress`, which polls it and keeps the window behind it disabled; Cancel stops
it.

**Files are replaced only when the new one is complete.** `VideoWriter` and
`mfio::encodeFile` write to a scratch file beside the destination
(`folders::scratchBeside`: the name with `.exporting` before the extension, which the
sound encoder tells the format by) and move the finished file into place
(`folders::moveIntoPlace`, `MoveFileEx` replacing). A cancel or a failure deletes only the
scratch file. The scratch file is the export's own and overwritten, so what a crash left
there is reclaimed by the next export; finished work is never left in it: where the
destination can't be replaced (open in a player), `mfio::finishExport` moves it to a name
of its own — "name (new)", numbered past any there — and says so; the export is
done all the same (its clipping and undecoded warnings follow). Only if that move fails
too is the work left in the scratch file, and the message says to move it before
exporting there again. The WAV writer checks every write, so a full
disk fails rather than leaving a short file that would be moved into place.

**An export never writes over the project's own files.** The default name for a
clip's export is the clip's name in its file's folder — for a clip named after its
file, the file itself. The default names are made fresh (`freshName`: "name (2)" and
on, past any file already there), and a destination that is one of the project's
sources — by path (`folders::samePath`: full paths, case aside), or by file identity,
which catches a short name, a link, or another name for the same share, asked only when the destination
or its scratch file exists (nothing else can be overwritten) — is refused,
saying why, and the dialog asked again. So is one whose scratch file is a source, as the
export overwrites that first (`mfio::exportScratch` names it, for the writers and this
alike). The identities are asked with a time limit (`folders::fileIdentitiesWithin`,
3 s), a drive or share at a time, each on a thread of its own (`folders::allWithin`): a
share whose server has gone away answers only when the network gives up, and would hang
the window, but holds up only its own paths; what isn't answered in time is compared by
path alone
(`askVideoExport`, and the same loop for sound). *Export Sound* writes the timeline's or a
clip's sound through `encoder.cpp`'s formats, mixed the same way (`renderSound`).

**Clipping is said.** The mix is clamped to full scale (`TimelineSource::render`), so
sound pushed past it — overlapping loud clips, volumes past 100% — is clipped in the
file with nothing else to show for it. `TimelineSource::peak()` keeps the loudest sample
before the clamp; after an export whose peak is past 1, `warnClipping` says by how many
dB, and what brings it back under: for the timeline, the mix volume that would fit
(rounded down, so it does), since it scales everything at once; for a clip, its own
volume when that is what took it over.


## The project file (`.vcep`)

One little-endian binary file, version 1:

```
"VCEP" u32 version
sources:  count, each { id, path, frames, flags (video|sound<<1|still<<2), width, height,
                        fpsNum, fpsDen, fileTime, fileSize }        -- only those used
clips:    count, each { id, name, gain, timestamp, segments { source, start, length, muted } }
tracks:   count, each { id, name, gain, muted, hidden, placements { clip, start, length } }
states:   count, each { nextClipId, nextTrackId, mixGain, format, clip indices, track indices }
history:  u8 present; if so: count, each { parent, lastChild, name } (state i), current node
current:  index of the live state     view: selClip, selStart, selEnd, playhead     "END!"
```

**Records are shared.** The clip and track tables hold each distinct record once (by
its bytes), and a state is a list of indices, so a history step that changed one clip
costs one clip record and a few indices. The history is therefore written by default;
*Store the edit history in project files* can turn it off.

**Saving** writes `name.vcep.saving` beside the project and swaps it in
(`folders::moveIntoPlace`, as exports do), so a save that fails part way leaves the last
good file; it then deletes what it wrote, the project being still in memory to save
again. The name is not a `.vcep`, so one left by a save that never finished (the power
gone between the write and the move) isn't offered as a project, and the next save
replaces it. **Loading** reads the whole file, checks every count against
what is left of it and every index against its table, and changes nothing unless all of
it is good. A damaged history (one that doesn't rebuild into a tree) costs the history,
not the project. Ids are raised past every id any state uses. Paths are kept as they
were; a file not found is the loader's to report, and *Locate* to fix.


## Volume: clip, track and mix

Three volumes, all linear gains held to 0 … `kMaxClipGain` (+24 dB), all
non-destructive settings rather than rewritten audio:

| Volume | Where it is | Applies to |
|---|---|---|
| **Clip** (`Clip::gain`) | the slider and % at the bottom of its card — one length on every card (`layout::cardMetrics`), the track headers' length, though a card is as wide as its clip is long | the clip wherever it plays: its card, *Export clip*, and every placement of it — a placement has no volume of its own |
| **Track** (`Track::gain`) | the slider in its header, under a "Volume 100%" line | its placements, in the mix |
| **Mix** (`Project::mixGain`) | **Mix volume** on the toolbar, by Play All | the whole mix — Play All and *Export* — on top of the other two |

In the mix a placement is heard at clip × track × mix (`Project::mixGainOf`, which
`plan::timelineAudio` applies, so playback and an export take it from the same list).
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
  box on a dragged 123.4% and pressing OK doesn't round it to the 123% displayed.
  Each box says what else sets the level heard, since in the mix three volumes
  multiply and only one is being set.

**Heard while playing.** A volume changed by any of these reaches the playing (or
paused) source within a tick, without re-arming it — see *Timeline playback*.

**Saved** with every state in the project file (see *The project file*).



## Transport bar layout (`App::layoutTransport`, `layout::flowTransport`)

The bar is four groups: transport actions from the left (**+ Add Media**,
**+ Add Track**, **⭳ Export**, **▶ Play All**, **■ Stop**), then the **Mix volume** (caption,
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
there; at 150% the four groups need about 2220 px, so the history group takes a
second row and everything else keeps the first. (Window size and position are
persisted in `HKCU\Software\VideoClipEditor\WindowPlacement`, so the default only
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
makes the pictures and waveforms crawl sideways and is markedly harder to read than an
occasional jump, so the view only moves when the playhead reaches a margin near an
edge, and then jumps by most of a screen.

**Manual scrolling wins — while the playhead is elsewhere.** Any hand scroll —
wheel, scrollbar, or key — and a `Ctrl`+wheel zoom clear `followPlayhead`, because
moving the view during playback means you have deliberately gone to look somewhere
other than where the playhead is; without this the next timer tick would haul the view
straight back and manual scrolling would appear broken while playing. It is re-armed
by starting or resuming playback and by clicking to move the playhead (statements
about where you want to be watching), and by the playhead itself being back inside the
view, clear of the paging margins (`layout::followTick`): scrolled a little with the
playhead still in sight, or scrolled ahead for it to play into, you are watching it
again.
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

### Revealing new clips in the library — `revealClips`

The library has the same problem as the tracks: a new card can land off-screen, and a
command whose result is not seen reads as one that did nothing. `revealClips(ids)`
scrolls the library with `layout::scrollToReveal` over the span of those cards (all of
them if they fit, else from the first; the card padding as the margin) and outlines
them in the accent colour (`flashIds`, cleared by the timer at `flashUntil`, 2.5 s).
The cards' content-space position comes from `cardsScroll`, the scroll `layoutCards`
laid them out at — `clampScroll` lays out *before* it clamps, so `libScroll` itself
can already differ.

While the library is not on screen (`libraryShowing`: under the full-window editor, or
in a minimized window, whose client area is 0 x 0 and so leaves nothing to scroll),
the ids wait in `revealLater`, and `revealPending` shows them from `closeClipEditor`
and `WM_SIZE` (the window restored). Files handed over by another copy of the app
arrive while this window may still be minimized: the other copy restores it only
after its message is posted. A toast that promised the reveal ("…when you close the
editor") sets `toastPromisesReveal` and is dropped when it happens; any later toast
resets the flag. `resetForAnotherProject` clears these lists: clip ids start at 1 in
every project.

The toast announcing cards lists them in `toastAvoid` (reset by every `toast()`), and
`paintToast`, whose place is over the top of the library, moves to the library's foot
when it would cover one of them there and not at the foot.

**Add Media** (`addMediaPaths`, also how files handed over by another copy arrive)
appends at the end of the library; it reveals what it added and toasts "Added ‘x’ / N
clips to the end of the library" — except into an empty library, where everything is
new and nothing needs telling apart. The box naming files that failed comes first, so
the outline and toast don't run out behind it. A launch request that also had a
project to open says what became of the project in the toast and the media line under
it (`openLaunchRequest`), rather than one replacing the other.

**New clip from selection** is also mistaken for the two commands people look for
beside it, *Crop to selection* (trim the clip itself) and an export (make a file). So:

- `Document::addClipFromRange` inserts the clip right after its source, behind the run
  of clips there that lie inside it (`afterPieces` / `insideOf`: every segment within
  one of the source's, same file) — the pieces cut from it before — so a take's pieces
  follow it in the order they were made, and a piece of a piece follows that piece,
  ahead of its siblings (they are the same file, but not inside it). A duplicate of a
  whole clip counts as inside it; a take since moved to other media has no pieces.
- The name prompt (`dlg::promptText`'s `note`, a paragraph that widens for a long
  unbroken name up to S(640)) says beforehand where the clip goes, that the original
  is left as it is (Crop to selection is the other command), and that nothing is
  written to disk until it is exported, naming the export the clip's menu offers
  (video, or sound for a piece without pictures); a toast says it again after, and
  `revealClips` shows the card.


## Timeline: moving a placed clip (drag feedback)

`Mode::ClipMove` (started in `onLDown` when `placedAt(p)` hits) drags a placed
clip. During the drag `paintTimeline` draws a **live ghost** of the clip (name,
pictures and waveform) at the snapped target position under the cursor — coloured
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
the first nudge. The raw position is put on the project's frame grid first
(`snapTimeline`), so a clip dropped anywhere starts on a frame edge; the targets
themselves are exact, and an engaged snap wins.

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
| Drag a placed clip with **Arrange ▸ Ripple drag** ticked | same, no modifier needed |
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

- **`Arrange ▸ Ripple drag`** — `rippleMode`, a standing, session-scoped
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
- **`Clip::timestamp`** (FILETIME ticks) is the source file's last-write time for a
  clip added from a file, or when it was made for a new clip from a selection; the
  project file keeps it.


## Project view state (selection + playhead persistence)

The selection (`selClipId`/`selStart`/`selEnd`) and the playhead are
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
- The project file keeps the block after the history (see *The project file*); a
  selection whose clip has gone is dropped on load.

### Surviving edits: `clampSelection`

A selection is positioned by hand, so it is only ever **narrowed**, never thrown
away as a blanket precaution. `clampSelection(project, clipId, start, end)`
(`document.{h,cpp}`) is the single rule: clamp the bounds to the clip's current
length, and drop the selection (`clipId = -1`, bounds zeroed) only when nothing
of it survives — the clip is gone, or the range no longer overlaps the clip.

Both places that can invalidate a selection go through it, so the two cannot
drift apart:

- `Document::loadProject` validates on the way in — a selection whose clip is
  gone, or whose bounds fall outside the clip (e.g. it was cropped in another
  session), is dropped rather than restored as a bogus highlight.
- `App::validateSelection()`, called from `App::afterHistory()` — the common tail
  of undo, redo, removing a clip, removing a track and removing a clip's
  *placement* from a track. This used to clear the selection outright, which is
  the bug where removing a clip from the timeline silently wiped the selection on
  the corresponding **library** clip: that edit doesn't touch the clip at
  all, so there was nothing to invalidate.

Validating (rather than restoring from `ViewState`) is the right move after
undo/redo precisely because `ViewState` sits outside the undo tree — there is no
older selection to roll back to, only the live one to check.


## Timeline playback — the arrangement snapshot and its fingerprint

The engine is never handed the live project: the WASAPI render thread would then
be reading model data the UI thread is editing. `playAll` instead builds a
**snapshot** — `segmentsFor(plan::timelineAudio(…))`, a `std::vector<TimelineSegment>`
of `{buffer, offset, timelineStart, length, gain, fades}`, plus the total length — and `TimelineSource` mixes from that.
Gaps need no representation at all: `render` zero-fills the output block before
mixing the segments that overlap it, so silence between clips is what you get by
construction.

The cost of a snapshot is that it goes stale the instant the arrangement changes,
and a stale snapshot is *inaudibly* wrong — it plays a perfectly plausible
arrangement that simply isn't the one on screen. `App` therefore records
**`armedFingerprint`**: an FNV-1a hash of exactly the inputs the snapshot's
*arrangement* is built from (per track: id, mute; per placed clip: clip id, start,
length, and each segment's source, offset, length, mute and the source's sound buffer
— so sound that finishes loading while the timeline plays is heard from then on; then
the total length). It is
derived rather than maintained, so no mutation site has to remember to invalidate
anything — which matters, since the arrangement can change from clip drags,
ripples, mutes, deletions, segment edits, undo, redo and history jumps.

**Volumes are not in it.** Each segment's gain (clip × track × mix,
`Project::mixGainOf`, which an export applies too) is a `LiveGain` the UI can set
while the source plays: `syncPlaybackGains` takes `plan::timelineAudio` again — the
list the segments were built from, in the same order — and hands each its volume — from every timer tick while playing, from each step of a slider
drag, and before a resume. A source that isn't sounding (paused) takes it at once
rather than ramping (`LiveGain::set(g, now)`): resumed, a ramp would start from the
volume it was paused at, which the user has since changed. Re-arming for a volume would restart from the
*heard* position on every step of a drag, repeating the audio already queued each
time. A `LiveGain` ramps a change over `kRampFrames` (512) frames, since a step is a
click and a dragged slider is a run of steps. The ramp is counted in frames, not
render calls: when the device's rate differs from the project's (any 44.1 kHz
device: the project's sound is at 48 kHz) the engine resamples and asks the
source for one frame per call, and a ramp spread across each call would be a step
again. A segment not sounding in a call takes the new volume at once (nothing is
playing that a step could click). The gains are only handed over while the fingerprint still
matches — after an arrangement change segment *i* may no longer be the walk's *i*,
and the re-arm builds them fresh anyway. The preview's `TimelineSource` gets its
clip's volume the same way (`armedPreview`, for the clip it was armed for).

A clip played before its files' sound has been read is armed with no sound there
(`segmentsFor` leaves those segments silent). `armPreview` records which of the clip's
files' sound it had (`previewSoundFp`, over the buffer pointers); while it plays,
`syncPreviewSource` re-arms it at the engine's position once that changes, and a
paused one that would resume stale is restarted from its cursor instead
(`togglePreview` counts it as a pending seek). The picture isn't disturbed: the re-arm
touches only the sound.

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
`stopAll()` by itself leaves the playhead where it is, because every edit that changes
what plays from under playback calls it, and none of those should send it to the start.

The playhead is **always drawn**, playing or not. It used to be hidden while a library
clip's preview owned the transport — and `previewClipId` outlives the preview itself,
paused or played out — so after auditioning any clip the timeline showed no playhead
until the next Play All, and clicking the ruler moved one nobody could see. Clicking
the ruler or an empty stretch of lane hands the transport to the timeline, as Play
All does: unless the timeline is playing, a clip preview (playing, paused or played
out) is stopped and let go (`stopAll`), so the readout shows the playhead and Space
plays the timeline from the click rather than carrying on with the clip.

`armTimeline(atFrame)` is the one place that builds and hands over a snapshot and
is the only writer of `armedFingerprint`; `stopAll()` clears it back to 0.


## Clip preview playback (cursor, play/pause, seeking)

Clip auditioning is driven from `App` by a small block of preview state, with
`previewCursor` as the **single authoritative play position** (in clip frames):
it is what the yellow cursor is drawn at, and what play/resume starts from.

- `previewClipId` — the clip the armed source belongs to (`-1` = none).
- `previewBegin` / `previewEnd` — the frame range the armed `TimelineSource`
  covers: the whole clip, or `[selStart, selEnd)` for a selection audition.
  `previewIsSel` records which of the two it is.
- `previewSeekPending` — the cursor was moved while stopped/paused, so the next
  play must re-arm the source instead of resuming the engine in place.

Four functions own all of it:

- **`startPreview(clipId, startFrame, useSel)`** arms a `TimelineSource` of the
  clip's sound (`plan::clipAudio`) ending at the range's end, and starts it at
  `startFrame` (its `seek`/`position` are clip time). A start frame outside the range snaps to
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
  sets `previewSeekPending`, so clicking the clip decides where the next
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

`onTimer` tracks the cursor as `engine.position()` and `onPlayEnd`
parks it at `previewEnd` — neither reads the live selection, so editing the
selection mid-playback can't drag the cursor around. `stopAll()` clears the whole
block, except that the full-window editor keeps its clip, and its cursor, in the
viewer. An edit of the clip's segments (`afterEdit`) drops the armed source, so the
next play re-arms rather than resuming sound that no longer matches.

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
blocky) and from `PeakCache::rangeMinMax` otherwise. The range asked for sets the
scale even where the sound doesn't cover it: a video's sound can end before its
pictures (or start after), and there the strip stays empty — silence, as playback has
it — rather than the sound being stretched across the width, out of line with the
filmstrip and the cursor (`wf::draw` draws the covered part in the rectangle's matching
part).

`paint()` was already double-buffered (a back buffer copied out with `BitBlt`,
`WM_ERASEBKGND` returning 1), so no tearing work was needed.

**4. A playback tick repaints only what moves (`ui.cpp`).** Redrawing the whole
window each tick cost 6.5–7 ms with a library of 36 clips (nine cards on screen,
each a strip of thumbnails over a waveform) — 45% of the 15 ms between ticks. Now:

- `refreshPlaying` invalidates the toolbar's position readout (`timeRc`), the
  viewer's header and scrub bar, and either the timeline playhead's column where it
  was last drawn and where it is now (`paintedPlayheadX`, `playheadColumn`) or the
  previewed card's cursor, likewise (`paintedCursorX`). The full-window editor, a
  gesture in progress and a toast still repaint everything: what they draw follows
  the pointer or floats over several panels.
- The viewer's picture is invalidated only when the frame to show changes
  (`pollViewerFrame` compares `VideoPlayer::frameFor` with `paintedFrame`), or, with no
  frame, when what is said there instead (a gap, a file that can't be shown, which one)
  is different from what was (`paintedMessage`): playing sound alone repaints nothing. Asking
  every tick is what keeps the player going: its queue moves on only as frames are
  asked for, and it posts `WM_APP_FRAME` only when it fills an empty one.
- Starting and stopping — reaching the end included — repaint everything
  (`onTimer` sees `engine.isPlaying()` differ from the timer's rate): the play
  buttons and the viewer's header change then.
- `WM_PAINT` takes the update **region** (`GetUpdateRgn` before `BeginPaint`), not
  `ps.rcPaint`: the strips a tick invalidates lie in the toolbar, the viewer and the
  timeline, and their bounding box is most of the window. `paint()` selects it as the
  back buffer's clip region, skips a panel, card or lane clip it doesn't reach
  (`RectVisible`), and the drawing helpers (`fill`, `roundFill`, `textOut`, the
  slider and icons) return early for a shape outside it — GDI lays out text and
  shapes in full before clipping them away. `wf::draw` computes only the columns the
  clip box reaches, each exactly as a whole draw would, so a partial redraw meets
  the rest without a seam.
- The back buffer (`BackBuffer`) is kept between paints and remade only when the
  window's size changes; `paint()` brackets its drawing in `SaveDC`/`RestoreDC` so
  nothing a painter leaves selected outlives the paint.

Measured on the same library: 1.7–2.2 ms a tick, timeline or card playing, of which
about 0.9 ms is the viewer's picture (a `StretchDIBits` of a frame decoded to the
viewer's size, at the video's frame rate) and 0.1 ms layout.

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
plays"* — and it isn't. a placement plays its whole clip (`plan::timelineAudio` and
`timelineVideo` take the clip's segments from its start); there is no trim anywhere
in the playback path. The overlay was
advertising a feature that does not exist, and it did in fact mislead — it
prompted "won't the timing be off, and won't multiple tracks then be visually
misaligned?", which is a real problem, but only for the trim semantics the overlay
implied.

The supported way to put *part* of a clip into an arrangement is **New clip from
selection** → drag the new clip onto the track. That preserves the invariant that a
block's width is its clip, so lanes stay aligned, the playhead stays linear, and
there is no per-placement in/out state to serialise.

If timeline trimming is ever wanted, the shape is a per-placement in/out on
`PlacedClip`, which `plan.h` would slice the clip's segments by (`segs::slice`), and a
file version bump. It is a separate feature from the selection and should not be
spelled by overloading it.

`paintSelection(hdc, rect, c0, perPx, s0, s1)` draws it on the card and on the
editor's main lane: the rest of the clip's pictures and waveform dimmed (`AlphaBlend`),
a yellow band along the top and bottom of the selected stretch, and an edge line each
side; a sub-pixel selection is widened to one pixel so a very short one still shows.
Callers guard with `selectionCovers(clipId)` rather than re-deriving "does this clip
own the selection".


## Selection editing (independent edges)

A selection can be adjusted one edge at a time instead of redrawn. All three
selection surfaces use the same anchor-based sweep: the grabbed edge follows the
cursor while the opposite edge is pinned as the anchor, and `selStart/selEnd` are
kept sorted via `min/max` so the highlight never blinks or needs a swap on mouse-up.

- **Card** (`Mode::WaveSelect`, over its pictures and waveform): on `onLDown`, if a selection already
  exists on the clicked clip, `hitSelEdge` (grab band `selEdgeGrab() == S(8)` px
  each side, nearer edge wins) decides whether the press grabbed the start edge,
  the end edge, or neither. An edge grab pins the opposite edge in `waveAnchor` and
  sets `waveEdgeDrag`; otherwise a fresh selection starts at the click. A no-move
  edge grab leaves the selection intact (only a non-edge plain click seeks/clears).
- **Editor main view** (`editDrag == 1`): same logic against `edMainX(selStart/End)`,
  pinning `mainDragAnchor` and setting `mainEdgeDrag`.
- **Editor fine-tune strips** (`editDrag == 2/3`): each strip is a dedicated edge
  control — the whole lane is the grab zone (`beginStripDrag`/`updateStripEdge`).
- **Edges fall on frames** (`snapClip`), and while one moves the viewer shows the
  frame at it (`scrubTo`), so a cut is placed by its picture as well as its sound.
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
`editDrag == 0` and so does nothing. In the editor a scrub — along the viewer's bar
(`Mode::ViewerScrub`) or the ruler (`Mode::EdRulerSeek`) — counts as a drag for Esc
too, and just ends where it is: a seek has nothing to put back, and closing the editor
under a held button would leave the scrub running in the main window.

**The editor's ruler seeks** (`Mode::EdRulerSeek`, `rulerSeekTo`): a press or drag
along it moves the clip's cursor to the frame under the pointer, as the timeline's
ruler moves the playhead, and leaves the selection alone — a plain click on the lane
seeks too but clears it. The cursor has a ▼ handle in the ruler's tick band
(`paintHandle`, shared with the timeline's playhead), clipped to the band. Both seeks
go to `editorSeekFrame`: snapped to a picture's start, and never the clip's very end,
which a playing preview takes as "start again" — the last frame's start instead. A
drag move landing on the same frame seeks nothing, and a drag begun while the
selection played plays it again once back inside it (`seekClip`'s `backToSel`; a frame
outside it plays the whole clip from there). While playing, `seekClip` moves the source
already armed (`engine.seek`) when the frame is inside its range, instead of arming a
new one on every mouse move. `closeClipEditor` ends any gesture still under way in the
editor, however it closes — an undo can take its clip away mid-drag.


## Selection undo — `selhist::History` (`selhistory.h`)

**Ctrl+Z steps back through selections as well as edits.** A selection is
positioned by hand and one stray click destroys it, so it needs to be undoable —
but it is *not* project state, and putting it in the document's snapshot tree
would copy the whole `Project` per drag and fill the redo-branch picker with
entries that change nothing in the project. So it gets its own stack.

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
**DPI-aware and self-sizing**; every dialog (`promptText`, `exportOptions`,
`videoExport`, `videoFormat`, `progress`, `volume`, `history`, the hand-off's waiting
window) goes through it and none of them contain hardcoded pixel coordinates.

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

**Checking the layout**: `VideoClipEditor.exe --dialogtest N` (`main.cpp`) brings
up one dialog over a dummy parent so it can be eyeballed / screenshotted at any
DPI without loading a project — 1 = video export, 2 = the project's picture,
3 = sound export, 4 = progress, 7 = volume, anything else = the text prompt. Append
`sel` (e.g. `--dialogtest1sel`) for the export's long selection-scoped "Applies to:"
line and a portrait project (see `ScopeLine`).
Because these dialogs size themselves from measured text, this is the only way to
catch a layout regression short of running the real workflow.

The video export and the project's picture share `SizeRows`: a size picked from a list
or typed in (the list then reads *Custom*), and a frame rate; a rate not in the list (a
file's own) is added to it. `progress` polls the job a few times a second and closes
itself when it has stopped; Cancel (or closing it) asks the job to stop and keeps
waiting until it has.


## Selftest

`VideoClipEditor.exe --selftest` runs headlessly and writes `bin/selftest.log` (one
`[PASS]`/`[FAIL]` line per check, a count at the end; exit code 0 only if all pass).
It needs nothing but Windows: its test videos are written with the app's own encoder
(`VideoWriter`), every frame carrying its own number as ten black/white blocks and a red
and a green corner marker, so frame accuracy and orientation are read straight off what
comes back; every file it makes starts with `_selftest` and is deleted again.

What the video editor's own checks cover:

- **The time base**: round trips through 100 ns; every frame of eight common grids
  starts where the one before ends and is found again by `gridIndex`; snapping;
  timecodes; frame rates as text.
- **Segment lists**: slice, cut, mute and unmute (no join left behind), normalize,
  locate.
- **What plays**: the top track covers the ones below only where it has pictures; an
  audio clip is transparent; a hidden track shows what is behind; the mix and its
  volumes; a muted track or stretch; a placement shorter than its clip.
- **Edit lists**: video B-frame delay and sound priming with an empty edit, from boxes
  the test builds; a damaged box; a file that isn't MP4.
- **Media**: a written video probes as written; every frame read in order is exact and
  needs no seek; frames out of order are exact; a time inside a frame; past the end,
  without seeking again; the quick key frame then the exact one without a second seek;
  a smaller decode size; the sound in step with the pictures (a beep on frame 30, within
  6 ms); 29.97 fps exact on its grid; a PNG still at any time, scaled.
- **The mixer**: offsets into a source, the fades, silence past a source's end, a
  segment whose sound isn't read yet.
- **Export**: a timeline with a cut, black and a still written and read back frame by
  frame (the still pillarboxed), its sound where the timeline put it; a cancelled
  export leaves no file; the suggested bit rates.
- **The document and its file**: the same file is one source; the first video sets the
  project's picture; cropping shortens every placement, growing pushes the next clip
  along; no step for no change; mute/hide/move a track; delete and undo; ids never
  reused; a new clip from a range; the file round-trips clips, tracks, the picture, the
  whole history, the view and a relinked path; a reopened project undoes; without its
  history it opens at one step; a truncated file or another app's file is refused and
  the open project left alone.
- **The loader**: sound and waveform; thumbnails in time order; the nearest thumbnail;
  a missing file reported; cleared for another project.
- **The player**: paused, the exact frame asked for; playing, it keeps up with a clock
  frame by frame, never backwards; black where nothing shows.

Carried over from the audio editor, adapted where the code changed: writing to every
device format; the heard-position arithmetic; an engine that isn't running; the engine
on the real output device (a −80 dBFS tone read back from this process's session meter,
and a device reopen); both toolbars' wrapping and label fit (the editor's widths now from
`layout::editorToolbarWidths`, shared with `ui.cpp`); the editor's content layout
(`layout::editorContent`: order, no overlap, the lane's floor, the smallest window) and
the rulers' tick step; `transport::decide`; scrollbars,
reveal, zoom and follow; sticky snapping; ripple; selection history; waveform drawing;
the volume slider's scale, a card's layout, volumes as text; live volume changes; launch
parsing, the hand-off ticket, the remembered folder, the association (against a scratch
registry key) and the window's first placement.

What it can't reach: the window itself — its clicks, drags and painting are checked by
driving the app with `tools/drive.ps1` (launch it, send it mouse messages, screenshot it
with `PrintWindow`, answer its dialogs), not by the selftest.


## Undo / scopes

Each command is one step, however much it changes: a crop, a deleted or muted range,
a new clip, a placement, a ripple, a volume, a track's mute, hide or move, the
project's picture. A command that changes nothing — a mute over sound already muted, a
drag that lands where it began, OK on a volume typed in unchanged, a format set to what
it was — records none.


## History window and undo feedback

The problem this solves: some edits change nothing on screen — a volume, a muted
stretch of sound. After a few of those, undoing twice and redoing once, nothing on
screen distinguishes "applied" from "undone" — and the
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
`applied`, `current`, `saved`, `branches`); `historyIndex()` says where we are;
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
than the dialog closing with a choice — because answering "was that
undone?" usually means trying two positions and *looking or listening*, not making one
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


## Unsaved-changes guard

`Document` remembers the undo node that was current at the last save/load/new
(`savedNode_`) *and* the selection at that moment (`savedView_`), both set by
`markSaved()` in `init`/`saveProject`/`loadProject`. `isModified()` is
`undo_.current() != savedNode_` **or** the selection differing from
`savedView_`, so undoing back to the saved state clears the dirty flag and
redoing away re-sets it — no separate dirty bit to keep in sync with the history
(see *Project view state* for why the playhead is excluded). A file found elsewhere
(*Locate*, `relinkSource`) counts too: the project is the same, the path it saves is not. The UI shows a `*`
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
offsets, the clip-editor overlay, any drag in progress, what the media store has read
and the viewer's pictures (keyed by source and clip ids, which start at 1 in every
project). It is one
routine, `App::resetForAnotherProject`, shared by New and Open: Open used to reset its
own shorter list and skipped closing the full-window editor, which then showed
whichever clip of the opened project had the same id — ids start at 1 in every
project. Open resets after a successful load (a failed one changes nothing) and then
restores the selection and playhead the file saved. Session **preferences**
deliberately survive — ripple mode, whether to store the history — because they describe how the
user works rather than this project.

**There is deliberately no separate "Close Project".** The app has no
documentless state — the library and timeline *are* the window — so closing a
project could only ever mean being left in front of an empty one, which is what
New Project already does. A second menu item doing the same thing would suggest a
difference that doesn't exist.

