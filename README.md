# Audio Clip Editor

A lightweight native-Windows audio clip editor built in C++ with the Win32 API,
**Media Foundation** (decode/encode), and **WASAPI** (low-latency mixed playback).
No external audio libraries — everything ships with Windows.

It's aimed at the simple workflow that Audacity/REAPER make fiddly: load a bunch
of clips, audition them, trim/crop, and arrange them on tracks.

## Features

- **Load any number of audio files as clips.** Supports every format Media
  Foundation can decode (WAV, MP3, M4A/AAC, FLAC, WMA, …). Clips show in a
  word-wrapped grid of cards, each with an **oscilloscope waveform** (a min/max
  envelope that turns into a real sample-accurate scope trace as you zoom in). Card widths
  are **proportional to clip length** at the same scale as the timeline (down to a
  minimum that fits the card's controls), and a global **Scale** slider in the
  toolbar zooms both together.
- **Rearrange the clip library.** Drag a card by its title bar and drop it in a
  new spot to reorder the grid (a caret shows where it will land), or **right-click
  the empty library area** to sort every clip **by name (A–Z)** or **by time
  (oldest first)** — the time being the source file's date, or when a derived clip
  was created. Reorders and sorts are each a single undo step.
- **Play any clip** with a per-card play/pause button, and **stop** it with the
  ■ button beside it, which puts its cursor back at the start (or at the start of
  its selection, if it has one) for the next play — by that button or `Space`.
  Click the waveform to seek / skip around — the yellow cursor is always where
  playback will pick up, so clicking while paused or stopped moves the restart
  point. Pause always pauses, including in the middle of a selection audition, and
  play continues from where it was paused. Playback is real, mixed, low-latency WASAPI, and the
  cursor follows the audio you are **actually hearing** rather than the audio
  already handed to the sound card, moving smoothly at the screen refresh rate
  instead of hopping in lumps — so it lines up with the waveform under it even at
  the fine-tune strips' zoom.
- **Playback follows your output device.** Unplug the headphones and it carries on
  through the speakers; plug them in, or pick another output in Windows' settings, and
  it moves there — from what you last heard, without stopping. A note says where the
  sound now goes. With no output device at all the app still runs: playback waits where
  it is until one is connected, then carries on from there.
- **Select a section** of any clip by dragging across its waveform. While a
  selection is active the card shows **Crop** and **New clip** buttons, and the
  card's play button auditions **only the selected part** (so you can preview
  before committing). Once you have a selection you can **adjust either edge on its
  own** — grab the left or right boundary and drag it (the cursor turns into a
  ↔ resize arrow when you're near an edge) instead of redrawing the whole
  selection. This works on the clip cards, in the full-window editor's main view,
  and via the editor's fine-tune edge strips. A selection is an **editing cursor**
  — it says what the next operation applies to — not a trim: a clip already placed
  on a track always plays in full, whatever is selected. To put only part of a clip
  into an arrangement, use **New clip** and drag the resulting clip onto the track.
- **Make a new clip out of a selection** — the **New clip** button on the card
  (or right-click → *New clip from selection*, or the same button in the
  full-window editor) slices the selection into a separate library clip you name,
  leaving the original untouched. The new clip keeps the original's **volume**, so
  a sentence cut from a take you turned up (or volume-matched) sounds as it did in
  the take. This is the intended way to get "just this bit"
  of a recording as something you can arrange, rename, clean up, or export on its
  own. Note it makes a *clip*, not a file — for a file, use *Export selection…*.
- **Full-window clip editor.** Double-click a clip card (or right-click
  → *Open in editor*) to blow the clip up to a full-window view for precise work.
  It has its own toolbar (play, play selection, crop, save selection, capture noise, clear, done).
  **Play** and **Play selection** are two independent transports: each pauses only
  what it started, each turns into its own **Pause** button while it is the one
  running, and pressing one while the other is playing switches straight over — so
  the button you press is always the button that reacts. `Space` is the universal
  play/pause and acts on whatever is armed. Because dragging a pixel-precise edge
  on a zoomed-out waveform is fiddly, the editor also has
  a pair of **fine-tune edge strips**: two zoomed lanes, one centred on the
  selection's **start** and one on its **end**, so you can nudge each boundary
  exactly. The strips appear automatically when the main view is too coarse, or any
  time via the **Fine-tune edges** toggle, and each strip **wheel-zooms** to dial in
  the window. The play cursor is drawn in the strips too whenever playback passes
  through their window, so you can watch (and hear) exactly where an edge falls
  relative to the audio. `Esc` closes the editor.
- **Crop a clip** to the selection — the **Crop** button (or right-click → Crop).
  Cropping only trims the clip inside the editor (a single undo step); it **never
  overwrites or deletes the original file on disk**. To keep a cropped copy, use
  **New clip** (makes a new clip from the selection) or export.
- **Undo/redo tree.** `Ctrl+Z` undoes anything. `Ctrl+Shift+Z` redoes — and when
  the history has branched, it pops up a menu of the redo branches with
  descriptions so you can pick which future to walk into. Selections are undoable
  too: `Ctrl+Z` first walks back through the selections you've made since the last
  edit, so a stray click that wipes a carefully-placed selection costs one
  keystroke, and only once those run out does it undo the edit itself.
  Undo and redo **say what they just did** in a badge under the tracks pane
  (*"Undone: Match timbre of 23 clips to their average"*), including when there
  is nothing left to undo — effects change how clips sound without changing
  anything on screen, so otherwise undoing one looks like a key that did nothing.
  A second line says **where that leaves you**: *"3 of 12 steps undone · Ctrl+Z
  next: Add 'take 5' to Track 1 · Ctrl+Shift+Z brings it back"*. Once that has
  gone, the **≡ History** button keeps a **↶3** badge for as long as you are
  behind the latest step, and hovering **Undo** or **Redo** names exactly what
  each would do. Clips with a timbre EQ on show an **EQ** tag, so whether a match
  is in effect is visible on the clips themselves.
- **History** — the **≡ History** button in the toolbar right next to Undo and
  Redo, or `Edit ▸ History…` / `Ctrl+H`. It lists every step taken in this
  project, oldest first, so you can see whether an effect like timbre matching or
  noise reduction is applied right now. Steps in effect are ticked; steps you
  undid stay listed but greyed (Redo brings them back), and the list marks which
  step the saved file holds. Click any step to jump straight to it, and keep the
  window open while you listen — the project moves behind it.
- **The history is saved with the project.** Reopen a project days later and the
  whole list is still there — every step by name, which ones are in effect, and
  the branches you didn't take — and `Ctrl+Z` still walks back through them. This
  matters most for exactly the effects you can't see: a session boundary is
  normally where "did I apply the timbre match?" stops being answerable, and now
  it isn't. Saving is cheap for ordinary edits (moving clips, volumes, renames
  cost nothing extra, because the audio hasn't changed), but destructive effects
  leave the previous version of every clip they touched in the history, and that
  audio has to be stored. If it gets out of hand the older steps are kept **by
  name only** — still listed, so the record stays complete, just not somewhere
  you can jump back to — and the save says so. Turn the whole thing off with
  **File ▸ Store the edit history in project files** for smaller files; projects
  saved that way are readable by older versions of the app, and older projects
  open fine either way.
- **Tracks & timeline.** The timeline sits on top (sized to just fit the current
  number of tracks) with the clip library below it. Start with one track, add as
  many as you like — once there are more tracks than fit, the tracks pane grows a
  **vertical scrollbar** (and the wheel over the track headers scrolls them), and
  adding a track scrolls it into view. An arrangement wider than the window grows a
  **horizontal scrollbar** to match, and can also be scrolled with the wheel or the
  `←`/`→`/`Home`/`End` keys. Drag a clip card up onto a track to drop it
  at any time offset; drag placed clips to move them. Right-click a card →
  **Add to “Track 1”** drops it at the end of that track instead; with more than
  one track the item becomes an **Add to track ▸** submenu listing them by name,
  so you always know where the clip is about to land. Since the end of a long
  track is off the right-hand edge, the view scrolls to the new clip and a
  message says which track it went to and at what time, so the
  command can't look like it did nothing. Clips **can't overlap** on a
  track, and they **snap** to butt up flush against a neighbour — but only in the
  direction that doesn't get in your way. Sliding *toward* a neighbour never pulls,
  so you can leave a gap as small as you like; nudge *past* it and the clip lands
  exactly flush and stays there until you drag properly clear. So flush placement
  needs no aim, and every other position is still reachable.
- **Change the space between two clips without disturbing the rest.** Moving a
  clip normally eats into one gap and opens up the next, which wrecks the timing
  of everything downstream. **Shift+drag** a placed clip instead and it carries
  every clip after it on that track along with it: exactly one gap changes and
  all the later spacing is preserved. To set a gap exactly rather than by eye,
  right-click a placed clip → **Space before this clip…** and type it in seconds
  (or **Close the space before this clip** to butt it up against its
  predecessor) — the clips after it move to match either way. Sliding left stops
  when the clip is flush against the one in front; sliding right is unlimited.
  You can press Shift after you've already started dragging and the drag turns
  into a ripple there and then — and once it has, letting go of Shift won't undo
  it (press Esc if you want to abandon the drag). The clip you're dragging shows
  what it's about to do: `move • +0.42 s`, or `ripple • gap 1.35 s • carrying 4
  clips` — and an ordinary drag reminds you the other gesture is there. If a drag
  runs into the next clip it says so rather than just going red and springing
  back, and points at Shift as the way through. If you're doing a lot of this,
  tick **Ripple drag** — in the **Arrange** menu, or in a placed clip's
  right-click menu next to the two space commands — and every clip drag carries
  the later clips with no modifier at all; Shift then means "just this one clip".
- **The view follows the playhead** while the timeline plays, so a long
  arrangement doesn't just run off the right-hand edge. It pages ahead when the
  playhead nears the edge rather than scrolling continuously, which keeps the
  waveforms readable. Scrolling by hand during playback stops it following while the
  playhead is out of view (you went to look at something on purpose); once the
  playhead is back in view it's followed again, and pressing play or clicking to move
  the playhead re-arms it too.
- **Prominent Play All** button plays every track together from the playhead (from
  the beginning, once it has played to the end); **■ Stop** stops and puts the
  playhead back at the beginning, where *Play All* pauses and resumes in place.
  Playback always reflects the arrangement as it stands: silence between clips is
  played as silence, an edit made while it's running is heard straight away, and
  pausing, rearranging and then playing again picks up the new arrangement rather
  than the one you paused.
- **Clip, track and mix volume.** Three volumes, each with a slider and its value
  beside it:
  - a **clip's**, along the bottom of its card (the same length on every card, however
    long the clip) — it applies wherever the clip plays:
    its card, *Export clip*, and every place it is on the timeline;
  - a **track's**, in its header under the *Volume* line;
  - the **mix volume**, on the toolbar by *Play All* — the whole mix, *Play All* and
    *Export Mixdown*, on top of the track and clip volumes. A clip played on its card
    or exported on its own isn't affected.

  In the mix a clip is heard at its volume × its track's × the mix volume. Each
  slider runs from silence at the left end through 100% in the middle (it snaps
  there) to +24 dB (1600%) at the right, with 100–200% taking the first half of the
  right side so fine adjustments stay fine; every volume — including what *Match
  volume* sets — has a place on it. To **type a volume in** exactly, as a percentage
  (`150%`) or in decibels (`+3.5 dB`, `-6 dB`), double-click the % beside a slider, or
  right-click: a card → *Set volume…*, a placed clip → *Set this clip's volume…*, a
  track header → *Set track volume…* or *Mix volume…*, or *Track ▸ Mix volume…*. Volumes
  change **while playing**, so you can set them by ear. Each change is one undo step
  (a click that leaves a slider where it was is none), and Esc during a drag puts the
  volume back. The mix volume is saved with the project; *Export Mixdown* tells you
  if the mix clips, and what mix volume would fit.
- **Voice cleaner (noise reduction).** Right-click → *Voice cleaner* runs an STFT
  denoiser to strip steady background noise. Three **algorithms**: automatic
  **spectral subtraction** or **Wiener filter** (noise floor estimated from the
  quietest frames; pick light / medium / aggressive), or the Audacity-style
  **noise profile** gate — a faithful reimplementation of Audacity's Noise
  Reduction effect with the same two-step workflow and the same options. Drag a
  selection over a noise-only stretch, capture it with **Get noise profile**
  (button in the dialog, or right-click → *Voice cleaner → Capture noise from
  selection*) — or capture from an **entire clip** (right-click → *Voice cleaner →
  Capture noise from whole clip*) or from **inside the full-window editor** (the
  **Capture noise** toolbar button, which uses the current selection if one is
  active, else the whole clip) — then clean any clip with **Noise reduction (dB)** (0–48),
  **Sensitivity** (0.01–24), **Frequency smoothing (bands)** (0–12), and
  **Reduce / Residue** — Residue keeps only what would be removed, so you can
  audition exactly what you're losing. You can clean at three **scopes** — a
  single clip, **every clip on one track** (right-click the track header →
  *Voice cleaner — this track*), or **every clip in the whole project** (clip menu
  → *Voice cleaner → All clips*). A track/project clean uses one set of options
  and lands as a single undo step.
- **Remove non-voice.** Where the voice cleaner attacks *steady* noise, this
  attacks *non-speech events*: right-click a clip → *Remove non-voice* to silence
  bumps, thumps, chair and paper shuffling, door slams, keyboard clicks — and the
  room tone between sentences — leaving only the speech. Each analysis frame is
  scored for harmonic (voiced) structure, speech-band energy and level; the
  detections are then grown to catch the consonants around them and merged across
  short gaps, so words aren't chopped. Everything outside a voice segment is faded
  down, but the clip's **length and timing never change** — non-voice is
  attenuated in place, not cut out. Pick **Sensitivity** (Gentle / Balanced /
  Strict), **Attenuation** (0–96 dB), **Hold after speech** and **Fade**, or
  switch the output to **Preview removed** to audition exactly what would be taken
  away. Same three scopes as the voice cleaner — this clip, every clip on one
  track (track-header right-click), or the whole project — each a single undo step.
- **Match timbre across clips.** Sentences recorded in separate takes rarely sound
  quite alike, even when nothing obvious changed: a few centimetres of mic
  distance moves the low end, a few degrees off-axis rolls off the top, a
  different spot in the room recolours the mids. **Match timbre** measures each
  clip's average tone colour over its speech and gives every clip **one fixed EQ
  curve** toward a common target — the same from the clip's first word to its
  last, so nothing shifts in the middle of a sentence. Pick which clips:
  - **a track** — right-click its header → *Match timbre — this track…*;
  - **all tracks** — a track header → *Match timbre — all tracks…*, or a card →
    *Match timbre (EQ) → Clips on the timeline (all tracks)…*. Clips that sit only
    in the library (the recording you cut them from, an outtake) are left out;
  - **the whole project** — a card → *Match timbre (EQ) → All clips (whole
    project)…*;
  - **one clip to the rest** — right-click a placed clip → *Match this clip's
    timbre to the rest of the track…*, or a card → *Match timbre (EQ) → This clip,
    to match the others…*. Only that clip changes; the others are left alone.

  When the clips come from tracks, the dialog lists the tracks with tick boxes, so
  you can widen or narrow the match before applying it — leave a music or effects
  track out of *all tracks*, or match a clip to the takes on two tracks instead of
  one. The *Applies to* line and the *Match to* list follow the ticks. A clip
  alone on its track can still open the dialog this way: tick the track whose
  takes it should match.

  Then choose what to match to: **the average of them all** (the default — it
  moves each clip as little as possible and favours none) or one clip as the
  standard (*Sound like 'take 2'*), when you know which take sounds right (two
  clips with the same name are listed with where each one is, so you can tell
  them apart). The
  standard itself is left exactly as it is, and the choice is remembered — and
  shared with *Match volume*, so matching tone and then level to the same take
  means picking it once. **Maximum change** caps how far any clip may be moved
  (default 12 dB, ceiling 24 — past that an EQ isn't matching tone any more, it's
  lifting a clip's noise floor into audibility), **Smoothing** controls how broad
  the correction curve is, and *Keep each clip's loudness* makes sure this
  changes only tone, never level. One undo step for the whole set.

  **Match timbre and volume in one go:** tick *Also match their volume, in the same
  step* in the *Match timbre* dialog. The volumes are measured with the new EQs on
  — what you'll actually hear — against the same target, and one undo takes back
  both. The summary reports the tone and the volume halves together.

  **The EQ is a setting on each clip, not a change to its audio.** A clip that has
  one shows an **EQ** tag on its card and on its blocks in the timeline, so you can
  always see whether a match (or the undo of one) is in effect. Matching again
  *replaces* a clip's EQ rather than piling a second one on top, edits like crop or
  the voice cleaner keep it, and **Remove the EQ** (in the *Match timbre (EQ)*
  submenu — this clip or all clips — or a track header's menu) takes it off
  exactly, back to the clip's own audio. Everything you hear, see and export —
  previews, the timeline, the waveform, *Export clip*, the mixdown — goes through
  the EQ — *Split selection out to a WAV file* too, at the clip's own volume.
  Projects save the EQs; an older version of the app opens such a project fine,
  just without them.

  The correction only covers the range speech actually occupies (about
  90 Hz – 11 kHz). Below and above that a recording is mostly its own rumble and
  hiss, and matching one clip's rumble to another's is both pointless and, if a
  room has a fan in it, capable of swamping the real correction entirely.

  **The result box tells you whether it worked**, not just what it did: it names
  the two clips that were furthest apart in tone and how far apart they were, then
  the two that are furthest apart *afterwards* — say *7.2 dB apart before, 0.9 dB
  after* (matching one clip to the rest, it's how far that clip was from the
  target, and is now). That second number is the one to read. It also says at what frequency
  the largest correction landed **and which clip needed it** — because *8 dB at
  250 Hz* is a mic-distance difference and *8 dB at 40 Hz* is a fan, and across
  two dozen takes that figure is usually one outlier worth going to look at. If it's still a few dB, the EQ
  was held back: raise **Maximum change**, or lower **Smoothing** so the
  correction can follow finer detail. If it's near zero, the clips now measure
  alike, and anything you can still hear is not a tone-colour difference at all —
  it can't fix **reverb** (a room tail is a difference in *time*, not tone, and no
  EQ can add or remove one), **compression** on some clips but not others,
  differing **background noise** (use the voice cleaner), or delivery. Knowing
  which of the two you have saves re-running the same match and hoping.
- **Match volume across clips.** Clips recorded at different distances from the
  mic, or on different days, come out at different levels. **Match volume** sets
  each clip's volume so its *speech* is as loud as the target — measured over
  speech only, so pauses don't drag the measurement down, and quiet takes get
  pulled up without the silence between words counting against them. Loudness
  is weighted the way the ear hears it (the broadcast standard's K-weighting,
  ITU-R BS.1770), so the extra bass of a take recorded close to the mic, room
  rumble, or a DC offset doesn't make a clip count as louder than it sounds. It works
  exactly like *Match timbre*: the same ranges (a track, all tracks, the whole
  project, or one clip to the rest — the menus sit side by side), the same choice
  of target (**the average of them all**, or one clip as the standard: *As loud as
  'take 2'*, which keeps its own volume), **one volume per clip**, and one undo
  step. It only moves the clips' volume sliders, never their audio, so you can
  still adjust any of them by hand afterwards, and running it again on clips that
  already match changes nothing.

  The result box names the loudest and quietest clips and how far apart they were
  and are now, the biggest change made, and warns about the three things that make
  a correct match still sound wrong: a clip that needed more than a volume can give
  (−26 to +24 dB) — usually a sign it differs in some other way too; a clip whose
  peaks were pushed **past full scale**, which would distort on playback and in the
  export; and tracks set to **different volumes**, since track volume applies on
  top of clip volume. Silent clips are left out and counted.
- **Clean / de-noise just part of a clip.** Drag a selection, then pick
  **This clip (selection)…** — the first entry in the *Voice cleaner* and
  *Remove non-voice* submenus, right above *This clip…* and *All clips*. The range
  is chosen in the menu rather than buried in the dialog, so you can see it is an
  option before opening anything; the dialog then restates it on an
  **Applies to:** line. Everything outside the selection is left bit-for-bit
  untouched, with a short crossfade at the edges so the join is inaudible. The
  effect still *analyses* the whole clip — a few seconds of solid speech on its own
  gives an automatic noise estimator nothing quiet to work from — so what lands
  inside the selection is exactly what a whole-clip run would have put there. Handy
  for killing one door slam, or one noisy passage, without touching the rest of the
  take. Track- and project-wide runs are always whole-clip.
- **Silence or delete a selection.** *Remove non-voice* can only remove what it can
  recognise, and some noises genuinely aren't recognisable: a chair creak, a
  swallow, a shuffle that happens to ring is harmonic, mid-band and about as long
  as a syllable — which is to say it looks exactly like a spoken vowel to any
  detector, at any sensitivity. When you can hear it but the machine can't, say so
  directly: drag a selection, then right-click the clip (or use the full-window
  editor's toolbar) and pick **Silence selection (keep timing)** or
  **Delete selection (close gap)**. Silencing leaves the clip exactly as long as it
  was, so a pause between sentences stays the length it was and nothing downstream
  on the timeline shifts; deleting cuts the range out and closes the gap. Both fade
  at the edges so the edit can't click, both are a single undo step, and neither
  touches the file on disk.
- **Reusable noise captures.** Each captured noise profile is remembered as a
  **recent capture** (its computed spectral profile — the per-capture work that's
  shared across every clip it cleans — is cached, so re-using it is instant). Any
  clip's right-click *Voice cleaner → Apply noise capture ▸* lists the recent
  captures; pick one to clean that clip with it in a single click (most-recently
  used floats to the top). Captures live for the session.
- **Open a project by double-clicking it.** Tick **File ▸ Open .acep projects with
  this app when double-clicked** once, and from then on double-clicking a `.acep`
  file in Explorer opens it here (untick it to stop). It's set up for your Windows
  account only, needs no administrator rights, and points at *this* copy of the
  app — if you move the app, tick it again from the new copy. Unticking hands `.acep`
  files back to whatever opened them before. If you once told Windows to *Always*
  open `.acep` files with something else, that choice comes first; the app tells you
  when this happens and how to switch it, and clicking the item again then offers to
  remove the app's registration instead. While it's ticked, project files show the
  app's project icon (a page with the microphone). You can also open a
  project, or add audio files as clips, from the command line or by dropping them
  onto `AudioClipEditor.exe`: `AudioClipEditor.exe "My show.acep" "pickup 3.wav"`
  opens the project and adds the WAV to it. If the app is already running, the files
  go to that window instead of a second copy: double-clicking the project that's
  already open just brings it to the front, and another project opens there (asking
  first if there are unsaved changes). If a dialog is open in that window, the project
  waits until you've closed it, or until you've let go of whatever you're dragging; if
  the app is busy with a long job, until that's done — a small window says so, and
  offers to open it in a new window instead, or not at all (closing that window just
  puts it away; the project still opens when the app is free); if the window is
  closing, it opens in a new one.
- **Recent projects on the taskbar.** Every project you open or save goes on Windows'
  recent list. While double-clicking `.acep` files opens them here (above),
  right-clicking the app's taskbar button lists them under *Recent*; clicking one opens
  it, in the window already open if there is one. They also appear in Explorer's
  recent files. (Windows leaves out projects kept in the Temp folder, and everything
  when recent items are turned off in Settings ▸ Personalization ▸ Start.)
- **Save / load projects.** Projects are saved as a single `.acep` file with the
  whole library and timeline (audio embedded), so a project is fully
  self-contained — and, unless you turn it off, the **edit history** as well.
  Your **current selection and playhead position are saved too**,
  so reopening a project puts you back exactly where you left off (a selection
  whose clip has since gone is quietly dropped). A selection is real work, so
  changing one counts as an unsaved change — you get the `*` and the usual save
  prompt on exit, and never lose a carefully-placed selection by accident. (The
  playhead is saved but doesn't flag the project, since it moves on its own
  during playback.) `Ctrl+S` saves; the File menu has New / Open / Save / Save As.
  **Open Project starts in the folder of the last project you opened or saved** —
  however you opened it, and in a later session too — and **Save As starts beside
  the project** (or, for one never saved, in that same folder).
  The title bar shows a `*` while there are unsaved changes, and the app **prompts
  you to save** (Save / Don't Save / Cancel) before closing or opening another
  project if the current one has unsaved edits — so you never lose work by accident.
- **Start over — `Ctrl+N` or File ▸ New Project.** Empties the library and the
  timeline back to a single empty track, forgets the current filename, and asks to
  save first if there's anything unsaved. Your effect settings (voice cleaner,
  timbre matching, ripple mode) carry over, since those describe how you work
  rather than what you were working on. There's no separate *Close Project*: this
  app is always showing a project, so closing one can only mean being left in
  front of an empty one — which is exactly what New does.
- **Export a single clip, or just the selection.** Right-click a clip card →
  *Export clip to file…* or *Export selection to file…*, which opens the same
  audio dialog as the mixdown. Edits live in the project file and the original
  source file on disk is **never written to**, so this is how you get an edited
  (cleaned, cropped, timbre-matched) clip back out as audio — **at its volume**,
  just as its card plays it, so a volume you set or matched comes with it. If that
  volume takes the clip's peaks past full scale you're told, since the file would
  be clipped there. The defaults follow the clip — its own sample rate, and a mono
  clip stays mono. (*New clip from
  selection* is the in-project counterpart: it adds a clip to the library rather
  than writing a file.)
- **Keep just the good part, in one click.** Right-click a clip card →
  *Split selection out to a WAV file (replaces this clip)*. It slices the
  selection into a new clip, writes that clip out as a WAV, and retires the clip
  it came from — the three separate commands above done back to back, with none
  of their dialogs, because for this gesture the answers are always the same. The
  new clip is named `<clip> (selection)`, keeps the old clip's slot in the library
  and its volume, and the file goes **next to the audio the clip came from** (or
  next to the project, or in your Music folder) under the same name. Nothing on
  disk is overwritten: a name that's taken steps to `… (2)`, `… (3)`, and a toast
  shows where the file landed. It's a single undo step, and it only asks a question
  when the clip is on the timeline — those placements go with it.
- **Export the mixdown.** *File → Export Mixdown* renders all tracks together, at
  the mix volume, and saves through the same audio dialog — pick **format, sample
  rate, bit depth** (16/24-bit PCM or 32-bit float for WAV), **bitrate** (compressed
  formats), and mono/stereo. The mix is resampled to the chosen output rate on the
  way out. If it goes past full scale you're told by how much — those peaks are
  clipped in the file — and what mix volume would fit.
- **Mixed source rates are unified.** Clips can come from files of any sample rate
  or bit depth; each is resampled to the project's internal rate on load. The
  project runs at **≥ 48 kHz internally** and the engine resamples to the audio
  device on playback, so nothing plays back at the wrong pitch.
- **Menu bar** (File / Edit / Track / Arrange / Help) mirrors the toolbar and adds project
  I/O, mixdown export, and a Controls reference.

## Building

Requires Visual Studio 2022 or later (MSVC, the Build Tools will do) with a Windows
10/11 SDK, and CMake. Without `-G`, CMake uses the newest Visual Studio it finds, unless
a `CMAKE_GENERATOR` environment variable names another generator: `-A x64` needs a
Visual Studio one, so then add `-G "Visual Studio 17 2022"` (or the one you have).

```sh
cmake -S . -B build -A x64
cmake --build build --config Release
```

The executable is written to `bin/AudioClipEditor.exe`. The icons are built from
`art/` by `python art/make_icon.py` (needs Pillow and skia-python), but the `.ico`
files are committed, so a normal build doesn't need that.

Run the headless backend self-test (decode/encode/peaks round-trip) with:

```sh
bin/AudioClipEditor.exe --selftest    # writes bin/selftest.log
```

## Controls

| Action | How |
|---|---|
| Add clips | **+ Add Files** (multi-select) |
| Play / pause a clip | green button on the card, or `Space` on the active clip (plays only the selection when one is active) |
| Stop a clip and go back to its start (or its selection's) | the ■ button beside the card's play button, or right-click the card → **Stop** |
| Audition the whole clip vs. the selection | in the editor, **▶ Play** and **▶ Play selection** are separate transports — each becomes its own **Pause**, and pressing one while the other plays switches over |
| Seek within a clip | click the waveform |
| Make a selection | drag across the waveform |
| Adjust one selection edge | grab the left or right edge of an existing selection and drag it (cursor shows ↔); works on cards, the editor main view, and the fine-tune strips |
| Cancel a drag in progress | `Esc` — abandons the drag and puts things back as they were when it started: a selection sweep or edge-nudge restores the previous selection, a clip drag drops nothing |
| Undo a selection | `Ctrl+Z` steps back through the selections you have made since the last edit (and `Ctrl+Shift+Z` / `Ctrl+Y` forward again); once they run out it undoes the edit itself |
| Open the full-window editor | **double-click** a clip card, or right-click → *Open in editor* |
| Fine-tune selection edges | in the editor, drag the **Start edge** / **End edge** strip knobs (wheel over a strip to zoom); toggle with **Fine-tune edges** |
| Close the full-window editor | `Esc` (when no drag is in progress) or the **Done** button |
| Crop to a selection | **Crop** button on the card while a selection is active |
| Make a new clip from a selection | **New clip** button on the card, or right-click the card → *New clip from selection* |
| Keep only the selection, as a file | right-click the card → *Split selection out to a WAV file (replaces this clip)* — new clip + WAV + the old clip gone, no dialogs, one undo step |
| Clip actions | **right-click a card**: play selection, save selection as new clip, crop, export clip / selection to a file, split the selection out to a file, voice cleaner, remove non-voice, match timbre, match volume, set volume, rename, delete, add to a track |
| Rename a clip | right-click → Rename |
| Reorder clips | drag a card by its title bar to a new spot in the library (caret shows the drop point) |
| Sort clips | right-click the empty library area → *Sort clips by name* / *by time* |
| Set clip / track volume | drag the volume slider on the card or track header |
| Set the mix volume (all tracks) | drag the **Mix volume** slider on the toolbar |
| Type a volume in (`150%`, `+3.5 dB`) | double-click the % beside a slider (a track's *Volume* line); or right-click a card → *Set volume…*, a placed clip → *Set this clip's volume…*, a track header → *Set track volume…* / *Mix volume…*; or *Track ▸ Mix volume…* |
| Make clips equally loud | right-click a track header → *Match volume — this track…* / *— all tracks…*; a card → *Match volume ▸* (*This clip, to match the others* / *Clips on the timeline* / *All clips*); or a placed clip → *Match this clip's volume to the rest of the track…* |
| Clean up noise | right-click a card → *Voice cleaner → This clip / All clips*, or right-click a track header → *Voice cleaner — this track* |
| Remove bumps / shuffling (keep only voice) | right-click a card → *Remove non-voice → This clip / All clips*, or right-click a track header → *Remove non-voice — this track* |
| Make separately-recorded clips sound alike | right-click a track header → *Match timbre — this track…* / *— all tracks…*; a card → *Match timbre (EQ) ▸* (*This clip, to match the others* / *Clips on the timeline* / *All clips*); or a placed clip → *Match this clip's timbre to the rest of the track…* |
| Take a timbre EQ off | right-click a card → *Match timbre (EQ) ▸ Remove the EQ — this clip / all clips*, or a track header → *Remove the EQ — this track* |
| See which clips have an EQ on | the **EQ** tag on the card and on its blocks in the timeline |
| Match to one particular take | in either *Match* dialog, set **Match to:** to *Sound like / As loud as '<that clip>'* — it's remembered for both |
| Clean / de-noise only part of a clip | drag a selection, then right-click a card → *Voice cleaner* / *Remove non-voice* → **This clip (selection)…** |
| Get rid of a noise *Remove non-voice* won't touch | drag a selection over it, then right-click a card (or use the editor toolbar) → *Silence selection (keep timing)* / *Delete selection (close gap)* |
| Capture a noise profile | select a noise-only stretch, then right-click → *Voice cleaner → Capture noise from selection* (or the **Get noise profile** button in the dialog); or *Capture noise from whole clip*; or the **Capture noise** button in the full-window editor |
| Apply a saved noise capture | right-click a card → *Voice cleaner → Apply noise capture ▸* and pick a recent capture |
| Track actions | **right-click a track header/lane**: voice-clean the track, remove non-voice, match timbre or volume (this track, or all tracks), set the track or mix volume, rename, remove |
| Add a track | **+ Add Track** |
| Place a clip on a track | drag a clip card up into a track lane (drops at any time offset), or right-click → **Add to “Track 1”** (**Add to track ▸** when there are several) |
| Move a placed clip | drag it along the track — a live ghost shows where it will land (drag vertically to change tracks) |
| Butt a clip flush against a neighbour | drag it slightly *past* the neighbour's edge — it snaps flush and holds |
| Leave a tiny gap instead | approach the neighbour without crossing it (no pull that way), or pull clear of a snap and come back |
| Change one gap and keep the spacing after it | **`Shift`+drag** a placed clip — every clip after it on that track moves with it |
| Set the space before a clip exactly | right-click it → **Space before this clip…**, type it in seconds |
| Butt a clip against the one before it | right-click it → **Close the space before this clip** |
| Make that the standing behaviour | right-click a placed clip (or the **Arrange** menu) → **Dragging a clip carries the later ones**; `Shift` then means "just this one" |
| Remove a placed clip | right-click it → Remove |
| Set the playhead | click a track lane or the ruler. It's shown whether or not anything is playing, and the click stops a clip being previewed in the library, so `Space` then plays the timeline from there |
| Play all tracks | **▶ Play All** (`Space` when nothing is being previewed) |
| Stop and go back to the beginning | **■ Stop** on the toolbar |
| Undo / Redo | `Ctrl+Z` / `Ctrl+Shift+Z` (or the toolbar buttons) |
| See what's been done, and what's still applied | the **≡ History** button in the toolbar, or `Ctrl+H` / Edit ▸ History… — click a step to jump to it; kept when the project is reopened |
| Save projects without their edit history | File ▸ **Store the edit history in project files** (uncheck) |
| New project | `Ctrl+N` (File ▸ New Project) |
| Add files / Save project | `Ctrl+O` / `Ctrl+S` |
| Open / Save / Export | **File** menu |
| Double-click a `.acep` to open it | **File ▸ Open .acep projects with this app when double-clicked** (once) |
| Open a project or add files from the command line | `AudioClipEditor.exe project.acep [audio files…]` |
| Scroll library | mouse wheel over the clip area |
| Scroll the timeline sideways | drag the **horizontal scrollbar** along the bottom, roll the wheel over the lanes, or `←` / `→` (`Ctrl`+`←`/`→` or `PgUp`/`PgDn` to page) |
| Jump to the start / end of the arrangement | `Home` / `End` |
| Scroll the tracks vertically | `Shift`+wheel, wheel over the track headers, or drag the scrollbar on the right |
| Zoom the timeline | `Ctrl`+wheel over the lanes (the point under the pointer stays put), or drag the **Scale** slider in the toolbar (the playhead stays put while it's on screen) — the scale applies to the clip cards too |

## Architecture

| File | Role |
|---|---|
| `audio_buffer.h` | Canonical float PCM buffer + min/max (oscilloscope) bucket cache |
| `model.h` | `Clip`, `Track`, `PlacedClip`, `Project` |
| `decoder.{h,cpp}` | Media Foundation Source Reader → stereo float at the device rate |
| `encoder.{h,cpp}` | WAV (manual RIFF, 16/24-bit PCM or 32-bit float) + Media Foundation Sink Writer (MP3/AAC/WMA); resamples to the chosen output rate |
| `engine.{h,cpp}` | WASAPI render engine; `BufferSource` (preview) + `TimelineSource` (mix all tracks), whose volumes change while they play; linear-resamples the project rate to the device rate on the audio thread |
| `undo.h` | Snapshot-based undo **tree** with branching redo; flattens to the step list the History window shows, and can jump to any step on it |
| `document.{h,cpp}` | Owns the project + undo tree; every edit commits a snapshot |
| `waveform.{h,cpp}` | GDI oscilloscope rendering: min/max envelope zoomed out, sample line zoomed in |
| `dsp.{h,cpp}` | FFT, speech-aware K-weighted loudness, STFT noise reduction (spectral subtraction / Wiener / Audacity-style profile gate), voice isolation (non-speech removal), LTAS timbre matching, manual silence/delete edits |
| `match.{h,cpp}` | Making clips alike, shared by *Match timbre* and *Match volume*: which clips a command covers, what they're matched to, and the before/after measurements |
| `dialogs.{h,cpp}` | Text prompt, export-options modal, voice-cleaner options, remove-non-voice options, match-timbre and match-volume options, typing a volume in, history list, open/save file & project dialogs |
| `volume.h` | A volume as text: the % and dB readouts, and reading a typed volume |
| `ui.cpp` | Main window: menu bar, layout, painting, hit-testing, all interaction |
| `launch.h` | What a command line asks to open: the project, and audio files to add |
| `placement.h` | How the main window first appears: as it was when last closed, or as a shortcut's *Run* setting asks |
| `handoff.{h,cpp}` | Handing files you open to the copy of the app that is already running |
| `assoc.{h,cpp}` | The per-user `.acep` file association (File ▸ Open .acep projects with this app…) |
| `resources.rc`, `app.ico`, `project.ico` | The manifest and the icons (the program's, and the one `.acep` files show); `art/make_icon.py` builds the icons |
| `selftest.cpp` | `--selftest` backend round-trip checks (decode/encode/peaks/DSP) |

All audio is decoded to the project's internal rate (**max(48 kHz, device mix
rate)**) as stereo float, so clips of any source rate/bit depth are unified. When
the device mix rate is below the internal rate, the engine linear-resamples on
the audio thread during playback. Sample-rate / bit-depth / channel / container
conversion for output happens at export time.


## License

MIT - see [LICENSE](LICENSE). Free to use, modify and redistribute; provided
as-is, with no warranty.

The icon is made from the "studio microphone" of Google's
[Noto Emoji](https://github.com/googlefonts/noto-emoji), under the Apache License 2.0;
see [THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md).
