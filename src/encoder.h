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

// Files are written by way of a temporary one beside them, moved into place once
// complete: a write that fails part way, or is cancelled, leaves whatever was at the
// path untouched -- an earlier export being replaced, say.
//
// The temporary path for `path`: its name with "." + `what` before the extension
// (which a writer may tell the format by), and a number after that if a file of the
// name is there already -- it may be the work of an earlier write whose move failed,
// or a file of the user's, and isn't touched.
std::wstring tempBeside(const std::wstring& path, const wchar_t* what = L"exporting");
// Put the finished `tmp` in place of `path`. False, with why, if it can't be (the
// file is open in another program, say); `tmp` is then left as it is, holding the
// work, and the message names it.
bool moveIntoPlace(const std::wstring& tmp, const std::wstring& path, std::wstring* err);

// Encode a canonical stereo-float buffer to disk with the given options
// (downmixing to mono / re-encoding as needed), by way of tempBeside. Returns false
// + message on error.
bool encodeFile(const std::wstring& path, const AudioBuffer& buf,
                const ExportOptions& opts, std::wstring* err = nullptr);

} // namespace mfio
