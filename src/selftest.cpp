// Headless self-test: the model's rules, the media layer, export, the document and
// its file, the background readers, playback geometry -- and, ported from the audio
// editor this app grew out of, the engine, the layout arithmetic and the launch rules.
// Run with:  VideoClipEditor.exe --selftest
// Results are written to selftest.log next to the exe. Everything it needs it makes
// itself (its test videos are written with the app's own encoder), and every file it
// makes starts with _selftest and is deleted again.
#include "audio_buffer.h"
#include "decoder.h"
#include "encoder.h"
#include "document.h"
#include "engine.h"
#include "assoc.h"
#include "exepath.h"
#include "folders.h"
#include "handoff.h"
#include "launch.h"
#include "layout.h"
#include "media.h"
#include "mediastore.h"
#include "mp4.h"
#include "placement.h"
#include "plan.h"
#include "resource.h"
#include "timebase.h"
#include "transport.h"
#include "selhistory.h"
#include "snap.h"
#include "videoexport.h"
#include "videoplayer.h"
#include "volume.h"
#include "waveform.h"
#include <windows.h>
#include <objbase.h>
#include <mmdeviceapi.h>
#include <audiopolicy.h>
#include <endpointvolume.h>
#include <mmreg.h>
#include <ksmedia.h>
#include <shellapi.h>
#include <shlwapi.h>
#include <wincodec.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <wrl/client.h>
#include <string>
#include <cmath>
#include <cstdio>
#include <vector>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <set>

// This process's audio session on the default output device -- the default session,
// which the engine's stream joins: its peak meter, which shows what the process
// actually hands Windows' mixer, and whether it plays at full volume, unmuted.
struct OwnSession {
    Microsoft::WRL::ComPtr<IAudioMeterInformation> meter;   // null if there is none
    bool atFullVolume = false;
};
static OwnSession ownSession() {
    using Microsoft::WRL::ComPtr;
    OwnSession s;
    ComPtr<IMMDeviceEnumerator> devices;
    ComPtr<IMMDevice> device;
    ComPtr<IAudioSessionManager> manager;
    ComPtr<IAudioSessionControl> control;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                IID_PPV_ARGS(devices.GetAddressOf()))) ||
        FAILED(devices->GetDefaultAudioEndpoint(eRender, eConsole, device.GetAddressOf())) ||
        FAILED(device->Activate(__uuidof(IAudioSessionManager), CLSCTX_ALL, nullptr,
                                (void**)manager.GetAddressOf())) ||
        FAILED(manager->GetAudioSessionControl(nullptr, 0, control.GetAddressOf())) ||
        FAILED(control.As(&s.meter)))
        return OwnSession{};
    ComPtr<ISimpleAudioVolume> volume;
    float level = 0.0f;
    BOOL muted = TRUE;
    s.atFullVolume = SUCCEEDED(manager->GetSimpleAudioVolume(nullptr, FALSE, volume.GetAddressOf())) &&
                     SUCCEEDED(volume->GetMasterVolume(&level)) && SUCCEEDED(volume->GetMute(&muted)) &&
                     level > 0.999f && !muted;
    return s;
}

static AudioBufferPtr makeSine(int rate, double seconds, double freq) {
    auto b = std::make_shared<AudioBuffer>();
    b->sampleRate = rate; b->channels = 2;
    int64_t nf = (int64_t)(rate * seconds);
    b->samples.resize((size_t)nf * 2);
    for (int64_t i = 0; i < nf; ++i) {
        float v = (float)(0.5 * std::sin(2.0 * 3.14159265358979 * freq * i / rate));
        b->samples[i * 2] = v; b->samples[i * 2 + 1] = v;
    }
    return b;
}

static double rms(const AudioBuffer& b) {
    double s = 0; for (float v : b.samples) s += (double)v * v;
    return b.samples.empty() ? 0 : std::sqrt(s / b.samples.size());
}

// A whole buffer as something the engine plays, at `gain`: a clip of one segment.
static std::shared_ptr<TimelineSource> toneSource(const AudioBufferPtr& b, float gain = 1.0f) {
    TimelineSegment s;
    s.buf = b; s.length = b->frames(); s.gain = gain;
    return std::make_shared<TimelineSource>(std::vector<TimelineSegment>{ s }, b->frames());
}

// The test pictures: every frame carries its own number as ten black or white blocks
// (bit 0 leftmost), a red square marks the top-left corner and a green one the
// top-right, so a decoder's frame accuracy and the picture's orientation can both be
// read straight off what comes back.
static void drawIndex(std::vector<uint32_t>& px, int w, int h, int n) {
    std::fill(px.begin(), px.end(), 0xFF808080u);
    for (int b = 0; b < 10; ++b) {
        const uint32_t c = (n >> b) & 1 ? 0xFFFFFFFFu : 0xFF000000u;
        for (int y = 32; y < 56; ++y) for (int x = 32 + b * 30; x < 56 + b * 30; ++x) px[(size_t)y * w + x] = c;
    }
    for (int y = 0; y < 24; ++y)
        for (int x = 0; x < 24; ++x) { px[(size_t)y * w + x] = 0xFFFF0000u; px[(size_t)y * w + (w - 1 - x)] = 0xFF00FF00u; }
}
// The number drawIndex put on a frame `srcW` wide, read from `f` (any size); -1 if
// the frame isn't one of the test pictures (black, say).
static int readIndex(const media::Frame& f, int srcW) {
    const double s = (double)f.w / srcW;
    int n = 0;
    for (int b = 0; b < 10; ++b) {
        const int x = (int)((32 + b * 30 + 12) * s), y = (int)((32 + 12) * s);
        if (x >= f.w || y >= f.h) return -1;
        const uint32_t p = f.px[(size_t)y * f.w + x];
        const int g = (int)((p >> 16) & 255) + (int)((p >> 8) & 255) + (int)(p & 255);
        if (g > 3 * 190) n |= 1 << b;
        else if (g > 3 * 70) return -1;     // grey where a block should be: not a test frame
    }
    return n;
}
static bool isBlack(const media::Frame& f) {
    for (int y = 0; y < f.h; y += 7)
        for (int x = 0; x < f.w; x += 7)
            if ((f.px[(size_t)y * f.w + x] & 0xFFFFFF) > 0x202020) return false;
    return true;
}
// The colour at (x, y): 'r', 'g', 'k' (black) or '?' -- for the orientation markers.
static char colourAt(const media::Frame& f, int x, int y) {
    const uint32_t p = f.px[(size_t)y * f.w + x];
    const int r = (p >> 16) & 255, g = (p >> 8) & 255, b = p & 255;
    if (r > 180 && g < 90 && b < 90) return 'r';
    if (g > 180 && r < 90 && b < 90) return 'g';
    if (r < 40 && g < 40 && b < 40) return 'k';
    return '?';
}

// Write a test video: `count` frames of drawIndex at `fps`, w x h, with a 440 Hz tone
// and a 1 kHz beep for 0.1 s from 1.0 s when `withSound`. False if Windows can't encode.
static bool writeTestVideo(const std::wstring& path, int w, int h, int fpsNum, int fpsDen, int count,
                           bool withSound, std::wstring* err) {
    vexport::Options o;
    o.width = w; o.height = h; o.fpsNum = fpsNum; o.fpsDen = fpsDen;
    o.videoKbps = 6000; o.audio = withSound;
    vexport::VideoWriter vw;
    if (!vw.open(path, o, err)) return false;
    std::vector<uint32_t> px((size_t)w * h);
    std::vector<float> snd;
    for (int n = 0; n < count; ++n) {
        drawIndex(px, w, h, n);
        const int64_t t0 = (int64_t)std::llround((double)n * 1e7 * fpsDen / fpsNum);
        const int64_t t1 = (int64_t)std::llround((double)(n + 1) * 1e7 * fpsDen / fpsNum);
        if (!vw.writeVideo(px.data(), t0, t1 - t0)) { if (err) *err = L"writeVideo"; vw.abandon(); return false; }
        if (withSound) {
            const int64_t a0 = tb::gridStart(n, fpsNum, fpsDen), a1 = tb::gridStart(n + 1, fpsNum, fpsDen);
            snd.assign((size_t)(a1 - a0) * 2, 0.0f);
            for (int64_t i = a0; i < a1; ++i) {
                const double t = (double)i / kRate;
                const double v = 0.3 * std::sin(2 * 3.14159265358979 * 440 * t) +
                                 (t >= 1.0 && t < 1.1 ? 0.5 * std::sin(2 * 3.14159265358979 * 1000 * t) : 0.0);
                snd[(size_t)(i - a0) * 2] = snd[(size_t)(i - a0) * 2 + 1] = (float)v;
            }
            if (!vw.writeAudio(snd.data(), (int)(a1 - a0), tb::toHns(a0))) { if (err) *err = L"writeAudio"; vw.abandon(); return false; }
        }
    }
    return vw.finish(err);
}
// Write drawIndex(k) at each of `startsHns` (the last lasting as long as the one before),
// no sound, a key frame every `keyframeSpacing` frames (0: the encoder's choice) -- for a
// variable frame rate, and for key frames far apart.
static bool writeFramesAt(const std::wstring& path, int w, int h, const std::vector<int64_t>& startsHns,
                          int keyframeSpacing, std::wstring* err) {
    vexport::Options o;
    o.width = w; o.height = h; o.fpsNum = 30; o.fpsDen = 1;
    o.videoKbps = 4000; o.audio = false; o.keyframeSpacing = keyframeSpacing;
    vexport::VideoWriter vw;
    if (!vw.open(path, o, err)) return false;
    std::vector<uint32_t> px((size_t)w * h);
    for (size_t k = 0; k < startsHns.size(); ++k) {
        drawIndex(px, w, h, (int)k);
        const int64_t d = k + 1 < startsHns.size() ? startsHns[k + 1] - startsHns[k]
                                                   : (k > 0 ? startsHns[k] - startsHns[k - 1] : 333333);
        if (!vw.writeVideo(px.data(), startsHns[k], d)) { vw.abandon(); if (err) *err = L"writeVideo"; return false; }
    }
    return vw.finish(err);
}

// Copy `src`'s video stream into `dst` without re-encoding, giving its frames the times
// `startsHns` -- a variable frame rate, which Windows' encoder won't write (it re-times
// what it is given to its constant rate). The source must have no B-frames, so its
// samples are stored in the order they show.
static bool remuxWithTimes(const std::wstring& src, const std::wstring& dst,
                           const std::vector<int64_t>& startsHns) {
    using Microsoft::WRL::ComPtr;
    ComPtr<IMFSourceReader> rd;
    if (FAILED(MFCreateSourceReaderFromURL(src.c_str(), nullptr, &rd))) return false;
    rd->SetStreamSelection((DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
    rd->SetStreamSelection((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, TRUE);
    ComPtr<IMFMediaType> native;
    if (FAILED(rd->GetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, &native))) return false;
    ComPtr<IMFSinkWriter> w;
    ComPtr<IMFAttributes> a;
    MFCreateAttributes(&a, 1);
    a->SetGUID(MF_TRANSCODE_CONTAINERTYPE, MFTranscodeContainerType_MPEG4);
    DWORD stream = 0;
    if (FAILED(MFCreateSinkWriterFromURL(dst.c_str(), nullptr, a.Get(), &w)) ||
        FAILED(w->AddStream(native.Get(), &stream)) ||
        FAILED(w->SetInputMediaType(stream, native.Get(), nullptr)) || FAILED(w->BeginWriting()))
        return false;
    size_t k = 0;
    for (; k < startsHns.size(); ++k) {
        DWORD flags = 0; LONGLONG ts = 0;
        ComPtr<IMFSample> s;
        if (FAILED(rd->ReadSample((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, nullptr, &flags, &ts, &s)) ||
            (flags & MF_SOURCE_READERF_ENDOFSTREAM) || !s)
            break;
        const int64_t d = k + 1 < startsHns.size() ? startsHns[k + 1] - startsHns[k] : 200000;
        s->SetSampleTime(startsHns[k]);
        s->SetSampleDuration(d);
        if (FAILED(w->WriteSample(stream, s.Get()))) return false;
    }
    return SUCCEEDED(w->Finalize()) && k == startsHns.size();
}

// An uncompressed AVI of `slots` frames at 30 fps, `w` x `h` (w * 3 a multiple of 4),
// frame k showing drawIndex's k -- except where `dropped(k)`: an empty chunk, a frame
// the recorder dropped. Each frame then keeps the nominal duration though the next
// starts later: what a file that stores no durations gives (AVI, MKV, WMV).
static bool writeDroppedAvi(const std::wstring& path, int w, int h, int slots, bool (*dropped)(int)) {
    std::vector<uint8_t> f;
    auto u32 = [&](uint32_t v) { for (int i = 0; i < 4; ++i) f.push_back((uint8_t)(v >> (8 * i))); };
    auto u16 = [&](uint16_t v) { f.push_back((uint8_t)v); f.push_back((uint8_t)(v >> 8)); };
    auto cc = [&](const char* s) { f.insert(f.end(), s, s + 4); };
    auto patch = [&](size_t at, uint32_t v) { for (int i = 0; i < 4; ++i) f[at + i] = (uint8_t)(v >> (8 * i)); };
    const uint32_t frameBytes = (uint32_t)w * h * 3;
    cc("RIFF"); const size_t riffSize = f.size(); u32(0); cc("AVI ");
    cc("LIST"); const size_t hdrlSize = f.size(); u32(0); cc("hdrl");
    cc("avih"); u32(56);
    u32(33333); u32(frameBytes * 30); u32(0); u32(0x10 /*AVIF_HASINDEX*/); u32((uint32_t)slots); u32(0); u32(1);
    u32(frameBytes); u32((uint32_t)w); u32((uint32_t)h); u32(0); u32(0); u32(0); u32(0);
    cc("LIST"); const size_t strlSize = f.size(); u32(0); cc("strl");
    cc("strh"); u32(56);
    cc("vids"); cc("DIB "); u32(0); u16(0); u16(0); u32(0); u32(1); u32(30); u32(0); u32((uint32_t)slots);
    u32(frameBytes); u32(0xFFFFFFFFu); u32(0); u16(0); u16(0); u16((uint16_t)w); u16((uint16_t)h);
    cc("strf"); u32(40);
    u32(40); u32((uint32_t)w); u32((uint32_t)h); u16(1); u16(24); u32(0); u32(frameBytes); u32(0); u32(0); u32(0); u32(0);
    patch(strlSize, (uint32_t)(f.size() - strlSize - 4));
    patch(hdrlSize, (uint32_t)(f.size() - hdrlSize - 4));
    cc("LIST"); const size_t moviSize = f.size(); u32(0); const size_t movi = f.size(); cc("movi");
    struct Entry { uint32_t offset, length; };
    std::vector<Entry> index;
    std::vector<uint32_t> px((size_t)w * h);
    for (int k = 0; k < slots; ++k) {
        const uint32_t len = dropped(k) ? 0 : frameBytes;
        index.push_back({ (uint32_t)(f.size() - movi), len });
        cc("00db"); u32(len);
        if (!len) continue;
        drawIndex(px, w, h, k);
        for (int y = h - 1; y >= 0; --y)   // bottom-up rows of BGR
            for (int x = 0; x < w; ++x) {
                const uint32_t p = px[(size_t)y * w + x];
                f.push_back((uint8_t)p); f.push_back((uint8_t)(p >> 8)); f.push_back((uint8_t)(p >> 16));
            }
    }
    patch(moviSize, (uint32_t)(f.size() - moviSize - 4));
    cc("idx1"); u32((uint32_t)index.size() * 16);
    for (const Entry& e : index) { cc("00db"); u32(e.length ? 0x10 /*AVIIF_KEYFRAME*/ : 0); u32(e.offset); u32(e.length); }
    patch(riffSize, (uint32_t)(f.size() - 8));
    FILE* fp = _wfopen(path.c_str(), L"wb");
    if (!fp) return false;
    const bool ok = fwrite(f.data(), 1, f.size(), fp) == f.size();
    return fclose(fp) == 0 && ok;
}

// Where the 1 kHz beep starts in `a`, in seconds; -1 if it isn't found.
static double beepOnset(const AudioBuffer& a) {
    const size_t n = a.samples.size() / 2;
    if (n < 48000) return -1;
    double base = 0;
    for (size_t i = 24000; i < 28800; ++i) base += a.samples[i * 2] * a.samples[i * 2];
    base /= 4800;
    for (size_t i = 24000; i + 96 < n; ++i) {
        double e = 0;
        for (size_t k = 0; k < 96; ++k) e += a.samples[(i + k) * 2] * a.samples[(i + k) * 2];
        if (e / 96 > base * 1.8) return (double)i / kRate;
    }
    return -1;
}

// A still picture for the WIC path: drawIndex(n) as a PNG.
static bool writeTestPng(const std::wstring& path, int w, int h, int n) {
    using Microsoft::WRL::ComPtr;
    ComPtr<IWICImagingFactory> f;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f)))) return false;
    ComPtr<IWICStream> st;
    ComPtr<IWICBitmapEncoder> enc;
    ComPtr<IWICBitmapFrameEncode> fr;
    if (FAILED(f->CreateStream(&st)) || FAILED(st->InitializeFromFilename(path.c_str(), GENERIC_WRITE)) ||
        FAILED(f->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc)) ||
        FAILED(enc->Initialize(st.Get(), WICBitmapEncoderNoCache)) ||
        FAILED(enc->CreateNewFrame(&fr, nullptr)) || FAILED(fr->Initialize(nullptr)) ||
        FAILED(fr->SetSize((UINT)w, (UINT)h)))
        return false;
    WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
    if (FAILED(fr->SetPixelFormat(&fmt))) return false;
    std::vector<uint32_t> px((size_t)w * h);
    drawIndex(px, w, h, n);
    return SUCCEEDED(fr->WritePixels((UINT)h, (UINT)w * 4, (UINT)(px.size() * 4), (BYTE*)px.data())) &&
           SUCCEEDED(fr->Commit()) && SUCCEEDED(enc->Commit());
}

