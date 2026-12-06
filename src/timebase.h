#pragma once
#include "model.h"
#include <cstdint>
#include <cmath>
#include <string>
#include <cwchar>

// Conversions between the project's time base (frames of audio at kRate) and the
// two other clocks in play: Media Foundation's (100 ns units, "hns") and a video
// frame grid (a frame rate as num/den). Pure, so the selftest reaches it.
namespace tb {

constexpr int64_t kHnsPerSec = 10000000;

// Project frames <-> hns, rounded to the nearest. A day of frames times 1e7 is
// ~4e16, well inside int64.
inline int64_t toHns(int64_t frames) {
    const int64_t n = frames * kHnsPerSec;
    return (n >= 0 ? n + kRate / 2 : n - kRate / 2) / kRate;
}
inline int64_t fromHns(int64_t hns) {
    const int64_t n = hns * kRate;
    return (n >= 0 ? n + kHnsPerSec / 2 : n - kHnsPerSec / 2) / kHnsPerSec;
}

// The video frame grid at `num`/`den` frames per second: where frame k starts, in
// project frames (rounded to the nearest), and which frame is showing at project
// frame f (the last one starting at or before it). A zero rate has no grid: frame
// k starts at k and every f is its own frame, so callers needn't special-case it.
inline int64_t gridStart(int64_t k, int num, int den) {
    if (num <= 0 || den <= 0) return k;
    const int64_t n = k * (int64_t)kRate * den;
    return (n >= 0 ? n + num / 2 : n - num / 2) / num;
}
inline int64_t gridIndex(int64_t f, int num, int den) {
    if (num <= 0 || den <= 0) return f;
    // floor((f + 0.5) * num / (kRate * den)) -- the half frame makes it the inverse
    // of gridStart's rounding: gridIndex(gridStart(k)) == k for every k.
    const int64_t a = (2 * f + 1) * (int64_t)num, b = 2LL * kRate * den;
    return a >= 0 ? a / b : -((-a + b - 1) / b);
}
// The grid boundary nearest to f.
inline int64_t snapToGrid(int64_t f, int num, int den) {
    if (num <= 0 || den <= 0) return f;
    const int64_t k = gridIndex(f, num, den);
    const int64_t a = gridStart(k, num, den), b = gridStart(k + 1, num, den);
    return (f - a <= b - f) ? a : b;
}
// One frame's length near f (frames differ by one sample where the rate doesn't
// divide kRate, as at 29.97).
inline int64_t gridStep(int64_t f, int num, int den) {
    if (num <= 0 || den <= 0) return 1;
    const int64_t k = gridIndex(f, num, den);
    return gridStart(k + 1, num, den) - gridStart(k, num, den);
}

// "30", "29.97", "23.976" -- a frame rate as people write it.
inline std::wstring fpsText(int num, int den) {
    if (num <= 0 || den <= 0) return L"–";
    wchar_t b[32];
    const double v = (double)num / den;
    if (num % den == 0) swprintf(b, 32, L"%d", num / den);
    else swprintf(b, 32, L"%.3f", v);
    std::wstring s = b;
    if (s.find(L'.') != std::wstring::npos) {
        while (!s.empty() && s.back() == L'0') s.pop_back();
        if (!s.empty() && s.back() == L'.') s.pop_back();
    }
    return s;
}

// "0:12:07" -- minutes, seconds and the frame within the second, at a frame rate;
// or "0:12.25" (hundredths) when there is none.
inline std::wstring timecode(int64_t f, int num, int den) {
    if (f < 0) f = 0;
    wchar_t b[48];
    if (num <= 0 || den <= 0) {
        const double s = (double)f / kRate;
        const int m = (int)(s / 60);
        swprintf(b, 48, L"%d:%05.2f", m, s - m * 60);
        return b;
    }
    const int64_t k = gridIndex(f, num, den);
    // Seconds from the frame number, so a frame never shows a second it doesn't
    // start in; frames within the second counted against the nominal rate.
    const int64_t secFrames = (num + den - 1) / den;   // 30 at 29.97
    const int64_t s = (int64_t)std::floor((double)k * den / num);
    int64_t inSec = k - (int64_t)std::ceil((double)s * num / den);
    if (inSec < 0) inSec = 0;
    if (inSec >= secFrames) inSec = secFrames - 1;
    swprintf(b, 48, L"%lld:%02lld:%02lld", (long long)(s / 60), (long long)(s % 60), (long long)inSec);
    return b;
}

} // namespace tb
