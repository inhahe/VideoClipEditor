# Known issues / technical debt

Open items only. Fixed things move out of this file; the design rationale for a fix
belongs in `design.md`.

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

### The whole window repaints at 66 Hz while anything plays

- **Where:** `App::onTimer` → `refresh()` → `paint()`, which redraws every card,
  thumbnail and lane into a back buffer each tick.
- **Symptom:** with many clips in the library, playback ticks cost more than they
  should; not yet measured where it starts to show.
- **Proper fix:** invalidate only what moves (the viewer, the playhead's column, the
  playing card's cursor), and draw only what intersects the update region (cards
  outside it skipped), or cache the library in a bitmap redrawn only when it changes.