int runSelfTest() {
    std::wstring dir = exeDir();
    std::wstring logPath = dir + L"\\selftest.log";
    FILE* log = _wfopen(logPath.c_str(), L"w, ccs=UTF-8");
    auto out = [&](const std::wstring& s) { if (log) { fwprintf(log, L"%ls\n", s.c_str()); fflush(log); } };

    int pass = 0, fail = 0;
    auto check = [&](bool ok, const std::wstring& name, const std::wstring& detail = L"") {
        if (ok) { pass++; out(L"[PASS] " + name + (detail.empty() ? L"" : L"  (" + detail + L")")); }
        else    { fail++; out(L"[FAIL] " + name + (detail.empty() ? L"" : L"  (" + detail + L")")); }
    };
    auto num = [](double v, int digits = 3) {
        wchar_t b[64]; swprintf(b, 64, L"%.*f", digits, v); return std::wstring(b);
    };

    if (!mfio::startup()) { out(L"[FAIL] MFStartup"); if (log) fclose(log); return 2; }
    media::startup();
    out(L"Media Foundation started; hardware decoding available: " +
        std::wstring(media::hardwareDecoding() ? L"yes" : L"no"));

    // The thread mfio::startup sets up is the one that runs the window, and Windows
    // expects a UI thread to be a single-threaded apartment.
    {
        APTTYPE type = APTTYPE_CURRENT;
        APTTYPEQUALIFIER qual = APTTYPEQUALIFIER_NONE;
        const bool known = SUCCEEDED(CoGetApartmentType(&type, &qual));
        check(known && (type == APTTYPE_STA || type == APTTYPE_MAINSTA),
              L"COM: the UI thread is a single-threaded apartment",
              known ? L"apartment type " + std::to_wstring((int)type) : L"unknown");
    }
    const int rate = kRate;   // what the blocks carried over from the audio editor call it

    // ================================================================ the video editor's own

    // ---- the time base: project frames, Media Foundation's clock, a frame grid
    {
        bool trip = true;
        for (int64_t f : { 0LL, 1LL, 47999LL, 48000LL, 123456789LL, 4147200000LL })
            trip = trip && tb::fromHns(tb::toHns(f)) == f;
        check(trip, L"timebase: frames survive a trip through 100 ns units");
        bool grid = true; std::wstring where;
        const std::pair<int, int> rates[] = { { 24000, 1001 }, { 24, 1 }, { 25, 1 }, { 30000, 1001 },
                                              { 30, 1 }, { 50, 1 }, { 60000, 1001 }, { 60, 1 } };
        for (auto r : rates)
            for (int64_t k = 0; k < 20000 && grid; ++k) {
                const int64_t a = tb::gridStart(k, r.first, r.second), b = tb::gridStart(k + 1, r.first, r.second);
                if (b <= a || tb::gridIndex(a, r.first, r.second) != k || tb::gridIndex(b - 1, r.first, r.second) != k ||
                    tb::snapToGrid(a, r.first, r.second) != a) {
                    grid = false;
                    where = tb::fpsText(r.first, r.second) + L" fps, frame " + std::to_wstring(k);
                }
            }
        check(grid, L"timebase: every frame of a grid starts where the one before ends, and is found again", where);
        check(tb::gridStart(1, 30000, 1001) == 1602 && tb::gridStart(30, 30000, 1001) == 48048 &&
              tb::gridStart(30, 30, 1) == 48000,
              L"timebase: 29.97 and 30 fps frames start where they should");
        check(tb::snapToGrid(1700, 30, 1) == 1600 && tb::snapToGrid(2500, 30, 1) == 3200 &&
              tb::snapToGrid(777, 0, 0) == 777,
              L"timebase: snapping goes to the nearer frame edge, and nowhere without a grid");
        check(tb::timecode(48000, 30, 1) == L"0:01:00" && tb::timecode(48000 + 1600 * 5, 30, 1) == L"0:01:05" &&
              tb::timecode(tb::gridStart(30, 30000, 1001), 30000, 1001) == L"0:01:00" &&
              tb::timecode(tb::gridStart(29, 30000, 1001), 30000, 1001) == L"0:00:29" &&
              tb::timecode(kRate * 61 + kRate / 4, 0, 0) == L"1:01.25",
              L"timebase: timecodes count frames within the second",
              tb::timecode(tb::gridStart(30, 30000, 1001), 30000, 1001));
        check(tb::fpsText(30000, 1001) == L"29.97" && tb::fpsText(24000, 1001) == L"23.976" &&
              tb::fpsText(25, 1) == L"25" && tb::fpsText(0, 0) == L"–",
              L"timebase: frame rates are written as people write them");
    }

    // ---- segment lists: a clip's whole edit
    {
        auto eq = [](const std::vector<Segment>& a, const std::vector<Segment>& b) {
            if (a.size() != b.size()) return false;
            for (size_t i = 0; i < a.size(); ++i) if (!sameSegment(a[i], b[i])) return false;
            return true;
        };
        const std::vector<Segment> v = { { 1, 0, 1000 }, { 2, 500, 300 }, { 1, 2000, 700 } };
        check(segs::total(v) == 2000, L"segments: a clip is as long as its segments together");
        check(eq(segs::slice(v, 900, 1400), { { 1, 900, 100 }, { 2, 500, 300 }, { 1, 2000, 100 } }),
              L"segments: a slice takes the parts of each segment inside it");
        check(eq(segs::cut(v, 900, 1400), { { 1, 0, 900 }, { 1, 2100, 600 } }) && segs::total(segs::cut(v, 900, 1400)) == 1500,
              L"segments: a cut closes the gap");
        const std::vector<Segment> one = { { 1, 0, 1000 } };
        const std::vector<Segment> split = segs::cut(one, 400, 600);
        check(eq(split, { { 1, 0, 400 }, { 1, 600, 400 } }), L"segments: a cut in one segment leaves two");
        check(eq(segs::normalize({ { 1, 0, 400 }, { 1, 400, 600 }, { 3, 0, 0 } }), one),
              L"segments: neighbours that continue each other are one, and empty ones go");
        const std::vector<Segment> muted = segs::setMuted(one, 200, 300, true);
        check(eq(muted, { { 1, 0, 200 }, { 1, 200, 100, true }, { 1, 300, 700 } }) && segs::total(muted) == 1000,
              L"segments: muting a range keeps the length and marks just that range");
        check(eq(segs::setMuted(muted, 200, 300, false), one), L"segments: unmuting it again leaves no join behind");
        int i = -1; int64_t off = -1;
        const bool l1 = segs::locate(v, 1000, i, off) && i == 1 && off == 0;
        const bool l2 = segs::locate(v, 1999, i, off) && i == 2 && off == 699;
        const bool l3 = segs::locate(v, 5000, i, off) && i == 2 && off == 700;
        check(l1 && l2 && l3 && !segs::locate({}, 0, i, off), L"segments: a clip frame is found in its segment");
        check(segs::slice(v, 3000, 4000).empty() && segs::slice(v, 500, 500).empty(),
              L"segments: a slice of nothing is empty");
    }

    // ---- what plays: the picture's compositing and the mix (plan.h)
    {
        std::vector<Source> srcs(4);
        srcs[0].id = 1; srcs[0].hasVideo = srcs[0].hasAudio = true; srcs[0].width = 640; srcs[0].height = 360;
        srcs[1].id = 2; srcs[1].hasAudio = true;                                   // sound only
        srcs[2].id = 3; srcs[2].hasVideo = true; srcs[2].still = true;            // a picture
        srcs[3].id = 4; srcs[3].hasVideo = true;                                   // pictures only
        const plan::SourceLookup look = [&](int id) -> const Source* {
            for (const Source& s : srcs) if (s.id == id) return &s;
            return nullptr;
        };
        Project p;
        auto clip = [&](int id, std::vector<Segment> s, float gain = 1.0f) {
            Clip c; c.id = id; c.name = L"c" + std::to_wstring(id); c.segments = std::move(s); c.gain = gain;
            p.library.push_back(c);
        };
        clip(1, { { 1, 1000, 10000 } });                // A: video + sound
        clip(2, { { 2, 0, 20000 } }, 0.5f);             // B: sound only
        clip(3, { { 3, 0, 5000 } });                    // C: a still
        clip(4, { { 4, 0, 10000 } });                   // D: pictures only
        clip(5, { { 2, 0, 2000 } });                    // E: sound only, on the top track
        auto place = [](Track& t, int clipId, int64_t at, int64_t len) {
            PlacedClip pc; pc.clipId = clipId; pc.startFrame = at; pc.lengthFrames = len; t.clips.push_back(pc);
        };
        Track t0; t0.id = 1; place(t0, 1, 0, 10000); place(t0, 5, 10000, 2000); place(t0, 3, 15000, 5000);
        Track t1; t1.id = 2; place(t1, 4, 5000, 10000);
        Track t2; t2.id = 3; t2.gain = 2.0f; place(t2, 2, 0, 20000);
        p.tracks = { t0, t1, t2 };
        p.mixGain = 1.5f;
        auto span = [](int64_t a, int64_t b, int src, int64_t at, bool still = false) {
            plan::VideoSpan s; s.start = a; s.end = b; s.sourceId = src; s.srcAt = at; s.still = still; return s;
        };
        auto same = [](const std::vector<plan::VideoSpan>& x, const std::vector<plan::VideoSpan>& y) {
            if (x.size() != y.size()) return false;
            for (size_t i = 0; i < x.size(); ++i)
                if (x[i].start != y[i].start || x[i].end != y[i].end || x[i].sourceId != y[i].sourceId ||
                    (!x[i].still && x[i].srcAt != y[i].srcAt) || x[i].still != y[i].still)
                    return false;
            return true;
        };
        const std::vector<plan::VideoSpan> v = plan::timelineVideo(p, look);
        check(same(v, { span(0, 10000, 1, 1000), span(10000, 15000, 4, 5000), span(15000, 20000, 3, 0, true) }),
              L"plan: the top track's pictures cover the ones below, and only where it has pictures",
              std::to_wstring(v.size()) + L" spans");
        p.tracks[0].hidden = true;
        check(same(plan::timelineVideo(p, look), { span(5000, 15000, 4, 0) }),
              L"plan: a hidden track shows what is behind it");
        p.tracks[0].hidden = false;
        check(plan::at(v, 9999) && plan::at(v, 9999)->sourceId == 1 && plan::at(v, 10000)->sourceId == 4 &&
              !plan::at(v, 20000) && plan::at(v, 0) && plan::at(v, 12345)->srcFrame(12345) == 5000 + 2345,
              L"plan: what shows at a time, and from where in its file");
        const std::vector<plan::AudioSpan> a = plan::timelineAudio(p, look);
        bool aok = a.size() == 3;
        if (aok) {
            aok = a[0].sourceId == 1 && a[0].start == 0 && a[0].srcAt == 1000 && a[0].length == 10000 &&
                  std::fabs(a[0].gain - 1.5f) < 1e-6f &&
                  a[1].sourceId == 2 && a[1].start == 10000 && a[1].length == 2000 &&
                  a[2].sourceId == 2 && a[2].start == 0 && std::fabs(a[2].gain - 0.5f * 2.0f * 1.5f) < 1e-6f;
        }
        check(aok, L"plan: every track's sound is mixed, at clip x track x mix volume", std::to_wstring(a.size()) + L" spans");
        p.tracks[2].muted = true;
        check(plan::timelineAudio(p, look).size() == 2, L"plan: a muted track's sound is left out");
        p.tracks[2].muted = false;
        Clip m; m.id = 9; m.segments = { { 1, 0, 100 }, { 1, 100, 100, true } };
        const auto mv = plan::clipVideo(m, look);
        const auto ma = plan::clipAudio(m, look, 1.0f);
        check(mv.size() == 1 && mv[0].end == 200 && ma.size() == 1 && ma[0].length == 100,
              L"plan: muting a stretch silences it without cutting its pictures");
        check(plan::clipVideo(p.library[0], look, 7000, 4000).size() == 1 &&
              plan::clipVideo(p.library[0], look, 7000, 4000)[0].end == 11000,
              L"plan: a placement shorter than its clip plays only its length");
    }

    // ---- where an MP4's tracks start (mp4.h): edit lists, which Media Foundation ignores
    {
        auto be32 = [](std::vector<uint8_t>& b, uint32_t v) {
            for (int i = 3; i >= 0; --i) b.push_back((uint8_t)(v >> (i * 8)));
        };
        auto be64 = [&](std::vector<uint8_t>& b, uint64_t v) { be32(b, (uint32_t)(v >> 32)); be32(b, (uint32_t)v); };
        auto box = [&](const char* type, const std::vector<uint8_t>& body) {
            std::vector<uint8_t> b;
            be32(b, (uint32_t)(body.size() + 8));
            b.insert(b.end(), type, type + 4);
            b.insert(b.end(), body.begin(), body.end());
            return b;
        };
        auto cat = [](std::initializer_list<std::vector<uint8_t>> parts) {
            std::vector<uint8_t> out;
            for (const auto& p : parts) out.insert(out.end(), p.begin(), p.end());
            return out;
        };
        auto mdhd = [&](uint32_t scale) {
            std::vector<uint8_t> b; be32(b, 0); be32(b, 0); be32(b, 0); be32(b, scale); be32(b, 0); be32(b, 0);
            return box("mdhd", b);
        };
        auto hdlr = [&](const char* kind) {
            std::vector<uint8_t> b; be32(b, 0); be32(b, 0); b.insert(b.end(), kind, kind + 4);
            for (int i = 0; i < 12; ++i) b.push_back(0);
            return box("hdlr", b);
        };
        std::vector<uint8_t> mv; be32(mv, 0); be32(mv, 0); be32(mv, 0); be32(mv, 1000); be32(mv, 0);
        // Video: B-frame delay of 1024 ticks at 15360/s (two frames at 30 fps), v0 elst.
        std::vector<uint8_t> ve; be32(ve, 0); be32(ve, 1); be32(ve, 4000); be32(ve, 1024); be32(ve, 0x00010000);
        // Sound: an empty edit of 0.5 s, then the priming (1024 samples at 48000), v1 elst.
        std::vector<uint8_t> ae; be32(ae, 0x01000000); be32(ae, 2);
        be64(ae, 500); be64(ae, (uint64_t)-1); be32(ae, 0x00010000);
        be64(ae, 4000); be64(ae, 1024); be32(ae, 0x00010000);
        const std::vector<uint8_t> moov = box("moov", cat({
            box("mvhd", mv),
            box("trak", cat({ box("edts", box("elst", ve)), box("mdia", cat({ mdhd(15360), hdlr("vide") })) })),
            box("trak", cat({ box("edts", box("elst", ae)), box("mdia", cat({ mdhd(48000), hdlr("soun") })) })),
        }));
        const mp4::Starts st = mp4::fromMoov(moov.data(), moov.size());
        check(st.video.found && st.video.offsetHns == 666667,
              L"mp4: a video track's B-frame delay is read from its edit list", std::to_wstring(st.video.offsetHns));
        check(st.audio.found && std::llabs(st.audio.offsetHns - (int64_t)((1024.0 / 48000 - 0.5) * 1e7)) <= 1,
              L"mp4: a sound track's priming, less an empty edit in front of it", std::to_wstring(st.audio.offsetHns));
        const std::wstring notMp4 = dir + L"\\_selftest_notmp4.bin";
        if (FILE* f = _wfopen(notMp4.c_str(), L"wb")) { fwrite("RIFF\x10\0\0\0WAVEfmt ", 1, 16, f); fclose(f); }
        check(!mp4::read(notMp4).video.found && !mp4::read(dir + L"\\_selftest_absent.mp4").audio.found,
              L"mp4: another kind of file, or none, has no edit lists");
        DeleteFileW(notMp4.c_str());
        // Damaged: a box claiming to be longer than the file.
        std::vector<uint8_t> bad = moov; bad[3] = 0xFF; bad[2] = 0xFF;
        const mp4::Starts sb = mp4::fromMoov(bad.data(), bad.size());
        check(!sb.video.found || sb.video.offsetHns >= 0, L"mp4: a damaged box is not read past its end");

        // Frame times from the sample tables: five samples at 1000/s, decode times 0,
        // 100 (x2), then 50 (x2) apart, composition offsets 200, 0, 0, 100, 100.
        auto tables = [&](uint32_t samples, const std::vector<uint32_t>& stts, const std::vector<uint32_t>& ctts,
                          bool fragmented = false) {
            std::vector<uint8_t> sz; be32(sz, 0); be32(sz, 0); be32(sz, samples);
            std::vector<uint8_t> ts; be32(ts, 0); be32(ts, (uint32_t)stts.size() / 2);
            for (uint32_t v : stts) be32(ts, v);
            std::vector<uint8_t> cs; be32(cs, 0); be32(cs, (uint32_t)ctts.size() / 2);
            for (uint32_t v : ctts) be32(cs, v);
            std::vector<uint8_t> stbl = cat({ box("stts", ts), box("stsz", sz) });
            if (!ctts.empty()) stbl = cat({ stbl, box("ctts", cs) });
            const std::vector<uint8_t> trak = box("trak", box("mdia", cat({ mdhd(1000), hdlr("vide"),
                                                                           box("minf", box("stbl", stbl)) })));
            return box("moov", fragmented ? cat({ box("mvex", {}), trak }) : trak);
        };
        const std::vector<uint8_t> good = tables(5, { 2, 100, 3, 50 }, { 1, 200, 2, 0, 2, 100 });
        const std::vector<int64_t> vt = mp4::videoTimesFromMoov(good.data(), good.size());
        // dts 0 100 200 250 300; + 200 0 0 100 100 -> 200 100 200 350 400 ms
        const std::vector<int64_t> wantT = { 2000000, 1000000, 2000000, 3500000, 4000000 };
        // Tables that don't cover every sample, or claim more than there is: nothing,
        // so the frames are read instead.
        const std::vector<uint8_t> shortStts = tables(5, { 2, 100 }, {});
        const std::vector<uint8_t> longCtts = tables(5, { 5, 100 }, { 9, 0 });
        std::vector<uint8_t> cut = good; cut.resize(cut.size() - 6);
        // A fragmented file's tables may hold only its first fragment: none taken.
        const std::vector<uint8_t> frag = tables(5, { 2, 100, 3, 50 }, { 1, 200, 2, 0, 2, 100 }, true);
        check(vt == wantT && mp4::videoTimesFromMoov(shortStts.data(), shortStts.size()).empty() &&
              mp4::videoTimesFromMoov(longCtts.data(), longCtts.size()).empty() &&
              mp4::videoTimesFromMoov(cut.data(), cut.size()).empty() &&
              mp4::videoTimesFromMoov(frag.data(), frag.size()).empty(),
              L"mp4: frame times from the sample tables; tables that don't add up, or a fragmented "
              L"file's, give none");
    }

    // ---- media: a video written with the app's own encoder, and read back frame by frame
    const std::wstring vid = dir + L"\\_selftest_video.mp4";
    const int VW = 480, VH = 270;
    bool haveVideo = false;
    {
        std::wstring err;
        haveVideo = writeTestVideo(vid, VW, VH, 30, 1, 90, true, &err);
        check(haveVideo, L"video: H.264 and AAC written with the Sink Writer", err);
    }
    if (haveVideo) {
        const media::Info in = media::probe(vid);
        check(in.ok && in.hasVideo && in.hasAudio && in.width == VW && in.height == VH &&
              in.fpsNum == 30 * in.fpsDen && std::llabs(in.durationHns - 30000000) < 1000000,
              L"video: probed as written", std::to_wstring(in.width) + L"x" + std::to_wstring(in.height) + L" " +
              tb::fpsText(in.fpsNum, in.fpsDen) + L" fps, " + num(in.durationHns / 1e7) + L" s");
        media::Reader rd;
        std::wstring err;
        const bool opened = rd.open(vid, VW, VH, &err);
        check(opened && rd.outW() == VW && rd.outH() == VH, L"video: opened for frames at full size", err);
        if (opened) {
            int wrong = 0; std::wstring firstWrong;
            const int seeks0 = rd.seekCount();
            for (int k = 0; k < 90; ++k) {
                media::FramePtr f = rd.frameAt(tb::toHns(tb::gridStart(k, 30, 1)));
                const int got = f ? readIndex(*f, VW) : -2;
                if (got != k) { if (!wrong++) firstWrong = std::to_wstring(k) + L" read as " + std::to_wstring(got); }
            }
            check(wrong == 0, L"video: every frame, in order, is the one asked for", firstWrong);
            check(rd.seekCount() == seeks0, L"video: playing through decodes forward without seeking",
                  std::to_wstring(rd.seekCount() - seeks0) + L" seeks");
            media::FramePtr f0 = rd.frameAt(0);
            check(f0 && colourAt(*f0, 2, 2) == 'r' && colourAt(*f0, VW - 3, 2) == 'g',
                  L"video: the picture comes back the right way up and round");
            wrong = 0; firstWrong.clear();
            for (int k : { 75, 3, 44, 89, 0, 60, 61, 59, 30 }) {
                media::FramePtr f = rd.frameAt(tb::toHns(tb::gridStart(k, 30, 1)));
                const int got = f ? readIndex(*f, VW) : -2;
                if (got != k) { if (!wrong++) firstWrong = std::to_wstring(k) + L" read as " + std::to_wstring(got); }
            }
            check(wrong == 0, L"video: frames asked for out of order are exact too (seek, then decode forward)", firstWrong);
            media::FramePtr mid = rd.frameAt(tb::toHns(tb::gridStart(10, 30, 1) + 800));
            check(mid && readIndex(*mid, VW) == 10, L"video: a time inside a frame gives that frame");
            rd.frameAt(tb::toHns(kRate * 5));
            const int s1 = rd.seekCount();
            media::FramePtr end = rd.frameAt(tb::toHns(kRate * 5));
            rd.frameAt(tb::toHns(kRate * 6));
            check(end && readIndex(*end, VW) == 89 && rd.seekCount() == s1,
                  L"video: past the end, the last frame stays -- without seeking again for it");
            const int64_t target = tb::toHns(tb::gridStart(70, 30, 1));
            media::FramePtr key = rd.keyFrameAt(target);
            const int s2 = rd.seekCount();
            const bool reach = rd.reachable(target);
            media::FramePtr exact = rd.frameAt(target);
            check(key && key->pts <= target && reach && exact && readIndex(*exact, VW) == 70 && rd.seekCount() == s2,
                  L"video: a quick key frame, then the exact one decoded on from it without another seek",
                  key ? L"key frame at " + num(key->pts / 1e7) + L" s" : L"none");
        }
        media::Reader halfSize;
        if (halfSize.open(vid, VW / 2, VH / 2, &err)) {
            media::FramePtr f = halfSize.frameAt(tb::toHns(tb::gridStart(33, 30, 1)));
            check(halfSize.outW() == VW / 2 && f && f->w == VW / 2 && readIndex(*f, VW) == 33,
                  L"video: decoded straight to a smaller size, the right frame still");
        } else check(false, L"video: opens at a smaller size", err);
        // An export bigger than the picture: decoded straight to it, enlarged, when asked
        // -- and only then (the viewer and thumbnails never enlarge).
        media::Reader twice, asIs;
        if (twice.open(vid, VW * 2, VH * 2, &err, true) && asIs.open(vid, VW * 2, VH * 2, &err)) {
            media::FramePtr f = twice.frameAt(tb::toHns(tb::gridStart(33, 30, 1)));
            check(twice.outW() == VW * 2 && f && f->w == VW * 2 && f->h == VH * 2 && readIndex(*f, VW) == 33 &&
                  asIs.outW() == VW,
                  L"video: decoded straight to a bigger size when asked, the right frame still");
        } else check(false, L"video: opens at a bigger size", err);
        // The sound, on the pictures' timeline: the beep that starts with frame 30.
        AudioBufferPtr snd = mfio::decodeFile(vid, kRate, &err, in.audioOffsetHns);
        const double onset = snd ? beepOnset(*snd) : -1;
        check(snd && std::fabs(onset - 1.0) < 0.006 && std::llabs(snd->frames() - 3 * kRate) < kRate / 10,
              L"video: its sound is in step with its pictures", L"beep at " + num(onset, 4) + L" s");
    }
    if (haveVideo) {
        const std::wstring ntsc = dir + L"\\_selftest_2997.mp4";
        std::wstring err;
        if (writeTestVideo(ntsc, VW, VH, 30000, 1001, 60, false, &err)) {
            media::Reader rd;
            int wrong = 0;
            if (rd.open(ntsc, VW, VH, &err))
                for (int k = 0; k < 60; ++k) {
                    media::FramePtr f = rd.frameAt(tb::toHns(tb::gridStart(k, 30000, 1001)));
                    if (!f || readIndex(*f, VW) != k) ++wrong;
                }
            else wrong = -1;
            const media::Info ni = media::probe(ntsc);
            check(wrong == 0 && ni.fpsNum == 30000 && ni.fpsDen == 1001 && !ni.hasAudio,
                  L"video: 29.97 fps, every frame exact on its grid", std::to_wstring(wrong) + L" wrong");
        } else check(false, L"video: a 29.97 fps file can be written", err);
        DeleteFileW(ntsc.c_str());
    }

    // ---- the frames' own times (media::frameTimes), and a variable frame rate
    if (haveVideo) {
        const media::Info in = media::probe(vid);
        const std::vector<int64_t> ft = media::frameTimes(vid, in.videoOffsetHns, nullptr, nullptr);
        bool even = ft.size() == 90;
        for (size_t k = 0; even && k < ft.size(); ++k)
            even = std::llabs(ft[k] - (int64_t)std::llround(k * 1e7 / 30)) <= 2;
        check(even && !mp4::videoTimes(vid).empty(),
              L"frame times: one per frame, from the file's sample tables (B-frames reordered)",
              std::to_wstring(ft.size()) + L" times");
        // Which key frame a seek lands on, without decoding: a key frame every second, so
        // 0, 0.4 and 0.9 s land on the first, 1.1 and 1.9 s on the next, a second on.
        {
            const std::wstring keys = dir + L"\\_selftest_keys.mp4";
            std::vector<int64_t> at30;
            for (int k = 0; k < 60; ++k) at30.push_back((int64_t)std::llround(k * 1e7 / 30));
            std::wstring kerr;
            if (writeFramesAt(keys, VW, VH, at30, 30, &kerr)) {
                media::KeyProbe kp;
                const bool opened = kp.open(keys, media::probe(keys).videoOffsetHns);
                const int64_t k0 = kp.landsOn(0), k4 = kp.landsOn(4000000), k9 = kp.landsOn(9000000),
                              k11 = kp.landsOn(11000000), k19 = kp.landsOn(19000000);
                check(opened && k0 != INT64_MIN && k0 == k4 && k4 == k9 && k11 == k19 &&
                      std::llabs((k11 - k0) - 10000000) <= 2,
                      L"key frames: where a seek lands, found without decoding",
                      num((k11 - k0) / 1e7, 3) + L" s between the first two");
            } else check(false, L"key frames: a test video with a key frame every second", kerr);
            DeleteFileW(keys.c_str());
        }
        // A variable frame rate -- ten frames 40 ms apart, then twenty 20 ms apart, as a
        // phone's can be: the test video's first 30 frames, re-timed without re-encoding.
        std::vector<int64_t> starts;
        for (int k = 0, t = 0; k < 30; ++k) { starts.push_back(t); t += k < 10 ? 400000 : 200000; }
        const std::wstring vfr = dir + L"\\_selftest_vfr.mp4";
        if (in.videoOffsetHns == 0 && remuxWithTimes(vid, vfr, starts)) {
            const media::Info vi = media::probe(vfr);
            const std::vector<int64_t> vt = media::frameTimes(vfr, vi.videoOffsetHns, nullptr, nullptr);
            bool same = vt.size() == starts.size();
            for (size_t k = 0; same && k < vt.size(); ++k) same = std::llabs(vt[k] - starts[k]) <= 2;
            check(same, L"frame times: a variable frame rate's own frame times",
                  std::to_wstring(vt.size()) + L" times");
            // The advanced video processor re-times frames onto the nominal rate unless
            // told not to (Reader::keepFrameTimes): frames then come out dropped and
            // repeated.
            media::Reader rd;
            std::wstring err;
            int wrong = rd.open(vfr, VW, VH, &err) ? 0 : -1;
            for (size_t k = 0; wrong >= 0 && k < starts.size(); ++k) {
                media::FramePtr f = rd.frameAt(starts[k] + 1000);
                if (!f || readIndex(*f, VW) != (int)k || std::llabs(f->pts - starts[k]) > 2) ++wrong;
            }
            check(wrong == 0, L"video: a variable frame rate decodes every frame, at its own time",
                  std::to_wstring(wrong) + L" wrong");
            // Each frame shows until the next starts, and the last to the end; played,
            // the picture moves on frame by frame (a phone's variable-rate MP4, whose
            // stored durations are the gaps: see the AVI below for ones that fall short).
            int bad = 0;
            for (size_t k = 0; k < starts.size(); ++k) {
                media::FramePtr f = rd.frameAt(starts[k] + 1000);
                const int64_t until = rd.shownUntil();
                const bool ok = k + 1 < starts.size() ? std::llabs(until - starts[k + 1]) <= 2 : until == INT64_MAX;
                if (!f || !ok) ++bad;
            }
            check(bad == 0, L"video: a variable frame rate's frames each show until the next starts",
                  std::to_wstring(bad) + L" wrong");
            VideoPlayer vp;
            vp.start(nullptr, 0);
            vp.setBox(VW, VH);
            auto vfrPic = std::make_shared<VideoPlayer::Picture>();
            plan::VideoSpan whole; whole.start = 0; whole.end = tb::fromHns(starts.back() + 400000);
            whole.sourceId = 1; whole.srcAt = 0;
            vfrPic->spans = { whole }; vfrPic->paths[1] = vfr; vfrPic->length = whole.end;
            vp.show(vfrPic, 0, true);
            std::set<int> seen;
            const auto t0 = std::chrono::steady_clock::now();
            for (;;) {
                const double el = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
                if (el > 1.2) break;
                bool exact = false;
                if (media::FramePtr f = vp.frameFor((int64_t)(el * kRate), &exact); f && exact) seen.insert(readIndex(*f, VW));
                Sleep(4);
            }
            vp.stop();
            check(seen.size() >= 20, L"player: playing a variable frame rate, the picture moves on frame by frame",
                  std::to_wstring(seen.size()) + L" of 30 frames shown");

        } else check(false, L"frame times: the test video re-timed to a variable frame rate");
        {
            // Frames dropped in a recording: every third frame of an AVI is an empty
            // chunk, so the frame before it keeps its nominal 33 ms though the next
            // starts 67 ms on (as in any file that stores no durations). Each frame shows
            // until the next starts -- the reader reads one past what it returns, to
            // know -- and the last to the end; one whose duration ends before the time
            // asked for is not the file's last. Played, the picture moves on frame by frame.
            const std::wstring avi = dir + L"\\_selftest_dropped.avi";
            auto drop = [](int k) { return k % 3 == 2; };
            std::vector<int> shown;   // the frames there are
            for (int k = 0; k < 45; ++k) if (!drop(k)) shown.push_back(k);
            {
            media::Reader ar;
            std::wstring aerr;
            if (writeDroppedAvi(avi, VW, VH, 45, drop) && ar.open(avi, VW, VH, &aerr)) {
                int bad = 0;
                int64_t durSeen = -1;
                std::wstring firstBad;
                for (size_t i = 0; i < shown.size(); ++i) {
                    const int64_t at = (int64_t)std::llround(shown[i] * 1e7 / 30);
                    media::FramePtr f = ar.frameAt(at + 1000);
                    if (f && durSeen < 0) durSeen = f->dur;
                    const int64_t until = ar.shownUntil();
                    const int64_t want = i + 1 < shown.size() ? (int64_t)std::llround(shown[i + 1] * 1e7 / 30) : INT64_MAX;
                    const bool ok = f && readIndex(*f, VW) == shown[i] &&
                                    (want == INT64_MAX ? until == INT64_MAX : std::llabs(until - want) <= 10);
                    if (!ok && !bad++)
                        firstBad = L"frame " + std::to_wstring(shown[i]) + L": " +
                                   (f ? std::to_wstring(readIndex(*f, VW)) : std::wstring(L"none")) +
                                   L", until " + num(until / 1e4, 1) + L" ms";
                }
                check(bad == 0 && durSeen > 0 && durSeen < 400000,
                      L"video: a frame whose stored duration falls short shows until the next starts",
                      firstBad + L"; stored duration " + num(durSeen / 1e4, 1) + L" ms");
                // Not an MP4: its frame times are read from the frames themselves.
                const std::vector<int64_t> at = media::frameTimes(avi, 0, nullptr, nullptr);
                bool same = at.size() == shown.size();
                for (size_t i = 0; same && i < at.size(); ++i)
                    same = std::llabs(at[i] - (int64_t)std::llround(shown[i] * 1e7 / 30)) <= 10;
                check(same, L"frame times: a file without sample tables has its frames read for them",
                      std::to_wstring(at.size()) + L" of " + std::to_wstring(shown.size()));
                VideoPlayer vp;
                vp.start(nullptr, 0);
                vp.setBox(VW, VH);
                auto ap = std::make_shared<VideoPlayer::Picture>();
                plan::VideoSpan whole; whole.start = 0; whole.end = kRate * 45 / 30;
                whole.sourceId = 1; whole.srcAt = 0;
                ap->spans = { whole }; ap->paths[1] = avi; ap->length = whole.end;
                vp.show(ap, 0, true);
                std::set<int> seen;
                const auto t0 = std::chrono::steady_clock::now();
                for (;;) {
                    const double el = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
                    if (el > 1.7) break;
                    bool exact = false;
                    if (media::FramePtr f = vp.frameFor((int64_t)(el * kRate), &exact); f && exact) seen.insert(readIndex(*f, VW));
                    Sleep(4);
                }
                vp.stop();
                check(seen.size() * 4 >= shown.size() * 3, L"player: playing it, the picture moves on frame by frame",
                      std::to_wstring(seen.size()) + L" of " + std::to_wstring(shown.size()) + L" frames shown");
            } else check(false, L"video: an AVI with dropped frames, written and read", aerr);
            }   // the reader closes the file
            DeleteFileW(avi.c_str());
        }
        DeleteFileW(vfr.c_str());
        SourceMedia m;
        for (int64_t h : starts) m.frameStarts.push_back(tb::fromHns(h));
        int64_t a = -1, b = -1, a2 = -1, b2 = -1, a0 = -1, b0 = -1;
        const bool e1 = m.frameEdges(tb::fromHns(starts[12]) + 10, a, b);
        const bool e2 = m.frameEdges(tb::fromHns(starts[29]) + 10, a2, b2);
        const bool e0 = m.frameEdges(-50, a0, b0);
        SourceMedia none;
        // Past the last frame's end -- a video whose sound runs on after its pictures --
        // there is no frame: sound alone, every sample a place to cut.
        int64_t a3 = -1, b3 = -1;
        const bool e3 = m.frameEdges(b2 + 100, a3, b3);
        // Pictures that start late: the stretch before the first is one frame of its
        // own, so a step on from 0 lands on the first picture.
        SourceMedia late;
        late.frameStarts = { 1000, 2600, 4200 };
        int64_t a4 = -1, b4 = -1;
        const bool e4 = late.frameEdges(300, a4, b4);
        check(e1 && a == tb::fromHns(starts[12]) && b == tb::fromHns(starts[13]) &&
              e2 && a2 == tb::fromHns(starts[29]) && b2 - a2 == tb::fromHns(starts[29]) - tb::fromHns(starts[28]) &&
              e0 && a0 == 0 && b0 == tb::fromHns(starts[1]) && !e3 && e4 && a4 == 0 && b4 == 1000 &&
              !none.frameEdges(100, a, b),
              L"frame edges: the frame a time falls in, from the real times; the last lasts as long as "
              L"the one before, and after it there is none; before pictures that start late, the stretch "
              L"up to the first; none without an index");
    }

    // ---- still pictures (WIC)
    const std::wstring png = dir + L"\\_selftest_still.png";
    const bool havePng = writeTestPng(png, 400, 300, 7);
    check(havePng, L"still: a PNG written to read back");
    if (havePng) {
        const media::Info in = media::probe(png);
        check(in.ok && in.still && in.hasVideo && !in.hasAudio && in.width == 400 && in.height == 300,
              L"still: probed as a picture");
        media::Reader rd; std::wstring err;
        const bool ok = rd.open(png, 200, 150, &err);
        media::FramePtr a = ok ? rd.frameAt(0) : nullptr, b = ok ? rd.frameAt(123456789) : nullptr;
        check(a && a == b && a->w == 200 && a->h == 150 && readIndex(*a, 400) == 7 && colourAt(*a, 1, 1) == 'r',
              L"still: the same picture at any time, scaled to fit", err);
        // Enlarged only when asked (an export bigger than the picture): the reader does
        // it, once, rather than the export scaling every frame itself.
        media::Reader enlarged, plain;
        media::FramePtr bf = enlarged.open(png, 800, 600, &err, true) ? enlarged.frameAt(0) : nullptr;
        media::FramePtr sf = plain.open(png, 800, 600, &err) ? plain.frameAt(0) : nullptr;
        check(bf && bf->w == 800 && bf->h == 600 && readIndex(*bf, 400) == 7 && sf && sf->w == 400,
              L"still: enlarged to fit when asked, and only then", err);
    }

    // ---- the mixer: offsets into a source, and the fades at every cut
    {
        auto ramp = std::make_shared<AudioBuffer>();
        ramp->sampleRate = kRate; ramp->channels = 2;
        for (int i = 0; i < 10000; ++i) { ramp->samples.push_back(i / 10000.0f); ramp->samples.push_back(i / 10000.0f); }
        TimelineSegment s; s.buf = ramp; s.bufStart = 1000; s.timelineStart = 500; s.length = 2000;
        s.fadeIn = s.fadeOut = 96;
        TimelineSegment past = s; past.bufStart = 9500; past.timelineStart = 3000; past.length = 2000; past.fadeIn = past.fadeOut = 0;
        TimelineSegment none; none.timelineStart = 0; none.length = 6000;   // a source not read yet
        TimelineSource mix({ s, past, none }, 6000);
        std::vector<float> o(6000 * 2, 9.0f);
        const int got = mix.render(o.data(), 6000);
        auto at = [&](int i) { return o[(size_t)i * 2]; };
        check(got == 6000 && at(0) == 0.0f && at(499) == 0.0f && at(2600) == 0.0f && at(5999) == 0.0f,
              L"mixer: silence outside the stretches");
        check(std::fabs(at(1500) - 0.2f) < 1e-4f && std::fabs(at(500 + 200) - 0.12f) < 1e-4f,
              L"mixer: a stretch plays from its offset into the source", num(at(1500), 4));
        check(at(500) < 0.11f * 0.05f && at(500 + 96) > 0.1f && at(2499) < at(2400) * 0.05f,
              L"mixer: a stretch fades in at its start and out at its end");
        check(at(3000) > 0.9f && at(3499) > 0.9f && at(3500) == 0.0f && at(4999) == 0.0f,
              L"mixer: past the end of its source's sound, a stretch is silent");
        // Two stretches of 0.8 overlapping: the sound is clamped to full scale, and how
        // far past it the mix went is kept, for an export to say it clipped.
        auto dc = std::make_shared<AudioBuffer>();
        dc->sampleRate = kRate; dc->channels = 2;
        dc->samples.assign(2000 * 2, 0.8f);
        TimelineSegment d1; d1.buf = dc; d1.timelineStart = 0; d1.length = 2000;
        TimelineSegment d2 = d1; d2.timelineStart = 1000;
        TimelineSource loud({ d1, d2 }, 3000);
        std::vector<float> lo(3000 * 2);
        loud.render(lo.data(), 3000);
        check(lo[1500 * 2] == 1.0f && std::fabs(loud.peak() - 1.6f) < 1e-4f,
              L"mixer: clamped to full scale, and how far past it the sound went is kept", num(loud.peak(), 3));
    }

    // ---- no output device: playback carries on in silence, on a clock of its own
    {
        PlaybackEngine eng;
        std::wstring err;
        const bool ok = eng.init(&err, false);
        std::atomic<int> ended{ 0 };
        eng.setEndCallback([&] { ++ended; });
        eng.setSourceRate(kRate);
        eng.play(toneSource(makeSine(kRate, 0.6, 440.0)), 0);
        Sleep(300);
        const int64_t mid = eng.position();
        const bool wasPlaying = eng.isPlaying();
        Sleep(600);
        check(ok && !eng.hasDevice() && eng.deviceStatus().none && wasPlaying &&
              mid > kRate * 15 / 100 && mid < kRate * 45 / 100 && ended.load() == 1 && !eng.isPlaying(),
              L"engine without a device: playback moves on in silence, in real time, and ends",
              L"at 300 ms: " + num((double)mid / kRate) + L" s; ended " + std::to_wstring(ended.load()));
        eng.play(toneSource(makeSine(kRate, 5.0, 440.0)), 0);
        Sleep(200);
        eng.pause();
        const int64_t a = eng.position();
        Sleep(250);
        const int64_t b = eng.position();
        eng.resume();
        Sleep(200);
        const int64_t c = eng.position();
        check(a == b && c > b + kRate / 20 && c < b + kRate * 4 / 10,
              L"engine without a device: a pause holds the clock, and resuming carries on without a jump",
              num((double)(c - b) / kRate) + L" s in 200 ms after resuming");
        eng.shutdown();
    }

    // ---- export: a timeline with a cut, a gap and a still, written and read back
    if (haveVideo && havePng) {
        std::wstring err;
        const media::Info vin = media::probe(vid);
        AudioBufferPtr snd = mfio::decodeFile(vid, kRate, &err, vin.audioOffsetHns);
        vexport::Job job;
        job.opts.width = VW; job.opts.height = VH; job.opts.fpsNum = 30; job.opts.fpsDen = 1;
        job.opts.videoKbps = 4000; job.opts.audio = true;
        job.path = dir + L"\\_selftest_export.mp4";
        job.paths[1] = vid; job.paths[2] = png;
        auto span = [](int64_t a, int64_t b, int src, int64_t at, bool still = false) {
            plan::VideoSpan s; s.start = a; s.end = b; s.sourceId = src; s.srcAt = at; s.still = still; return s;
        };
        // Source frames 30..59, then 0..9, then 10 frames of black, then the still.
        job.video = { span(0, 48000, 1, 48000), span(48000, 64000, 1, 0), span(80000, 96000, 2, 0, true) };
        TimelineSegment seg; seg.buf = snd; seg.bufStart = 12000; seg.timelineStart = 0; seg.length = 48000; seg.gain = 1.0f;
        job.audio = { seg };   // the source's 0.25 .. 1.25 s: its beep lands at 0.75 s
        job.length = 96000;
        std::atomic<double> progress{ 0.0 };
        const auto t0 = std::chrono::steady_clock::now();
        const bool ok = vexport::render(job, nullptr, &progress, &err);
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        check(ok && progress.load() == 1.0, L"export: a timeline written to an MP4", err.empty() ? num(ms, 0) + L" ms" : err);
        if (ok) {
            const media::Info ei = media::probe(job.path);
            check(ei.width == VW && ei.height == VH && ei.fpsNum == 30 * ei.fpsDen && ei.hasAudio &&
                  std::llabs(ei.durationHns - 20000000) < 700000,
                  L"export: the file is the size, rate and length asked for", num(ei.durationHns / 1e7) + L" s");
            media::Reader rd;
            int wrong = 0; std::wstring firstWrong;
            if (rd.open(job.path, VW, VH, &err)) {
                for (int k = 0; k < 60; ++k) {
                    media::FramePtr f = rd.frameAt(tb::toHns(tb::gridStart(k, 30, 1)));
                    bool good = false;
                    if (f) {
                        if (k < 30) good = readIndex(*f, VW) == k + 30;
                        else if (k < 40) good = readIndex(*f, VW) == k - 30;
                        else if (k < 50) good = isBlack(*f);
                        // The 4:3 still fitted into 16:9: black bars left and right.
                        else good = colourAt(*f, 5, VH / 2) == 'k' && colourAt(*f, VW / 2, VH - 20) == '?';
                    }
                    if (!good && !wrong++) firstWrong = L"frame " + std::to_wstring(k);
                }
            } else wrong = -1;
            check(wrong == 0, L"export: every frame shows what the timeline shows there -- the cut, the black, the still",
                  firstWrong);
            AudioBufferPtr es = mfio::decodeFile(job.path, kRate, &err, ei.audioOffsetHns);
            const double onset = es ? beepOnset(*es) : -1;
            check(es && std::fabs(onset - 0.75) < 0.006, L"export: the sound is where the timeline put it",
                  L"beep at " + num(onset, 4) + L" s");
        }
        DeleteFileW(job.path.c_str());
        std::atomic<bool> stop{ true };
        const bool cancelled = !vexport::render(job, &stop, nullptr, &err);
        check(cancelled && GetFileAttributesW(job.path.c_str()) == INVALID_FILE_ATTRIBUTES,
              L"export: a cancelled export leaves no file behind");

        // Replacing a file: written beside it and moved into place once complete, so a
        // cancelled (or failed) export leaves the earlier file as it was, and a finished
        // one replaces it, with nothing left beside it.
        auto contents = [](const std::wstring& p) {
            std::string s;
            if (FILE* fp = _wfopen(p.c_str(), L"rb")) {
                char b[4096]; size_t n;
                while ((n = fread(b, 1, sizeof b, fp)) > 0) s.append(b, n);
                fclose(fp);
            }
            return s;
        };
        auto put = [](const std::wstring& p, const std::string& s) {
            if (FILE* fp = _wfopen(p.c_str(), L"wb")) { fwrite(s.data(), 1, s.size(), fp); fclose(fp); }
        };
        const std::string earlier = "an earlier export";
        put(job.path, earlier);
        const std::wstring tmpVideo = folders::scratchBeside(job.path, L"exporting");
        stop = true;
        const bool again = vexport::render(job, &stop, nullptr, &err);
        check(!again && contents(job.path) == earlier &&
              GetFileAttributesW(tmpVideo.c_str()) == INVALID_FILE_ATTRIBUTES,
              L"export: cancelled over an earlier file, that file is left as it was");
        stop = false;
        err.clear();
        const bool replaced = vexport::render(job, &stop, nullptr, &err);
        check(replaced && media::probe(job.path).hasVideo && GetFileAttributesW(tmpVideo.c_str()) == INVALID_FILE_ATTRIBUTES,
              L"export: finished, it replaces the earlier file and leaves nothing beside it", err);
        // A scratch file a crashed export left is the export's own: the next one
        // overwrites it, and leaves nothing there.
        put(tmpVideo, "half an export");
        err.clear();
        const bool reclaimed = vexport::render(job, &stop, nullptr, &err);
        check(reclaimed && GetFileAttributesW(tmpVideo.c_str()) == INVALID_FILE_ATTRIBUTES,
              L"export: what a crashed export left in its scratch file is reclaimed by the next", err);
        // The file to replace open elsewhere (a player): the finished export is kept
        // under a name of its own, which the message names -- not left in the scratch
        // file the next export overwrites.
        const std::wstring kept = dir + L"\\_selftest_export (new).mp4";
        DeleteFileW(kept.c_str());
        HANDLE held = CreateFileW(job.path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        err.clear();
        vexport::Report keptRep;
        const bool keptOk = vexport::render(job, &stop, nullptr, &err, &keptRep);
        if (held != INVALID_HANDLE_VALUE) CloseHandle(held);
        check(held != INVALID_HANDLE_VALUE && keptOk && folders::samePath(keptRep.keptAs, kept) &&
              media::probe(kept).hasVideo && GetFileAttributesW(tmpVideo.c_str()) == INVALID_FILE_ATTRIBUTES,
              L"export: where the file can't be replaced, the export is kept under a name of its own, and says which",
              err.empty() ? keptRep.keptAs : err);
        DeleteFileW(kept.c_str());
        DeleteFileW(job.path.c_str());
        const std::wstring wavOut = dir + L"\\_selftest_export.wav";
        put(wavOut, earlier);
        mfio::ExportOptions wo; wo.sampleRate = kRate; wo.channels = 2; wo.format = mfio::ExportFormat::WAV;
        wo.bitsPerSample = 16;
        err.clear();
        const std::wstring tmpWav = folders::scratchBeside(wavOut, L"exporting");
        const bool wavOk = snd && mfio::encodeFile(wavOut, *snd, wo, &err);
        check(wavOk && contents(wavOut).compare(0, 4, "RIFF") == 0 &&
              GetFileAttributesW(tmpWav.c_str()) == INVALID_FILE_ATTRIBUTES,
              L"export: a sound export replaces the earlier file the same way", err);
        DeleteFileW(wavOut.c_str());
        check(folders::scratchBeside(L"C:\\a\\b.c.mp4", L"exporting") == L"C:\\a\\b.c.exporting.mp4" &&
              folders::scratchBeside(L"C:\\a\\b", L"exporting") == L"C:\\a\\b.exporting" &&
              folders::scratchBeside(L"C:\\a.d\\b", L"exporting") == L"C:\\a.d\\b.exporting",
              L"export: the file is written beside its place under the same extension");
        check(vexport::suggestedKbps(1920, 1080, 30, 1, 1) == 7500 && vexport::suggestedKbps(320, 240, 30, 1, 0) == 1000,
              L"export: the suggested bit rates", std::to_wstring(vexport::suggestedKbps(1920, 1080, 30, 1, 1)));
        // Before writing, the pictures a job shows are opened as the export opens them:
        // one that can't be is named, with why. An export written regardless reports it
        // (Report::unreadable) -- what can change after the check: a file moved meanwhile.
        vexport::Job missing = job;
        missing.paths[2] = dir + L"\\_selftest_not_there.png";
        const std::map<int, std::wstring> bad = vexport::unreadablePictures(missing, nullptr, nullptr);
        vexport::Report rep;
        err.clear();
        const bool wrote = vexport::render(missing, nullptr, nullptr, &err, &rep);
        check(bad.size() == 1 && bad.count(2) && !bad.at(2).empty() && vexport::unreadablePictures(job, nullptr, nullptr).empty() &&
              wrote && rep.unreadable == std::vector<int>{ 2 } && rep.keptAs.empty() && rep.peak > 0.0f && rep.peak <= 1.0f,
              L"export: pictures that can't be decoded are named before writing, and reported by the export",
              bad.count(2) ? bad.at(2) : err);
        DeleteFileW(job.path.c_str());
    }

    // ---- the document: sources, clips, edits of segments, placements
    {
        Document d; d.init();
        Source s; s.path = L"C:\\fake\\a.mp4"; s.frames = 480000; s.hasVideo = s.hasAudio = true;
        s.width = 1920; s.height = 1080; s.fpsNum = 30; s.fpsDen = 1; s.fileTime = 5; s.fileSize = 6;
        const int sa = d.addSource(s);
        const int sa2 = d.addSource(s);
        Source s2 = s; s2.fileSize = 7;
        const int sb = d.addSource(s2);
        check(sa == sa2 && sb != sa && d.findSource(sb), L"document: the same file is one source; a changed one another");
        check(!d.effectiveFormat().set(), L"document: an empty project has no picture yet");
        {
            // Photos alone don't give a project its picture: a camera's 6000 x 4000 is no
            // size to make a video in (Windows' encoder refuses it), and has no rate.
            Document ph; ph.init();
            Source st; st.path = L"C:\\fake\\photo.jpg"; st.frames = 0; st.hasVideo = true; st.still = true;
            st.width = 6000; st.height = 4000;
            const int sp = ph.addSource(st);
            const int pc = ph.addClip(L"photo", { { sp, 0, kStillDefaultFrames } }, 1, L"Add clip 'photo'");
            check(!ph.project().format.set() && !ph.effectiveFormat().set(),
                  L"document: photos alone don't set the project's picture",
                  std::to_wstring(ph.effectiveFormat().width) + L" x " + std::to_wstring(ph.effectiveFormat().height));
            // A still's middle deleted: one shorter still, not two pieces of it (which
            // lost it its "Picture length…"); its sound muted: nothing to do, no step.
            const std::vector<Segment> whole = ph.project().findClip(pc)->segments;
            ph.setClipSegments(pc, segs::cut(whole, kRate, 2 * kRate), L"Delete selection");
            const Clip* cut = ph.project().findClip(pc);
            const size_t steps = ph.history().size();
            const bool muted = ph.setClipSegments(pc, segs::setMuted(cut->segments, 0, kRate, true), L"Mute");
            cut = ph.project().findClip(pc);
            check(cut->segments.size() == 1 && cut->segments[0].length == kStillDefaultFrames - kRate &&
                  cut->segments[0].srcStart == 0 && !muted && ph.history().size() == steps,
                  L"document: a still with its middle deleted is one shorter still; muting it changes nothing",
                  std::to_wstring(cut->segments.size()) + L" pieces");
        }
        {
            // An export's default size, made one Windows' encoder takes: 4096 a side and
            // 36,864 macroblocks at most, the shape kept; sizes that fit are left alone.
            int a = 6000, b = 4000, c = 1920, e = 1080, g = 3840, k = 2160, m = 5120, n = 2880, p = 2160, q = 3840;
            vexport::fitEncoder(a, b); vexport::fitEncoder(c, e); vexport::fitEncoder(g, k);
            vexport::fitEncoder(m, n); vexport::fitEncoder(p, q);
            auto ok = [](int w, int h) { return w <= 4096 && h <= 4096 && ((w + 15) / 16) * ((h + 15) / 16) <= 36864 && !(w & 1) && !(h & 1); };
            check(ok(a, b) && std::fabs((double)a / b - 1.5) < 0.01 && a > 3600 && ok(m, n) && m > 3900 &&
                  c == 1920 && e == 1080 && g == 3840 && k == 2160 && p == 2160 && q == 3840,
                  L"export: a default size too big for the encoder is made one it takes, in the same shape",
                  std::to_wstring(a) + L" x " + std::to_wstring(b) + L", " + std::to_wstring(m) + L" x " + std::to_wstring(n));
        }
        const int c = d.addClip(L"a", { { sa, 0, 480000 } }, 1, L"Add clip 'a'");
        check(d.project().format.width == 1920 && d.project().format.fpsNum == 30,
              L"document: the first video sets the project's picture");
        const int t1 = d.project().tracks[0].id;
        d.placeClip(t1, c, 0, L"place");
        d.placeClip(t1, c, 500000, L"place");
        const bool shrunk = d.setClipSegments(c, segs::slice(d.project().findClip(c)->segments, 0, 96000), L"Crop");
        const Track* t = d.project().findTrack(t1);
        check(shrunk && t->clips[0].lengthFrames == 96000 && t->clips[1].startFrame == 500000 &&
              t->clips[1].lengthFrames == 96000, L"document: cropping a clip shortens every placement of it");
        d.setClipSegments(c, { { sa, 0, 600000 } }, L"Longer");
        t = d.project().findTrack(t1);
        check(t->clips[0].endFrame() == 600000 && t->clips[1].startFrame == 600000,
              L"document: a placement that grows pushes the next clip along rather than overlap it");
        check(!d.setClipSegments(c, { { sa, 0, 600000 } }, L"same"), L"document: an edit that changes nothing is no step");
        d.undo();
        t = d.project().findTrack(t1);
        check(t->clips[1].startFrame == 500000 && t->clips[0].lengthFrames == 96000, L"document: undo puts the placements back");
        d.redo(-1);
        check(d.setTrackMuted(t1, true) && !d.setTrackMuted(t1, true) && d.setTrackHidden(t1, true) &&
              d.project().findTrack(t1)->muted && d.project().findTrack(t1)->hidden,
              L"document: muting and hiding a track are steps, once each");
        const int t2 = d.addTrack();
        check(d.moveTrack(t2, -1) && d.project().tracks[0].id == t2 && !d.moveTrack(t2, -1),
              L"document: a track moves up in front, and no further than the top");
        d.removeClip(c);
        check(!d.project().findClip(c) && d.project().findTrack(t1)->clips.empty(),
              L"document: deleting a clip takes its placements with it");
        d.undo();
        check(d.project().findClip(c) && d.project().findTrack(t1)->clips.size() == 2, L"document: and undo brings both back");
        // Ids: undoing an add and adding again never hands the old id out again.
        const int c2 = d.addClip(L"b", { { sb, 0, 1000 } }, 1, L"Add clip 'b'");
        d.undo();
        const int c3 = d.addClip(L"c", { { sb, 0, 1000 } }, 1, L"Add clip 'c'");
        check(c3 != c2 && c3 > c2, L"document: ids are never handed out twice in a session");
        const int part = d.addClipFromRange(c3, 100, 400, L"part", L"New clip");
        const Clip* pc = d.project().findClip(part);
        check(pc && pc->frames() == 300 && pc->segments[0].srcStart == 100, L"document: a new clip from a range");
        check(d.addClipFromRange(c3, 2000, 3000, L"x", L"x") == -1, L"document: nothing of the range, no clip");
        {
            // A piece goes beside its take, after the pieces cut from it before -- not at
            // the end of the library, where it can be a long scroll from what it came from.
            Document lb; lb.init();
            const int ta = lb.addSource(s), tb = lb.addSource(s2);
            const int take = lb.addClip(L"take", { { ta, 0, 1000 } }, 1, L"Add 'take'");
            const int other = lb.addClip(L"other", { { tb, 0, 1000 } }, 1, L"Add 'other'");
            const int p1 = lb.addClipFromRange(take, 0, 100, L"p1", L"New clip");
            lb.addClipFromRange(take, 200, 300, L"p2", L"New clip");
            lb.addClipFromRange(other, 0, 100, L"q1", L"New clip");   // the take ends the library
            auto order = [&] {
                std::wstring o;
                for (const Clip& x : lb.project().library) o += (o.empty() ? L"" : L" ") + x.name;
                return o;
            };
            check(order() == L"take p1 p2 other q1", L"document: a new clip goes beside its take, after its earlier pieces",
                  order());
            // A piece of a piece follows that piece, not its siblings: p2 is the same
            // file, but not inside p1.
            lb.addClipFromRange(p1, 10, 50, L"pp", L"New clip");
            check(order() == L"take p1 pp p2 other q1", L"document: a piece of a piece goes right after it", order());
            lb.undo();
            lb.undo();
            check(order() == L"take p1 p2 other", L"document: and undo takes them out of the middle again", order());
        }
        Document::HistoryPosition hp = d.historyPosition();
        check(hp.undone == 0 && hp.nextUndo == L"New clip" && hp.steps > 5, L"document: where the project is in its history");

        // ---- the project file: everything, and the history, round trip
        const std::wstring proj = dir + L"\\_selftest_project.vcep";
        d.view().selClipId = c3; d.view().selStart = 100; d.view().selEnd = 900; d.view().playheadFrame = 12345;
        d.relinkSource(sb, [&] { Source m = s2; m.path = L"D:\\moved\\b.mp4"; return m; }());
        check(d.isModified(), L"document: finding a file elsewhere is something to save");
        // What a save that never finished left beside the project (the power gone between
        // its write and its move) is the next save's to replace.
        if (FILE* fp = _wfopen((proj + L".saving").c_str(), L"wb")) { fputs("half a save", fp); fclose(fp); }
        const bool saved = d.saveProject(proj, true);
        check(saved && !d.isModified() && GetFileAttributesW((proj + L".saving").c_str()) == INVALID_FILE_ATTRIBUTES,
              L"project file: saved (over what an unfinished save left beside it)");
        Document e; e.init();
        std::wstring why;
        const bool loaded = e.loadProject(proj, &why);
        bool same = loaded && e.project().library.size() == d.project().library.size() &&
                    e.project().tracks.size() == d.project().tracks.size() &&
                    e.project().format.width == 1920 && e.history().size() == d.history().size() &&
                    e.historyIndex() == d.historyIndex();
        for (size_t i = 0; same && i < d.project().library.size(); ++i) {
            const Clip& x = d.project().library[i]; const Clip& y = e.project().library[i];
            same = x.id == y.id && x.name == y.name && x.segments.size() == y.segments.size() && x.gain == y.gain;
        }
        for (size_t i = 0; same && i < d.project().tracks.size(); ++i) {
            const Track& x = d.project().tracks[i]; const Track& y = e.project().tracks[i];
            same = x.id == y.id && x.muted == y.muted && x.hidden == y.hidden && x.clips.size() == y.clips.size();
        }
        check(same, L"project file: clips, tracks, the picture and the whole history come back", why);
        const Source* rs = loaded ? e.findSource(sb) : nullptr;
        check(rs && rs->path == L"D:\\moved\\b.mp4" && e.view().selClipId == c3 && e.view().selEnd == 900 &&
              e.view().playheadFrame == 12345 && !e.isModified(),
              L"project file: the sources' paths and the view come back");
        const int before = e.historyIndex();
        e.undo();
        check(loaded && e.historyIndex() == before - 1 && e.canRedo(), L"project file: a reopened project can still undo");
        const int c4 = e.addClip(L"d", { { sb, 0, 10 } }, 1, L"add");
        bool fresh = true;
        for (const Clip& k : d.project().library) fresh = fresh && k.id != c4;
        check(fresh && c4 > c3, L"project file: ids in a reopened project don't collide with its history's");
        // Without the history: one step.
        d.saveProject(proj, false);
        Document f; f.init();
        check(f.loadProject(proj, &why) && f.history().size() == 1 && f.project().library.size() == d.project().library.size(),
              L"project file: saved without its history, it opens at one step");
        // Damaged: cut short, and not a project at all. Nothing changes in the document.
        {
            HANDLE h = CreateFileW(proj.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
            LARGE_INTEGER sz{}; GetFileSizeEx(h, &sz);
            LARGE_INTEGER half; half.QuadPart = sz.QuadPart / 2;
            SetFilePointerEx(h, half, nullptr, FILE_BEGIN); SetEndOfFile(h); CloseHandle(h);
        }
        const size_t had = f.project().library.size();
        const bool refused = !f.loadProject(proj, &why);
        check(refused && !why.empty() && f.project().library.size() == had,
              L"project file: a damaged file is refused, and the open project left as it was", why);
        if (FILE* fp = _wfopen(proj.c_str(), L"wb")) { fwrite("ACEPxxxx", 1, 8, fp); fclose(fp); }
        check(!f.loadProject(proj, &why), L"project file: another app's file is refused", why);
        DeleteFileW(proj.c_str());
    }

    // ---- reading sources in the background (MediaStore)
    if (haveVideo) {
        MediaStore store;
        store.start(nullptr, 0);
        Source s; s.id = 1; s.path = vid;
        Source gone; gone.id = 2; gone.path = dir + L"\\_selftest_not_there.mp4";
        store.request(s);
        store.request(gone);
        for (int i = 0; i < 400; ++i) {
            store.drain();
            const SourceMedia* a = store.get(1), * b = store.get(2);
            if (a && b && a->state != SourceMedia::State::Loading && b->state != SourceMedia::State::Loading) break;
            Sleep(50);
        }
        const SourceMedia* m = store.get(1);
        bool sorted = m && !m->thumbs.empty();
        for (size_t i = 1; sorted && i < m->thumbs.size(); ++i) sorted = m->thumbs[i]->pts > m->thumbs[i - 1]->pts;
        check(m && m->state == SourceMedia::State::Ready && m->audio && m->peaks && !m->peaks->empty() &&
              std::llabs(m->audio->frames() - 3 * kRate) < kRate / 10,
              L"loader: a file's sound is read, with its waveform");
        check(sorted && m->thumbs[0]->w <= MediaStore::kThumbW && readIndex(*m->thumbs[0], VW) == 0,
              L"loader: its thumbnails, in time order, small", m ? std::to_wstring(m->thumbs.size()) + L" thumbnails" : L"");
        const media::Frame* nearest = m ? m->thumbAt(tb::gridStart(60, 30, 1)) : nullptr;
        check(nearest && std::llabs(nearest->pts - 20000000) <= 20000000, L"loader: the thumbnail nearest a time");
        const SourceMedia* g = store.get(2);
        check(g && g->state == SourceMedia::State::Failed && !g->error.empty(),
              L"loader: a file that isn't there is said to be missing", g ? g->error : L"");
        check(m && m->frameStarts.size() == 90, L"loader: the file's frame times",
              m ? std::to_wstring(m->frameStarts.size()) : L"");
        // Key frames 4 s apart: the key-frame pass finds one picture, and the exact pass
        // that follows (the file being short) makes the filmstrip from the real frames.
        const std::wstring gop = dir + L"\\_selftest_longgop.mp4";
        std::vector<int64_t> starts;
        for (int k = 0; k < 120; ++k) starts.push_back((int64_t)std::llround(k * 1e7 / 30));
        std::wstring err;
        if (writeFramesAt(gop, VW, VH, starts, 120, &err)) {
            Source g; g.id = 3; g.path = gop;
            store.request(g);
            const SourceMedia* gm = nullptr;
            for (int i = 0; i < 400; ++i) {
                store.drain();
                gm = store.get(3);
                if (gm && gm->frameStarts.size() == 120 && gm->thumbs.size() >= 6) break;
                Sleep(50);
            }
            bool order = gm && !gm->thumbs.empty();
            for (size_t i = 1; order && i < gm->thumbs.size(); ++i) order = gm->thumbs[i]->pts > gm->thumbs[i - 1]->pts;
            check(gm && gm->thumbs.size() >= 6 && order && readIndex(*gm->thumbs[1], VW) > 0,
                  L"loader: key frames far apart, so the thumbnails are made again from the exact frames",
                  gm ? std::to_wstring(gm->thumbs.size()) + L" thumbnails" : L"");
        } else check(false, L"loader: a long-GOP test video can be written", err);

        // A WAV file of a second of stereo silence in format `tag` (1: PCM).
        auto writeWav = [&](const std::wstring& path, uint16_t tag) {
            FILE* fp = _wfopen(path.c_str(), L"wb");
            if (!fp) return false;
            const uint32_t dataBytes = 48000 * 4;
            auto u32 = [&](uint32_t v) { fwrite(&v, 4, 1, fp); };
            auto u16 = [&](uint16_t v) { fwrite(&v, 2, 1, fp); };
            fwrite("RIFF", 1, 4, fp); u32(36 + dataBytes); fwrite("WAVE", 1, 4, fp);
            fwrite("fmt ", 1, 4, fp); u32(16); u16(tag); u16(2); u32(48000); u32(48000 * 4); u16(4); u16(16);
            fwrite("data", 1, 4, fp); u32(dataBytes);
            const std::vector<char> zero(dataBytes, 0);
            fwrite(zero.data(), 1, zero.size(), fp);
            fclose(fp);
            return true;
        };
        auto waitDone = [&](int id) -> const SourceMedia* {
            const SourceMedia* sm = nullptr;
            for (int i = 0; i < 400; ++i) {
                store.drain();
                sm = store.get(id);
                if (sm && sm->state != SourceMedia::State::Loading) break;
                Sleep(10);
            }
            return sm;
        };
        // Sound in a codec Windows can't decode: said to be unreadable, with why, and
        // the file still loads (it isn't missing).
        const std::wstring odd = dir + L"\\_selftest_oddcodec.wav";
        writeWav(odd, 0x1234);
        Source oc; oc.id = 4; oc.path = odd;
        store.request(oc);
        const SourceMedia* om = waitDone(4);
        check(om && om->state == SourceMedia::State::Ready && om->audioDone && !om->audio && !om->soundError.empty(),
              L"loader: a sound Windows can't decode is said to be unreadable, with why",
              om ? (om->state == SourceMedia::State::Failed ? L"failed: " + om->error : om->soundError) : L"");

        // Reloaded (Locate) while the path it replaces is still being looked into: what
        // is found at the old path is dropped, not taken for the new one's.
        Source r1; r1.id = 30; r1.path = dir + L"\\_selftest_not_there.mp4";
        store.request(r1);
        Sleep(200);   // found missing meanwhile; it waits to be drained
        Source r2 = r1; r2.path = vid;
        store.request(r2, true);
        const SourceMedia* rm = waitDone(30);
        check(rm && rm->state == SourceMedia::State::Ready && rm->error.empty() && rm->audio,
              L"loader: a source reloaded while its old path was being read takes only the new one's",
              rm ? rm->error : L"");

        // A file's sound doesn't wait for other files' pictures: queued behind eight
        // videos whose pictures take a while (the long-GOP one, read exactly), a sound
        // file's sound is in before the last of them has its thumbnails.
        const std::wstring snd = dir + L"\\_selftest_lane.wav";
        writeWav(snd, 1);
        for (int k = 0; k < 8; ++k) { Source v; v.id = 40 + k; v.path = gop; store.request(v); }
        Source sl; sl.id = 50; sl.path = snd;
        store.request(sl);
        bool seen = false, soundFirst = false;
        for (int i = 0; i < 2000 && !seen; ++i) {
            store.drain();
            const SourceMedia* lm = store.get(50), * last = store.get(47);
            if (lm && lm->audioDone) { seen = true; soundFirst = last && !last->thumbsDone; }
            else Sleep(5);
        }
        check(seen && soundFirst, L"loader: a file's sound doesn't wait for other files' pictures");

        store.clear();
        // What the worker was in the middle of is abandoned at its next frame, not at once.
        int idleMs = 0;
        while (store.busy() && idleMs < 3000) { Sleep(10); idleMs += 10; }
        check(!store.get(1) && !store.busy() && idleMs < 1000, L"loader: cleared for another project, promptly",
              std::to_wstring(idleMs) + L" ms to stop");
        store.stop();
        DeleteFileW(gop.c_str());
        DeleteFileW(odd.c_str());
        DeleteFileW(snd.c_str());
    }

    // ---- the viewer's pictures (VideoPlayer)
    if (haveVideo) {
        VideoPlayer vp;
        vp.start(nullptr, 0);
        vp.setBox(VW, VH);
        auto pic = std::make_shared<VideoPlayer::Picture>();
        plan::VideoSpan sp; sp.start = 0; sp.end = 3 * kRate; sp.sourceId = 1; sp.srcAt = 0;
        pic->spans = { sp }; pic->paths[1] = vid; pic->length = 3 * kRate;
        auto waitFor = [&](int64_t t) -> media::FramePtr {
            for (int i = 0; i < 200; ++i) {
                bool exact = false;
                media::FramePtr f = vp.frameFor(t, &exact);
                if (f && exact) return f;
                Sleep(20);
            }
            return nullptr;
        };
        vp.show(pic, tb::gridStart(45, 30, 1), false);
        media::FramePtr a = waitFor(tb::gridStart(45, 30, 1));
        vp.show(pic, tb::gridStart(12, 30, 1), false);
        media::FramePtr b = waitFor(tb::gridStart(12, 30, 1));
        check(a && readIndex(*a, VW) == 45 && b && readIndex(*b, VW) == 12,
              L"player: paused, it shows exactly the frame asked for");
        // Playing: the time runs on by the clock, and the frames keep up with it.
        vp.show(pic, 0, true);
        const auto start = std::chrono::steady_clock::now();
        int frames = 0, exactCount = 0, backwards = 0, last = -1;
        for (;;) {
            const double el = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
            if (el > 1.5) break;
            const int64_t t = (int64_t)(el * kRate);
            bool exact = false;
            media::FramePtr f = vp.frameFor(t, &exact);
            // Until the first frame of this playback arrives, the frame shown is the
            // last one from before: only frames decoded for it count.
            if (f && (exact || last >= 0)) {
                const int k = readIndex(*f, VW);
                if (k < last) ++backwards;
                last = std::max(last, k);
                ++frames; if (exact) ++exactCount;
            }
            Sleep(10);
        }
        check(frames > 50 && backwards == 0 && last >= 40 && exactCount * 10 >= frames * 9,
              L"player: playing, it keeps up with the clock, frame by frame",
              std::to_wstring(exactCount) + L" of " + std::to_wstring(frames) + L" ticks exact, reached frame " +
                  std::to_wstring(last));
        auto gap = std::make_shared<VideoPlayer::Picture>();
        plan::VideoSpan later = sp; later.start = kRate; later.end = 2 * kRate;
        gap->spans = { later }; gap->paths[1] = vid; gap->length = 2 * kRate;
        vp.show(gap, 100, false);
        Sleep(300);
        bool ex = false;
        check(!vp.frameFor(100, &ex) && ex, L"player: where nothing shows, it is black");

        // What the worker answers for `t`, once it has: a frame, or null for black.
        auto settle = [&](int64_t t) -> media::FramePtr {
            for (int i = 0; i < 200; ++i) {
                bool exact = false;
                media::FramePtr f = vp.frameFor(t, &exact);
                if (exact) return f;
                Sleep(20);
            }
            return nullptr;
        };
        // A source id names a file only within a project (another project's source 1
        // is another file), and a located source keeps its id: the file kept open for
        // an id is the one at its path.
        const std::wstring gone = dir + L"\\_selftest_put_back.mp4";
        DeleteFileW(gone.c_str());
        auto moved = std::make_shared<VideoPlayer::Picture>(*pic);
        moved->paths[1] = gone;
        vp.show(moved, tb::gridStart(12, 30, 1), false);
        const media::FramePtr fa = settle(tb::gridStart(12, 30, 1));
        check(!fa && !vp.problem(1, gone).empty() && vp.problem(1, vid).empty(),
              L"player: a source id that names another file now opens that file",
              fa ? L"showed the old file's frame " + std::to_wstring(readIndex(*fa, VW)) : L"");
        // A file put back where it was: still remembered as missing until its source is
        // reloaded (Locate), and then it shows. (Source 2 has only ever been this path.)
        auto lost = std::make_shared<VideoPlayer::Picture>(*pic);
        lost->spans[0].sourceId = 2;
        lost->paths.clear(); lost->paths[2] = gone;
        vp.show(lost, tb::gridStart(20, 30, 1), false);
        const media::FramePtr fl = settle(tb::gridStart(20, 30, 1));
        CopyFileW(vid.c_str(), gone.c_str(), FALSE);
        vp.show(lost, tb::gridStart(25, 30, 1), false);
        const media::FramePtr fk = settle(tb::gridStart(25, 30, 1));
        vp.reload(2);
        vp.show(lost, tb::gridStart(30, 30, 1), false);
        const media::FramePtr fb = settle(tb::gridStart(30, 30, 1));
        check(!fl && !fk && fb && readIndex(*fb, VW) == 30 && vp.problem(2, gone).empty(),
              L"player: a file put back where it was shows once its source is reloaded, not before");

        // Frames whose time passed before they were shown: with the clock at 1000 times
        // the video's speed, every frame is late. A late frame still shows, so the
        // pictures move on -- frames dropped -- rather than freezing on one. Two ways a
        // frame gets late, each watched for 1.5 s. A frozen picture shows none. A moving
        // one shows as many as there are to show -- how many depends on how busy the
        // machine is, so it is measured against what there was: at least a third.
        //  - Each picture slow to produce (slowDecodingForTest: 20 ms, ~31 with Sleep's
        //    tick) and asked for every millisecond: the clock has moved on before each
        //    is out, and the worker makes it the picture shown without queueing it.
        //    Every picture the worker produced should show (about 48).
        //  - The decoder quick and asked every 15 ms, as the window does: frames pass
        //    while queued, and frameFor finds them gone by. Every ask should show a new
        //    one (about 95).
        // The pace must be the test's own, not the machine's, whose decodes of the small
        // test video run from well under a millisecond to several. So the asks are paced
        // by a high-resolution timer -- Sleep(1) waits a whole 15.6 ms tick -- and
        // paused between, not spun, so the decoder keeps its core.
        auto loop = std::make_shared<VideoPlayer::Picture>();
        for (int k = 0; k < 600; ++k) {   // 1,800 s: 1.8 s at 1000x
            plan::VideoSpan s2 = sp; s2.start = k * 3 * kRate; s2.end = (k + 1) * 3 * kRate;
            loop->spans.push_back(s2);
        }
        loop->paths[1] = vid; loop->length = 1800 * kRate;
        HANDLE tick = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                             TIMER_ALL_ACCESS);
        auto pause = [&](int ms) {
            LARGE_INTEGER due; due.QuadPart = -10000LL * ms;   // relative
            if (tick && SetWaitableTimer(tick, &due, 0, nullptr, nullptr, FALSE)) WaitForSingleObject(tick, 1000);
            else Sleep(ms);
        };
        // The pictures shown in 1.5 s of playing at 1000x; how often it was asked, and how
        // many the worker produced meanwhile. A picture is a frame other than the last,
        // as the window tells (paintedFrame), not one of another index: 15 ms at 1000x is
        // five times round the 3 s loop, so asks 15 ms apart land on the same frame of it
        // but for the timer's overshoot.
        auto pictures = [&](int slowMs, int askEveryMs, int& calls, int& produced) {
            vp.slowDecodingForTest(slowMs);
            vp.show(loop, 0, true);
            const int produced0 = vp.producedForTest();
            const auto t0 = std::chrono::steady_clock::now();
            media::FramePtr prev = vp.frameFor(0);
            int changes = 0;
            calls = 0;
            for (;;) {
                const double el = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
                if (el > 1.5) break;
                media::FramePtr f = vp.frameFor((int64_t)(el * 1000 * kRate));
                ++calls;
                if (f && f != prev) { ++changes; prev = f; }
                pause(askEveryMs);
            }
            produced = vp.producedForTest() - produced0;
            vp.slowDecodingForTest(0);
            return changes;
        };
        // What there was to show must be something (the run ran), and a third of it shown.
        int asks = 0, made = 0;
        const int slow = pictures(20, 1, asks, made);
        check(made >= 5 && slow * 3 >= made, L"player: a decoder slower than the video drops frames; the picture doesn't freeze",
              std::to_wstring(slow) + L" pictures of " + std::to_wstring(made) + L" produced in 1.5 s at 1000x, "
              L"20 ms more each, " + std::to_wstring(asks) + L" asks");
        const int passed = pictures(0, 15, asks, made);
        check(asks >= 5 && passed * 3 >= asks, L"player: frames that pass while queued still show; the picture doesn't freeze",
              std::to_wstring(passed) + L" pictures in 1.5 s at 1000x, " + std::to_wstring(asks) + L" asks");
        vp.stop();
        if (tick) CloseHandle(tick);
        DeleteFileW(gone.c_str());
    }
    DeleteFileW(vid.c_str());
    DeleteFileW(png.c_str());

    // ================================================================ from the audio editor

    // ---- writing in the output device's format (writeDeviceFrames)
    // Each format the engine accepts is written in its own width -- a packed 24-bit
    // device gets three bytes a sample, not four -- and nothing past the frames given:
    // the device's buffer is exactly that long. Read back, each sample is what was
    // meant: left and right, their average on a mono device, silence on any further
    // channel, integers clamped to full scale.
    {
        // A device's format as Windows describes it: the plain form, or the extensible
        // one, whose SubFormat says float or integer and whose container may be wider
        // than its valid bits. `align` < 0: a frame of channels x bits/8, as it should be.
        auto plain = [](WORD tag, int bits, int ch, int align = -1) {
            WAVEFORMATEX w{};
            w.wFormatTag = tag; w.nChannels = (WORD)ch; w.nSamplesPerSec = 48000;
            w.wBitsPerSample = (WORD)bits;
            w.nBlockAlign = (WORD)(align < 0 ? ch * bits / 8 : align);
            w.nAvgBytesPerSec = 48000 * w.nBlockAlign;
            return w;
        };
        auto ext = [&](const GUID& sub, int bits, int valid, int ch, int align = -1) {
            WAVEFORMATEXTENSIBLE w{};
            w.Format = plain(WAVE_FORMAT_EXTENSIBLE, bits, ch, align);
            w.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
            w.Samples.wValidBitsPerSample = (WORD)valid;
            w.SubFormat = sub;
            return w;
        };
        const GUID kFloat = KSDATAFORMAT_SUBTYPE_IEEE_FLOAT, kPcm = KSDATAFORMAT_SUBTYPE_PCM;

        // What deviceFormatOf accepts, and what it refuses.
        bool accepts = true, refuses = true;
        std::wstring which;
        const WAVEFORMATEXTENSIBLE good[] = {
            ext(kFloat, 32, 32, 2), ext(kPcm, 16, 16, 2), ext(kPcm, 24, 24, 1), ext(kPcm, 32, 24, 6),
        };
        for (const auto& w : good) if (!deviceFormatOf(w.Format).ok) { accepts = false; which = deviceFormatOf(w.Format).problem; }
        for (const auto& w : { plain(WAVE_FORMAT_IEEE_FLOAT, 32, 2), plain(WAVE_FORMAT_PCM, 16, 2), plain(WAVE_FORMAT_PCM, 24, 2) })
            if (!deviceFormatOf(w).ok) { accepts = false; which = deviceFormatOf(w).problem; }
        check(accepts, L"device format: 32-bit float and 16-, 24- and 32-bit integer devices are played to", which);
        const WAVEFORMATEX bad1[] = {
            plain(WAVE_FORMAT_PCM, 8, 2), plain(WAVE_FORMAT_IEEE_FLOAT, 64, 2), plain(WAVE_FORMAT_IEEE_FLOAT, 16, 2),
            plain(6 /* A-law */, 32, 2), plain(WAVE_FORMAT_PCM, 16, 0),
            plain(WAVE_FORMAT_PCM, 32, 2, 6),   // a 32-bit container in 3-byte frames: the stride the buffer has
        };
        for (const auto& w : bad1) { const DeviceFormat f = deviceFormatOf(w); if (f.ok || f.problem.empty()) refuses = false; }
        // An extensible one: a SubFormat that is neither PCM nor float; a 32-bit
        // container in 3-byte frames; and a header too short to hold its SubFormat,
        // which mustn't be read past its end (this one's SubFormat says PCM, so only
        // the length check refuses it).
        const WAVEFORMATEXTENSIBLE odd = ext(GUID{ 0x12345678 }, 32, 32, 2);
        WAVEFORMATEXTENSIBLE shortHeader = ext(kPcm, 16, 16, 2);
        shortHeader.Format.cbSize = 0;
        for (const auto& w : { odd, ext(kPcm, 32, 24, 2, 6), shortHeader }) {
            const DeviceFormat f = deviceFormatOf(w.Format);
            if (f.ok || f.problem.empty()) refuses = false;
        }
        check(refuses, L"device format: any other -- 8-bit, 64-bit float, not PCM, a frame that doesn't "
                       L"match its samples -- is refused, saying why");

        const float stereo[] = { 0.5f, -0.25f, 1.5f, -2.0f };   // two frames, the second past full scale
        bool exact = true, fenced = true;
        std::wstring bad;
        const std::pair<GUID, int> kinds[] = { { kFloat, 32 }, { kPcm, 16 }, { kPcm, 24 }, { kPcm, 32 } };
        for (const auto& [sub, bits] : kinds)
            for (int ch : { 1, 2, 6 }) {
                const DeviceFormat f = deviceFormatOf(ext(sub, bits, bits, ch).Format);
                const size_t width = (size_t)f.bits / 8, bytes = 2 * (size_t)ch * width;
                std::vector<uint8_t> buf(bytes + 16, 0xAB);
                if (!writeDeviceFrames(buf.data(), stereo, 2, f)) exact = false;
                for (size_t k = bytes; k < buf.size(); ++k) if (buf[k] != 0xAB) fenced = false;
                auto read = [&](int i, int c) -> double {
                    const uint8_t* s = buf.data() + ((size_t)i * ch + c) * width;
                    if (f.isFloat) { float v; memcpy(&v, s, 4); return v; }
                    if (f.bits == 16) { int16_t v; memcpy(&v, s, 2); return v / 32767.0; }
                    if (f.bits == 24) {
                        int32_t v = (int32_t)((uint32_t)s[0] | ((uint32_t)s[1] << 8) | ((uint32_t)s[2] << 16));
                        if (v & 0x800000) v -= 0x1000000;
                        return v / 8388607.0;
                    }
                    int32_t v; memcpy(&v, s, 4); return v / 2147483647.0;
                };
                for (int i = 0; i < 2; ++i)
                    for (int c = 0; c < ch; ++c) {
                        const double l = stereo[i * 2], r = stereo[i * 2 + 1];
                        double want = ch == 1 ? 0.5 * (l + r) : c == 0 ? l : c == 1 ? r : 0.0;
                        if (!f.isFloat) want = std::max(-1.0, std::min(1.0, want));
                        const double tol = f.isFloat ? 0.0 : f.bits == 16 ? 1.0 / 32767 : 1e-6;
                        if (std::fabs(read(i, c) - want) > tol) {
                            exact = false;
                            bad = std::to_wstring(f.bits) + (f.isFloat ? L"-bit float, " : L"-bit, ") +
                                  std::to_wstring(ch) + L" ch";
                        }
                    }
            }
        check(exact, L"device format: float, 16-, 24- and 32-bit devices get each sample as meant", bad);
        check(fenced, L"device format: ...and nothing past the frames given (a 24-bit device's buffer isn't overrun)");
        // A refused format is written nothing at all, and says so, so the device's buffer
        // can be let go as silence.
        // So is one marked writable that the writer has no width for: it doesn't take
        // `ok` on trust.
        std::vector<uint8_t> untouched(64, 0xAB);
        bool wrote = writeDeviceFrames(untouched.data(), stereo, 2, deviceFormatOf(bad1[0]));
        DeviceFormat handMade; handMade.ok = true; handMade.bits = 8; handMade.channels = 2;
        wrote = writeDeviceFrames(untouched.data(), stereo, 2, handMade) || wrote;
        handMade.isFloat = true; handMade.bits = 64;
        wrote = writeDeviceFrames(untouched.data(), stereo, 2, handMade) || wrote;
        check(!wrote && std::all_of(untouched.begin(), untouched.end(), [](uint8_t b) { return b == 0xAB; }),
              L"device format: a refused one is written nothing, and says so");
    }

    // ---- playback position (device frames played -> source frames heard)
    {
        // A 48 kHz device fed in 480-frame (10 ms) chunks, no resampling.
        RenderTimeline t;
        t.reset(0);
        check(t.sourceAt(0) == 0, L"playback position: empty history reads the reset point");
        for (int i = 0; i < 5; ++i) t.push(480, 480, 480 * (i + 1));
        // The whole point: a query landing *inside* a chunk interpolates rather
        // than snapping to the chunk boundary. Without this the playhead steps
        // by 10 ms at a time however fast the UI repaints.
        check(t.sourceAt(1200) == 1200, L"playback position interpolates inside a chunk",
              std::to_wstring(t.sourceAt(1200)));
        check(t.sourceAt(480) == 480, L"playback position is exact on a chunk boundary",
              std::to_wstring(t.sourceAt(480)));
        // It must never read ahead of the audio: 5 chunks written, 2 played
        // means the listener is at 960, not at the render position of 2400.
        check(t.sourceAt(960) == 960, L"playback position lags the render position",
              std::to_wstring(t.sourceAt(960)));
        check(t.sourceAt(99999) == 2400, L"playback position saturates once everything has played",
              std::to_wstring(t.sourceAt(99999)));

        // Resampling: a 44.1 kHz source into a 48 kHz device consumes fewer
        // source frames than it writes device frames, and the mapping has to
        // follow the *source*, which is what the playhead is drawn against.
        RenderTimeline r;
        r.reset(0);
        for (int i = 0; i < 4; ++i) r.push(480, 441, 441 * (i + 1));
        check(r.sourceAt(480) == 441, L"playback position follows a resampled source",
              std::to_wstring(r.sourceAt(480)));
        // 720 device frames is 720 * 441/480 = 661.5 source frames.
        check(r.sourceAt(720) == 661, L"playback position interpolates a resampled chunk",
              std::to_wstring(r.sourceAt(720)));

        // A seek drops the history, so the position reads as the new one
        // immediately rather than tracking the stale audio still draining out of
        // the device buffer -- that is what makes seeking feel instant.
        RenderTimeline s;
        s.reset(0);
        for (int i = 0; i < 3; ++i) s.push(480, 480, 480 * (i + 1));
        s.reset(96000);
        check(s.sourceAt(480) == 96000, L"playback position jumps immediately on a seek",
              std::to_wstring(s.sourceAt(480)));
        check(s.devWritten == 1440, L"playback position keeps counting device frames across a seek",
              std::to_wstring(s.devWritten));

        // History older than the ring falls back to the reset point rather than
        // reading a recycled entry.
        RenderTimeline w;
        w.reset(7);
        for (int i = 0; i < RenderTimeline::kRecs + 20; ++i) w.push(480, 480, 480 * (i + 1));
        check(w.sourceAt(0) == 7, L"playback position falls back when history has been recycled",
              std::to_wstring(w.sourceAt(0)));
        const int64_t newestSrc = 480 * (RenderTimeline::kRecs + 20);
        check(w.sourceAt(w.devWritten) == newestSrc, L"playback position still tracks after wrapping",
              std::to_wstring(w.sourceAt(w.devWritten)));

        // A paused or silent fill consumes no source, so the position must hold
        // still rather than sliding forward with the device clock.
        RenderTimeline p;
        p.reset(0);
        p.push(480, 480, 480);
        p.push(480, 0, 480);
        {
            // Moving to another device: its clock starts from 0, and what is heard next
            // carries on from where the source is.
            RenderTimeline q;
            q.push(480, 480, 480); q.push(480, 480, 960);
            q.restartDevice(960);
            const bool fresh = q.devWritten == 0 && q.recCount == 0 && q.sourceAt(0) == 960;
            q.push(480, 480, 1440);
            check(fresh && q.sourceAt(240) == 1200 && q.sourceAt(480) == 1440,
                  L"playback position restarts with a new device's clock, from where the source was",
                  std::to_wstring(q.sourceAt(240)));
        }
        check(p.sourceAt(720) == 480, L"playback position holds still through a silent fill",
              std::to_wstring(p.sourceAt(720)));
    }

    // ---- an engine that isn't running: never started, or init failed because it can't
    // run at all (COM, device enumeration). The app keeps running with it ("Playback
    // will be silent"), and its timer asks isPlaying() every 33 ms from the moment the
    // window exists, so every call has to be a quiet no-op. (A running engine without
    // a device is something else: it takes play() and waits for one.)
    {
        PlaybackEngine idle;
        auto tone = makeSine(48000, 0.1, 440.0);
        idle.setSourceRate(48000);
        idle.play(toneSource(tone), 0);
        idle.pause(); idle.resume(); idle.seek(100);
        const bool quiet = !idle.isPlaying() && !idle.isPaused() && !idle.hasSource() &&
                           idle.position() == 0 && idle.total() == 0 && idle.posDiag().recCount == 0 &&
                           !idle.hasDevice() && !idle.deviceStatus().open && idle.deviceStatus().name.empty();
        idle.stop();
        idle.shutdown();
        check(quiet, L"playback engine that isn't running: every call is a quiet no-op");
    }

    // ---- playback position, end to end through a real device
    // RenderTimeline above covers the arithmetic; this covers the wiring that
    // feeds it -- the audio clock's frequency units and the QPC extrapolation,
    // which are exactly the parts that would silently report nonsense. Plays a
    // 440 Hz tone at -80 dBFS: far below hearing (the smallest step of a 16-bit
    // sample is -96 dBFS), but this process's audio-session peak meter sees it,
    // which shows the samples really reach Windows' mixer from the audio thread.
    {
        PlaybackEngine eng;
        std::wstring engErr;
        LARGE_INTEGER qf; QueryPerformanceFrequency(&qf);
        auto nowSec = [&] {
            LARGE_INTEGER q; QueryPerformanceCounter(&q);
            return (double)q.QuadPart / (double)qf.QuadPart;
        };
        // init fails only when the engine can't run at all. Without an output device it
        // runs and waits for one, and only then are these skipped: a device that is
        // there but didn't open is the engine's failure.
        const PlaybackEngine::DeviceStatus started =
            eng.init(&engErr) ? eng.deviceStatus() : PlaybackEngine::DeviceStatus{};
        if (!engErr.empty()) {
            check(false, L"playback engine starts", engErr);
        } else if (!started.open && started.none) {
            out(L"[SKIP] playback engine: no audio output device");
            eng.shutdown();
        } else if (!started.open) {
            check(false, L"playback engine opens the default output device", started.problem);
            eng.shutdown();
        } else {
            check(!started.name.empty(), L"playback engine names the device it plays to", started.name);
            // init() is what calls IAudioClient::Start(), so this is the moment
            // the device clock starts running -- the anchor the startup settling
            // window below is measured from.
            const double tStreamStart = nowSec();
            const AudioBufferPtr tone = makeSine(eng.sampleRate(), 2.0, 440.0);   // peak 0.5
            const float kGain = 2e-4f, kFaint = 0.5f * kGain;                    // -80 dBFS
            auto faint = [&] { return toneSource(tone, kGain); };
            eng.setSourceRate(tone->sampleRate);
            eng.play(faint(), 0);
            const OwnSession session = ownSession();
            const auto& meter = session.meter;
            float peak = 0.0f;

            // Sample the position repeatedly, timing each sample with QPC --
            // Sleep(20) really sleeps ~30 ms at the default timer resolution, so
            // the ticks have to be measured rather than assumed.
            std::vector<int64_t> pos; std::vector<double> at;
            std::vector<PlaybackEngine::PosDiag> dg;
            const double t0 = nowSec();
            for (int i = 0; i < 35; ++i) {
                Sleep(20);
                pos.push_back(eng.position()); dg.push_back(eng.posDiag()); at.push_back(nowSec());
                float p = 0.0f;
                if (meter && SUCCEEDED(meter->GetPeakValue(&p))) peak = std::max(peak, p);
            }
            eng.stop();
            // Something, and nothing louder than the tone itself: it is this tone.
            if (meter && !session.atFullVolume)
                out(L"[SKIP] playback reaches Windows' mixer: this program is turned down or muted "
                    L"in the Volume Mixer");
            else
                check(meter && peak > kFaint * 0.1f && peak < kFaint * 10.0f,
                      L"playback reaches Windows' mixer (this process's session peak meter sees the tone)",
                      meter ? L"peak " + std::to_wstring(peak) : L"no session meter");

            bool monotonic = true;
            double worstRate = 0.0, bestRate = 1e9;
            for (size_t i = 1; i < pos.size(); ++i) {
                if (pos[i] < pos[i - 1]) monotonic = false;
                // Skip the stream's startup settling, measured from the moment
                // IAudioClient::Start() ran rather than as a tick count.
                //
                // Two separate things happen in that window. The buffer is still
                // filling, so the heard position legitimately lags. And the audio
                // driver's own clock is not yet linear: IAudioClock reports one
                // ~12 ms (~510-530 frame) downward step, exactly once, 60-130 ms
                // after Start(), after which it tracks QPC to within 0.1% for the
                // rest of the stream. That step is in the *device* clock reading
                // itself -- not the render timeline, not either clamp in
                // position() -- so the engine has nothing to correct: it is
                // faithfully reporting what the hardware says.
                //
                // This used to be `i < 4`, which made the check fail about one run
                // in six. The transient happens at a fixed time after Start(), but
                // a tick count anchors to whenever this loop happened to begin, so
                // the step landed inside the skip on most runs and just past it on
                // the rest. (Raising the process priority made it *more* frequent,
                // not less -- which is what ruled out CPU starvation as the cause.)
                if (at[i - 1] - tStreamStart < 0.35) continue;
                const double dt = at[i] - at[i - 1];
                if (dt <= 0) continue;
                // Frames advanced per second of wall clock, as a multiple of the
                // sample rate. 1.0 means the playhead is keeping perfect time.
                const double rate = (double)(pos[i] - pos[i - 1]) / dt / eng.sampleRate();
                worstRate = std::max(worstRate, rate);
                bestRate = std::min(bestRate, rate);
            }
            check(monotonic, L"playback position never goes backwards");
            const double overall = (double)pos.back() / eng.sampleRate() / (at.back() - t0);
            check(overall > 0.9 && overall < 1.1, L"playback position keeps real time",
                  std::to_wstring(overall) + L"x");
            // The actual regression, and the reason the average above is not
            // enough on its own: every tick must advance by about its own
            // duration. Reporting the render position instead gets the average
            // right (0.99x) while swinging between 0.63x and 1.31x tick to tick,
            // which is what a stuttering playhead looks like. Measured here:
            // 0.9991x to 1.0008x. The thresholds sit between the two.
            const bool steady = bestRate > 0.8;
            check(steady, L"playback position never stalls between ticks",
                  std::to_wstring(bestRate) + L"x");
            check(worstRate < 1.25, L"playback position never lurches between ticks",
                  std::to_wstring(worstRate) + L"x");
            // This one fails intermittently and only on a loaded machine, so when
            // it does, dump the series that produced it: a plateau followed by a
            // catch-up looks quite different from a single lost increment, and
            // without the samples the two are indistinguishable after the fact.
            if (!steady) {
                for (size_t i = 1; i < pos.size(); ++i) {
                    const double dt = at[i] - at[i - 1];
                    wchar_t line[160];
                    swprintf(line, 160,
                             L"       tick %2d  dt %6.2f ms  dpos %7lld  rate %6.3fx  "
                             L"dev %8lld (+%5lld)  heard %8lld  rend %8lld  lead %6lld  recs %2d%s%s",
                             (int)i, dt * 1000.0, (long long)(pos[i] - pos[i - 1]),
                             dt > 0 ? (double)(pos[i] - pos[i - 1]) / dt / eng.sampleRate() : 0.0,
                             (long long)dg[i].devPlayed,
                             (long long)(dg[i].devPlayed - dg[i - 1].devPlayed),
                             (long long)dg[i].heard, (long long)dg[i].rendered,
                             (long long)(dg[i].rendered - dg[i].heard), dg[i].recCount,
                             dg[i].clamped ? L"  CLAMPED" : L"", dg[i].drained ? L"  DRAINED" : L"");
                    out(line);
                }
            }

            // Moving to the default device mid-playback -- what the engine does when the
            // device goes away or the default output changes -- carries on from what had
            // been heard:
            //  - a new stream, with a new clock: its device frames are counted from 0;
            //  - the playhead doesn't jump ahead by the audio still queued for the old
            //    device (that is played on the new one): just after the move it stands no
            //    further on than the time since the move allows;
            //  - once it moves again it keeps real time, however long the device took to
            //    open (Bluetooth can take a second);
            //  - the tone still reaches the mixer; and since the device is the same one, the
            //    device callback, which is for a change of device, doesn't hear of it.
            std::atomic<int> moves{ 0 };
            eng.setDeviceCallback([&moves] { ++moves; });
            eng.play(faint(), 0);
            Sleep(300);
            int64_t last = eng.position();   // which also refreshes posDiag
            const PlaybackEngine::PosDiag beforeReopen = eng.posDiag();
            const int64_t atReopen = last;
            const double tReopen = nowSec();
            eng.reopenDevice();
            bool forward = true;
            int64_t held = -1, resumedPos = 0;
            double heldAt = 0.0, resumedAt = 0.0, tLast = tReopen;
            int ticksSince = -1;
            float peakAfter = 0.0f;
            OwnSession after;
            for (int i = 0; i < 150 && ticksSince < 30; ++i) {   // up to 3 s for the device to open
                Sleep(20);
                const int64_t p = eng.position();
                const double tNow = nowSec();
                if (p < last) forward = false;
                if (held < 0) { held = p; heldAt = tNow; }
                else if (ticksSince < 0) { if (p > held) { resumedPos = p; resumedAt = tNow; ticksSince = 0; } }
                else {
                    ++ticksSince;
                    if (ticksSince == 10) after = ownSession();   // the new stream's
                    float pk = 0.0f;
                    if (ticksSince > 10 && after.meter && SUCCEEDED(after.meter->GetPeakValue(&pk)))
                        peakAfter = std::max(peakAfter, pk);
                }
                last = p; tLast = tNow;
            }
            const PlaybackEngine::PosDiag afterReopen = eng.posDiag();
            const bool stillPlaying = eng.isPlaying();
            const double rate = eng.sampleRate();
            const double sinceReopen = nowSec() - tReopen;
            // A new stream has been written no more than the time since the reopen (and
            // a buffer); the old one would count everything since init on top.
            const bool counted = afterReopen.devEnd <= (int64_t)((sinceReopen + 0.1) * rate) &&
                                 beforeReopen.devEnd > (int64_t)(0.1 * rate);
            // How far past what real time allows the playhead stood just after the move.
            const double aheadMs = ((double)(held - atReopen) / rate - (heldAt - tReopen)) * 1000.0;
            const double queuedMs = (double)(beforeReopen.rendered - beforeReopen.heard) / rate * 1000.0;
            const double rateAfter = ticksSince > 0 ? (double)(last - resumedPos) / rate / (tLast - resumedAt) : 0.0;
            eng.stop();
            eng.setDeviceCallback(nullptr);
            check(counted,
                  L"playback moves to the default device: a new stream, its device frames counted from 0",
                  std::to_wstring(beforeReopen.devEnd) + L" -> " + std::to_wstring(afterReopen.devEnd) +
                      L" at " + std::to_wstring(eng.sampleRate()) + L" Hz");
            check(aheadMs < 3.0,
                  L"playback moves to the default device: the audio queued for the old one is played, not skipped",
                  L"ahead " + std::to_wstring(aheadMs) + L" ms; " + std::to_wstring(queuedMs) + L" ms were queued");
            check(stillPlaying && forward && ticksSince >= 30 && rateAfter > 0.8 && rateAfter < 1.2,
                  L"playback moves to the default device: it carries on forward, at real time once it moves again",
                  std::to_wstring(rateAfter) + L"x, moving again " +
                      (ticksSince < 0 ? std::wstring(L"never")
                                      : std::to_wstring((int)((resumedAt - tReopen) * 1000.0)) + L" ms after"));
            check(moves == 0,
                  L"playback moves to the default device: reopening the same one isn't told as a change",
                  std::to_wstring(moves.load()));
            if (after.meter && !after.atFullVolume)
                out(L"[SKIP] playback moves to the default device: the mixer check needs this program "
                    L"at full volume");
            else
                check(peakAfter > kFaint * 0.1f && peakAfter < kFaint * 10.0f,
                      L"playback moves to the default device: the tone still reaches the mixer",
                      L"peak " + std::to_wstring(peakAfter));

            // Windows saying the default output changed while it is still the device in
            // use -- as it does when the one in use goes away and the loop has already
            // moved -- moves nothing: the stream goes on (its device frames keep counting)
            // and no change is told.
            eng.setDeviceCallback([&moves] { ++moves; });
            eng.play(faint(), 0);
            Sleep(300);
            eng.position();
            const PlaybackEngine::PosDiag beforeNote = eng.posDiag();
            eng.noteDefaultChanged();
            Sleep(400);
            eng.position();
            const PlaybackEngine::PosDiag afterNote = eng.posDiag();
            eng.stop();
            eng.setDeviceCallback(nullptr);
            check(afterNote.devEnd >= beforeNote.devEnd + (int64_t)(0.25 * rate) && moves == 0,
                  L"playback stays put when the default output 'changes' to the device in use",
                  std::to_wstring(beforeNote.devEnd) + L" -> " + std::to_wstring(afterNote.devEnd));
            eng.shutdown();
        }
    }

    // ---- editor toolbar wrapping
    {
        auto toolbar = [](float sc, int winW) {
            auto S = [&](int v) { return (int)(v * sc + 0.5f); };
            const int pad = S(14), doneW = S(96);
            const int avail = std::max(S(200), winW - pad - doneW - S(16));
            return layout::flowButtons(layout::editorToolbarWidths(sc), pad, S(10), S(34), S(8), avail, S(10));
        };
        auto wide = toolbar(1.0f, 1900);
        check(wide.rows == 1 && wide.height <= 56, L"editor toolbar: one row when it fits",
              std::to_wstring(wide.rows));
        auto dpi150 = toolbar(1.5f, 1500);
        bool allVisible = true;
        for (const RECT& r : dpi150.rects) if (r.right > 1500) allVisible = false;
        check(dpi150.rows >= 2 && allVisible, L"editor toolbar wraps at 150% DPI, no button off the edge",
              std::to_wstring(dpi150.rows) + L" rows");
        auto tiny = toolbar(1.0f, 300);
        bool everyPlaced = true;
        for (size_t i = 0; i < tiny.rects.size(); ++i)
            if (i != 3 && tiny.rects[i].right == tiny.rects[i].left) everyPlaced = false;
        check(everyPlaced && tiny.rows > 2, L"editor toolbar: every button is placed even when very narrow");
        // The labels and the widths are declared in different places, and the buttons
        // draw centred with no ellipsis, so a label that outgrows its width is clipped
        // at both ends: measure every label, the alternates included.
        struct Lbl { size_t idx; const wchar_t* text; };
        static const Lbl labels[] = {
            { 0, L"\u25B6 Play" }, { 0, L"\u275A\u275A Pause" },
            { 1, L"\u25B6 Play selection" }, { 1, L"\u275A\u275A Pause selection" },
            { 2, L"Fine-tune edges" }, { 2, L"\u2713 Fine-tune edges" },
            { 4, L"Crop to selection" },
            { 5, L"Mute sound in selection" }, { 5, L"Unmute sound in selection" },
            { 6, L"Delete selection" }, { 7, L"New clip from selection" }, { 8, L"Clear selection" },
        };
        for (float sc : { 1.0f, 1.5f }) {
            auto S = [&](int v) { return (int)(v * sc + 0.5f); };
            const std::vector<int> w = layout::editorToolbarWidths(sc);
            HDC sdc = GetDC(nullptr);
            HFONT f = CreateFontW(-S(14), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET,
                                  OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                  VARIABLE_PITCH, L"Segoe UI");
            HGDIOBJ of = SelectObject(sdc, f);
            std::wstring worst; int worstOver = -100000;
            for (const Lbl& l : labels) {
                SIZE sz{};
                GetTextExtentPoint32W(sdc, l.text, (int)wcslen(l.text), &sz);
                const int over = sz.cx - w[l.idx];
                if (over > worstOver) { worstOver = over; worst = l.text; }
            }
            SelectObject(sdc, of); DeleteObject(f); ReleaseDC(nullptr, sdc);
            check(worstOver <= -6,
                  std::wstring(L"editor toolbar: every label fits its button at ") + (sc == 1.0f ? L"100%" : L"150%") + L" DPI",
                  L"tightest \"" + worst + L"\" with " + std::to_wstring(-worstOver) + L" px spare");
        }
        // The editor under its toolbar: parts in order, none overlapping, none inside
        // out; the ruler's ticks in a band of their own under its text; the lane keeping
        // its floor before the viewer keeps its own.
        {
            auto rowsOk = [](const layout::EditorContent& e, bool strips) {
                auto sane = [](const RECT& r) { return r.bottom >= r.top && r.right >= r.left; };
                bool ok = sane(e.viewer) && sane(e.rulerText) && sane(e.ticks) && sane(e.lane) &&
                          e.viewer.bottom <= e.rulerText.top && e.rulerText.bottom <= e.ticks.top &&
                          e.ticks.bottom <= e.lane.top && e.ticks.bottom > e.ticks.top &&
                          e.rulerText.bottom > e.rulerText.top;
                if (strips) ok = ok && sane(e.left) && sane(e.right) && e.left.right <= e.right.left;
                return ok;
            };
            auto h = [](const RECT& r) { return (int)(r.bottom - r.top); };
            std::wstring bad;
            for (float sc : { 1.0f, 1.5f })
                for (bool strips : { false, true }) {
                    auto S = [&](int v) { return (int)(v * sc + 0.5f); };
                    const layout::EditorContent e = layout::editorContent(sc, S(14), S(60), 1586, 926, S(14), strips);
                    if (!rowsOk(e, strips) || h(e.lane) < S(110) || h(e.viewer) < S(120) ||
                        (strips && e.lane.bottom > e.left.top))
                        bad += L" " + std::to_wstring((int)(sc * 100)) + (strips ? L"% strips" : L"%");
                }
            check(bad.empty(), L"editor layout: viewer, ruler text, its ticks under it, lane and strips, in order",
                  bad.empty() ? L"" : L"wrong at" + bad);
            // Room for the lane at its floor but not for the viewer at its own: the lane
            // keeps it. (The viewer used to keep its floor and squeeze the lane.)
            const layout::EditorContent mid = layout::editorContent(1.0f, 14, 150, 1586, 400, 14, false);
            check(rowsOk(mid, false) && h(mid.lane) >= 110 && h(mid.viewer) < 120,
                  L"editor layout: short of room, the lane keeps its floor and the viewer gives way",
                  L"lane " + std::to_wstring(h(mid.lane)) + L", viewer " + std::to_wstring(h(mid.viewer)));
            // The smallest window, its toolbar wrapped to six rows, the fine-tune strips
            // showing: too small for everything, but nothing inside out.
            const layout::EditorContent tiny = layout::editorContent(1.0f, 14, 268, 448, 546, 14, true);
            check(rowsOk(tiny, true), L"editor layout: in the smallest window nothing is inside out",
                  L"lane " + std::to_wstring(tiny.lane.top) + L".." + std::to_wstring(tiny.lane.bottom));
            check(layout::tickSeconds(60, 60) == 1 && layout::tickSeconds(20, 60) == 4 &&
                  layout::tickSeconds(0, 60) == 1 && layout::tickSeconds(1000, 60) == 1,
                  L"ruler ticks: whole doublings of a second, at least the gap apart");
        }
        for (float sc : { 1.0f, 1.5f }) {
            auto S = [&](int v) { return (int)(v * sc + 0.5f); };
            const layout::CardMetrics cm = layout::cardMetrics(sc);
            HDC sdc = GetDC(nullptr);
            HFONT f = CreateFontW(-S(12), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET,
                                  OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                  VARIABLE_PITCH, L"Segoe UI");
            HGDIOBJ of = SelectObject(sdc, f);
            struct CB { const wchar_t* text; int w; };
            const CB cbs[] = { { L"New clip", cm.saveW }, { L"Crop", cm.cropW } };
            std::wstring worst; int worstOver = -100000;
            for (const CB& b : cbs) {
                SIZE sz{}; GetTextExtentPoint32W(sdc, b.text, (int)wcslen(b.text), &sz);
                const int over = sz.cx - b.w;
                if (over > worstOver) { worstOver = over; worst = b.text; }
            }
            SelectObject(sdc, of); DeleteObject(f); ReleaseDC(nullptr, sdc);
            check(worstOver <= -6,
                  std::wstring(L"clip card: selection button labels fit at ") + (sc == 1.0f ? L"100%" : L"150%") + L" DPI",
                  L"tightest \"" + worst + L"\" with " + std::to_wstring(-worstOver) + L" px spare");
        }
    }

    // ---- main transport toolbar wrapping
    //
    // The reported symptom was the position/length readout being cut off
    // mid-digit ("0:00.00 / 0:2") once the History button joined Undo and Redo
    // on the right: the bar's groups were placed at fixed positions and simply
    // overlapped. layoutTransport now asks layout::flowTransport which row each
    // group belongs on, and the property that matters is that nothing is ever
    // clipped -- checked here across a sweep of widths, because the failure only
    // shows up at whatever size the user happens to drag the window to.
    {
        // The widths layoutTransport uses, from the one place both read them.
        struct TB4 { layout::TransportFlow f; layout::TransportMetrics m; };
        auto bar = [](float sc, int clientW) {
            const layout::TransportMetrics m = layout::transportMetrics(sc);
            TB4 t{ layout::flowTransport(clientW, m.margin, m.gap, m.leftW, m.mixGap, m.mixW,
                                         m.timeGap, m.timeW, m.rightW), m };
            return t;
        };

        // The default window is 1700x950, i.e. a 1678 px client at 150% DPI. Four
        // groups don't fit on one row there, so the history group goes below and
        // the buttons, the mix volume and the readout keep the top row.
        auto def150 = bar(1.5f, 1678);
        check(def150.f.rows == 2 && def150.f.mixRow == 0 && def150.f.midRow == 0 &&
              def150.f.rightRow == 1,
              L"transport bar: at the default window, 150% DPI, only the history group wraps",
              std::to_wstring(def150.f.rows) + L" rows");
        // At 100% DPI the default window holds all four on one row.
        check(bar(1.0f, 1678).f.rows == 1, L"transport bar: one row at the default window, 100% DPI");
        // Narrower: the readout drops too rather than being cut off, and lands at the
        // left margin of its own row, with the history group beside it if it fits.
        auto narrow = bar(1.5f, 1300);
        check(narrow.f.mixRow == 0 && narrow.f.midRow == 1 &&
              narrow.f.midX == (int)(12 * 1.5f + 0.5f),
              L"transport bar: the readout wraps to the left margin rather than being cut off",
              std::to_wstring(narrow.f.rows) + L" rows, readout on " +
                  std::to_wstring(narrow.f.midRow) + L" at " + std::to_wstring(narrow.f.midX));
        // Narrower still: the mix volume goes to a row of its own rather than off the edge.
        auto narrower = bar(1.5f, 1000);
        check(narrower.f.mixRow == 1 && narrower.f.mixX == (int)(12 * 1.5f + 0.5f),
              L"transport bar: the mix volume wraps rather than running off the edge",
              std::to_wstring(narrower.f.rows) + L" rows, mix on " + std::to_wstring(narrower.f.mixRow));

        // The property, over every width the window can plausibly take: the
        // readout and the mix volume always have their full width available, and
        // the history group never starts left of the margin.
        bool readoutFits = true, mixFits = true, rightOnScreen = true, sane = true;
        int worstW = 0, worstMixW = 0;
        for (float sc : { 1.0f, 1.25f, 1.5f, 2.0f }) {
            for (int w = 420; w <= 2600; w += 7) {
                auto t = bar(sc, w);
                const int limit = w - t.m.margin;
                if (t.f.midX + t.m.timeW > limit && limit - t.m.margin >= t.m.timeW) {
                    readoutFits = false; worstW = w;
                }
                if (t.f.mixX + t.m.mixW > limit && limit - t.m.margin >= t.m.mixW) {
                    mixFits = false; worstMixW = w;
                }
                if (t.f.rightX < t.m.margin) rightOnScreen = false;
                if (t.f.rows < 1 || t.f.rows > 4) sane = false;
            }
        }
        check(readoutFits, L"transport bar: the readout is never clipped at any width",
              L"failed at client width " + std::to_wstring(worstW));
        check(mixFits, L"transport bar: the mix volume is never clipped at any width",
              L"failed at client width " + std::to_wstring(worstMixW));
        check(rightOnScreen, L"transport bar: the history group never starts off the left edge");
        check(sane, L"transport bar: never needs more than a row per group");

        // The transport buttons draw centred with no ellipsis, so a label wider
        // than its button is clipped at both ends. Same drift risk as the editor
        // toolbar above; History is the newest and the tightest.
        for (float sc : { 1.0f, 1.5f }) {
            auto S = [&](int v) { return (int)(v * sc + 0.5f); };
            const layout::TransportMetrics m = layout::transportMetrics(sc);
            HDC sdc = GetDC(nullptr);
            HFONT f = CreateFontW(-S(14), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET,
                                  OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                  VARIABLE_PITCH, L"Segoe UI");
            HGDIOBJ of = SelectObject(sdc, f);
            struct TL { const wchar_t* text; int w; };
            // History's button also carries the "steps undone" badge (at least S(26)
            // wide, inset S(6), with S(2) before it), which takes its right end; the
            // label, inset S(6) at the left, has to fit in what is left (paintTransport).
            const TL tls[] = {
                { L"+ Add Media", m.addW }, { L"+ Add Track", m.trackW }, { L"\u2B73 Export", m.exportW },
                { L"\u25A0 Stop", m.stopW },
                { L"\u21B6 Undo", m.undoW }, { L"\u21B7 Redo", m.redoW },
                { L"\u2261 History", m.historyW - S(6) - S(6) - S(26) - S(2) },
            };
            std::wstring worst; int worstOver = -100000;
            for (const TL& b : tls) {
                SIZE sz{}; GetTextExtentPoint32W(sdc, b.text, (int)wcslen(b.text), &sz);
                const int over = sz.cx - b.w;
                if (over > worstOver) { worstOver = over; worst = b.text; }
            }
            // Play All is the one drawn with the big semibold font, and like the
            // editor's transport buttons it is sized for its widest alternate so
            // that starting playback doesn't re-flow the bar under the cursor.
            HFONT fb = CreateFontW(-S(17), 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET,
                                   OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                   VARIABLE_PITCH, L"Segoe UI");
            SelectObject(sdc, fb);
            for (const wchar_t* t : { L"\u25B6  Play All", L"\u275A\u275A  Pause" }) {
                SIZE sz{}; GetTextExtentPoint32W(sdc, t, (int)wcslen(t), &sz);
                const int over = sz.cx - m.playW;
                if (over > worstOver) { worstOver = over; worst = t; }
            }
            check(worstOver <= -6,
                  std::wstring(L"transport bar: every button label fits at ") +
                      (sc == 1.0f ? L"100%" : L"150%") + L" DPI",
                  L"tightest \"" + worst + L"\" with " + std::to_wstring(-worstOver) + L" px spare");
            // The captions and readouts are drawn in the small font, clipped to their
            // boxes with no ellipsis, so text too wide is silently cut: the mix
            // volume's caption, and its readout at its widest ("1600%").
            HFONT fs = CreateFontW(-S(12), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET,
                                   OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                   VARIABLE_PITCH, L"Segoe UI");
            SelectObject(sdc, fs);
            int capSpare = 100000;
            std::wstring capWorst;
            const TL caps[] = { { L"Mix volume", m.mixLabW }, { L"1600%", m.mixPctW }, { L"Scale", m.scaleLabW } };
            for (const TL& c : caps) {
                SIZE sz{}; GetTextExtentPoint32W(sdc, c.text, (int)wcslen(c.text), &sz);
                if (c.w - sz.cx < capSpare) { capSpare = c.w - sz.cx; capWorst = c.text; }
            }
            SelectObject(sdc, of); DeleteObject(fs); DeleteObject(fb); DeleteObject(f); ReleaseDC(nullptr, sdc);
            check(capSpare >= 2,
                  std::wstring(L"transport bar: the captions and the mix volume's readout fit at ") +
                      (sc == 1.0f ? L"100%" : L"150%") + L" DPI",
                  L"tightest \"" + capWorst + L"\" with " + std::to_wstring(capSpare) + L" px spare");
        }
    }

    // ---- where Play All starts (transport::timelineStart)
    // At the playhead -- but from the beginning once it has played to the end, where
    // there is nothing left to play, or past an end that has since moved in.
    {
        const int64_t len = 48000 * 10;
        check(transport::timelineStart(0, len) == 0 && transport::timelineStart(96000, len) == 96000 &&
              transport::timelineStart(len - 1, len) == len - 1,
              L"play all: starts at the playhead");
        check(transport::timelineStart(len, len) == 0 && transport::timelineStart(len + 4800, len) == 0 &&
              transport::timelineStart(-5, len) == 0,
              L"play all: ...but from the beginning once it has played to the end (or past one since moved in)");
        // Played out, the playhead rests where the next Play All starts from the
        // beginning -- not a tick short of the end, where it would replay the tail.
        check(transport::timelineStart(transport::timelineRestAtEnd(len), len) == 0,
              L"play all: where the playhead rests after playing out, the next play starts from the beginning");
    }

    // ---- preview transport (which control does what to the engine)
    //
    // transport::decide is what stands behind the play/pause buttons. The reported
    // bug was that pressing the editor's "Play selection" turned the neighbouring
    // "Play" into Pause -- both buttons shared one rule, so a selection audition
    // was indistinguishable from a whole-clip play. The two-button case is now
    // ownRangeOnly, and these checks pin both callers' behaviour down.
    {
        using namespace transport;
        const int C = 7;                 // the clip under the buttons
        const int64_t SB = 1000, SE = 5000;   // its selection

        auto armed = [&](bool isSel, bool playing) {
            State s; s.clipId = C; s.isSel = isSel;
            s.begin = isSel ? SB : 0; s.end = isSel ? SE : 20000;
            s.playing = playing; s.paused = !playing;
            return s;
        };
        auto press = [&](bool wantSel, bool ownRangeOnly) {
            Press p; p.clipId = C; p.wantSel = wantSel;
            p.ownRangeOnly = ownRangeOnly; p.selBegin = SB; p.selEnd = SE;
            return p;
        };

        // The editor pair: each button pauses only what it started...
        check(decide(armed(true, true), press(true, true)).act == Act::Pause,
              L"transport: Play selection pauses its own audition");
        check(decide(armed(false, true), press(false, true)).act == Act::Pause,
              L"transport: Play pauses its own whole-clip playback");
        // ...and switches playback to itself rather than pausing the other one.
        // This is the reported bug: pressing one used to stop the other.
        {
            Plan p = decide(armed(false, true), press(true, true));
            check(p.act == Act::Restart && p.from == From::SelStart,
                  L"transport: Play selection during whole-clip play switches to the selection");
        }
        {
            Plan p = decide(armed(true, true), press(false, true));
            check(p.act == Act::Restart && p.from == From::Cursor,
                  L"transport: Play during a selection audition switches to the whole clip");
        }

        // The single combined control (library card / Space) still pauses whatever
        // is running, whichever range that is -- otherwise its pause button would
        // restart a selection audition instead of pausing it.
        check(decide(armed(true, true), press(false, false)).act == Act::Pause,
              L"transport: the combined control pauses a selection audition");
        check(decide(armed(false, true), press(true, false)).act == Act::Pause,
              L"transport: the combined control pauses whole-clip playback");

        // Paused and asked for the same range again => resume in place, not restart,
        // so pause/play doesn't jump back to the start of the range.
        check(decide(armed(true, false), press(true, true)).act == Act::Resume,
              L"transport: pressing Play selection again resumes in place");
        check(decide(armed(false, false), press(false, true)).act == Act::Resume,
              L"transport: pressing Play again resumes in place");

        // A seek while paused must re-arm rather than resume, or playback would
        // carry on from where it stopped and ignore the click.
        { State s = armed(true, false); s.seekPending = true;
          check(decide(s, press(true, true)).act == Act::Restart,
                L"transport: a pending seek forces a restart instead of a resume"); }

        // A selection edited since the audition was armed is a different range,
        // so it must re-arm at the new head.
        { State s = armed(true, false); s.begin = SB + 500;
          Plan p = decide(s, press(true, true));
          check(p.act == Act::Restart && p.from == From::SelStart,
                L"transport: a moved selection edge re-arms at the new selection start"); }

        // A different clip, and the timeline owning the engine, both start fresh.
        { Press p = press(false, true); p.clipId = C + 1;
          Plan pl = decide(armed(false, true), p);
          check(pl.act == Act::Restart && pl.from == From::ClipStart,
                L"transport: playing a different clip starts at its head"); }
        { State s = armed(false, true); s.timeline = true;
          check(decide(s, press(false, true)).act == Act::Restart,
                L"transport: a preview press during timeline playback takes the engine over"); }
    }

    // ---- scrollbars (the tracks pane can overflow both ways at once)
    {
        using layout::scrollBarsNeeded; using layout::scrollThumb; using layout::scrollFromThumb;
        const int T = 12;   // bar thickness

        // Nothing overflows -> no bars, and the pane keeps its full size.
        { auto b = scrollBarsNeeded(500, 300, 800, 400, T);
          check(!b.horz && !b.vert, L"scrollbars: content that fits needs no bars"); }

        { auto b = scrollBarsNeeded(5000, 300, 800, 400, T);
          check(b.horz && !b.vert, L"scrollbars: a long arrangement needs only a horizontal bar"); }
        { auto b = scrollBarsNeeded(500, 5000, 800, 400, T);
          check(!b.horz && b.vert, L"scrollbars: many tracks need only a vertical bar"); }
        { auto b = scrollBarsNeeded(5000, 5000, 800, 400, T);
          check(b.horz && b.vert, L"scrollbars: overflowing both ways needs both"); }

        // The reason for the second pass: content that fits the bare pane but not
        // once the *other* bar has taken its strip. One pass would report no bar
        // and silently clip the last few pixels.
        { auto b = scrollBarsNeeded(795, 5000, 800, 400, T);
          check(b.vert, L"scrollbars: tall content still takes a vertical bar");
          check(b.horz, L"scrollbars: a vertical bar narrowing the pane forces a horizontal one"); }
        { auto b = scrollBarsNeeded(5000, 395, 800, 400, T);
          check(b.horz && b.vert,
                L"scrollbars: a horizontal bar shortening the pane forces a vertical one"); }
        // ...which is exactly why computeLayout() grows the tracks pane by one
        // bar thickness when the arrangement is too wide: the lanes then still
        // fit underneath the horizontal bar, so no vertical one is summoned.
        // Two bars where one would do looks like a bug to the user.
        { const int lanes = 388;                       // content height for N tracks
          auto b = scrollBarsNeeded(5000, lanes, 800, lanes + T, T);
          check(b.horz && !b.vert,
                L"scrollbars: a pane grown to fit its bar needs no vertical bar"); }

        // Thumb geometry: proportional, and it reaches both ends exactly.
        { auto t = scrollThumb(0, 2000, 500, 400, 28);
          check(t.offset == 0, L"scrollbars: at scroll 0 the thumb sits at the gutter start");
          check(t.length == 100, L"scrollbars: thumb length is the visible fraction of the gutter"); }
        { auto t = scrollThumb(1500, 2000, 500, 400, 28);   // 1500 == maxScroll
          check(t.offset + t.length == 400,
                L"scrollbars: at full scroll the thumb ends exactly at the gutter end"); }
        { auto t = scrollThumb(750, 2000, 500, 400, 28);
          check(t.offset == 150, L"scrollbars: mid-scroll places the thumb proportionally"); }

        // A hugely long arrangement must not shrink the thumb to nothing, or it
        // becomes impossible to grab -- the exact case this feature is for.
        { auto t = scrollThumb(0, 5000000, 500, 400, 28);
          check(t.length == 28, L"scrollbars: a very long arrangement keeps a grabbable thumb"); }
        { auto t = scrollThumb(5000000 - 500, 5000000, 500, 400, 28);
          check(t.offset + t.length == 400,
                L"scrollbars: ...and that thumb still reaches the end"); }

        // Dragging the thumb must invert the mapping, or the view drifts away
        // from the pointer over a drag.
        { const int maxScroll = 1500;
          for (int pos : { 0, 375, 750, 1125, 1500 }) {
              auto t = scrollThumb(pos, 2000, 500, 400, 28);
              const int back = scrollFromThumb(t.offset, 400, t.length, maxScroll);
              check(std::llabs((long long)back - pos) <= 2,
                    L"scrollbars: dragging the thumb round-trips to the same scroll",
                    std::to_wstring(pos) + L" -> " + std::to_wstring(back)); } }

        // The pointer can leave the gutter in either direction mid-drag.
        { check(scrollFromThumb(-500, 400, 100, 1500) == 0,
                L"scrollbars: dragging above the gutter clamps to the start");
          check(scrollFromThumb(9999, 400, 100, 1500) == 1500,
                L"scrollbars: dragging below the gutter clamps to the end"); }

        // Degenerate cases that would otherwise divide by zero.
        { auto t = scrollThumb(0, 0, 0, 0, 28);
          check(t.length == 0 && t.offset == 0, L"scrollbars: an empty viewport yields no thumb");
          check(scrollFromThumb(50, 100, 100, 0) == 0,
                L"scrollbars: a full-length thumb cannot scroll"); }

        // ---- scrollToReveal: bringing a just-placed clip into view.
        // Viewport 500 wide showing content up to 5000, margin 20.
        { using layout::scrollToReveal;
          const int vis = 500, mg = 20, maxS = 4500;
          check(scrollToReveal(0, vis, 100, 300, mg, maxS) == 0,
                L"reveal: a span already in view does not move the scroll");
          check(scrollToReveal(0, vis, 600, 800, mg, maxS) == 320,
                L"reveal: a span past the right edge scrolls just far enough",
                std::to_wstring(scrollToReveal(0, vis, 600, 800, mg, maxS)));
          check(scrollToReveal(1000, vis, 600, 800, mg, maxS) == 580,
                L"reveal: a span past the left edge scrolls back to it",
                std::to_wstring(scrollToReveal(1000, vis, 600, 800, mg, maxS)));
          // Wider than the viewport: no position shows all of it, so show the start.
          check(scrollToReveal(0, vis, 1000, 3000, mg, maxS) == 980,
                L"reveal: a span too wide to fit lines up its start",
                std::to_wstring(scrollToReveal(0, vis, 1000, 3000, mg, maxS)));
          // The margin must not push the scroll negative at the very start...
          check(scrollToReveal(300, vis, 0, 200, mg, maxS) == 0,
                L"reveal: revealing the content start clamps at zero");
          // ...nor past the end of the content.
          check(scrollToReveal(0, vis, 4900, 5000, mg, maxS) == 4500,
                L"reveal: revealing the content end clamps at the last scroll");
          // Degenerate viewports: no crash, no nonsense.
          check(scrollToReveal(700, 0, 0, 100, mg, maxS) == 700,
                L"reveal: a zero-height viewport leaves the scroll alone");
          check(scrollToReveal(0, 30, 100, 120, mg, maxS) == 90,
                L"reveal: a viewport smaller than two margins drops the margin",
                std::to_wstring(scrollToReveal(0, 30, 100, 120, mg, maxS))); }

        // ---- zooming: what a zoom holds still.
        // 90 px/s at 48 kHz; a 1000-px view scrolled 900 px (10 s) in. A drag of the
        // Scale slider is dozens of steps, each rounding to a whole pixel, so the
        // slider cases run a whole one: 50 steps in to 900 px/s, then 50 out to 30.
        { using namespace layout;
          const double rate = 48000;
          const int vis = 1000, scroll0 = 900;
          std::vector<double> scales;
          for (int i = 1; i <= 50; ++i) scales.push_back(90.0 * std::pow(10.0, i / 50.0));
          for (int i = 1; i <= 50; ++i) scales.push_back(900.0 * std::pow(30.0 / 900.0, i / 50.0));
          const auto viewX = [](int64_t f, int s, double p) { return (int)(f * p) - s; };
          // On screen, the playhead stays on its pixel at every step.
          { const int64_t ph = (int64_t)(13.0 * rate);       // about 270 px into the view
            double ppf = 90.0 / rate; int s = scroll0;
            const int phX = viewX(ph, s, ppf);
            const SliderZoom z = beginSliderZoom(ph, s, vis, ppf);
            int worst = 0;
            for (double to : scales) {
                const ZoomAnchor a = sliderZoomStep(z, ph, s, ppf);
                ppf = to / rate; s = scrollKeeping(a, ppf);
                worst = std::max(worst, std::abs(viewX(ph, s, ppf) - phX));
            }
            check(z.onPlayhead && phX > 200 && phX < 300 && worst == 0,
                  L"zoom: a Scale slider drag keeps an on-screen playhead on its pixel throughout",
                  std::to_wstring(worst)); }
          // Off screen (40 s, past the right edge), the playhead isn't what is being
          // looked at: the middle of the view stays the middle, to within the pixel,
          // rather than creeping toward the start as the steps go by.
          { const int64_t offScreen = (int64_t)(40.0 * rate);
            double ppf = 90.0 / rate; int s = scroll0;
            const double mid = (s + vis / 2 + 0.5) / ppf;     // the content at the middle pixel
            const SliderZoom z = beginSliderZoom(offScreen, s, vis, ppf);
            double worst = 0;
            for (double to : scales) {
                const ZoomAnchor a = sliderZoomStep(z, offScreen, s, ppf);
                ppf = to / rate; s = scrollKeeping(a, ppf);
                worst = std::max(worst, std::fabs((s + vis / 2 + 0.5) / ppf - mid) * ppf);
            }
            check(!z.onPlayhead && worst < 0.5 + 1e-6,
                  L"zoom: with the playhead off screen, a slider drag holds the middle of the view throughout",
                  std::to_wstring(worst)); }
          // Either edge of the view still counts as on screen.
          check(beginSliderZoom((int64_t)(10.0 * rate) + 10, scroll0, vis, 90.0 / rate).onPlayhead &&
                beginSliderZoom((int64_t)(1900 / (90.0 / rate)) + 1, scroll0, vis, 90.0 / rate).onPlayhead,
                L"zoom: a playhead on either edge of the view is held where it is");
          // A step that leaves the scale as it was -- the slider dragged on past its
          // end, Ctrl+wheel at a limit -- leaves the scroll exactly where it was.
          { bool same = true;
            for (double pps : { 8.0, 90.0, 777.7, 2000.0 })
                for (int s : { 0, 1, 899, 123457 })
                    for (int x : { 0, 1, 500, 999 }) {
                        const double p = pps / 44100;
                        same = same && scrollKeeping(anchorAtPixel(s, x, p), p) == s;
                    }
            check(same, L"zoom: a step at the same scale leaves the scroll where it was"); }
          // Ctrl+wheel holds the pointer, read afresh each notch: rolling the wheel in
          // and out again must not walk the view anywhere.
          // (Many starting points: whether a biased rounding creeps depends on them.)
          { int crept = 0;
            for (int start : { 0, 1, 7, 899, 1234, 50001 })
                for (int x : { 0, 37, 100, 999 }) {
                    double ppf = 90.0 / rate; int s = start;
                    for (int i = 0; i < 50; ++i) {
                        s = scrollKeeping(anchorAtPixel(s, x, ppf), ppf * 1.15); ppf *= 1.15;
                        s = scrollKeeping(anchorAtPixel(s, x, ppf), ppf / 1.15); ppf /= 1.15;
                    }
                    if (s != start) ++crept;
                }
            check(crept == 0, L"zoom: rolling Ctrl+wheel in and out leaves the view where it was",
                  std::to_wstring(crept) + L" of 24 crept"); } }

        // ---- following the playhead while the timeline plays (a 1000-px view at 1000).
        { using layout::followTick;
          const int vis = 1000, s = 1000, mg = 24;
          auto f = followTick(true, 1500, s, vis, mg);
          check(f.following && f.scrollPos == s, L"follow: a playhead well inside the view moves nothing");
          f = followTick(true, 1990, s, vis, mg);
          check(f.following && f.scrollPos == 1966,
                L"follow: past the right margin, the view pages to put it a margin in",
                std::to_wstring(f.scrollPos));
          f = followTick(true, 10, 500, vis, mg);
          check(f.scrollPos == 0, L"follow: a page near the start stops at zero");
          // Scrolled away by hand: the view stays where it was put...
          f = followTick(false, 300, s, vis, mg);
          check(!f.following && f.scrollPos == s,
                L"follow: scrolled away by hand, a playhead elsewhere doesn't pull the view back");
          f = followTick(false, 1010, s, vis, mg);
          check(!f.following && f.scrollPos == s,
                L"follow: ...nor one just inside an edge, which would jump the view by the margin");
          // ...until the playhead plays back into it, and from there on it is followed.
          f = followTick(false, 1100, s, vis, mg);
          check(f.following && f.scrollPos == s,
                L"follow: the playhead back in the view is followed again, without a jump");
          f = followTick(f.following, 1990, f.scrollPos, vis, mg);
          check(f.following && f.scrollPos == 1966,
                L"follow: ...so the view pages after it once it reaches the right margin"); }
    }

    // ---- sticky snapping (dragging a clip along a lane)
    {
        using snapping::Sticky;
        // Neighbours make 1000 and 2000 interesting; 0 is the timeline start.
        const std::vector<int64_t> tg{ 0, 1000, 2000 };
        const int64_t tol = 50;

        // The point of the whole exercise: approaching a snap point must not
        // pull, so a position just short of one is actually reachable.
        { Sticky s; s.begin(500);
          check(s.update(900, tg, tol) == 900, L"snap: approaching a target does not pull");
          check(s.update(990, tg, tol) == 990, L"snap: stopping just short of a target keeps the gap");
          check(s.update(999, tg, tol) == 999, L"snap: one frame short of a target is reachable");
          check(!s.engaged(), L"snap: nothing is engaged while merely approaching"); }

        // ...but crossing one lands flush, so snapping still costs no aim.
        { Sticky s; s.begin(500);
          check(s.update(1010, tg, tol) == 1000, L"snap: crossing a target lands flush on it");
          check(s.engaged(), L"snap: crossing engages"); }
        { Sticky s; s.begin(1500);
          check(s.update(995, tg, tol) == 1000, L"snap: crossing from the far side lands flush too"); }

        // Engaged, it resists until the mouse is more than tol away.
        { Sticky s; s.begin(500);
          s.update(1010, tg, tol);
          check(s.update(1040, tg, tol) == 1000, L"snap: an engaged target holds while dragging away");
          check(s.update(960, tg, tol) == 1000, L"snap: it holds on the other side as well");
          check(s.update(1051, tg, tol) == 1051, L"snap: past the tolerance it lets go");
          check(!s.engaged(), L"snap: letting go disengages"); }

        // Having let go, the far side is approachable -- which is how a position
        // inside the tolerance band, unreachable on the way in, is reached.
        { Sticky s; s.begin(500);
          s.update(1010, tg, tol);
          s.update(1051, tg, tol);              // pull free
          check(s.update(1005, tg, tol) == 1005, L"snap: coming back toward a target does not re-pull");
          check(s.update(1001, tg, tol) == 1001, L"snap: a position inside the band is reachable from outside"); }

        // A clip already sitting flush must resist the first nudge, or one butted
        // against a neighbour would drift off on a stray pixel.
        { Sticky s; s.begin(1000);
          check(s.update(1020, tg, tol) == 1000, L"snap: a clip starting flush resists being nudged off");
          check(s.update(1060, tg, tol) == 1060, L"snap: ...and still releases when pulled properly"); }

        // A fast drag that sweeps over a target and ends far past it is a move
        // through, not a landing; grabbing it would strand the clip behind the mouse.
        { Sticky s; s.begin(0);
          check(s.update(5000, tg, tol) == 5000, L"snap: sweeping past targets does not grab any of them");
          check(!s.engaged(), L"snap: a sweep leaves nothing engaged"); }

        // With two targets crossed in one step, the one ending nearest wins.
        { Sticky s; s.begin(980);
          const std::vector<int64_t> pair{ 1000, 1030 };
          check(s.update(1040, pair, tol) == 1030, L"snap: the nearest of several crossed targets wins");
          // A target the step stopped short of is not crossed, so it cannot win
          // even when it is the nearer one.
          Sticky s2; s2.begin(980);
          check(s2.update(1025, pair, tol) == 1000, L"snap: a target not yet reached is not a candidate"); }

        // Painting must not be able to move the clip: repeating a position is inert.
        { Sticky s; s.begin(500);
          const int64_t a = s.update(1010, tg, tol);
          check(s.update(1010, tg, tol) == a, L"snap: repeating a position changes nothing");
          check(s.update(1010, tg, tol) == a, L"snap: ...however many times it repeats"); }

        // begin() must wipe the previous gesture, or the next drag inherits a
        // stuck target it never touched.
        { Sticky s; s.begin(500);
          s.update(1010, tg, tol);
          s.begin(3000);
          check(!s.engaged(), L"snap: a new drag starts disengaged");
          check(s.update(3010, tg, tol) == 3010, L"snap: a new drag is free of the old target"); }
    }

    // ---- ripple (changing one gap without disturbing the ones behind it)
    {
        // Three clips, 100 frames each, with gaps of 50 and 200 in front of the
        // second and third. The point of a ripple is that editing the first gap
        // leaves the second exactly as it was.
        auto lane = []() {
            Track t; t.id = 1;
            const int64_t st[3] = { 0, 150, 450 };
            for (int i = 0; i < 3; ++i) {
                PlacedClip pc; pc.clipId = i + 1; pc.startFrame = st[i]; pc.lengthFrames = 100;
                t.clips.push_back(pc);
            }
            return t;
        };

        { Track t = lane();
          check(t.gapBefore(0) == 0, L"ripple: the first clip starts flush with the timeline");
          check(t.gapBefore(1) == 50, L"ripple: the gap before a clip is measured from the one before it",
                std::to_wstring(t.gapBefore(1)));
          check(t.gapBefore(2) == 200, L"ripple: ...and again for the next", std::to_wstring(t.gapBefore(2))); }

        // Widening the first gap.
        { Track t = lane();
          check(t.ripple(1, 70) == 70, L"ripple: sliding right is unrestricted");
          check(t.gapBefore(1) == 120, L"ripple: the edited gap grew by the delta", std::to_wstring(t.gapBefore(1)));
          check(t.gapBefore(2) == 200, L"ripple: the gap behind it is untouched", std::to_wstring(t.gapBefore(2)));
          check(t.clips[2].startFrame == 520, L"ripple: the last clip moved by the same delta");
          check(t.clips[0].startFrame == 0, L"ripple: clips before the edit don't move"); }

        // Narrowing it, and the clamp when it runs out of room.
        { Track t = lane();
          check(t.ripple(1, -50) == -50, L"ripple: closing a gap exactly is allowed");
          check(t.gapBefore(1) == 0, L"ripple: the clip ends up flush against its neighbour");
          check(t.gapBefore(2) == 200, L"ripple: ...still without disturbing the next gap"); }
        { Track t = lane();
          check(t.ripple(1, -900) == -50,
                L"ripple: sliding left stops flush against the clip in front");
          check(t.gapBefore(1) == 0, L"ripple: the clamped slide leaves no overlap");
          check(t.clips[0].endFrame() == t.clips[1].startFrame,
                L"ripple: ...they meet exactly, edge to edge"); }

        // The first clip has the start of the timeline in front of it, not a clip.
        { Track t = lane(); t.clips[0].startFrame = 30;
          check(t.gapBefore(0) == 30, L"ripple: the first clip's gap is its distance from zero");
          check(t.ripple(0, -500) == -30, L"ripple: the whole lane stops at the start of the timeline");
          check(t.clips[0].startFrame == 0, L"ripple: ...landing exactly on frame 0");
          // Every clip moves by the clamped -30, so no start frame survives --
          // the *gaps* are what survive, which is the property that matters.
          check(t.clips[1].startFrame == 120 && t.clips[2].startFrame == 420,
                L"ripple: sliding the whole lane carries every clip along");
          check(t.gapBefore(1) == 20 && t.gapBefore(2) == 200,
                L"ripple: ...and every gap between them is unchanged"); }

        // Degenerate asks are no-ops rather than corruption.
        { Track t = lane();
          check(t.ripple(1, 0) == 0, L"ripple: a zero delta reports that nothing moved");
          check(t.ripple(9, 100) == 0, L"ripple: an out-of-range index does nothing");
          check(t.ripple(-1, 100) == 0, L"ripple: ...and so does a negative one");
          check(t.clips[1].startFrame == 150, L"ripple: no-ops really leave the lane alone");
          check(t.gapBefore(9) == 0 && t.gapBefore(-1) == 0,
                L"ripple: an out-of-range gap reads as zero"); }

        // Rippling the last clip is just moving it; nothing follows.
        { Track t = lane();
          check(t.ripple(2, 25) == 25, L"ripple: the last clip can still be rippled");
          check(t.clips[2].startFrame == 475 && t.clips[1].startFrame == 150,
                L"ripple: ...and moves alone, since nothing is behind it"); }

        // A ripple can never reorder or overlap the lane, whatever it is asked for.
        { for (int64_t d : { -10000LL, -201LL, -200LL, -1LL, 0LL, 1LL, 5000LL }) {
            Track t = lane(); t.ripple(2, d);
            bool sorted = true, clear = true;
            for (int i = 1; i < 3; ++i) {
                if (t.clips[i].startFrame < t.clips[i - 1].startFrame) sorted = false;
                if (t.clips[i].startFrame < t.clips[i - 1].endFrame()) clear = false;
            }
            check(sorted && clear, L"ripple: any delta leaves the lane sorted and non-overlapping",
                  L"delta " + std::to_wstring(d));
          } }
    }

    // ---- selection history (Ctrl+Z stepping back through selections)
    {
        using selhist::History; using selhist::Sel; using selhist::same;
        // Stand-ins for document undo-tree nodes; only their identity matters.
        const int nodeA = 1, nodeB = 2;   // distinct values, so the addresses cannot be folded
        const void* A = &nodeA; const void* B = &nodeB;

        const Sel none{ -1, 0, 0 }, s1{ 7, 100, 200 }, s2{ 7, 300, 900 }, s3{ 9, 0, 50 };

        { History h; check(!h.canUndo(A) && !h.canRedo(A),
                           L"selection history: nothing to undo before any selection"); }

        // The basic ask: two selections, then step back to the first.
        { History h;
          h.record(A, none, s1);
          h.record(A, s1, s2);
          check(h.canUndo(A), L"selection history: a change is undoable");
          check(same(h.undo(s2), s1), L"selection history: undo returns the previous selection");
          check(same(h.undo(s1), none), L"selection history: undo again reaches the empty selection");
          check(!h.canUndo(A), L"selection history: undo stops at the start"); }

        // Redo has to retrace exactly, including the state undone from.
        { History h;
          h.record(A, none, s1); h.record(A, s1, s2);
          h.undo(s2);
          check(h.canRedo(A), L"selection history: an undone change is redoable");
          check(same(h.redo(s1), s2), L"selection history: redo returns the undone selection"); }

        // A gesture that ends where it began (a click re-picking the same range)
        // must not leave a dead entry that Ctrl+Z appears to ignore.
        { History h; h.record(A, s1, s1);
          check(!h.canUndo(A), L"selection history: an unchanged selection records nothing"); }

        // Making a new selection after undoing abandons the redo branch.
        { History h;
          h.record(A, none, s1); h.record(A, s1, s2);
          h.undo(s2);
          h.record(A, s1, s3);
          check(!h.canRedo(A), L"selection history: a new selection clears the redo branch");
          check(same(h.undo(s3), s1), L"selection history: the new change is itself undoable"); }

        // The whole point of the base token: once the document moves, these
        // entries describe states that are no longer reachable.
        { History h;
          h.record(A, none, s1); h.record(A, s1, s2);
          check(!h.canUndo(B), L"selection history: a document edit invalidates the stack");
          check(h.canUndo(A), L"selection history: the stack is keyed to its own history node");
          // Recording against the new node rebuilds from scratch rather than
          // appending to entries belonging to the old one.
          h.record(B, s2, s3);
          check(h.undoDepth() == 1 && same(h.undo(s3), s2),
                L"selection history: recording after an edit starts a fresh stack"); }

        { History h;
          h.record(A, none, s1);
          h.reset(A);
          check(!h.canUndo(A) && h.undoDepth() == 0, L"selection history: reset empties the stack"); }
    }

    // ---- waveform rendering, off-screen
    //
    // wf::draw is GDI, but it draws into whatever DC it is given, so a DIB
    // section makes it fully testable: render, then read the pixels back. Worth
    // testing because the envelope path was rewritten from a single ~3000-vertex
    // Polygon to one PolyPolyline of per-column vertical segments -- a 10x speed
    // -up (11 ms -> 1 ms on a 20 s clip at 1478 px, which is what let the
    // playhead reach the screen refresh rate) whose correctness is entirely
    // about the column geometry.
    {
        const int W = 400, H = 100;
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bi.bmiHeader.biWidth = W; bi.bmiHeader.biHeight = -H;   // top-down
        bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        void* bits = nullptr;
        HDC dc = CreateCompatibleDC(nullptr);
        HBITMAP dib = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        HGDIOBJ oldb = SelectObject(dc, dib);
        RECT rc = { 0, 0, W, H };

        // Left half loud, right half silent: the envelope must be tall on one
        // side and reduced to the centre line on the other.
        auto wbuf = std::make_shared<AudioBuffer>();
        wbuf->sampleRate = 48000; wbuf->channels = 1;
        const int64_t wn = 200000;
        wbuf->samples.assign((size_t)wn, 0.0f);
        for (int64_t i = 0; i < wn / 2; ++i)
            wbuf->samples[(size_t)i] = (float)std::sin(2 * 3.14159265358979 * 300.0 * i / 48000.0);
        PeakCache wpc; wpc.build(*wbuf);

        const COLORREF wcol = RGB(255, 0, 0);
        auto colHeight = [&](int x) {
            int n = 0;
            for (int y = 0; y < H; ++y) {
                DWORD px = ((DWORD*)bits)[(size_t)y * W + x];
                if ((px & 0x00FFFFFF) == 0x00FF0000) ++n;   // BGRA: red
            }
            return n;
        };

        // Zoomed out: 200000 frames across 400 px is 500 frames/px, well past the
        // 256-frame bucket size, so this exercises the peak-cache envelope path.
        memset(bits, 0, (size_t)W * H * 4);
        wf::draw(dc, rc, *wbuf, wpc, 0, wn, wcol);
        GdiFlush();
        check(colHeight(50) > H / 2, L"waveform: loud column fills most of the height",
              std::to_wstring(colHeight(50)));
        // The silent half must still leave a mark: a zero-height column would
        // make a quiet passage disappear entirely rather than read as a flat line.
        check(colHeight(350) >= 1 && colHeight(350) <= 3,
              L"waveform: silent column collapses to the centre line",
              std::to_wstring(colHeight(350)));
        int painted = 0;
        for (int x = 0; x < W; ++x) if (colHeight(x) > 0) ++painted;
        check(painted == W, L"waveform: every pixel column is drawn",
              std::to_wstring(painted));

        // Zoomed in past the bucket size takes the raw-sample branch; and fewer
        // frames than pixels takes the sub-sample scope branch. Both must still
        // put ink in the rectangle and nothing outside it.
        memset(bits, 0, (size_t)W * H * 4);
        wf::draw(dc, rc, *wbuf, wpc, 0, 4000, wcol);        // 10 frames/px, raw
        GdiFlush();
        check(colHeight(200) > 1, L"waveform: raw-sample zoom draws an envelope",
              std::to_wstring(colHeight(200)));

        memset(bits, 0, (size_t)W * H * 4);
        wf::draw(dc, rc, *wbuf, wpc, 0, 100, wcol);         // 4 px/frame, scope
        GdiFlush();
        int inked = 0;
        for (int x = 0; x < W; ++x) inked += colHeight(x);
        check(inked > W, L"waveform: sub-sample zoom draws a scope trace",
              std::to_wstring(inked));

        // An empty or inverted range must draw nothing rather than assert.
        memset(bits, 0, (size_t)W * H * 4);
        wf::draw(dc, rc, *wbuf, wpc, 5000, 5000, wcol);
        GdiFlush();
        int blank = 0;
        for (int x = 0; x < W; ++x) blank += colHeight(x);
        check(blank == 0, L"waveform: empty range draws nothing", std::to_wstring(blank));

        // A range running past the end of the sound (a video whose sound ends first)
        // keeps its scale: the sound fills the first half, loud then quiet, and the
        // second half stays empty -- not the sound stretched over the whole width.
        memset(bits, 0, (size_t)W * H * 4);
        wf::draw(dc, rc, *wbuf, wpc, 0, 2 * wn, wcol);
        GdiFlush();
        check(colHeight(50) > H / 2 && colHeight(150) >= 1 && colHeight(150) <= 3 && colHeight(300) == 0,
              L"waveform: a range past the end of the sound keeps its scale; the rest stays empty",
              std::to_wstring(colHeight(50)) + L" / " + std::to_wstring(colHeight(150)) + L" / " +
                  std::to_wstring(colHeight(300)) + L" px at x 50 / 150 / 300");

        // Repainting a few columns (a playback tick) draws them exactly as a whole draw
        // does, and nothing else: the two meet without a seam.
        memset(bits, 0, (size_t)W * H * 4);
        wf::draw(dc, rc, *wbuf, wpc, 0, wn, wcol);
        GdiFlush();
        std::vector<DWORD> whole((DWORD*)bits, (DWORD*)bits + (size_t)W * H);
        memset(bits, 0, (size_t)W * H * 4);
        SaveDC(dc);
        IntersectClipRect(dc, 190, 0, 211, H);
        wf::draw(dc, rc, *wbuf, wpc, 0, wn, wcol);
        RestoreDC(dc, -1);
        GdiFlush();
        bool same = true, outside = false;
        for (int y = 0; y < H; ++y)
            for (int x = 0; x < W; ++x) {
                const DWORD px = ((DWORD*)bits)[(size_t)y * W + x];
                if (x >= 190 && x < 211) same = same && px == whole[(size_t)y * W + x];
                else outside = outside || (px & 0x00FFFFFF) != 0;
            }
        check(same && !outside, L"waveform: a few columns repainted match the whole draw, and only they are drawn");

        SelectObject(dc, oldb); DeleteObject(dib); DeleteDC(dc);
    }

    // ---- the volume slider's scale (layout::volumeToFrac / fracToVolume)
    // Every volume a clip or track can have must have a position: volume matching sets
    // up to +24 dB, and a scale that stopped short would pin the knob at its end and
    // turn a click on it into a drop of everything above.
    {
        const float top = kMaxClipGain;
        bool round = true; std::wstring bad;
        for (float g : { 0.0f, 0.25f, 0.5f, 1.0f, 1.5f, 2.0f, 4.0f, 6.0f, 10.0f, 16.0f }) {
            const float back = layout::fracToVolume(layout::volumeToFrac(g, top), top);
            if (std::fabs(back - g) > 1e-3f * std::max(1.0f, g)) {
                round = false; bad += std::to_wstring(g) + L"->" + std::to_wstring(back) + L" ";
            }
        }
        check(round, L"volume slider: every volume up to +24 dB has a position and reads back", bad);
        check(std::fabs(layout::volumeToFrac(0.5f, top) - 0.25f) < 1e-6f &&
              std::fabs(layout::volumeToFrac(1.0f, top) - 0.5f) < 1e-6f &&
              std::fabs(layout::volumeToFrac(2.0f, top) - 0.75f) < 1e-4f &&
              std::fabs(layout::volumeToFrac(top, top) - 1.0f) < 1e-6f,
              L"volume slider: 0-100% is the left half as before, 200% halfway along the right, "
              L"+24 dB at the end");
        bool mono = true;
        for (int i = 1; i <= 100; ++i)
            if (layout::fracToVolume(i / 100.0f, top) < layout::fracToVolume((i - 1) / 100.0f, top))
                mono = false;
        check(mono && layout::fracToVolume(2.0f, top) == top && layout::fracToVolume(-1.0f, top) == 0.0f,
              L"volume slider: louder all the way along, and clamped at both ends");
    }

    // ---- a card's layout (layout::cardMetrics / cardRects)
    // A card is as wide as its clip is long, but its volume slider is one length on
    // every card, so the same drag is the same change whichever clip it is on, and a
    // short clip's is long enough to set. The narrowest card holds that row, the
    // selection's Crop / New clip buttons, and the title row (play, stop, the start of
    // the name, the x). Checked on the rectangles the library is laid out with, on
    // cards of every width from the narrowest up.
    {
        const float scales[] = { 1.0f, 1.25f, 1.5f, 1.75f, 2.0f };
        bool same = true, fits = true, buttons = true, title = true;
        std::wstring bad;
        for (float sc : scales) {
            const layout::CardMetrics m = layout::cardMetrics(sc);
            for (int w = m.minW; w <= 3000; w += 37) {
                const RECT card = { 50, 200, 50 + w, 200 + m.h };
                const layout::CardRects r = layout::cardRects(m, card);
                if (r.vol.right - r.vol.left != m.volW || r.vol.left != card.left + m.volLeft) {
                    same = false; bad = std::to_wstring(w) + L" px card";
                }
                if (r.volPct.right > card.right - m.rightPad || r.volPct.left < r.vol.right) fits = false;
                if (r.crop.left < r.wave.left || r.savesel.right > r.wave.right ||
                    r.crop.right > r.savesel.left)
                    buttons = false;
                // The title row, left to right: play, stop, the name -- with room for
                // its beginning -- and the x, none over another.
                if (r.stop.left < r.play.right || r.name.left < r.stop.right ||
                    r.name.right - r.name.left < (int)(40 * sc + 0.5f) || r.del.left < r.name.right ||
                    r.stop.top != r.play.top || r.stop.bottom != r.play.bottom)
                    title = false;
            }
        }
        check(same, L"card volume: the slider is the same length on every card, however long its clip", bad);
        check(fits, L"card volume: ...and it and its readout fit on the narrowest card");
        check(buttons, L"card: the narrowest card's waveform holds the Crop and New clip buttons");
        check(title, L"card: play, stop, the name and the x sit side by side, the name with room, on every card");
        // A track header holds the same slider, its grab margin (S(6), App::sliderHit)
        // short of the lanes, where a click is meant for a clip.
        bool header = true;
        for (float sc : scales) {
            const layout::CardMetrics m = layout::cardMetrics(sc);
            if (m.volLeft + m.volW + (int)(6 * sc + 0.5f) >= m.headerW) header = false;
        }
        check(header, L"track header: holds the cards' volume slider and its grab area, short of the lanes");
        // The readout is drawn in the small font, clipped to its box with no ellipsis,
        // so a value too wide is silently cut: at its widest, and the smallest volume
        // it shows, at every common scale.
        int spare = 100000;
        for (float sc : scales) {
            auto S = [&](int v) { return (int)(v * sc + 0.5f); };
            const layout::CardMetrics m = layout::cardMetrics(sc);
            HDC sdc = GetDC(nullptr);
            HFONT fs = CreateFontW(-S(12), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET,
                                   OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                   VARIABLE_PITCH, L"Segoe UI");
            HGDIOBJ of = SelectObject(sdc, fs);
            for (const wchar_t* t : { L"1600%", L"<0.1%" }) {
                SIZE sz{}; GetTextExtentPoint32W(sdc, t, (int)wcslen(t), &sz);
                spare = std::min(spare, (int)(m.pctW - sz.cx));
            }
            SelectObject(sdc, of); DeleteObject(fs); ReleaseDC(nullptr, sdc);
        }
        check(spare >= 2, L"card volume: the readout fits its widest value at 100% to 200% DPI",
              std::to_wstring(spare) + L" px spare");
    }

    // ---- a volume as text (volume.h): what the readouts say and the box reads
    // Both units, since people think of a volume both ways; refused rather than quietly
    // clamped past the limits, since a typed number that silently became another is
    // worse than one sent back.
    {
        auto about = [](float a, double b) { return std::fabs(a - b) < 1e-4 * std::max(1.0, b); };
        struct Case { const wchar_t* text; double gain; };   // gain < 0: refused
        const Case cases[] = {
            { L"150%", 1.5 }, { L" 150 % ", 1.5 }, { L"150", 1.5 }, { L"100", 1.0 },
            { L"0", 0.0 }, { L"0%", 0.0 }, { L"2.5%", 0.025 }, { L"1,5%", 0.015 },
            { L"+6 dB", 1.99526 }, { L"-6dB", 0.501187 }, { L"+6", 1.99526 }, { L"-6", 0.501187 },
            { L"0 dB", 1.0 }, { L"+0", 1.0 }, { L"−6 dB", 0.501187 }, { L"–6 DB", 0.501187 },
            { L"-inf dB", 0.0 }, { L"1600%", 16.0 }, { L"+24 dB", 15.8489 }, { L"+24.1 dB", 16.0 },
            { L"1601%", -1 }, { L"+25 dB", -1 }, { L"-5%", -1 }, { L"abc", -1 }, { L"", -1 },
            { L"12.5.3", -1 }, { L"dB", -1 }, { L"%", -1 }, { L"5 x", -1 },
            // A comma with three digits after it could be either kind, so it is asked
            // about -- unless a lone 0 before it settles it.
            { L"1,600%", -1 }, { L"1,000", -1 }, { L"0,025%", 0.00025 }, { L"12,5%", 0.125 },
        };
        std::wstring bad;
        for (const Case& c : cases) {
            const vol::Parsed p = vol::parse(c.text);
            const bool good = c.gain < 0 ? (!p.ok && !p.why.empty()) : (p.ok && about(p.gain, c.gain));
            if (!good)
                bad += std::wstring(L"'") + c.text + L"' -> " +
                       (p.ok ? std::to_wstring(p.gain) : std::wstring(L"refused")) + L"; ";
        }
        check(bad.empty(), L"volume text: percentages and decibels are read, and what can't be is refused", bad);
        check(vol::percent(1.5f) == L"150%" && vol::percent(0.025f) == L"2.5%" &&
              vol::percent(0.0f) == L"0%" && vol::percent(16.0f) == L"1600%" &&
              vol::percent(1.2345f) == L"123%",
              L"volume text: whole percents, with a decimal only under 10%",
              vol::percent(0.025f) + L" " + vol::percent(1.2345f));
        check(vol::percent(0.0003f) == L"<0.1%",
              L"volume text: a volume too small to show still doesn't read as silence",
              vol::percent(0.0003f));
        check(vol::decibels(1.0f) == L"0.0 dB" && vol::decibels(2.0f) == L"+6.0 dB" &&
              vol::decibels(0.5f) == L"-6.0 dB" && vol::decibels(0.0f) == L"silent",
              L"volume text: decibels are signed, 100% is 0 dB, and 0% is silent",
              vol::decibels(2.0f) + L" " + vol::decibels(0.5f));
        // What a readout shows, typed back in, is the volume it shows.
        bool round = true; std::wstring rb;
        for (float g : { 0.0f, 0.01f, 0.025f, 0.5f, 1.0f, 1.5f, 2.0f, 10.0f, 16.0f }) {
            const vol::Parsed p = vol::parse(vol::percent(g));
            if (!p.ok || std::fabs(p.gain - g) > 0.005f * std::max(1.0f, g)) { round = false; rb += vol::percent(g) + L" "; }
        }
        check(round, L"volume text: a readout typed back in reads as the volume it shows", rb);
    }

    // ---- volumes change while they play (LiveGain): ramped, not stepped
    // A step in the middle of a sound is a click, and a slider being dragged is a run
    // of steps; ramping each change over LiveGain::kRampFrames makes it a smooth move,
    // however many frames each render call asks for.
    {
        const int R = LiveGain::kRampFrames;
        auto buf = std::make_shared<AudioBuffer>();
        buf->sampleRate = rate; buf->channels = 2;
        buf->samples.assign(2 * 4800, 0.5f);
        std::vector<float> out(2 * 480);
        auto all = [&](float v) {
            for (float x : out) if (std::fabs(x - v) > 1e-6f) return false;
            return true;
        };
        auto falling = [&]() {   // left channel, frame by frame
            for (int i = 1; i < 480; ++i) if (out[(size_t)i * 2] > out[(size_t)(i - 1) * 2]) return false;
            return true;
        };

        const auto sp = toneSource(buf);
        TimelineSource& s = *sp;
        s.render(out.data(), 480);
        const bool before = all(0.5f);
        s.setSegmentGain(0, 0.5f);
        s.render(out.data(), 480);              // frames 0..479 of the ramp
        const bool ramp = out[0] < 0.5f && out[0] > 0.49f && out[958] > 0.25f && falling();
        s.render(out.data(), 480);              // ...the rest of it, then steady
        bool landed = std::fabs(out[(size_t)(R - 480 - 1) * 2] - 0.25f) < 1e-7f;
        for (int i = R - 480; i < 480; ++i) landed = landed && out[(size_t)i * 2] == 0.25f;
        s.render(out.data(), 480);
        check(before && ramp && landed && all(0.25f),
              L"live volume: a clip's preview takes a new volume while it plays, ramped over "
              + std::to_wstring(R) + L" frames to exactly the new volume",
              L"first " + std::to_wstring(out[0]));

        // When the device runs at another rate than the project the engine resamples,
        // and asks the source for one frame per call: the ramp must not collapse into
        // a step there.
        const auto onep = toneSource(buf);
        TimelineSource& one = *onep;
        one.setSegmentGain(0, 0.5f);
        float prev = 0.5f, first = 0.0f, f[2] = { 0, 0 };
        bool smooth = true;
        for (int i = 0; i < R; ++i) {
            one.render(f, 1);
            if (i == 0) first = f[0];
            if (!(f[0] < prev)) smooth = false;
            prev = f[0];
        }
        check(smooth && first > 0.49f && f[0] == 0.25f,
              L"live volume: ...also when rendered a frame at a time, as when resampling",
              L"first frame " + std::to_wstring(first) + L", last " + std::to_wstring(f[0]));

        // A source that isn't sounding (paused) takes a new volume at once: resumed, it
        // must not ramp from the volume it was paused at -- the user has changed it.
        const auto pausedp = toneSource(buf);
        TimelineSource& paused = *pausedp;
        paused.render(out.data(), 480);
        paused.setSegmentGain(0, 0.5f, true);
        paused.render(out.data(), 480);
        const bool previewAtOnce = all(0.25f);
        std::vector<TimelineSegment> pseg(1);
        pseg[0].buf = buf; pseg[0].timelineStart = 0; pseg[0].length = 4800; pseg[0].gain = 1.0f;
        TimelineSource pts(std::move(pseg), 4800);
        pts.render(out.data(), 480);
        pts.setSegmentGain(0, 0.5f, true);
        pts.render(out.data(), 480);
        check(previewAtOnce && all(0.25f),
              L"live volume: a paused preview or timeline takes a new volume at once, so resuming "
              L"doesn't start at the old one");

        std::vector<TimelineSegment> segs(2);
        segs[0].buf = buf; segs[0].timelineStart = 0;    segs[0].length = 4800; segs[0].gain = 1.0f;
        segs[1].buf = buf; segs[1].timelineStart = 2400; segs[1].length = 2400; segs[1].gain = 1.0f;
        TimelineSource ts(std::move(segs), 4800);
        ts.render(out.data(), 480);             // [0, 480): only the first is playing
        ts.setSegmentGain(1, 0.0f);             // the second, before it starts
        ts.setSegmentGain(7, 3.0f);             // no such segment: ignored
        ts.render(out.data(), 480);             // [480, 960)
        const bool untouched = all(0.5f);
        ts.seek(2400);
        ts.render(out.data(), 480);             // [2400, 2880): both, the second at 0
        // Silent when its volume changed, it takes the new one at once: no ramp down
        // from 100% at the moment it starts.
        const bool atOnce = all(0.5f);
        ts.setSegmentGain(0, 2.0f);
        ts.render(out.data(), 480);
        bool rampUp = out[0] > 0.5f && out[0] < 0.51f && out[958] < 1.0f;
        ts.render(out.data(), 480);
        rampUp = rampUp && out[(size_t)(R - 480 - 1) * 2] == 1.0f && out[958] == 1.0f;
        check(ts.segmentCount() == 2 && untouched && atOnce && rampUp,
              L"live volume: a timeline segment's volume changes while it plays; one not yet "
              L"sounding takes it at once, and the others are left alone",
              std::wstring(untouched ? L"" : L"another segment moved; ") +
              (atOnce ? L"" : L"one starting silent ramped down from its old volume; ") +
              (rampUp ? L"" : L"no ramp up"));
    }

    // ---- what the app opens when started with files (launch.h)
    {
        const launch::Request r = launch::parse({ L"take 1.wav", L"--selftest", L"Show.VCEP",
                                                  L"b.mp3", L"other.vcep", L"" });
        check(r.projects.size() == 2 && r.projects[0] == L"Show.VCEP" && r.projects[1] == L"other.vcep" &&
              r.media.size() == 2 && r.media[0] == L"take 1.wav" && r.media[1] == L"b.mp3",
              L"launch: .vcep files (any case) are projects in order, other files are clips, switches skipped");
        check(!launch::isProjectPath(L".vcep.wav") && launch::isProjectPath(L"x.vcep") &&
              !launch::isProjectPath(L"vcep") && launch::parse({}).projects.empty(),
              L"launch: the extension test");
        // A project is recognised by its contents too: reached by an 8.3 short name or
        // kept under another name, it is still a project, not audio to decode.
        const std::wstring bak = dir + L"\\_selftest_launch.vcep.bak";
        const std::wstring wav = dir + L"\\_selftest_launch.wav";
        if (FILE* f = _wfopen(bak.c_str(), L"wb")) { fwrite("VCEP", 1, 4, f); fclose(f); }
        if (FILE* f = _wfopen(wav.c_str(), L"wb")) { fwrite("RIFF", 1, 4, f); fclose(f); }
        check(launch::looksLikeProject(bak) && !launch::looksLikeProject(wav) &&
              launch::looksLikeProject(dir + L"\\_selftest_missing.vcep"),
              L"launch: a project is told by its contents, or by its extension when it can't be read");
        const launch::Request byContent = launch::parse({ bak, wav }, launch::looksLikeProject);
        check(byContent.projects.size() == 1 && byContent.media.size() == 1,
              L"launch: ...and parse uses whatever test it is given");
        DeleteFileW(bak.c_str()); DeleteFileW(wav.c_str());
        check(launch::isFileArg(L"a.wav") && !launch::isFileArg(L"--selftest") && !launch::isFileArg(L""),
              L"launch: switches and empty arguments are not files");

        // A request that came in as the window closed is handed to a fresh copy on its
        // command line, and must arrive as the same files: spaces, a drive's root (a
        // trailing backslash before the closing quote), quotes, backslashes before one.
        const std::vector<std::wstring> awkward = { L"C:\\My Takes\\take 1.wav", L"D:\\",
                                                   L"say \"hi\".vcep", L"x\\\\\"y", L"" };
        const std::wstring line = L"prog " + launch::commandLine(awkward);
        int argc = 0;
        LPWSTR* argv = CommandLineToArgvW(line.c_str(), &argc);
        bool same = argv && argc == (int)awkward.size() + 1;
        for (int i = 1; same && i < argc; ++i) same = awkward[(size_t)i - 1] == argv[i];
        if (argv) LocalFree(argv);
        check(same, L"launch: a command line handed on splits back into the same files", line);

        // "Is that the project already open?" is about the file, not how its path is
        // spelled: another name for it (a hard link here; an 8.3 name, a UNC path or a
        // junction in use) and another case -- beyond ASCII too -- are the same file.
        const std::wstring proj = dir + L"\\_selftest_caf\u00E9.vcep";
        const std::wstring upper = dir + L"\\_SELFTEST_CAF\u00C9.VCEP";
        const std::wstring link = dir + L"\\_selftest_link.vcep";
        const std::wstring other = dir + L"\\_selftest_other.vcep";
        DeleteFileW(link.c_str());
        if (FILE* f = _wfopen(proj.c_str(), L"wb")) { fwrite("VCEP", 1, 4, f); fclose(f); }
        if (FILE* f = _wfopen(other.c_str(), L"wb")) { fwrite("VCEP", 1, 4, f); fclose(f); }
        const bool linked = CreateHardLinkW(link.c_str(), proj.c_str(), nullptr) != FALSE;
        check(linked && launch::sameFile(proj, link) && launch::sameFile(proj, upper) &&
                  !launch::sameFile(proj, other),
              L"launch: the open project reached by another name or case is the same file; another isn't");
        check(launch::sameFile(dir + L"\\_selftest_gone_\u00E9.vcep", dir + L"\\_SELFTEST_GONE_\u00C9.VCEP") &&
                  !launch::sameFile(dir + L"\\_selftest_gone_1.vcep", dir + L"\\_selftest_gone_2.vcep"),
              L"launch: files that can't be opened compare by path, ignoring case as Windows does");
        // The identity the app keeps for the open project is the file as it was then. A
        // file changed since -- an earlier version from Previous Versions has the same
        // volume serial and id as the file, but not its time -- isn't the one open.
        const launch::FileIdentity asOpened = launch::fileIdentity(proj);
        if (FILE* f = _wfopen(proj.c_str(), L"ab")) { fwrite("more", 1, 4, f); fclose(f); }
        const HANDLE ph = CreateFileW(proj.c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ, nullptr,
                                      OPEN_EXISTING, 0, nullptr);
        if (ph != INVALID_HANDLE_VALUE) {   // a clearly later time, whatever the clock's resolution
            FILETIME later{}; GetSystemTimeAsFileTime(&later);
            later.dwHighDateTime += 1;
            SetFileTime(ph, nullptr, nullptr, &later);
            CloseHandle(ph);
        }
        check(asOpened.known && !launch::sameFile(proj, launch::fileIdentity(proj), proj, asOpened) &&
                  launch::sameFile(link, launch::fileIdentity(link), proj, launch::fileIdentity(proj)),
              L"launch: a file changed since it was opened isn't the one open; the same file as it is now is");
        DeleteFileW(link.c_str()); DeleteFileW(proj.c_str()); DeleteFileW(other.c_str());
        // An id of 0, or all ones, names no file in particular: a volume that reports
        // that for every file must not make every file the same one.
        FILE_ID_128 some{}; some.Identifier[3] = 7;
        check(!launch::usableFileId(launch::fileIdFromIndex(0)) &&
                  !launch::usableFileId(launch::fileIdFromIndex(~0ULL)) &&
                  launch::usableFileId(launch::fileIdFromIndex(12345)) && launch::usableFileId(some) &&
                  !launch::usableFileId(FILE_ID_128{}),
              L"launch: file ids of 0 or all ones (64-bit or 128-bit) aren't used to tell files apart");
    }

    // ---- handing a command line to the running copy (handoff.h): opened once, by
    // whichever side wins the ticket. Sender and receiver are this one process here.
    {
        const std::vector<std::wstring> files = { L"C:\\Takes\\show.vcep", L"D:\\b 2.wav" };
        // Stand-ins for the receiving copies' windows: only compared, never used.
        const HWND first = (HWND)(ULONG_PTR)0x1234, second = (HWND)(ULONG_PTR)0x5678;
        handoff::Ticket t(files);
        const bool before = t.claimant() == nullptr;
        const auto got = handoff::claim(t.wparam(), t.lparam(), first);
        const auto again = handoff::claim(t.wparam(), t.lparam(), second);
        check(t.valid() && before && got && *got == files && !again && t.claimant() == first &&
                  !t.abandon(),
              L"handoff: the first copy to claim gets the files and is named as the one that took them; "
              L"a second message for the ticket gets nothing, and the sender can no longer take them back");
        handoff::Ticket u(files);
        const bool gaveUp = u.abandon();
        check(u.valid() && !u.claimant() && gaveUp && !handoff::claim(u.wparam(), u.lparam(), first),
              L"handoff: once the sender stops waiting, a message arriving late is refused");
        WPARAM gonePid; LPARAM goneSerial;
        {
            handoff::Ticket v(files);
            gonePid = v.wparam(); goneSerial = v.lparam();
        }
        handoff::Ticket w(files);
        check(!handoff::claim(gonePid, goneSerial, first) &&
                  !handoff::claim(w.wparam(), w.lparam() + 1, first) &&
                  !handoff::claim(0, w.lparam(), first) && !handoff::claim(w.wparam(), w.lparam(), nullptr) &&
                  !w.claimant(),
              L"handoff: a ticket whose sender has gone, or that never existed, gives nothing; nor does a "
              L"claim without a window");
        check(handoff::message() != 0, L"handoff: the message is registered");
    }

    // ---- the folder Open Project starts in (folders.h)
    // The folder the last project was loaded from, remembered between sessions; if it
    // has gone since, the nearest folder above it that hasn't.
    {
        check(folders::parentOf(L"D:\\audio\\show.vcep") == L"D:\\audio" &&
              folders::parentOf(L"D:\\show.vcep") == L"D:\\" &&
              folders::parentOf(L"\\\\server\\share\\show.vcep") == L"\\\\server\\share" &&
              folders::parentOf(L"show.vcep").empty(),
              L"folders: a project's folder; a drive's root keeps its backslash; a bare name has none");
        // Nothing above a share's root is a folder: not "\\server", and not "\", which
        // would be the current drive's root -- where a vanished share used to lead.
        check(folders::parentOf(L"\\\\server\\share").empty() &&
              folders::parentOf(L"\\\\server").empty() &&
              folders::parentOf(L"//server/share/a") == L"//server/share",
              L"folders: a network share's root has nothing above it");

        const std::wstring base = dir + L"\\_selftest_folders";
        CreateDirectoryW(base.c_str(), nullptr);
        CreateDirectoryW((base + L"\\a").c_str(), nullptr);
        CreateDirectoryW((base + L"\\a\\b").c_str(), nullptr);
        const bool here = folders::nearestExisting(base + L"\\a\\b") == base + L"\\a\\b" &&
                          folders::nearestExistingWithin(base + L"\\a\\b", 5000) == base + L"\\a\\b";
        RemoveDirectoryW((base + L"\\a\\b").c_str());
        const bool up = folders::nearestExisting(base + L"\\a\\b") == base + L"\\a";
        RemoveDirectoryW((base + L"\\a").c_str());
        RemoveDirectoryW(base.c_str());
        const bool upTwo = folders::nearestExisting(base + L"\\a\\b") == dir;
        // A drive that isn't there at all leaves nothing to start in.
        std::wstring gone;
        const DWORD drives = GetLogicalDrives();
        for (wchar_t d = L'Z'; d >= L'D' && gone.empty(); --d)
            if (!(drives & (1u << (d - L'A')))) gone = std::wstring(1, d) + L":\\projects\\old";
        const bool none = gone.empty() || folders::nearestExisting(gone).empty();
        check(here && up && upTwo && none,
              L"folders: a folder that is there is used; one gone falls back to the nearest above it",
              std::wstring(here ? L"" : L"existing not used; ") + (up ? L"" : L"no fallback one up; ") +
              (upTwo ? L"" : L"no fallback two up; ") + (none ? L"" : L"a missing drive gave a folder"));

        const std::wstring key = L"Software\\VideoClipEditorSelftest\\Folders";
        RegDeleteTreeW(HKEY_CURRENT_USER, key.c_str());
        const bool unset = folders::remembered(key, L"Last").empty();
        const std::wstring stored = L"D:\\visual studio projects\\a show, take 2";
        folders::remember(key, L"Last", stored);
        const bool back = folders::remembered(key, L"Last") == stored;
        folders::remember(key, L"Last", L"E:\\x");
        const bool replaced = folders::remembered(key, L"Last") == L"E:\\x";
        RegDeleteTreeW(HKEY_CURRENT_USER, key.c_str());
        check(unset && back && replaced,
              L"folders: the remembered folder reads back as stored, the latest one, and nothing as nothing");

        // One path however written (case, "."), without touching the file; a share is no
        // local drive (an export's check by identity doesn't wait on one); a hard link
        // is the same file by identity, another file isn't.
        const std::wstring f1 = dir + L"\\_selftest_same.bin", f2 = dir + L"\\_selftest_other.bin",
                           ln = dir + L"\\_selftest_same_link.bin";
        for (const std::wstring* p : { &f1, &f2 })
            if (FILE* fp = _wfopen(p->c_str(), L"wb")) { fputs("x", fp); fclose(fp); }
        DeleteFileW(ln.c_str());
        const bool linked = CreateHardLinkW(ln.c_str(), f1.c_str(), nullptr) != FALSE;
        std::wstring upper = f1;
        for (wchar_t& ch : upper) ch = (wchar_t)towupper(ch);
        const launch::FileIdentity i1 = launch::fileIdentity(f1), il = launch::fileIdentity(ln),
                                   i2 = launch::fileIdentity(f2);
        check(folders::samePath(f1, upper) && !folders::samePath(f1, f2) &&
              folders::samePath(dir + L"\\_nothing_here.mp4", dir + L"\\.\\_NOTHING_here.mp4") &&
              (!linked || (i1.known && il.known && launch::sameFile(f1, i1, ln, il))) &&
              !(i1.known && i2.known && launch::sameFile(f1, i1, f2, i2)),
              L"folders: one path however written; a hard link is the same file",
              linked ? L"" : L"(no hard link on this drive)");
        // Identities asked with a time limit: answered in time here, and in order.
        const std::vector<launch::FileIdentity> within = folders::fileIdentitiesWithin({ f1, f2, ln }, 3000);
        check(within.size() == 3 && within[0].known && within[1].known &&
              launch::sameFile(f1, within[0], f1, i1) && !launch::sameFile(f1, within[0], f2, within[1]) &&
              (!linked || launch::sameFile(f1, within[0], ln, within[2])),
              L"folders: file identities asked with a time limit come back, in order");
        // A share that doesn't answer holds up only its own paths: the local file beside
        // it in the list is known, and the wait is the limit at most.
        const auto askedAt = std::chrono::steady_clock::now();
        const std::vector<launch::FileIdentity> mixed =
            folders::fileIdentitiesWithin({ L"\\\\no-such-server.invalid\\share\\a.mp4", f1 }, 1500);
        const double waited = std::chrono::duration<double>(std::chrono::steady_clock::now() - askedAt).count();
        check(mixed.size() == 2 && !mixed[0].known && mixed[1].known && waited < 2.5,
              L"folders: a share that doesn't answer holds up only its own paths", num(waited, 2) + L" s");
        DeleteFileW(ln.c_str()); DeleteFileW(f1.c_str()); DeleteFileW(f2.c_str());
    }

    // ---- double-click opens projects here (assoc.h), against a scratch registry
    // root so the test never touches the user's real file associations
    {
        const std::wstring top = L"Software\\VideoClipEditorSelftest";
        const std::wstring root = top + L"\\Classes";
        RegDeleteTreeW(HKEY_CURRENT_USER, top.c_str());
        const std::wstring exe = L"C:\\Apps\\Video Clip Editor\\VideoClipEditor.exe";
        check(!assoc::projectsOpenWith(root, exe), L"assoc: nothing registered to begin with");
        check(assoc::registerProjects(root, exe) && assoc::projectsOpenWith(root, exe) &&
                  !assoc::projectsOpenWith(root, L"D:\\elsewhere\\VideoClipEditor.exe"),
              L"assoc: registering makes .vcep open with this copy, and only this copy");
        check(assoc::openCommand(exe) == L"\"" + exe + L"\" \"%1\"",
              L"assoc: the open command quotes the program and the file", assoc::openCommand(exe));
        check(assoc::unregisterProjects(root) && !assoc::projectsOpenWith(root, exe),
              L"assoc: unregistering stops it");
        HKEY k = nullptr;
        const bool extGone = RegOpenKeyExW(HKEY_CURRENT_USER, (root + L"\\.vcep").c_str(), 0,
                                           KEY_READ, &k) == ERROR_FILE_NOT_FOUND;
        if (k) RegCloseKey(k);
        check(extGone, L"assoc: ...and leaves no empty keys behind");

        // Another app claims .vcep after we registered: unregistering must not undo
        // its claim.
        assoc::registerProjects(root, exe);
        HKEY e = nullptr;
        RegCreateKeyExW(HKEY_CURRENT_USER, (root + L"\\.vcep").c_str(), 0, nullptr, 0,
                        KEY_SET_VALUE, nullptr, &e, nullptr);
        const std::wstring theirs = L"SomeOtherApp.Document";
        if (e) {
            RegSetValueExW(e, nullptr, 0, REG_SZ, (const BYTE*)theirs.c_str(),
                           (DWORD)((theirs.size() + 1) * sizeof(wchar_t)));
            RegCloseKey(e);
        }
        assoc::unregisterProjects(root);
        wchar_t buf[256]{}; DWORD size = sizeof(buf);
        const bool kept = RegGetValueW(HKEY_CURRENT_USER, (root + L"\\.vcep").c_str(), nullptr,
                                       RRF_RT_REG_SZ, nullptr, buf, &size) == ERROR_SUCCESS &&
                          theirs == buf;
        HKEY pk = nullptr;
        const bool progGone = RegOpenKeyExW(HKEY_CURRENT_USER,
                                            (root + L"\\" + assoc::kProgId).c_str(), 0,
                                            KEY_READ, &pk) == ERROR_FILE_NOT_FOUND;
        if (pk) RegCloseKey(pk);
        check(kept && progGone,
              L"assoc: unregistering leaves another app's claim on .vcep alone, and removes ours");

        // .vcep already opened with something before we registered: unregistering
        // hands it back rather than leaving .vcep with no handler. Registering twice
        // must not forget the original.
        RegDeleteTreeW(HKEY_CURRENT_USER, top.c_str());
        const std::wstring before = L"EarlierApp.Document";
        RegSetKeyValueW(HKEY_CURRENT_USER, (root + L"\\.vcep").c_str(), nullptr, REG_SZ,
                        before.c_str(), (DWORD)((before.size() + 1) * sizeof(wchar_t)));
        const bool reg2 = assoc::registerProjects(root, exe) && assoc::registerProjects(root, exe);
        wchar_t iconValue[512]{}; DWORD isize = sizeof(iconValue);
        const bool iconRegistered =
            RegGetValueW(HKEY_CURRENT_USER, (root + L"\\" + assoc::kProgId + L"\\DefaultIcon").c_str(),
                         nullptr, RRF_RT_REG_SZ, nullptr, iconValue, &isize) == ERROR_SUCCESS &&
            assoc::projectIcon(exe) == iconValue;
        const bool unreg2 = assoc::unregisterProjects(root);
        wchar_t back[256]{}; DWORD bsize = sizeof(back);
        const bool restored = RegGetValueW(HKEY_CURRENT_USER, (root + L"\\.vcep").c_str(), nullptr,
                                           RRF_RT_REG_SZ, nullptr, back, &bsize) == ERROR_SUCCESS &&
                              before == back;
        check(reg2 && unreg2 && restored,
              L"assoc: unregistering hands .vcep back to what it opened with before", back);
        check(iconRegistered, L"assoc: projects are given the project icon", iconValue);

        // A registration from an earlier build, without the icon: brought up to date once,
        // then left alone. With nothing registered, nothing is written.
        RegDeleteTreeW(HKEY_CURRENT_USER, top.c_str());
        const bool nothingToRefresh = !assoc::refreshRegistration(root, exe);
        HKEY none = nullptr;
        const bool untouched = RegOpenKeyExW(HKEY_CURRENT_USER, top.c_str(), 0, KEY_READ, &none) ==
                               ERROR_FILE_NOT_FOUND;
        if (none) RegCloseKey(none);
        assoc::registerProjects(root, exe);
        RegDeleteKeyW(HKEY_CURRENT_USER, (root + L"\\" + assoc::kProgId + L"\\DefaultIcon").c_str());
        const bool refreshed = assoc::refreshRegistration(root, exe);
        wchar_t again[512]{}; DWORD asize = sizeof(again);
        const bool iconBack =
            RegGetValueW(HKEY_CURRENT_USER, (root + L"\\" + assoc::kProgId + L"\\DefaultIcon").c_str(),
                         nullptr, RRF_RT_REG_SZ, nullptr, again, &asize) == ERROR_SUCCESS &&
            assoc::projectIcon(exe) == again;
        const bool thenLeft = !assoc::refreshRegistration(root, exe) && assoc::projectsOpenWith(root, exe);
        check(nothingToRefresh && untouched && refreshed && iconBack && thenLeft,
              L"assoc: an earlier build's registration gets the icon on refresh, once; none is not created");
        assoc::unregisterProjects(root);

        // The icon string reads back, the way the shell reads DefaultIcon, as this exe and
        // the project icon's resource id -- and this exe has both icons, the program's
        // first (what Explorer shows for the exe is the first icon group enumerated), so
        // the one named can be loaded.
        const std::wstring self = exePath();
        std::wstring parsed = assoc::projectIcon(self);
        parsed.push_back(L'\0');
        const int index = PathParseIconLocationW(&parsed[0]);
        PathUnquoteSpacesW(&parsed[0]);
        const bool readsBack = index == -IDI_PROJECT && _wcsicmp(parsed.c_str(), self.c_str()) == 0;
        const UINT icons = ExtractIconExW(self.c_str(), -1, nullptr, nullptr, 0);
        HICON bigIcon = nullptr, smallIcon = nullptr;
        const UINT got = ExtractIconExW(self.c_str(), -IDI_PROJECT, &bigIcon, &smallIcon, 1);
        const bool loads = got > 0 && bigIcon && smallIcon;
        if (bigIcon) DestroyIcon(bigIcon);
        if (smallIcon) DestroyIcon(smallIcon);
        ULONG_PTR firstIcon = 0;
        EnumResourceNamesW(nullptr, RT_GROUP_ICON, [](HMODULE, LPCWSTR, LPWSTR name, LONG_PTR out) -> BOOL {
            *(ULONG_PTR*)out = IS_INTRESOURCE(name) ? (ULONG_PTR)name : ~(ULONG_PTR)0;
            return FALSE;   // the first is all that matters
        }, (LONG_PTR)&firstIcon);
        check(readsBack && icons >= 2 && loads && firstIcon == IDI_APP,
              L"assoc: the project icon's location reads back as this exe and its id, and loads from it",
              assoc::projectIcon(self) + L" (" + std::to_wstring(icons) + L" icons)");
        RegDeleteTreeW(HKEY_CURRENT_USER, top.c_str());
    }

    // ---- how the main window first appears (placement.h): as saved, unless the
    // launcher asked for something in particular
    {
        auto saved = [](UINT show, UINT flags) {
            WINDOWPLACEMENT wp{};
            wp.length = sizeof(wp); wp.showCmd = show; wp.flags = flags;
            wp.rcNormalPosition = { 10, 20, 810, 620 };
            return wp;
        };
        // Shown as `show`, restoring to maximized or not, at the saved size and place.
        auto is = [](const WINDOWPLACEMENT& wp, UINT show, bool restoresMaximized) {
            return wp.showCmd == show && ((wp.flags & WPF_RESTORETOMAXIMIZED) != 0) == restoresMaximized &&
                   wp.rcNormalPosition.left == 10 && wp.rcNormalPosition.bottom == 620;
        };
        const WINDOWPLACEMENT maxed = saved(SW_SHOWMAXIMIZED, 0), normal = saved(SW_SHOWNORMAL, 0);
        const WINDOWPLACEMENT minOfMax = saved(SW_SHOWMINIMIZED, WPF_RESTORETOMAXIMIZED);
        const WINDOWPLACEMENT minOfNormal = saved(SW_SHOWMINIMIZED, 0);
        check(is(startupPlacement(maxed, SW_SHOWNORMAL), SW_SHOWMAXIMIZED, false) &&
                  is(startupPlacement(normal, SW_SHOWDEFAULT), SW_SHOWNORMAL, false),
              L"placement: asked for nothing in particular, the window opens as it was saved");
        check(is(startupPlacement(minOfMax, SW_SHOWNORMAL), SW_SHOWMAXIMIZED, false) &&
                  is(startupPlacement(minOfNormal, SW_SHOWNORMAL), SW_SHOWNORMAL, false),
              L"placement: closed while minimized, it opens as it would have been restored, maximized included");
        check(is(startupPlacement(normal, SW_SHOWMAXIMIZED), SW_SHOWMAXIMIZED, false),
              L"placement: 'Run: Maximized' maximizes a window saved normal");
        check(is(startupPlacement(maxed, SW_SHOWMINNOACTIVE), SW_SHOWMINNOACTIVE, true) &&
                  is(startupPlacement(normal, SW_SHOWMINIMIZED), SW_SHOWMINIMIZED, false) &&
                  is(startupPlacement(minOfMax, SW_SHOWMINIMIZED), SW_SHOWMINIMIZED, true),
              L"placement: 'Run: Minimized' minimizes, restoring to the saved state, even run minimized twice");
        check(is(startupPlacement(normal, SW_SHOWNOACTIVATE), SW_SHOWNOACTIVATE, false) &&
                  is(startupPlacement(maxed, SW_SHOWNA), SW_SHOWMAXIMIZED, false),
              L"placement: not to be activated, a normal window shows without the focus; a maximized one stays so");
    }

    out(L"");
    out(L"==== " + std::to_wstring(pass) + L" passed, " + std::to_wstring(fail) + L" failed ====");
    if (log) fclose(log);

    media::shutdown();
    mfio::shutdown();
    return fail == 0 ? 0 : 1;
}
