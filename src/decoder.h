#pragma once
#include "audio_buffer.h"
#include <cstdint>
#include <string>

namespace mfio {

// Call once at startup / shutdown.
bool startup();
void shutdown();

// Decode the first audio stream of any file Media Foundation reads (wav, mp3, m4a,
// flac, wma, and the sound of mp4, mov, mkv, wmv, ... videos) to canonical stereo
// float PCM at `targetRate`, laid out so that sample 0 is time 0 of the file: the
// first sample's time, less `offsetHns` (the file's edit list, media::Info), says
// where the sound starts -- earlier samples (an encoder's priming) are dropped, and
// a later start is padded with silence, so the sound lines up with the pictures.
// Returns nullptr on failure and fills `err` with a short message. `keepGoing`, if
// given, is asked now and then (with `ctx`) and stops the decode, failed, when false.
AudioBufferPtr decodeFile(const std::wstring& path, int targetRate, std::wstring* err = nullptr,
                          int64_t offsetHns = 0, bool (*keepGoing)(void*) = nullptr, void* ctx = nullptr);

} // namespace mfio
