#pragma once
#include "audio_buffer.h"
#include <string>

namespace mfio {

enum class ExportFormat { WAV, MP3, AAC, WMA };

struct ExportOptions {
    ExportFormat format = ExportFormat::WAV;
    int channels = 2;           // 1 = mono, 2 = stereo
    int sampleRate = 48000;     // output rate; buffer is resampled to this
    int bitsPerSample = 16;     // WAV only: 16, 24 (int PCM) or 32 (IEEE float)
    int bitrateKbps = 192;      // for compressed formats
};

const wchar_t* extensionFor(ExportFormat f);   // ".wav" etc.
const wchar_t* labelFor(ExportFormat f);       // "WAV (PCM)" etc.

// Turn free text (a clip or project name) into something a save dialog can be
// pre-filled with: characters a path can't hold become '_', and trailing dots /
// spaces are dropped because Windows discards them silently, which would create
// a file under a different name than the dialog displayed. Never returns empty
// — a name made entirely of illegal characters falls back to `fallback`.
std::wstring safeFileName(const std::wstring& s, const std::wstring& fallback = L"clip");

// Build a full path for `baseName` + `ext` inside `dir`, stepping through
// "name (2)", "name (3)"... until one that doesn't exist yet is found. For the
// one-click exports that write a file without a Save-As dialog: there is no
// overwrite prompt to protect an earlier export, so the name gets out of its way
// instead. `baseName` is run through safeFileName, so callers can pass a clip
// name straight in. `dir` may be empty (relative to the working directory) and
// may or may not end in a separator.
std::wstring uniqueFilePath(const std::wstring& dir, const std::wstring& baseName,
                            const std::wstring& ext);

// An export is written to its scratch file (folders::scratchBeside(path, L"exporting"))
// and moved into place when complete, so a cancelled or failed one leaves whatever was
// at `path` -- an earlier export being replaced, say -- as it was.
//
// Put the finished export `scratch` at `path`. Where `path` can't be replaced (open in
// another program, say), the work is kept under a name of its own beside it -- "name
// (new).ext", numbered past any file there -- rather than left in the scratch file the
// next export overwrites, and false returned with a message naming it.
bool finishExport(const std::wstring& scratch, const std::wstring& path, std::wstring* err);

// Encode a canonical stereo-float buffer to disk with the given options
// (downmixing to mono / re-encoding as needed), by way of its scratch file. Returns
// false + message on error.
bool encodeFile(const std::wstring& path, const AudioBuffer& buf,
                const ExportOptions& opts, std::wstring* err = nullptr);

} // namespace mfio
