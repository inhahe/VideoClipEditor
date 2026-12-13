# Video Clip Editor

A lightweight native-Windows video clip editor built in C++ with the Win32 API and
**Media Foundation** (decoding and encoding video and sound), with **WASAPI**
playback. No external libraries — everything it uses ships with Windows.

It is aimed at the simple workflow that big editors make fiddly: load a bunch of
clips, watch them, cut out the parts you want, arrange them on tracks, and export the
result as an MP4. It grew out of [Audio Clip Editor](https://github.com/inhahe/AudioClipEditor)
and works the same way, with pictures.

![The main window: the clip library, with part of a clip selected; the viewer; and two tracks of the timeline](docs/screenshot-main.png)

![The full-window clip editor: a selection, and the strips that fine-tune its start and end to the frame](docs/screenshot-editor.png)

<sub>The screenshots show scenes from [Big Buck Bunny](https://peach.blender.org/)
(© 2008 Blender Foundation, [CC BY 3.0](https://creativecommons.org/licenses/by/3.0/)).</sub>

## Features

- **Load videos, sound and pictures as clips.** Anything Windows can play: MP4, MOV,
  MKV, AVI, WMV, MTS/M2TS, 3GP, WebM (with the codecs Windows has — H.264, HEVC with
  the HEVC extension, VP9, AV1 with its extension), WAV, MP3, M4A/AAC, FLAC, WMA, and
  pictures (PNG, JPG, BMP, GIF, TIFF, HEIC with its extension). Clips appear at once
  in a word-wrapped grid of cards, each with a **strip of thumbnails** over its
  **waveform**, and fill in as the files are read in the background. Card widths are
  **proportional to clip length** at the same scale as the timeline, and the **Scale**
  slider in the toolbar zooms both together. Clips added to a library that already
  has some go at its end; it scrolls to them and outlines them for a moment.
- **Nothing you load is ever changed.** A clip is a list of stretches of its file;
  cropping, cutting and muting change that list, never the file. Projects keep
  references to your files, not copies, so they stay small.
- **Phone videos and photos the right way up.** A video recorded with the phone
  sideways plays upright, and a photo's EXIF orientation is honoured. A phone's
  variable frame rate is kept as recorded: every frame plays, is stepped through and is
  cut at its own time.
- **Sound in step with the pictures.** MP4 and MOV files' edit lists — which say where
  each track really starts, and which Windows' own reader ignores — are read, so the
  sound neither leads nor trails the pictures.
- **A viewer** beside the library shows whatever you are working on: the clip you are
  playing or have clicked, or the timeline. Its header says what it shows and the
  timecode (minutes, seconds and frame); under the picture are a **scrub bar** for the
  whole of it and buttons for **the start, a frame back, play/pause, a frame on, the
  end**. Click the picture to play or pause. Drag the divider between the library and
  the viewer to make it bigger. Pictures follow the sound you are actually hearing,
  frame by frame.
- **Play any clip** with its card's play/pause button, and **stop** it with the ■
  beside it, which puts its cursor back at the start (or at the start of its
  selection). Click a clip's pictures or waveform to move its cursor; the viewer jumps
  there — first to the nearest key frame, at once, then to the exact frame.
- **Select a section** of a clip by dragging across it. **Edges snap to whole video
  frames**, so a cut never splits one, and while you drag an edge the viewer shows the
  frame at it — you place a cut by its picture as well as its sound. Grab either edge
  of an existing selection to adjust just that side. The card's play button then plays
  just the selection.
- **Edit with a selection:**
  - **Crop** (*Crop to selection*) — trim the clip itself to the selection.
  - **New clip** (*New clip from selection*) — make the selection a clip of its own; the
    original stays as it was. The new clip goes in the library right after the
    original (after any pieces cut from it before; a piece of a piece goes right after
    that piece), and the library scrolls to it and outlines it for a moment. Made in
    the full-window editor, it is shown when you close the editor.
  - Neither writes a file — clips are part of the project. To get a video file of a
    clip or a selection, export it (right-click → *Export clip to video file…* or
    *Export selection to video file…*); the save dialog starts in the folder the media
    came from.
  - **Delete selection** — cut it out and close the gap.
  - **Mute sound in selection** — silence it, keeping its length and its pictures (a
    cough, a bump, a word that mustn't be heard). *Unmute* brings it back.
- **Full-window clip editor.** Double-click a clip (or right-click → *Open in editor*)
  for a big viewer over the clip's pictures and waveform, with its own toolbar (play,
  play selection, crop, mute, delete, new clip, clear) and two **fine-tune strips** —
  zoomed lanes centred on the selection's start and end, with a tick at every frame —
  for placing an edge exactly. Wheel over a strip to zoom it. Click or drag along the
  ruler above the clip to move its cursor (the ▼ there) without losing the selection.
  `←`/`→` step a frame; `Esc` closes the editor.
- **Tracks & timeline** along the bottom. Drag a clip down onto a track to place it at
  any time; drag placed clips to move them. **The top track is in front**: where it has
  pictures they cover the tracks below — so a clip on Track 1 above Track 2 is a
  cutaway over it — while a gap in it, or a sound-only clip on it, shows what is behind.
  Sound from every track is mixed. Each track header has **👁** to hide its pictures and
  **🔊** to mute its sound; right-click it to move it up (in front) or down.
- **Clips snap and don't overlap.** A clip nudged just past a neighbour lands flush
  against it and holds; approach without crossing to leave a gap of any size. Positions
  fall on the project's frame grid.
- **Change one gap and keep the rest.** **Shift+drag** a placed clip and every clip
  after it on that track comes along, so exactly one gap changes. Right-click a placed
  clip → *Space before this clip…* to type a gap in seconds, or *Close the space before
  this clip*. *Arrange ▸ Ripple drag* makes carrying the later clips the standing
  behaviour (Shift then means "just this one").
- **Still pictures** last 5 seconds when added; right-click → *Picture length…* to
  change it (the clips after it on a track move along rather than overlap).
- **Play All** plays the timeline from the playhead (from the start once it has played
  to the end); **■ Stop** stops and goes back to the start. The view follows the
  playhead while it plays. Edits made while it plays are heard and seen at once.
- **Clip, track and mix volume.** A clip's volume (the slider on its card) applies
  wherever it plays; a track's (in its header) to everything on it; the **mix volume**
  (toolbar) to the whole mix. Each slider runs from silence through 100% (it snaps
  there) to +24 dB. Double-click the % beside a slider, or right-click, to type a
  volume in (`150%`, `+3.5 dB`). Volumes change while playing, so you can set them by
  ear.
- **Export video.** *File ▸ Export Video…* (`Ctrl+E`, or the toolbar's **Export**)
  writes the timeline as an **MP4 (H.264 + AAC)**; right-click a clip to export it, or
  just its selection, on its own. Choose the **size** (the project's, or a standard
  size in its shape — a portrait project is offered portrait sizes — or your own), the
  **frame rate**, the **quality** (smaller file / standard / high, or a bit rate of your
  own) and whether to include sound. A picture of another shape is fitted in with black
  around it. Exports run in the background with a progress window and a **Cancel**
  button. A file is written beside its place and moved there only once complete, so a
  cancelled or failed export leaves the folder as it was — an earlier file of the same
  name included — and an export won't write over a file the project uses. If the file
  being replaced is open in another program, the new one is kept beside it as
  "name (new)". The graphics card's encoder is used
  when there is one.
- **Export sound.** *File ▸ Export Sound…* writes the timeline's mixed sound (or, from
  a clip's menu, a clip's) as WAV, MP3, AAC or WMA. If an export's sound went past full
  scale (and so was clipped), it says by how much, and what mix volume — or clip
  volume — would fit.
- **The project's picture.** The first video you add (not a photo) sets the project's
  size and frame rate; *Arrange ▸ Project picture…* changes them. The timeline is shown and exported
  at that shape.
- **Files that have moved.** A clip whose file isn't where it was says so on its card;
  right-click → *Locate the missing file…* and pick it, and every clip using it is
  fixed. A file whose sound Windows can't decode says so where its waveform would be.
  An export that uses a file that can't be read — it opens each one as it will
  export it — names it and asks before going on (it would come out black, or silent,
  there); one that stops being readable during the export is named after it.
- **Undo/redo tree and History.** `Ctrl+Z` undoes anything; `Ctrl+Shift+Z` redoes,
  offering a menu when the history has branched. Selections are undoable too: `Ctrl+Z`
  first steps back through the selections made since the last edit. Undo and redo say
  what they did. **≡ History** (`Ctrl+H`) lists every step, which are in effect, and
  lets you jump to any of them.
- **The history is saved with the project**, so reopening a project days later still
  lets you undo — and it costs almost nothing, since projects hold no media. *File ▸
  Store the edit history in project files* turns it off.
- **Save / open projects** (`.vcep`), with your selection and playhead. `Ctrl+S`
  saves; the title shows `*` while there are unsaved changes, and you are asked before
  anything would discard them. Saving writes a new file beside the old one and swaps it
  in, so a save that fails part way never damages your project.
- **Open a project by double-clicking it.** Tick *File ▸ Open .vcep projects with this
  app when double-clicked* once (for your Windows account only, no administrator
  rights). You can also open a project or add files from the command line, or by
  dropping them on `VideoClipEditor.exe`; if the app is already running, they go to that
  window. Recent projects appear on the taskbar button's jump list.
- **Playback follows your output device**, as in Audio Clip Editor: unplug the
  headphones and it carries on through the speakers. With no output device at all,
  videos still play — in silence — and the sound comes in as soon as one is connected.

## Building

Requires Visual Studio 2022 or later (MSVC, the Build Tools will do) with a Windows
10/11 SDK, and CMake.

```sh
cmake -S . -B build -A x64
cmake --build build --config Release
```

The executable is written to `bin/VideoClipEditor.exe`. The icons are built from
`art/` by `python art/make_icon.py` (needs Pillow and skia-python), but the `.ico`
files are committed, so a normal build doesn't need that.

Run the headless self-test (decoding, encoding, frame accuracy, export, the project
file, the background readers, the layout rules) with:

```sh
bin/VideoClipEditor.exe --selftest    # writes bin/selftest.log
```

It makes its own test videos with Windows' encoder and needs no media of yours.
`python tools/make_test_media.py` (needs ffmpeg, numpy and Pillow) makes a set of test
files for trying the app by hand — frame-numbered videos, rotated phone clips, 29.97
fps, HEVC, a sideways phone photo.

## Controls

| Action | How |
|---|---|
| Add clips | **+ Add Media** (`Ctrl+O`), or right-click the empty library |
| Play / pause a clip | the green button on its card, or `Space` on the active clip (plays the selection when there is one) |
| Stop a clip and go back to its start | the ■ beside its play button |
| Move a clip's cursor | click its pictures or waveform; in the editor, click or drag along the ruler (keeps the selection) |
| Select a section | drag across a clip; grab an edge (↔) to move just that side |
| Crop / new clip from a selection | **Crop** / **New clip** on the card, or right-click |
| Cut out / mute a selection | right-click → *Delete selection* / *Mute sound in selection* |
| Full-window editor | double-click a clip, or right-click → *Open in editor*; `Esc` closes it |
| Fine-tune a selection's edges | in the editor, drag in the **Start edge** / **End edge** strips (wheel zooms them) |
| A frame back / on | `,` / `.` — or the viewer's ◀\| and \|▶ buttons; `←`/`→` in the editor |
| Scrub | drag along the bar under the viewer's picture |
| Resize the viewer | drag the divider between the library and the viewer |
| Place a clip on a track | drag its card down onto a lane, or right-click → *Add to …* |
| Move a placed clip | drag it (to another track too) |
| Change one gap, keep the rest | `Shift`+drag a placed clip, or right-click → *Space before this clip…* |
| Hide a track's pictures / mute its sound | 👁 / 🔊 in its header |
| Put a track in front / behind | right-click its header → *Move up* / *Move down* |
| A picture's length | right-click its clip → *Picture length…* |
| Volumes | drag the sliders; double-click the % to type one in |
| Play the timeline | **▶ Play All**, or `Space` |
| Stop and go back to the start | **■ Stop** |
| Move the playhead | click a lane or the ruler |
| Export | **⭳ Export** / `Ctrl+E` (the timeline); right-click a clip (the clip or its selection); *File ▸ Export Sound…* |
| The project's size and frame rate | *Arrange ▸ Project picture…* |
| Find a moved file | right-click its clip → *Locate the missing file…* |
| Undo / redo / history | `Ctrl+Z` / `Ctrl+Shift+Z` / `Ctrl+H`, or the toolbar |
| New / save project | `Ctrl+N` / `Ctrl+S` |
| Scroll the timeline | the scrollbar, the wheel over the lanes, `←`/`→`, `Home`/`End` |
| Zoom the timeline | `Ctrl`+wheel over the lanes, or the **Scale** slider |

## Architecture

| File | Role |
|---|---|
| `model.h` | Sources, segments, clips, tracks, the project; clip edits as segment-list operations |
| `timebase.h` | The one time base (48 kHz frames) and video frame grids |
| `plan.h` | What plays: the timeline's pictures (top track in front) and its mixed sound |
| `media.{h,cpp}`, `mp4.h` | Reading pictures: frame-exact, scaled, upright; edit lists |
| `decoder.{h,cpp}` | Reading sound |
| `mediastore.{h,cpp}` | Reading sources in the background: sound, waveforms, thumbnails |
| `videoplayer.{h,cpp}` | The viewer's decoding, ahead of playback |
| `videoexport.{h,cpp}` | Writing MP4 files |
| `encoder.{h,cpp}` | Writing sound files |
| `engine.{h,cpp}` | WASAPI playback and the mixer |
| `undo.h`, `document.{h,cpp}` | The undo tree; every edit; the `.vcep` file |
| `ui.cpp`, `dialogs.{h,cpp}` | The window and the dialogs |
| `selftest.cpp` | `--selftest` |

`design.md` has the details and the reasons.

## License

MIT - see [LICENSE](LICENSE). Free to use, modify and redistribute; provided
as-is, with no warranty.

The icon is made from the "clapper board" of Google's
[Noto Emoji](https://github.com/googlefonts/noto-emoji), under the Apache License 2.0;
see [THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md).
