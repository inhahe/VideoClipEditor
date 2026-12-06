# Known issues / technical debt

Open items only. Fixed things move out of this file; the design rationale for a fix
belongs in `design.md`.

## Bugs

### Footage decoded slower than it plays shows a picture only every second or so

- **Where:** `VideoPlayer::run`, which after a frame out after its time decodes the
  next for where the clock is, through `produce` → `media::Reader::frameAt(t)`, which
  decodes forward to `t` through every frame since the last one whenever `t` is under
  1.5 s ahead (`forwardTo`, `kForwardHns`), and seeks to the key frame before `t` only
  past that.
- **Symptom (by analysis, from the Opus max and Fable xhigh reviews of
  36b240a..2737f3f; not yet measured):** a decoder slower than real time — 4K60 H.264
  in software at ~25 ms a frame — is behind again after every picture; the next costs
  the frames skipped since (25, 50, 87, 140, 225 ms … growing ~1.5x a cycle) until the
  gap passes 1.5 s, and then a seek plus half a GOP (~750 ms for a 1 s GOP). The
  picture updates every 0.75–1.7 s while the sound plays on, though the decoder could
  deliver ~40 frames a second. It no longer freezes outright (2737f3f).
- **Not caught by the selftest:** `slowDecodingForTest` slows each picture produced,
  not each frame decoded, and the test video decodes the skipped frames almost free.
- **Reproduce:** play a 4K60 H.264 or HEVC file on a machine that decodes it in
  software (`testmedia/heavy4k_h264.mp4` and `heavy4k_hevc.mp4` here, made by hand;
  `tools/make_test_media.py` doesn't make them), and watch the viewer against the
  timecode.
- **Proper fix (a design choice — what to show when the decoder can't keep up):**
  either (a) while behind, show each frame as it is decoded, in order, and jump ahead
  only at a key frame — every frame the decoder can do, running late, caught up at
  each key frame; or (b) keep a running cost per decoded frame and, when it exceeds the
  frame interval, stop decoding forward through skipped frames and aim for frames the
  decoder can reach in time: key frames ahead of the clock (`keyFrameAt` near `t` plus
  the expected cost, its `landsOn` telling where it will land), showing each as the
  clock reaches it, back to every frame once the decoder is ahead again. (a) is
  smoother, (b) more current. Measure on the heavy 4K files;
  a selftest hook that charges per decoded frame (the reader's decode count) would make
  the test see it. Decoding on the GPU without the readback stall (below) would make
  the case rarer.

## Technical debt

### Every source's sound is held in memory, whole

- **Where:** `MediaStore::work` decodes a source's sound in full (`mfio::decodeFile`)
  into a `SourceMedia::audio` buffer of stereo float at 48 kHz, and keeps it for as long
  as the project is open.
- **Cost:** 23 MB a minute of footage. A project of an hour of clips holds ~1.4 GB.
- **Why it is this way:** the engine's mixer runs on the audio thread, which must not
  block on a decoder; whole buffers are what the audio editor's engine mixes, and they
  make the waveform and an export's mix trivial.
- **Proper fix:** stream it. A per-source cache of decoded blocks (a few seconds each),
  filled ahead of the playhead by a worker the way `VideoPlayer` fills frames, read by
  `TimelineSource` without locking (a block it doesn't have yet plays as silence and is
  counted); the waveform from the `PeakCache` alone, built in the same streaming pass
  and kept; an export decoding sequentially as it renders. Storing the cache as 16-bit
  would halve even that.

### Frames read back from the GPU stall the pipeline

- **Where:** `media::Reader` with the Direct3D 11 device: each frame is locked
  (`IMF2DBuffer::Lock2D`) into system memory to be drawn with GDI and encoded.
- **Symptom:** measured slower than software decoding (4K HEVC 17 ms a frame against
  11), so the GPU is used only for what software can't decode.
- **Proper fix:** keep frames on the GPU for the viewer: a Direct3D 11 swap chain in the
  viewer's rectangle, drawing the decoder's textures with the video processor, so only
  thumbnails and exports come back to system memory.
