// Headless self-test of the audio backend (decode / encode / peaks / slicing).
// Run with:  AudioClipEditor.exe --selftest
// Results are written to selftest.log next to the exe.
#include "audio_buffer.h"
#include "decoder.h"
#include "encoder.h"
#include "dsp.h"
#include "document.h"
#include "engine.h"
#include "assoc.h"
#include "exepath.h"
#include "folders.h"
#include "handoff.h"
#include "launch.h"
#include "layout.h"
#include "match.h"
#include "placement.h"
#include "resource.h"
#include "transport.h"
#include "selhistory.h"
#include "snap.h"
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
#include <wrl/client.h>
#include <string>
#include <cmath>
#include <cstdio>
#include <vector>
#include <algorithm>
#include <atomic>

// This process's audio session on the default output device -- the default session,
// which the engine's stream joins: its peak meter, which shows what the process
// actually hands Windows' mixer, and whether it plays at full volume, unmuted. Whether
// that meter reads before or after the session's volume isn't documented, so a check
// that relies on it only holds at full volume (the user may have turned this program
// down in the Volume Mixer, which Windows remembers per program).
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

// Deterministic shaped noise: a one-pole low-pass of an LCG (a falling, roughly
// speech-shaped spectrum) with a first-order high-frequency tilt -- the "different
// recording conditions" -- scaled by `amp`. The same seed at two amplitudes gives
// speech levels in exactly that ratio, so the gains a volume match should produce
// are known exactly.
static AudioBufferPtr tiltedNoise(double amp, double tilt, double seconds, uint32_t seed) {
    auto b = std::make_shared<AudioBuffer>();
    b->sampleRate = 48000; b->channels = 1;
    const int64_t n = (int64_t)(48000 * seconds);
    b->samples.resize((size_t)n);
    uint32_t s = seed;
    double y = 0.0, prev = 0.0;
    for (int64_t i = 0; i < n; ++i) {
        s = s * 1664525u + 1013904223u;
        const double w = (double)(int32_t)(s >> 1) / 1073741824.0 - 1.0;
        y = 0.7 * y + 0.3 * w;
        const double v = y - tilt * prev;
        prev = y;
        b->samples[(size_t)i] = (float)(amp * v);
    }
    return b;
}

// A timbre match of `b` onto `t`: the audio, and optionally the correction alone.
static AudioBufferPtr timbreMatched(const AudioBuffer& b, const dsp::TimbreProfile& t,
                                    const dsp::TimbreMatchOptions& o,
                                    std::vector<float>* shape = nullptr) {
    dsp::TimbreEq e = dsp::designTimbreEq(b, t, o);
    if (shape) *shape = e.shapeDb;
    return e.result;
}

static double rms(const AudioBuffer& b) {
    double s = 0; for (float v : b.samples) s += (double)v * v;
    return b.samples.empty() ? 0 : std::sqrt(s / b.samples.size());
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

    if (!mfio::startup()) { out(L"[FAIL] MFStartup"); if (log) fclose(log); return 2; }
    out(L"Media Foundation started.");

    // The thread mfio::startup sets up is the one that runs the window (here, the one
    // the tests run on), and Windows expects a UI thread to be a single-threaded
    // apartment: the shell calls it makes (file dialogs, recent documents) assume it.
    {
        APTTYPE type = APTTYPE_CURRENT;
        APTTYPEQUALIFIER qual = APTTYPEQUALIFIER_NONE;
        const bool known = SUCCEEDED(CoGetApartmentType(&type, &qual));
        check(known && (type == APTTYPE_STA || type == APTTYPE_MAINSTA),
              L"COM: the UI thread is a single-threaded apartment",
              known ? L"apartment type " + std::to_wstring((int)type) : L"unknown");
    }

    const int rate = 48000;
    auto sine = makeSine(rate, 1.0, 440.0);
    out(L"Generated 1s stereo 440Hz sine, frames=" + std::to_wstring(sine->frames()) +
        L" rms=" + std::to_wstring(rms(*sine)));

    // PeakCache
    PeakCache pc; pc.build(*sine);
    check(!pc.empty() && pc.peakInRange(0, sine->frames()) > 0.3f, L"PeakCache build",
          L"peak=" + std::to_wstring(pc.peakInRange(0, sine->frames())));

    // WAV round-trip
    std::wstring wav = dir + L"\\_selftest.wav";
    mfio::ExportOptions o; o.format = mfio::ExportFormat::WAV; o.sampleRate = rate; o.channels = 2;
    std::wstring err;
    bool wok = mfio::encodeFile(wav, *sine, o, &err);
    check(wok, L"WAV encode", err);
    if (wok) {
        auto dec = mfio::decodeFile(wav, rate, &err);
        bool ok = dec && std::llabs(dec->frames() - sine->frames()) < rate / 10 && rms(*dec) > 0.1;
        check(ok, L"WAV decode round-trip",
              dec ? (L"frames=" + std::to_wstring(dec->frames()) + L" rms=" + std::to_wstring(rms(*dec))) : err);
    }

    // Mono downmix WAV
    std::wstring wavm = dir + L"\\_selftest_mono.wav";
    mfio::ExportOptions om = o; om.channels = 1;
    bool mok = mfio::encodeFile(wavm, *sine, om, &err);
    check(mok, L"WAV mono downmix encode", err);
    if (mok) {
        auto dec = mfio::decodeFile(wavm, rate, &err);
        check(dec && rms(*dec) > 0.1, L"WAV mono decode", dec ? L"" : err);
    }

    // Compressed formats (best-effort; may be unsupported on some systems)
    struct { mfio::ExportFormat f; const wchar_t* ext; const wchar_t* name; } fmts[] = {
        { mfio::ExportFormat::MP3, L"_selftest.mp3", L"MP3 encode" },
        { mfio::ExportFormat::AAC, L"_selftest.m4a", L"AAC encode" },
        { mfio::ExportFormat::WMA, L"_selftest.wma", L"WMA encode" },
    };
    for (auto& F : fmts) {
        std::wstring p = dir + L"\\" + F.ext;
        mfio::ExportOptions co; co.format = F.f; co.sampleRate = rate; co.channels = 2; co.bitrateKbps = 192;
        std::wstring e2;
        bool ok = mfio::encodeFile(p, *sine, co, &e2);
        // These are informational, not hard failures.
        out((ok ? L"[ OK ] " : L"[SKIP] ") + std::wstring(F.name) + (ok ? L"" : L"  (" + e2 + L")"));
        if (ok) {
            auto dec = mfio::decodeFile(p, rate, &e2);
            out(L"       decode " + std::wstring(F.name) + L": " +
                (dec ? (L"frames=" + std::to_wstring(dec->frames())) : (L"failed - " + e2)));
        }
    }

    // DSP: speech loudness + noise reduction
    {
        double loud = dsp::speechLoudness(*sine);
        check(loud > 0.05, L"speechLoudness on sine", L"loud=" + std::to_wstring(loud));

        // sine + white noise
        auto noisy = makeSine(rate, 1.0, 300.0);
        unsigned seed = 12345u;
        for (auto& s : noisy->samples) {
            seed = seed * 1103515245u + 12345u;
            float n = (float)((int)((seed >> 16) & 0x7fff)) / 32768.0f - 0.5f;
            s += n * 0.15f;
        }
        dsp::NROptions nro; nro.algorithm = dsp::NRAlgorithm::SpectralSubtraction; nro.strength = dsp::NRStrength::Medium;
        auto clean = dsp::denoise(*noisy, nro);
        bool ok = clean && clean->channels == noisy->channels &&
                  std::llabs(clean->frames() - noisy->frames()) < rate / 10;
        check(ok, L"denoise spectral-subtraction",
              clean ? (L"frames=" + std::to_wstring(clean->frames()) + L" rms=" + std::to_wstring(rms(*clean))) : L"null");

        dsp::NROptions nrw; nrw.algorithm = dsp::NRAlgorithm::Wiener; nrw.strength = dsp::NRStrength::Aggressive;
        auto clean2 = dsp::denoise(*noisy, nrw);
        check(clean2 && clean2->frames() > 0, L"denoise wiener", clean2 ? L"" : L"null");
    }

    // DSP: Audacity-style profile-based noise reduction
    {
        // 2 s stereo buffer: constant white noise + a 440 Hz tone only in the middle.
        const double ampNoise = 0.05, ampTone = 0.4;
        const int64_t nf = rate * 2;
        const int64_t toneA = (int64_t)(rate * 0.75), toneB = (int64_t)(rate * 1.25);
        auto buf = std::make_shared<AudioBuffer>();
        buf->sampleRate = rate; buf->channels = 2;
        buf->samples.resize((size_t)nf * 2);
        unsigned seed = 777u;
        for (int64_t i = 0; i < nf; ++i) {
            float t = 0.0f;
            if (i >= toneA && i < toneB)
                t = (float)(ampTone * std::sin(2.0 * 3.14159265358979 * 440.0 * i / rate));
            for (int c = 0; c < 2; ++c) {
                seed = seed * 1103515245u + 12345u;
                float n = ((float)((seed >> 16) & 0x7fff) / 32768.0f - 0.5f) * 2.0f;
                buf->samples[i * 2 + c] = t + n * (float)ampNoise;
            }
        }

        // RMS over a frame range of one buffer (both channels).
        auto rmsRange = [](const AudioBuffer& b, int64_t a, int64_t z) {
            double s = 0; int64_t n = 0;
            for (int64_t i = a; i < z; ++i)
                for (int c = 0; c < b.channels; ++c) { double v = b.samples[i * b.channels + c]; s += v * v; n++; }
            return n ? std::sqrt(s / n) : 0.0;
        };

        // Profile from the first 0.5 s (noise only).
        auto noiseSlice = std::make_shared<AudioBuffer>();
        noiseSlice->sampleRate = rate; noiseSlice->channels = 2;
        noiseSlice->samples.assign(buf->samples.begin(), buf->samples.begin() + (size_t)(rate / 2) * 2);
        dsp::NoiseProfile prof = dsp::computeNoiseProfile(*noiseSlice);
        check(prof.valid() && prof.sampleRate == rate, L"noise profile capture",
              L"windows=" + std::to_wstring(prof.windows) + L" bins=" + std::to_wstring(prof.means.size()));

        // Too-short selection (< one STFT window) -> invalid profile.
        auto shortSlice = std::make_shared<AudioBuffer>();
        shortSlice->sampleRate = rate; shortSlice->channels = 2;
        shortSlice->samples.assign(buf->samples.begin(), buf->samples.begin() + 1000 * 2);
        dsp::NoiseProfile shortProf = dsp::computeNoiseProfile(*shortSlice);
        check(!shortProf.valid(), L"noise profile too short rejected");

        // Reduce at 20 dB: noise floor drops ~20 dB, tone survives.
        dsp::NRProfileOptions po; po.reductionDb = 20.0f; po.sensitivity = 6.0f; po.freqSmoothingBands = 0;
        auto red = dsp::denoiseWithProfile(*buf, prof, po);
        bool okRed = red && red->frames() == buf->frames() && red->channels == 2;
        check(okRed, L"profile NR output shape",
              red ? (L"frames=" + std::to_wstring(red->frames())) : L"null");
        if (okRed) {
            // Noise-only region: measure away from edges/tone (0.1 s .. 0.6 s).
            double nBefore = rmsRange(*buf, rate / 10, (int64_t)(rate * 0.6));
            double nAfter  = rmsRange(*red, rate / 10, (int64_t)(rate * 0.6));
            double attenDb = 20.0 * std::log10(nAfter / nBefore);
            check(attenDb < -14.0, L"profile NR noise attenuation",
                  L"atten=" + std::to_wstring(attenDb) + L" dB (want <= -14, target -20)");

            // Tone region interior (skip 0.1 s at each edge for attack/release).
            double tBefore = rmsRange(*buf, toneA + rate / 10, toneB - rate / 10);
            double tAfter  = rmsRange(*red, toneA + rate / 10, toneB - rate / 10);
            check(tAfter > 0.7 * tBefore, L"profile NR preserves tone",
                  L"before=" + std::to_wstring(tBefore) + L" after=" + std::to_wstring(tAfter));
        }

        // Reduce - residue == original (defaults: 6 dB / 6.00 / 6 bands).
        dsp::NRProfileOptions pd;
        auto r1 = dsp::denoiseWithProfile(*buf, prof, pd);
        dsp::NRProfileOptions pr = pd; pr.residue = true;
        auto r2 = dsp::denoiseWithProfile(*buf, prof, pr);
        if (r1 && r2 && r1->samples.size() == buf->samples.size() && r2->samples.size() == buf->samples.size()) {
            double maxDiff = 0;
            for (size_t i = 0; i < buf->samples.size(); ++i) {
                double d = std::fabs((double)r1->samples[i] - (double)r2->samples[i] - (double)buf->samples[i]);
                if (d > maxDiff) maxDiff = d;
            }
            check(maxDiff < 1e-3, L"profile NR reduce-residue identity",
                  L"maxDiff=" + std::to_wstring(maxDiff));
        } else {
            check(false, L"profile NR reduce-residue identity", L"null or size mismatch");
        }

        // Sample-rate mismatch -> rejected.
        dsp::NoiseProfile wrongRate = prof; wrongRate.sampleRate = 44100;
        check(dsp::denoiseWithProfile(*buf, wrongRate, pd) == nullptr, L"profile NR rate mismatch rejected");

        // Dispatch through dsp::denoise with algorithm=Profile.
        dsp::NROptions nrp; nrp.algorithm = dsp::NRAlgorithm::Profile;
        nrp.profile = pd; nrp.noiseProfile = &prof;
        auto viaDenoise = dsp::denoise(*buf, nrp);
        check(viaDenoise && viaDenoise->frames() == buf->frames(), L"denoise dispatch profile algo",
              viaDenoise ? L"" : L"null");
        nrp.noiseProfile = nullptr;
        check(dsp::denoise(*buf, nrp) == nullptr, L"denoise profile without capture rejected");
    }

    // Export sample-rate conversion + bit depths
    {
        struct { int rate; int bits; const wchar_t* tag; } cases[] = {
            { 44100, 16, L"WAV 44100/16" },
            { 48000, 24, L"WAV 48000/24" },
            { 96000, 32, L"WAV 96000/32f" },
        };
        for (auto& C : cases) {
            std::wstring p = dir + L"\\_selftest_" + std::to_wstring(C.rate) + L"_" +
                             std::to_wstring(C.bits) + L".wav";
            mfio::ExportOptions eo; eo.format = mfio::ExportFormat::WAV;
            eo.sampleRate = C.rate; eo.bitsPerSample = C.bits; eo.channels = 2;
            std::wstring e2;
            bool wok2 = mfio::encodeFile(p, *sine, eo, &e2);
            if (wok2) {
                auto dec = mfio::decodeFile(p, rate, &e2);   // decode back to project rate
                // duration must be preserved (within 0.1s) despite the rate change
                bool ok = dec && std::llabs(dec->frames() - sine->frames()) < rate / 10 && rms(*dec) > 0.1;
                check(ok, std::wstring(L"export ") + C.tag,
                      dec ? (L"frames=" + std::to_wstring(dec->frames()) + L" rms=" + std::to_wstring(rms(*dec))) : e2);
            } else {
                check(false, std::wstring(L"export ") + C.tag, e2);
            }
        }
    }

    // Slicing: the one helper crop, new-clip-from-selection, export and split-out use
    int64_t f0 = rate / 4, f1 = rate / 2;
    auto slice = sliceBuffer(*sine, f0, f1);
    check(slice->frames() == (f1 - f0) && slice->samples[0] == sine->samples[(size_t)(f0 * 2)],
          L"Buffer slice length",
          L"got=" + std::to_wstring(slice->frames()) + L" want=" + std::to_wstring(f1 - f0));
    check(sliceBuffer(*sine, -100, 10)->frames() == 10 &&
          sliceBuffer(*sine, sine->frames() - 5, sine->frames() + 100)->frames() == 5 &&
          sliceBuffer(*sine, 50, 50)->frames() == 0 &&
          sliceBuffer(*sine, sine->frames() + 10, sine->frames() + 20)->frames() == 0,
          L"Buffer slice clamps to the buffer, and an empty or outside range is empty");

    // Document project round-trip (.acep v3) + library sort / reorder
    {
        Document d; d.init(rate);
        auto mk = [&](const wchar_t* nm, uint64_t ts) {
            int id = d.addClip(nm, makeSine(rate, 0.2, 300.0), L"", L"add");
            if (Clip* c = d.project().findClip(id)) c->timestamp = ts;
            return id;
        };
        int charlieId = mk(L"Charlie", 300); mk(L"alpha", 100); mk(L"Bravo", 200);

        // View state (selection + playhead) rides along with the project.
        d.view().selClipId = charlieId;
        d.view().selStart = 1000; d.view().selEnd = 5000;
        d.view().playheadFrame = 7777;

        std::wstring proj = dir + L"\\_selftest.acep";
        check(d.saveProject(proj), L"project save (.acep)");
        Document d2; d2.init(rate);
        bool lok = d2.loadProject(proj);
        auto& lib = d2.project().library;
        check(lok && lib.size() == 3, L"project load (.acep)", L"clips=" + std::to_wstring(lib.size()));
        if (lok && lib.size() == 3) {
            check(lib[0].name == L"Charlie" && lib[1].name == L"alpha" && lib[2].name == L"Bravo",
                  L"project load preserves order");
            check(lib[0].timestamp == 300 && lib[1].timestamp == 100 && lib[2].timestamp == 200,
                  L"project load preserves timestamps");
            const ViewState& v = d2.view();
            check(v.selClipId == charlieId && v.selStart == 1000 && v.selEnd == 5000 &&
                  v.playheadFrame == 7777, L"project load preserves selection + playhead",
                  L"clip=" + std::to_wstring(v.selClipId) + L" sel=" +
                  std::to_wstring(v.selStart) + L".." + std::to_wstring(v.selEnd) +
                  L" playhead=" + std::to_wstring(v.playheadFrame));
            d2.sortLibrary(true);   // case-insensitive name: alpha, Bravo, Charlie
            auto& L2 = d2.project().library;
            check(L2[0].name == L"alpha" && L2[1].name == L"Bravo" && L2[2].name == L"Charlie",
                  L"sortLibrary by name");
            d2.sortLibrary(false);  // time oldest-first: 100, 200, 300
            auto& L3 = d2.project().library;
            check(L3[0].timestamp == 100 && L3[1].timestamp == 200 && L3[2].timestamp == 300,
                  L"sortLibrary by time");
            int firstId = L3[0].id;
            d2.moveClipInLibrary(firstId, 3);   // move head to the end
            auto& L4 = d2.project().library;
            check(L4[2].id == firstId, L"moveClipInLibrary reorder");

            // A selection pointing at a clip that no longer exists is dropped.
            d2.view().selClipId = 4242; d2.view().selStart = 10; d2.view().selEnd = 20;
            d2.saveProject(proj);
            Document d3; d3.init(rate);
            check(d3.loadProject(proj) && d3.view().selClipId == -1 &&
                  d3.view().selEnd == 0, L"project load drops a stale selection");
        }
        DeleteFileW(proj.c_str());
    }

    // clampSelection: the rule that decides whether a waveform selection survives an
    // edit. It is only allowed to narrow a selection, never to discard one that still
    // works -- removing a clip's placement from a track used to wipe the selection on
    // the corresponding library clip even though its audio was untouched.
    {
        Document d; d.init(rate);
        int keep = d.addClip(L"keep", makeSine(rate, 1.0, 300.0), L"", L"add");
        int other = d.addClip(L"other", makeSine(rate, 1.0, 400.0), L"", L"add");
        const int64_t nf = d.project().findClip(keep)->frames();
        int trackId = d.project().tracks[0].id;
        d.placeClip(trackId, other, 0, L"place");

        // The reported bug: an edit elsewhere in the project leaves it alone.
        int id = keep; int64_t s = 1000, e = 5000;
        d.removePlaced(trackId, 0, L"remove placement");
        clampSelection(d.project(), id, s, e);
        check(id == keep && s == 1000 && e == 5000,
              L"selection survives removing an unrelated placement",
              L"clip=" + std::to_wstring(id) + L" " + std::to_wstring(s) +
              L".." + std::to_wstring(e));

        // Deleting a *different* clip likewise leaves it alone.
        id = keep; s = 1000; e = 5000;
        d.removeClip(other);
        clampSelection(d.project(), id, s, e);
        check(id == keep && s == 1000 && e == 5000,
              L"selection survives deleting another clip");

        // Deleting the clip it belongs to drops it.
        id = keep; s = 1000; e = 5000;
        Document d2; d2.init(rate);
        int gone = d2.addClip(L"gone", makeSine(rate, 1.0, 300.0), L"", L"add");
        id = gone;
        d2.removeClip(gone);
        clampSelection(d2.project(), id, s, e);
        check(id == -1 && s == 0 && e == 0, L"selection dropped when its clip is deleted");

        // A range running past the end of a shortened buffer is narrowed, not lost.
        id = keep; s = nf - 100; e = nf + 5000;
        clampSelection(d.project(), id, s, e);
        check(id == keep && s == nf - 100 && e == nf,
              L"selection past the buffer end is clamped, not dropped",
              L"clip=" + std::to_wstring(id) + L" " + std::to_wstring(s) +
              L".." + std::to_wstring(e) + L" (nf=" + std::to_wstring(nf) + L")");

        // ...but one that survives as an empty range is dropped.
        id = keep; s = nf + 10; e = nf + 20;
        clampSelection(d.project(), id, s, e);
        check(id == -1 && s == 0 && e == 0, L"selection entirely past the end is dropped");

        // "No selection" stays that way.
        id = -1; s = 0; e = 0;
        clampSelection(d.project(), id, s, e);
        check(id == -1 && s == 0 && e == 0, L"clampSelection leaves an empty selection alone");
    }

    // Library drop geometry (layout.h): a 5-card grid reflowed 3-per-row.
    //   row 0: [0][1][2]   x = 0,100,200   y = 0..80
    //   row 1: [3][4]      x = 0,100       y = 100..180
    // Row 0's tail (x >= 300) and row 1's head are the same *index* but different
    // *places*; the caret must follow the cursor, or dropping at the end of a row
    // looks impossible.
    {
        std::vector<RECT> g;
        for (int i = 0; i < 5; ++i) {
            int col = i % 3, row = i / 3;
            g.push_back(RECT{ col * 100, row * 100, col * 100 + 90, row * 100 + 80 });
        }
        auto idx = [&](int x, int y) { return layout::insertIndex(g, POINT{ x, y }); };
        auto anc = [&](int x, int y) {
            POINT p{ x, y }; return layout::caretAnchor(g, p, layout::insertIndex(g, p));
        };
        check(idx(10, 40) == 0, L"library drop: left of the first card inserts at 0");
        check(idx(160, 40) == 2, L"library drop: past a card's centre inserts after it");
        check(idx(350, 40) == 3, L"library drop: row 0's empty tail inserts at 3");
        check(idx(10, 140) == 3, L"library drop: row 1's head also inserts at 3");
        check(idx(350, 140) == 5, L"library drop: past the last card appends");
        check(idx(200, 400) == 5, L"library drop: below every row appends");

        // The regression: aiming at the end of row 0 used to draw the caret at the
        // head of row 1, so there appeared to be no way to drop there.
        layout::CaretAnchor tail = anc(350, 40);
        check(tail.card == 2 && tail.trailing,
              L"library caret: row 0's tail trails card 2",
              L"card=" + std::to_wstring(tail.card) +
              L" trailing=" + std::to_wstring((int)tail.trailing));
        layout::CaretAnchor head = anc(10, 140);
        check(head.card == 3 && !head.trailing,
              L"library caret: row 1's head leads card 3",
              L"card=" + std::to_wstring(head.card) +
              L" trailing=" + std::to_wstring((int)head.trailing));
        // Same index, two different carets -- that is the whole point.
        check(idx(350, 40) == idx(10, 140) && tail.card != head.card,
              L"library caret: one index, two places");

        layout::CaretAnchor end = anc(350, 140);
        check(end.card == 4 && end.trailing, L"library caret: append trails the last card");
        layout::CaretAnchor first = anc(10, 40);
        check(first.card == 0 && !first.trailing, L"library caret: index 0 leads card 0");

        std::vector<RECT> none;
        check(layout::caretAnchor(none, POINT{ 0, 0 }, 0).card < 0,
              L"library caret: an empty library has no caret");
    }

    // Unsaved-changes flag: edits and selection changes count, playhead doesn't.
    {
        Document d; d.init(rate);
        std::wstring proj = dir + L"\\_selftest_dirty.acep";
        int id = d.addClip(L"clip", makeSine(rate, 0.2, 300.0), L"", L"add");
        check(d.isModified(), L"dirty after an edit");
        check(d.saveProject(proj) && !d.isModified(), L"clean after save");
        d.view().selClipId = id; d.view().selStart = 100; d.view().selEnd = 900;
        check(d.isModified(), L"selection change marks the project modified");
        check(d.saveProject(proj) && !d.isModified(), L"clean after saving the selection");
        d.view().playheadFrame = 4321;
        check(!d.isModified(), L"playhead move does not mark the project modified");
        DeleteFileW(proj.c_str());
    }

    // What happens to the rest of the project when an effect rewrites a clip's
    // audio (timbre matching, voice cleaner, remove non-voice -- they all land in
    // replaceClipBuffers). A clip already placed on a track must follow along: the
    // placement addresses the clip by id and resolves the buffer when it is used,
    // so the timeline, the mix and the export all pick up the new audio without
    // being touched. And the samples themselves have to survive a save, because
    // the .acep stores audio rather than a recipe for recreating it.
    {
        Document d; d.init(rate);
        std::wstring proj = dir + L"\\_selftest_effect.acep";
        int id = d.addClip(L"take", makeSine(rate, 0.5, 300.0), L"", L"add");
        int tid = d.project().tracks.empty() ? d.addTrack() : d.project().tracks[0].id;
        d.placeClip(tid, id, 1000, L"place");
        d.saveProject(proj);
        check(!d.isModified(), L"effect round-trip: clean before the effect");

        // Stand in for an effect: halve the amplitude and shorten the clip, so both
        // the samples and the length have something to propagate.
        const Clip* c0 = d.project().findClip(id);
        double origPeak = 0.0;
        for (float v : c0->buffer->samples) origPeak = std::max(origPeak, (double)std::fabs(v));
        auto edited = std::make_shared<AudioBuffer>();
        edited->sampleRate = c0->buffer->sampleRate;
        edited->channels = c0->buffer->channels;
        edited->samples.assign(c0->buffer->samples.begin(),
                               c0->buffer->samples.begin() + c0->buffer->samples.size() / 2);
        for (float& v : edited->samples) v *= 0.5f;
        const int64_t newFrames = edited->frames();
        d.replaceClipBuffers({ { id, edited } }, L"effect");

        check(d.isModified(), L"effect round-trip: rewriting a clip marks the project dirty");
        check(d.canUndo() && d.undoDesc() == L"effect",
              L"effect round-trip: one undo step, named");
        const Track* t = d.project().findTrack(tid);
        check(t && t->clips.size() == 1 && t->clips[0].lengthFrames == newFrames,
              L"effect round-trip: the placement's length follows the new buffer",
              L"len=" + std::to_wstring(t && !t->clips.empty() ? t->clips[0].lengthFrames : -1));
        const Clip* c1 = d.project().findClip(id);
        check(c1 && c1->peaks, L"effect round-trip: the waveform cache is rebuilt");
        // The mix reads the clip through the placement, so it must be the new audio.
        AudioBufferPtr mix = d.renderMix();
        double mixPeak = 0.0;
        for (int64_t i = 1000; i < 1000 + newFrames; ++i)
            mixPeak = std::max(mixPeak, (double)std::fabs(mix->samples[(size_t)i * 2]));
        check(std::fabs(mixPeak - origPeak * 0.5) < origPeak * 0.02,
              L"effect round-trip: the timeline mix uses the new audio",
              L"peak=" + std::to_wstring(mixPeak) + L" was=" + std::to_wstring(origPeak));
        check(mix->frames() == 1000 + newFrames,
              L"effect round-trip: the arrangement shortens with the clip",
              L"frames=" + std::to_wstring(mix->frames()));

        check(d.saveProject(proj) && !d.isModified(), L"effect round-trip: clean after saving");
        Document d2; d2.init(rate);
        bool ok = d2.loadProject(proj);
        const Clip* c2 = ok ? d2.project().findClip(id) : nullptr;
        check(c2 && c2->buffer && c2->buffer->samples == edited->samples,
              L"effect round-trip: the edited audio survives save + load");
        const Track* t2 = ok ? d2.project().findTrack(tid) : nullptr;
        check(t2 && t2->clips.size() == 1 && t2->clips[0].lengthFrames == newFrames &&
              t2->clips[0].startFrame == 1000,
              L"effect round-trip: the placement survives save + load");

        // Undo puts the original audio back everywhere, placement included.
        d.undo();
        const Clip* c3 = d.project().findClip(id);
        const Track* t3 = d.project().findTrack(tid);
        check(c3 && c3->frames() == newFrames * 2 &&
              t3 && t3->clips[0].lengthFrames == newFrames * 2,
              L"effect round-trip: undo restores the clip and its placement");
        DeleteFileW(proj.c_str());
    }

    // New Project: init() on a Document that already has content has to leave it
    // indistinguishable from startup, or "new" hands you a project that is already
    // dirty, still has the old undo history behind it, or has quietly inherited
    // the sample rate of whatever was loaded before.
    {
        Document d; d.init(rate);
        int id = d.addClip(L"old", makeSine(rate, 0.5, 300.0), L"", L"add");
        int tid = d.project().tracks.empty() ? d.addTrack() : d.project().tracks[0].id;
        d.placeClip(tid, id, 1000, L"place");
        d.addTrack();
        d.view().playheadFrame = 12345;
        d.view().selClipId = id;
        check(d.isModified() && d.canUndo(), L"new project: the old project is dirty first");

        d.init(rate);
        check(d.project().library.empty(), L"new project: the library is emptied");
        check(d.project().tracks.size() == 1 && d.project().tracks[0].clips.empty(),
              L"new project: one empty track, as at startup",
              std::to_wstring(d.project().tracks.size()));
        check(d.project().sampleRate == rate, L"new project: runs at the rate it was given");
        check(!d.isModified(), L"new project: starts clean, so exiting won't prompt");
        // The old history must not be reachable: undoing into the previous project
        // would resurrect clips the user just discarded.
        check(!d.canUndo() && !d.canRedo(), L"new project: no undo history carried over");
        check(d.view().playheadFrame == 0 && d.view().selClipId == -1,
              L"new project: playhead and selection reset");
        // A rate other than the previous one must actually take effect -- the
        // engine follows project().sampleRate, so a stale value plays back wrong.
        d.init(44100);
        check(d.project().sampleRate == 44100 && !d.isModified(),
              L"new project: a different sample rate takes effect and stays clean");
    }

    // Gaps between clips on a track are pure arrangement -- no audio changes --
    // which makes them the easiest kind of edit to lose: if rippleClips forgot to
    // commit, the project would look edited but never ask to be saved, and the
    // spacing would be gone on the next load with no warning at any point. So
    // pin the whole chain: the gap opens, it counts as a change, it is written to
    // the file, it comes back, and undo takes it away again.
    {
        Document d; d.init(rate);
        std::wstring proj = dir + L"\\_selftest_gaps.acep";
        int a = d.addClip(L"a", makeSine(rate, 0.5, 300.0), L"", L"add a");
        int b = d.addClip(L"b", makeSine(rate, 0.5, 400.0), L"", L"add b");
        int c = d.addClip(L"c", makeSine(rate, 0.5, 500.0), L"", L"add c");
        int tid = d.project().tracks.empty() ? d.addTrack() : d.project().tracks[0].id;
        const int64_t len = rate / 2;   // makeSine(0.5 s)
        d.placeClip(tid, a, 0, L"place a");
        d.placeClip(tid, b, len, L"place b");
        d.placeClip(tid, c, len * 2, L"place c");
        d.saveProject(proj);
        check(!d.isModified(), L"gaps: clean after saving the packed arrangement");

        // Open a gap in front of the middle clip. Everything after it must move
        // by the same amount -- that is what makes it a ripple rather than a move.
        const int64_t gap = rate / 4;
        const int64_t applied = d.rippleClips(tid, 1, gap, L"space before");
        check(applied == gap, L"gaps: the requested space is applied in full",
              std::to_wstring(applied));
        check(d.isModified(), L"gaps: opening a gap marks the project modified");
        check(d.canUndo() && d.undoDesc() == L"space before",
              L"gaps: opening a gap is one named undo step");
        const Track* t1 = d.project().findTrack(tid);
        check(t1 && t1->clips.size() == 3 && t1->gapBefore(1) == gap && t1->gapBefore(2) == 0 &&
              t1->clips[2].startFrame == len * 2 + gap,
              L"gaps: the later clips ride along and their own spacing is untouched");

        // The bit that actually bites: does it reach the file?
        check(d.saveProject(proj), L"gaps: the project saves");
        check(!d.isModified(), L"gaps: clean again after saving the gap");
        Document d2; d2.init(rate);
        const bool loaded = d2.loadProject(proj);
        const Track* t2 = loaded ? d2.project().findTrack(tid) : nullptr;
        check(t2 && t2->clips.size() == 3 && t2->gapBefore(1) == gap &&
              t2->clips[1].startFrame == len + gap && t2->clips[2].startFrame == len * 2 + gap,
              L"gaps: spacing survives save + load");

        // A ripple left is clamped by the gap in front, so it can never reorder
        // or overlap; asking for more than exists closes the gap exactly.
        const int64_t back = d.rippleClips(tid, 1, -(gap * 10), L"close space");
        check(back == -gap, L"gaps: sliding left is clamped to the gap that exists",
              std::to_wstring(back));
        const Track* t3 = d.project().findTrack(tid);
        check(t3 && t3->gapBefore(1) == 0 && t3->clips[2].startFrame == len * 2,
              L"gaps: closing the space puts the arrangement back exactly");
        // A no-op ripple must not leave a do-nothing undo step behind.
        d.saveProject(proj);
        check(d.rippleClips(tid, 1, -100, L"nothing") == 0 && !d.isModified(),
              L"gaps: a ripple with nowhere to go commits nothing");
        DeleteFileW(proj.c_str());
    }

    // History list. This is the only way to find out whether an effect that changes
    // nothing visible -- timbre matching, noise reduction -- is currently applied, so
    // the flags have to be exactly right: a step listed as applied when it has been
    // undone is worse than no list at all. It also has to list the *whole* reachable
    // line, undone steps included, or "did I undo that?" still can't be answered.
    {
        Document d; d.init(rate);
        {
            const auto h = d.history();
            check(h.size() == 1 && h[0].current && h[0].applied && h[0].saved,
                  L"history: a new project is one step, current and saved");
        }
        int a = d.addClip(L"a", makeSine(rate, 0.2, 300.0), L"", L"Add 'a'");
        d.markSaved();
        d.addClip(L"b", makeSine(rate, 0.2, 400.0), L"", L"Add 'b'");
        d.setClipGain(a, 0.5f, L"Level of 'a'");
        {
            const auto h = d.history();
            check(h.size() == 4 && h[3].current && d.historyIndex() == 3,
                  L"history: every step is listed, newest last",
                  std::to_wstring(h.size()));
            check(h[1].desc == L"Add 'a'" && h[3].desc == L"Level of 'a'",
                  L"history: steps carry the description the edit was committed with");
            check(h[0].applied && h[1].applied && h[2].applied && h[3].applied,
                  L"history: nothing undone yet, so every step is in effect");
            check(h[1].saved && !h[3].saved,
                  L"history: the saved marker sits on the step the file holds");
        }

        // Undone steps stay listed -- greyed, not applied -- because they are still
        // reachable with Redo, and that is precisely the question being asked.
        d.undo(); d.undo();
        {
            const auto h = d.history();
            check(h.size() == 4 && d.historyIndex() == 1,
                  L"history: undoing keeps the undone steps listed",
                  std::to_wstring(h.size()) + L"/" + std::to_wstring(d.historyIndex()));
            check(h[1].current && h[1].applied && !h[2].applied && !h[3].applied,
                  L"history: the undone steps are marked not applied");
            check(!d.isModified(), L"history: undoing back to the saved step is clean again");
        }

        // Jumping is undo/redo by another route, so it has to restore the same state.
        check(d.gotoHistory(3) && d.historyIndex() == 3 &&
              d.project().library.size() == 2 && d.project().library[0].gain == 0.5f,
              L"history: jumping forward restores the state that step produced");
        check(d.gotoHistory(0) && d.project().library.empty() && d.historyIndex() == 0,
              L"history: jumping to the start empties the project again");
        check(!d.gotoHistory(0) && !d.gotoHistory(-1) && !d.gotoHistory(99),
              L"history: jumping nowhere, or off the ends, does nothing");
        // ...and the trail it leaves must lead back the way it came: redo from here
        // has to walk forward through the same steps, not down some older branch.
        d.redo(d.defaultRedoBranch());
        d.redo(d.defaultRedoBranch());
        d.redo(d.defaultRedoBranch());
        check(d.historyIndex() == 3 && d.project().library.size() == 2,
              L"history: redo after a jump follows the same line back");

        // A new edit made after undoing forks the tree. The list follows the branch
        // just taken, and the fork point says how many other versions exist so the
        // user isn't left thinking the old ones vanished.
        d.undo();
        d.removeClip(a);
        {
            const auto h = d.history();
            check(h.size() == 4 && h[3].desc != L"Level of 'a'" && h[3].current,
                  L"history: a new edit after undo replaces the listed tail");
            check(h[2].branches == 2,
                  L"history: the fork point reports the alternative it isn't showing",
                  std::to_wstring(h[2].branches));
        }
    }

    // Edit history in the project file (.acep v4). The History window is the only
    // way to tell whether an inaudible-on-screen effect like a timbre match is still
    // applied, and before this the answer was thrown away on every reopen -- exactly
    // when it stops being answerable from memory. What makes it more than a
    // serialisation chore is that every step holds a whole Project, and Projects
    // share their audio through shared_ptr: write that naively and a twenty-step
    // history multiplies the file by twenty. So the sharing has to survive the round
    // trip, which is what most of these checks are really about.
    {
        const std::wstring proj = dir + L"\\_selftest_hist.acep";
        auto fileSize = [](const std::wstring& p) -> int64_t {
            WIN32_FILE_ATTRIBUTE_DATA fad{};
            if (!GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &fad)) return -1;
            ULARGE_INTEGER u; u.LowPart = fad.nFileSizeLow; u.HighPart = fad.nFileSizeHigh;
            return (int64_t)u.QuadPart;
        };
        const int64_t clipBytes = (int64_t)(rate * 0.5) * 2 * (int64_t)sizeof(float);

        Document d; d.init(rate);
        int a = d.addClip(L"a", makeSine(rate, 0.5, 300.0), L"", L"Add 'a'");
        int b = d.addClip(L"b", makeSine(rate, 0.5, 400.0), L"", L"Add 'b'");
        int tid = d.project().tracks[0].id;
        d.placeClip(tid, a, 0, L"Place 'a'");
        d.placeClip(tid, b, rate / 2, L"Place 'b'");
        d.setClipGain(a, 0.5f, L"Level of 'a'");
        check(d.saveProject(proj), L"history file: a project with history saves");

        // Six steps, none of which changed any audio, so the history costs nothing
        // beyond the two clips the project already contains. If the snapshots were
        // written per-step this would be six times the size.
        check(d.lastSaveHistoryBytes() == 0 && d.lastSaveHistoryDropped() == 0,
              L"history file: steps that reuse existing audio add nothing to the file",
              std::to_wstring(d.lastSaveHistoryBytes()));
        const int64_t packed = fileSize(proj);
        check(packed > clipBytes * 2 && packed < clipBytes * 2 + 65536,
              L"history file: the file is the audio once, not once per step",
              std::to_wstring(packed) + L" vs " + std::to_wstring(clipBytes * 2));

        {
            Document d2; d2.init(rate);
            check(d2.loadProject(proj), L"history file: it loads back");
            const auto h = d2.history();
            check(h.size() == 6, L"history file: every step comes back",
                  std::to_wstring(h.size()));
            check(h[1].desc == L"Add 'a'" && h[5].desc == L"Level of 'a'",
                  L"history file: the step names survive -- which is the whole point");
            check(h[5].current && h[5].saved && h[5].applied,
                  L"history file: you come back standing where you left, on the saved step");
            check(!d2.isModified(), L"history file: a freshly loaded project is clean");
            // The real test of the buffer pool: undo has to produce the *old* audio,
            // which only exists because the snapshot's clip found it in the pool.
            check(d2.project().findClip(a) && d2.project().findClip(a)->gain == 0.5f,
                  L"history file: the loaded state is the state that was saved");
            check(d2.canUndo(), L"history file: undo works on a loaded project");
            d2.undo();
            check(d2.project().findClip(a) && d2.project().findClip(a)->gain == 1.0f,
                  L"history file: undoing after a reload really restores the old state");
            check(d2.isModified(), L"history file: undoing past the saved step dirties it");
            d2.redo(d2.defaultRedoBranch());
            check(!d2.isModified() && d2.historyIndex() == 5,
                  L"history file: redoing back to the saved step cleans it again");
            // Walk all the way out and back: every snapshot in the chain has to be
            // real, not just the one that happened to be current.
            int steps = 0;
            while (d2.canUndo()) { d2.undo(); ++steps; }
            check(steps == 5 && d2.project().library.empty(),
                  L"history file: the chain undoes all the way back to the empty project",
                  std::to_wstring(steps));
        }

        // A destructive edit makes a genuinely new buffer, so the old one now exists
        // only in the history and has to be paid for -- once, not once per step.
        d.replaceClipBuffer(a, makeSine(rate, 0.5, 900.0), L"Rewrite 'a'");
        d.setClipGain(b, 0.25f, L"Level of 'b'");
        check(d.saveProject(proj), L"history file: saves after a destructive edit");
        check(d.lastSaveHistoryBytes() == clipBytes,
              L"history file: a superseded buffer costs exactly one copy",
              std::to_wstring(d.lastSaveHistoryBytes()) + L" vs " + std::to_wstring(clipBytes));
        {
            Document d2; d2.init(rate);
            check(d2.loadProject(proj), L"history file: loads with superseded audio in it");
            const Clip* now = d2.project().findClip(a);
            check(now && now->buffer && std::fabs(now->buffer->samples[100] -
                  makeSine(rate, 0.5, 900.0)->samples[100]) < 1e-6f,
                  L"history file: the current audio is the rewritten one");
            d2.undo();                                  // Level of 'b'
            d2.undo();                                  // Rewrite 'a'
            const Clip* was = d2.project().findClip(a);
            check(was && was->buffer && std::fabs(was->buffer->samples[100] -
                  makeSine(rate, 0.5, 300.0)->samples[100]) < 1e-6f,
                  L"history file: undoing a destructive edit gets the original audio back");
        }

        // Saving without the history writes what older builds wrote, and this build
        // still reads it -- the compatibility promise runs both ways.
        check(d.saveProject(proj, false), L"history file: saves with history turned off");
        check(fileSize(proj) < packed + clipBytes,
              L"history file: turning history off drops the superseded audio");
        {
            Document d2; d2.init(rate);
            check(d2.loadProject(proj), L"history file: a history-less project still loads");
            check(d2.history().size() == 1 && !d2.canUndo(),
                  L"history file: no history in the file means one step, as before");
            check(d2.project().library.size() == 2,
                  L"history file: the project itself is unaffected by dropping history");
        }

        // The budget. Squeeze it until the superseded audio cannot fit and the oldest
        // steps have to go name-only -- they must still be *listed*, because "was the
        // timbre match ever applied?" is answerable from a name alone.
        const int64_t saveBudget = Document::historyBudgetBytes();
        Document::setHistoryBudgetBytes(1);             // nothing extra fits at all
        check(d.saveProject(proj), L"history file: saves with the budget exhausted");
        check(d.lastSaveHistoryDropped() > 0,
              L"history file: an unaffordable step is dropped rather than written");
        {
            Document d2; d2.init(rate);
            check(d2.loadProject(proj), L"history file: a budget-trimmed project loads");
            const auto h = d2.history();
            check(h.size() == 8, L"history file: trimmed steps are still listed by name",
                  std::to_wstring(h.size()));
            int restorable = 0;
            for (const auto& e : h) if (e.restorable) ++restorable;
            check(restorable < (int)h.size() && restorable > 0,
                  L"history file: some steps kept their state and some did not",
                  std::to_wstring(restorable));
            check(h[7].current && h[7].restorable,
                  L"history file: where you are is never the step that gets dropped");
            // The root survives any budget because its library is empty and so costs
            // nothing -- the trimming is driven by audio, not by step count.
            check(h[0].restorable, L"history file: a step that needs no audio always fits");
            int firstGone = -1, lastKept = -1;
            for (int i = 0; i < (int)h.size(); ++i) {
                if (!h[(size_t)i].restorable && firstGone < 0) firstGone = i;
                if (h[(size_t)i].restorable && i != 7) lastKept = i;
            }
            check(firstGone > 0 && !d2.gotoHistory(firstGone),
                  L"history file: jumping to a step with no stored state is refused",
                  std::to_wstring(firstGone));
            check(lastKept >= 0 && d2.gotoHistory(lastKept) && d2.historyIndex() == lastKept,
                  L"history file: jumping to one that kept its state still works",
                  std::to_wstring(lastKept));
            d2.gotoHistory(7);
            // Undo must stop at the gap rather than walk into a step with no state.
            int walked = 0;
            while (d2.canUndo()) { d2.undo(); ++walked; }
            check(walked < 7, L"history file: undo stops where the stored states stop",
                  std::to_wstring(walked));
        }
        Document::setHistoryBudgetBytes(saveBudget);
        check(Document::historyBudgetBytes() == saveBudget,
              L"history file: the budget is restored for the rest of the run");

        // Branches. History is a tree, not a list: editing after an undo forks it,
        // and the abandoned branch is still reachable through the redo picker. The
        // file stores parent links and the remembered branch per node, so this is
        // where a flattening bug would show up -- a tree that comes back as a chain
        // would silently lose whichever alternative wasn't being followed.
        {
            Document f; f.init(rate);
            int x = f.addClip(L"x", makeSine(rate, 0.1, 300.0), L"", L"Add 'x'");
            f.addClip(L"y", makeSine(rate, 0.1, 400.0), L"", L"Add 'y'");
            f.undo();                                   // back to just 'x'
            f.setClipGain(x, 0.25f, L"Level of 'x'");   // forks: 'y' vs this
            check(f.redoBranchCount() == 0 && f.history()[1].branches == 2,
                  L"history file: the fork exists before saving");
            check(f.saveProject(proj), L"history file: a forked history saves");

            Document g; g.init(rate);
            check(g.loadProject(proj), L"history file: a forked history loads");
            const auto h = g.history();
            check(h.size() == 3 && h[2].desc == L"Level of 'x'" && h[2].current,
                  L"history file: the branch that was taken is the one listed");
            check(h[1].branches == 2,
                  L"history file: the fork point still knows about the other version",
                  std::to_wstring(h[1].branches));
            g.undo();
            check(g.redoBranchCount() == 2 && g.defaultRedoBranch() == 1,
                  L"history file: both branches come back, and the one last taken is default",
                  std::to_wstring(g.defaultRedoBranch()));
            check(g.redoChildDesc(0) == L"Add 'y'" && g.redoChildDesc(1) == L"Level of 'x'",
                  L"history file: the branches keep their order and their names");
            g.redo(0);                                  // deliberately the abandoned one
            check(g.project().library.size() == 2 &&
                  g.project().findClip(x) && g.project().findClip(x)->gain == 1.0f,
                  L"history file: the abandoned branch is still a real state to go to");
        }
        DeleteFileW(proj.c_str());

        // A history now outlives the session that made it, so its depth is bounded
        // by how long the project has been worked on rather than by one sitting.
        // Building and then destroying a deep one is the check: the teardown used to
        // recurse once per node, so this would have died in the destructor.
        {
            Document deep; deep.init(rate);
            int id = deep.addClip(L"d", makeSine(rate, 0.01, 300.0), L"", L"add");
            for (int i = 0; i < 20000; ++i)
                deep.setClipGain(id, 0.5f + (float)(i % 3) * 0.1f, L"level");
            check((int)deep.history().size() == 20002,
                  L"history: a twenty-thousand step history builds and walks",
                  std::to_wstring(deep.history().size()));
            int back = 0;
            while (deep.canUndo() && back < 30000) { deep.undo(); ++back; }
            check(back == 20001 && deep.project().library.empty(),
                  L"history: and undoes all the way back to the empty root",
                  std::to_wstring(back));
        }   // <- the destructor is the thing under test
        check(true, L"history: a deep history tears down without overflowing the stack");
    }

    // Sub-range preview source: the UI arms a BufferSource over [begin,end) and
    // maps clip frames to source frames with (frame - begin), so position() must
    // stay relative to begin and rendering must stop at end.
    {
        const int64_t begin = 1000, end = 5000, from = 1250;
        BufferSource src(sine, begin, end, 1.0f);
        check(src.total() == end - begin && src.position() == 0,
              L"preview source spans the selection",
              L"total=" + std::to_wstring(src.total()));
        src.seek(from - begin);                       // start playback at clip frame `from`
        check(src.position() == from - begin, L"preview source seek is begin-relative",
              L"pos=" + std::to_wstring(src.position()));
        float got[16] = { 0 };
        int n = src.render(got, 8);
        bool sameAudio = (n == 8);
        for (int i = 0; i < 8 && sameAudio; ++i)
            sameAudio = std::fabs(got[i * 2] - sine->samples[(size_t)(from + i) * 2]) < 1e-6f;
        check(sameAudio, L"preview source renders from the seek point");
        src.seek(end - begin - 4);                    // 4 frames left before the end
        float tail[64] = { 0 };
        check(src.render(tail, 32) == 4, L"preview source stops at the selection end");
        check(src.render(tail, 32) == 0, L"preview source drains once past the end");
    }

    // Playing an arrangement with a gap in it. Dragging a clip to the right is only
    // meaningful if the silence it opens is actually heard, and the engine plays a
    // *snapshot* of the arrangement rather than the arrangement itself -- so this
    // pins both halves: a snapshot taken after the drag has the silence in it, and a
    // snapshot taken before the drag does not (which is exactly why the UI has to
    // notice its snapshot has gone stale instead of resuming it).
    {
        Document d; d.init(rate);
        int a = d.addClip(L"a", makeSine(rate, 0.5, 300.0), L"", L"add a");
        int b = d.addClip(L"b", makeSine(rate, 0.5, 400.0), L"", L"add b");
        int tid = d.project().tracks.empty() ? d.addTrack() : d.project().tracks[0].id;
        const int64_t len = rate / 2;
        d.placeClip(tid, a, 0, L"place a");
        d.placeClip(tid, b, len, L"place b");

        // Built the way the UI's buildTimelineSegments() builds them -- the same walk
        // and volume (Project::forEachInMix, mixGainOf) and what each clip sounds
        // like -- so the thing under test is the arrangement the user would hear.
        auto snapshot = [&](const Document& doc) {
            std::vector<TimelineSegment> segs;
            const Project& p = doc.project();
            p.forEachInMix([&](const Track& t, const PlacedClip& pc, const Clip& c) {
                TimelineSegment s; s.buf = c.heard(); s.timelineStart = pc.startFrame;
                s.length = pc.lengthFrames; s.gain = p.mixGainOf(t, c);
                segs.push_back(s);
            });
            return std::make_shared<TimelineSource>(std::move(segs), p.timelineLengthFrames());
        };
        auto peak = [](IPlaybackSource& s, int64_t from, int frames) {
            std::vector<float> buf((size_t)frames * 2, 0.0f);
            s.seek(from);
            const int got = s.render(buf.data(), frames);
            float m = 0.0f;
            for (int i = 0; i < got * 2; ++i) m = std::max(m, std::fabs(buf[(size_t)i]));
            return m;
        };

        auto packed = snapshot(d);              // the pre-drag snapshot, kept on purpose
        const int64_t gap = rate / 4;           // shift 'b' a quarter second to the right
        check(d.rippleClips(tid, 1, gap, L"drag b right") == gap,
              L"gap playback: the drag opens the space it was asked for");
        auto spaced = snapshot(d);

        check(spaced->total() == len * 2 + gap,
              L"gap playback: the arrangement is as long as the gap made it",
              std::to_wstring(spaced->total()));
        // Straddle the gap the way the user did: start a little before it and play
        // through. Silence has to be silence, and the second clip has to survive.
        check(peak(*spaced, len - 1000, 512) > 0.1f,
              L"gap playback: the clip before the gap still sounds");
        check(peak(*spaced, len + 100, (int)gap - 200) == 0.0f,
              L"gap playback: the gap is heard as silence");
        check(peak(*spaced, len + gap + 100, 512) > 0.1f,
              L"gap playback: the clip after the gap comes back in");

        // The stale snapshot: same project, same frames, no silence. Resuming one of
        // these is what made a drag sound as though it had never happened.
        check(packed->total() == len * 2 && peak(*packed, len + 100, (int)gap - 200) > 0.1f,
              L"gap playback: a snapshot taken before the drag has no gap in it");
    }

    // Voice isolation ("remove non-voice"): a harmonic speech-like stretch plus a
    // low-frequency bump and a broadband shuffle burst, separated by room tone.
    {
        const double dur = 5.2;
        auto sig = std::make_shared<AudioBuffer>();
        sig->sampleRate = rate; sig->channels = 2;
        const int64_t nf = (int64_t)(rate * dur);
        sig->samples.assign((size_t)nf * 2, 0.0f);
        uint32_t rng = 12345u;
        auto urand = [&]() {                      // deterministic white noise in [-1,1)
            rng = rng * 1664525u + 1013904223u;
            return (double)(int32_t)rng / 2147483648.0;
        };
        const double vA = 0.80, vB = 2.00;        // voice
        const double bA = 3.00, bB = 3.30;        // bump (60 Hz thump)
        const double sA = 4.00, sB = 4.50;        // shuffle (broadband burst)
        for (int64_t i = 0; i < nf; ++i) {
            const double t = (double)i / rate;
            double v = 0.004 * urand();           // room tone everywhere
            if (t >= vA && t < vB) {              // harmonic voice: F0 140 Hz + 12 harmonics
                double s = 0;
                for (int k = 1; k <= 12; ++k)
                    s += std::sin(2.0 * 3.14159265358979 * 140.0 * k * (t - vA)) / k;
                v += 0.18 * s;
            }
            if (t >= bA && t < bB)                // decaying low thump
                v += 0.6 * std::exp(-(t - bA) * 12.0) * std::sin(2.0 * 3.14159265358979 * 60.0 * (t - bA));
            if (t >= sA && t < sB)                // shuffling / rustle
                v += 0.15 * urand();
            sig->samples[i * 2] = (float)v;
            sig->samples[i * 2 + 1] = (float)v;
        }
        auto regionRms = [](const AudioBuffer& b, double t0, double t1) {
            int64_t a = (int64_t)(t0 * b.sampleRate) * b.channels;
            int64_t z = std::min<int64_t>((int64_t)(t1 * b.sampleRate) * b.channels, (int64_t)b.samples.size());
            double s = 0; int64_t n = 0;
            for (int64_t i = a; i < z; ++i) { s += (double)b.samples[i] * b.samples[i]; ++n; }
            return n ? std::sqrt(s / n) : 0.0;
        };
        auto dbDrop = [](double before, double after) {
            return 20.0 * std::log10(std::max(after, 1e-12) / std::max(before, 1e-12));
        };

        dsp::VoiceIsolateOptions vio;             // defaults: balanced, 60 dB, 200 ms hold
        dsp::VoiceIsolateStats vst;
        LARGE_INTEGER qf, q0, q1; QueryPerformanceFrequency(&qf); QueryPerformanceCounter(&q0);
        auto clean = dsp::isolateVoice(*sig, vio, &vst);
        QueryPerformanceCounter(&q1);
        const double secs = (double)(q1.QuadPart - q0.QuadPart) / qf.QuadPart;
        out(L"Voice isolation: " + std::to_wstring(secs) + L" s for " + std::to_wstring(dur) +
            L" s of audio (" + std::to_wstring(dur / std::max(secs, 1e-9)) + L"x realtime)");
        check(clean && clean->frames() == nf, L"voice isolation preserves length",
              L"frames=" + std::to_wstring(clean ? clean->frames() : 0));
        if (clean) {
            double vKept = regionRms(*clean, 1.0, 1.9) / std::max(1e-12, regionRms(*sig, 1.0, 1.9));
            check(vKept > 0.95, L"voice isolation keeps speech",
                  L"kept=" + std::to_wstring(vKept * 100.0) + L"%");
            double bump = dbDrop(regionRms(*sig, bA + 0.02, bB), regionRms(*clean, bA + 0.02, bB));
            check(bump < -20.0, L"voice isolation removes bumps",
                  std::to_wstring(bump) + L" dB");
            double shuf = dbDrop(regionRms(*sig, sA + 0.05, sB - 0.05), regionRms(*clean, sA + 0.05, sB - 0.05));
            check(shuf < -20.0, L"voice isolation removes shuffling",
                  std::to_wstring(shuf) + L" dB");
            double tone = dbDrop(regionRms(*sig, 0.0, 0.6), regionRms(*clean, 0.0, 0.6));
            check(tone < -20.0, L"voice isolation removes room tone",
                  std::to_wstring(tone) + L" dB");
            check(vst.segments == 1 && vst.voiceSeconds > 0.9 && vst.voiceSeconds < 2.5,
                  L"voice isolation segment stats",
                  L"segments=" + std::to_wstring(vst.segments) +
                  L" voice=" + std::to_wstring(vst.voiceSeconds) + L"s");

            // reduce + residue == original (nothing invented, nothing lost)
            dsp::VoiceIsolateOptions rio = vio; rio.residue = true;
            auto res = dsp::isolateVoice(*sig, rio, nullptr);
            double maxDiff = 0.0;
            if (res && res->samples.size() == sig->samples.size())
                for (size_t i = 0; i < sig->samples.size(); ++i)
                    maxDiff = std::max(maxDiff,
                        std::fabs((double)clean->samples[i] + res->samples[i] - sig->samples[i]));
            check(res && maxDiff < 1e-5, L"voice isolation reduce+residue == original",
                  L"maxDiff=" + std::to_wstring(maxDiff));

            // "Only the selection": the effect still runs over the whole clip, then
            // blendProcessedRange keeps just part of that result. Chosen range
            // covers the bump (3.00-3.30) but not the shuffle (4.00-4.50).
            const int64_t r0 = (int64_t)(2.90 * rate), r1 = (int64_t)(3.50 * rate);
            auto partial = dsp::blendProcessedRange(*sig, *clean, r0, r1);
            check(partial && partial->frames() == nf && partial->channels == sig->channels,
                  L"range blend preserves length and channels");
            if (partial) {
                double outside = 0.0;
                for (int64_t i = 0; i < nf; ++i) {
                    if (i >= r0 && i < r1) continue;
                    for (int c = 0; c < 2; ++c)
                        outside = std::max(outside, std::fabs((double)partial->samples[i * 2 + c] -
                                                              sig->samples[i * 2 + c]));
                }
                check(outside == 0.0, L"range blend leaves audio outside the range untouched",
                      L"maxDiff=" + std::to_wstring(outside));

                // Past the crossfade edges the range holds the processed result exactly.
                double inside = 0.0;
                const int64_t guard = (int64_t)(0.02 * rate);
                for (int64_t i = r0 + guard; i < r1 - guard; ++i)
                    for (int c = 0; c < 2; ++c)
                        inside = std::max(inside, std::fabs((double)partial->samples[i * 2 + c] -
                                                             clean->samples[i * 2 + c]));
                check(inside < 1e-6, L"range blend keeps the processed result inside the range",
                      L"maxDiff=" + std::to_wstring(inside));

                double pb = dbDrop(regionRms(*sig, bA + 0.02, bB), regionRms(*partial, bA + 0.02, bB));
                check(pb < -20.0, L"range blend removes non-voice inside the range",
                      std::to_wstring(pb) + L" dB");
                double ps = dbDrop(regionRms(*sig, sA + 0.05, sB - 0.05),
                                   regionRms(*partial, sA + 0.05, sB - 0.05));
                check(std::fabs(ps) < 0.01, L"range blend keeps non-voice outside the range",
                      std::to_wstring(ps) + L" dB");
            }
            check(dsp::blendProcessedRange(*sig, *clean, r1, r0) == nullptr,
                  L"range blend rejects an empty range");
            AudioBuffer shortBuf; shortBuf.sampleRate = rate; shortBuf.channels = 2;
            shortBuf.samples.assign(1024, 0.0f);
            check(dsp::blendProcessedRange(*sig, shortBuf, r0, r1) == nullptr,
                  L"range blend rejects a mismatched buffer");

            // Statistics follow that range instead of covering the whole clip:
            // 0.0-0.6 s is room tone only, so nothing there is voice.
            dsp::VoiceIsolateStats rst;
            dsp::isolateVoice(*sig, vio, &rst, 0, (int64_t)(0.6 * rate));
            check(rst.segments == 0 && rst.voiceSeconds == 0.0 &&
                  std::fabs(rst.removedSeconds - 0.6) < 0.01,
                  L"voice isolation stats follow the range",
                  L"segments=" + std::to_wstring(rst.segments) +
                  L" removed=" + std::to_wstring(rst.removedSeconds) + L"s");
        }
    }

    // Clip names are free text but get offered as the default export file name.
    {
        auto sfn = [](const wchar_t* s) { return mfio::safeFileName(s); };
        check(sfn(L"take 2") == L"take 2", L"safeFileName leaves a clean name alone",
              sfn(L"take 2"));
        check(sfn(L"re: take 2/3 <best?>") == L"re_ take 2_3 _best__",
              L"safeFileName replaces path-illegal characters", sfn(L"re: take 2/3 <best?>"));
        // Windows drops these silently, so the file would not match the dialog.
        check(sfn(L"take 2. ") == L"take 2", L"safeFileName drops trailing dots and spaces",
              L"[" + sfn(L"take 2. ") + L"]");
        check(sfn(L"  take 2") == L"take 2", L"safeFileName drops leading spaces",
              L"[" + sfn(L"  take 2") + L"]");
        // Illegal characters still leave a usable name; only a name that sanitises
        // away to nothing falls back.
        check(sfn(L"???") == L"___", L"safeFileName keeps a fully-substituted name",
              sfn(L"???"));
        check(sfn(L"") == L"clip" && sfn(L"...") == L"clip" && sfn(L"   ") == L"clip",
              L"safeFileName never returns an empty name", sfn(L"..."));
    }

    // "Split selection out to a file" writes without a Save As dialog, so there is
    // no overwrite prompt standing between it and an earlier export: the name has to
    // get out of the way by itself.
    {
        const std::wstring ext = L".wav";
        const std::wstring first = mfio::uniqueFilePath(dir, L"split test", ext);
        check(first == dir + L"\\split test.wav",
              L"uniqueFilePath uses the plain name when nothing is there", first);

        auto touch = [](const std::wstring& p) {
            FILE* f = _wfopen(p.c_str(), L"wb"); if (f) fclose(f);
        };
        touch(first);
        const std::wstring second = mfio::uniqueFilePath(dir, L"split test", ext);
        check(second == dir + L"\\split test (2).wav",
              L"uniqueFilePath steps past a file that already exists", second);
        touch(second);
        check(mfio::uniqueFilePath(dir, L"split test", ext) == dir + L"\\split test (3).wav",
              L"uniqueFilePath keeps counting",
              mfio::uniqueFilePath(dir, L"split test", ext));
        // Same directory, spelled with a trailing separator: one backslash, not two.
        check(mfio::uniqueFilePath(dir + L"\\", L"split test", ext) ==
              dir + L"\\split test (3).wav",
              L"uniqueFilePath tolerates a trailing separator");
        DeleteFileW(first.c_str()); DeleteFileW(second.c_str());

        // The base name is a clip name -- free text -- so it goes through the same
        // sanitising the save dialog's suggestion does.
        check(mfio::uniqueFilePath(dir, L"re: take 2/3", ext) == dir + L"\\re_ take 2_3.wav",
              L"uniqueFilePath sanitises the clip name",
              mfio::uniqueFilePath(dir, L"re: take 2/3", ext));
    }

    // The project half of the same command: the slice replaces the clip it came out
    // of, in one undo step. Two steps (add, then delete) would leave a state in the
    // middle -- new clip present, old clip still there -- that nobody asked for.
    {
        Document d; d.init(rate);
        const int a = d.addClip(L"a", makeSine(rate, 1.0, 200.0), L"", L"add a");
        const int b = d.addClip(L"b", makeSine(rate, 1.0, 300.0), L"", L"add b");
        const int c = d.addClip(L"c", makeSine(rate, 1.0, 400.0), L"", L"add c");
        d.setClipGain(b, 0.5f, L"quieter");
        const int tid = d.project().tracks[0].id;
        d.placeClip(tid, b, 0, L"place b");
        d.placeClip(tid, c, rate * 2, L"place c");

        auto slice = makeSine(rate, 0.25, 300.0);
        const std::wstring wrote = L"D:\\somewhere\\b (selection).wav";
        const int nb = d.replaceClipWithNew(b, L"b (selection)", slice, wrote,
                                            L"Split selection out of 'b'");
        const auto& lib = d.project().library;
        check(nb > 0 && lib.size() == 3 && lib[1].id == nb && lib[1].name == L"b (selection)",
              L"split: the new clip takes the old one's slot in the library",
              L"size=" + std::to_wstring(lib.size()));
        check(lib[0].id == a && lib[2].id == c, L"split: the other clips stay put");
        check(lib[1].frames() == slice->frames(), L"split: the new clip holds the slice");
        check(lib[1].gain == 0.5f, L"split: the new clip inherits the old clip's volume");
        check(lib[1].sourcePath == wrote,
              L"split: the new clip is backed by the file just written");
        const auto& placed = d.project().tracks[0].clips;
        check(placed.size() == 1 && placed[0].clipId == c,
              L"split: placements of the replaced clip go with it",
              L"placements=" + std::to_wstring(placed.size()));

        // A clip that isn't there is not an edit -- if this committed anything, the
        // undo below would land on the wrong state.
        check(d.replaceClipWithNew(9999, L"x", slice, L"", L"nope") == -1,
              L"split: replacing a clip that isn't in the library does nothing");

        d.undo();
        check(d.project().library.size() == 3 && d.project().library[1].id == b &&
              d.project().tracks[0].clips.size() == 2,
              L"split: one undo brings back the clip and its placement");
    }

    // A bump next to speech must be removed just like one in the middle of a
    // silence. The gate's pre-roll / hold / gap-merge used to protect it, so a
    // take whose bumps cluster around the speech -- the normal case, and exactly
    // what a user selects when they want one gone -- came back barely changed
    // (measured -0.9 dB) while an identical isolated bump went to -60 dB.
    {
        const int rate = 48000;
        const double dur = 7.0;
        const int64_t nf = (int64_t)(dur * rate);
        auto sig = std::make_shared<AudioBuffer>();
        sig->sampleRate = rate; sig->channels = 2; sig->samples.assign(nf * 2, 0.0f);
        uint32_t rng = 99u;
        auto urand = [&]() { rng = rng * 1664525u + 1013904223u;
                             return (double)(int32_t)rng / 2147483648.0; };
        auto voice = [&](double t, double a, double b) {
            if (t < a || t >= b) return 0.0;
            double s = 0;
            for (int k = 1; k <= 12; ++k) s += std::sin(2.0 * 3.14159265358979 * 140.0 * k * (t - a)) / k;
            return 0.18 * s;
        };
        auto thump = [&](double t, double a, double b) {
            if (t < a || t >= b) return 0.0;
            return 0.6 * std::exp(-(t - a) * 12.0) * std::sin(2.0 * 3.14159265358979 * 60.0 * (t - a));
        };
        for (int64_t i = 0; i < nf; ++i) {
            const double t = (double)i / rate;
            double v = 0.004 * urand();
            v += voice(t, 0.50, 2.00);      // speech
            v += thump(t, 2.15, 2.45);      // bump 150 ms after speech ends
            v += voice(t, 3.00, 4.50);      // speech
            v += thump(t, 6.00, 6.30);      // bump far from any speech
            sig->samples[i * 2] = (float)v; sig->samples[i * 2 + 1] = (float)v;
        }
        auto regionRms = [](const AudioBuffer& b, double t0, double t1) {
            int64_t a = (int64_t)(t0 * b.sampleRate) * b.channels;
            int64_t z = std::min<int64_t>((int64_t)(t1 * b.sampleRate) * b.channels, (int64_t)b.samples.size());
            double s = 0; int64_t n = 0;
            for (int64_t i = a; i < z; ++i) { s += (double)b.samples[i] * b.samples[i]; ++n; }
            return n ? std::sqrt(s / n) : 0.0;
        };
        dsp::VoiceIsolateOptions vio;
        auto clean = dsp::isolateVoice(*sig, vio, nullptr);
        auto db = [&](double t0, double t1) {
            return 20.0 * std::log10(std::max(regionRms(*clean, t0, t1), 1e-12) /
                                     std::max(regionRms(*sig, t0, t1), 1e-12));
        };
        check(clean != nullptr, L"near-speech bump: isolation ran");
        if (clean) {
            // 150 ms after the speech ends, i.e. inside the 200 ms hold window.
            const double adjacent = db(2.17, 2.45);
            check(adjacent < -15.0, L"bump 150 ms after speech is removed",
                  std::to_wstring(adjacent) + L" dB");
            // The same bump far from any speech, as the upper bound to compare to.
            // The near one can't quite reach this: its energy is concentrated in
            // the first few ms and the gate needs fadeMs to close.
            const double isolated = db(6.02, 6.30);
            check(isolated < -20.0, L"bump far from speech is removed",
                  std::to_wstring(isolated) + L" dB");
            // The override must not eat the speech it sits next to.
            const double sp = db(0.60, 1.90);
            check(sp > -0.5, L"speech next to a bump is kept",
                  std::to_wstring(sp) + L" dB");
        }
    }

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
        idle.play(std::make_shared<BufferSource>(tone, 0, tone->frames()), 0);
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
            auto faint = [&] { return std::make_shared<BufferSource>(tone, 0, tone->frames(), kGain); };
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
        // The real editor toolbar: the widths computeEditorLayout passes, scaled
        // the way S() would. The negative entry is the transport/edit group gap.
        auto toolbar = [](float sc, int winW) {
            auto S = [&](int v) { return (int)(v * sc + 0.5f); };
            const std::vector<int> w = { S(96), S(140), S(150), -S(16), S(120),
                                         S(130), S(130), S(150), S(150), S(120) };
            const int pad = S(16), doneW = S(96);
            const int avail = std::max(S(200), winW - pad - doneW - S(16));
            return layout::flowButtons(w, pad, S(10), S(34), S(8), avail, S(10));
        };
        // 100% DPI, wide window: everything still fits on one row. The height
        // comes out just under the toolbar's historical 56 px, which is why
        // computeEditorLayout floors it there -- so nothing below it moves.
        auto wide = toolbar(1.0f, 1900);
        check(wide.rows == 1, L"editor toolbar: one row when it fits",
              std::to_wstring(wide.rows));
        check(wide.height <= 56, L"editor toolbar: single row still fits the old height",
              std::to_wstring(wide.height));
        // 150% DPI at the default 1500 px window -- the case that motivated this.
        auto dpi150 = toolbar(1.5f, 1500);
        check(dpi150.rows == 2, L"editor toolbar wraps at 150% DPI",
              std::to_wstring(dpi150.rows));
        // Every button must land somewhere reachable, i.e. inside the window.
        bool allVisible = true;
        for (const RECT& r : dpi150.rects)
            if (r.right > 1500) allVisible = false;
        check(allVisible, L"editor toolbar: no button runs off the window edge");
        // A wrapped row restarts at the left margin rather than continuing.
        int secondRowLeft = -1;
        for (const RECT& r : dpi150.rects)
            if (r.right > r.left && r.top != dpi150.rects[0].top) { secondRowLeft = r.left; break; }
        check(secondRowLeft == (int)(16 * 1.5f + 0.5f),
              L"editor toolbar: wrapped row starts at the left margin",
              std::to_wstring(secondRowLeft));
        // Absurdly narrow: still lays out, one button per row, nothing lost.
        auto tiny = toolbar(1.0f, 300);
        bool everyPlaced = true;
        for (size_t i = 0; i < tiny.rects.size(); ++i)
            if (i != 3 && tiny.rects[i].right == tiny.rects[i].left) everyPlaced = false;
        check(everyPlaced, L"editor toolbar: every button is placed even when very narrow");
        check(tiny.rows > 2, L"editor toolbar: keeps wrapping when very narrow",
              std::to_wstring(tiny.rows));

        // The labels and the widths above are declared in different places, so
        // they can drift -- and the buttons draw with DT_CENTER and no ellipsis,
        // so a label that outgrows its width is silently clipped at both ends.
        // Measure every label, including the alternates a button swaps to while
        // playing or toggled, with the real UI font at both 100% and 150%.
        //
        // The transport buttons are sized for their *widest* alternate on purpose:
        // resizing a button the moment playback starts would re-flow the whole
        // toolbar under the user's cursor.
        struct Lbl { size_t idx; const wchar_t* text; };
        static const Lbl labels[] = {
            { 0, L"\u25B6 Play" }, { 0, L"\u275A\u275A Pause" },
            { 1, L"\u25B6 Play selection" }, { 1, L"\u275A\u275A Pause selection" },
            { 2, L"Fine-tune edges" }, { 2, L"\u2713 Fine-tune edges" },
            { 4, L"Crop to selection\u2026" },
            { 5, L"Silence selection" }, { 6, L"Delete selection" },
            { 7, L"New clip from selection" },
            { 8, L"Capture noise (sel)" }, { 8, L"Capture noise (clip)" },
            { 9, L"Clear selection" },
        };
        for (float sc : { 1.0f, 1.5f }) {
            auto S = [&](int v) { return (int)(v * sc + 0.5f); };
            const std::vector<int> w = { S(96), S(140), S(150), -S(16), S(120),
                                         S(130), S(130), S(150), S(150), S(120) };
            HDC sdc = GetDC(nullptr);
            HFONT f = CreateFontW(-S(14), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET,
                                  OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                  VARIABLE_PITCH, L"Segoe UI");
            HGDIOBJ of = SelectObject(sdc, f);
            std::wstring worst; int worstOver = -100000;
            for (const Lbl& l : labels) {
                SIZE sz{};
                GetTextExtentPoint32W(sdc, l.text, (int)wcslen(l.text), &sz);
                int over = sz.cx - w[l.idx];
                if (over > worstOver) { worstOver = over; worst = l.text; }
            }
            SelectObject(sdc, of); DeleteObject(f); ReleaseDC(nullptr, sdc);
            // A few px of breathing room, since the button also draws a rounded edge.
            check(worstOver <= -6,
                  std::wstring(L"editor toolbar: every label fits its button at ") +
                      (sc == 1.0f ? L"100%" : L"150%") + L" DPI",
                  L"tightest \"" + worst + L"\" with " + std::to_wstring(-worstOver) + L" px spare");
        }

        // The clip card's selection buttons are sized by hand (layout::cardMetrics:
        // saveW / cropW) rather than measured, and they sit *over* the waveform, so a
        // label that outgrows its button spills onto the audio instead of being
        // clipped. They use fSmall, which is smaller than the toolbar font.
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
                  std::wstring(L"clip card: selection button labels fit at ") +
                      (sc == 1.0f ? L"100%" : L"150%") + L" DPI",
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
        check(bar(1.0f, 1478).f.rows == 1, L"transport bar: one row at the default window, 100% DPI");
        // Narrower: the readout drops too rather than being cut off, and lands at the
        // left margin of its own row, with the history group beside it if it fits.
        auto narrow = bar(1.5f, 1178);
        check(narrow.f.mixRow == 0 && narrow.f.midRow == 1 &&
              narrow.f.midX == (int)(12 * 1.5f + 0.5f),
              L"transport bar: the readout wraps to the left margin rather than being cut off",
              std::to_wstring(narrow.f.rows) + L" rows, readout on " +
                  std::to_wstring(narrow.f.midRow) + L" at " + std::to_wstring(narrow.f.midX));
        // Narrower still: the mix volume goes to a row of its own rather than off the edge.
        auto narrower = bar(1.5f, 878);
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
                { L"+ Add Files", m.addW }, { L"+ Add Track", m.trackW },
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

        SelectObject(dc, oldb); DeleteObject(dib); DeleteDC(dc);
    }

    // ---- manual region edits (the fallback for non-voice the detector can't see)
    {
        // 1 s of a steady tone at 48 kHz stereo, so any level change is obvious
        // and the crossfade has something continuous to be judged against.
        auto src = std::make_shared<AudioBuffer>();
        src->sampleRate = 48000; src->channels = 2;
        const int64_t n = 48000;
        src->samples.resize((size_t)n * 2);
        for (int64_t i = 0; i < n; ++i) {
            const float v = (float)(0.5 * std::sin(2.0 * 3.14159265358979 * 220.0 * i / 48000.0));
            src->samples[(size_t)i * 2] = v; src->samples[(size_t)i * 2 + 1] = v;
        }
        auto rms = [](const AudioBuffer& b, double t0, double t1) {
            int64_t a = (int64_t)(t0 * b.sampleRate) * b.channels;
            int64_t z = std::min<int64_t>((int64_t)(t1 * b.sampleRate) * b.channels, (int64_t)b.samples.size());
            double s = 0; int64_t c = 0;
            for (int64_t i = std::max<int64_t>(0, a); i < z; ++i) { s += (double)b.samples[i] * b.samples[i]; ++c; }
            return c ? std::sqrt(s / c) : 0.0;
        };

        // --- silenceRange: [0.4, 0.6) goes quiet, everything else is untouched,
        //     and the clip keeps its length.
        auto sil = dsp::silenceRange(*src, (int64_t)(0.4 * 48000), (int64_t)(0.6 * 48000));
        check(sil != nullptr, L"silenceRange: returned a buffer");
        if (sil) {
            check(sil->frames() == n, L"silenceRange keeps the clip length",
                  std::to_wstring(sil->frames()));
            // Skip the 5 ms ramps at each edge when measuring the silent part.
            check(rms(*sil, 0.41, 0.59) < 1e-6, L"silenceRange silences the range",
                  std::to_wstring(rms(*sil, 0.41, 0.59)));
            bool outsideIntact = true;
            for (int64_t i = 0; i < (int64_t)(0.4 * 48000) * 2 && outsideIntact; ++i)
                outsideIntact = (sil->samples[(size_t)i] == src->samples[(size_t)i]);
            for (int64_t i = (int64_t)(0.6 * 48000) * 2;
                 i < (int64_t)src->samples.size() && outsideIntact; ++i)
                outsideIntact = (sil->samples[(size_t)i] == src->samples[(size_t)i]);
            check(outsideIntact, L"silenceRange leaves audio outside the range bit-identical");
            // The ramp has to actually be a ramp, not a hard edge: audio just
            // inside the boundary still carries most of the original signal.
            check(rms(*sil, 0.400, 0.401) > 0.2, L"silenceRange ramps in rather than cutting",
                  std::to_wstring(rms(*sil, 0.400, 0.401)));
        }

        // --- deleteRange: [0.4, 0.6) is cut and the gap closed. The result is
        //     the 0.2 s range shorter, less the 5 ms crossfade overlap.
        auto del = dsp::deleteRange(*src, (int64_t)(0.4 * 48000), (int64_t)(0.6 * 48000));
        check(del != nullptr, L"deleteRange: returned a buffer");
        if (del) {
            const int64_t want = n - (int64_t)(0.2 * 48000) - (int64_t)(0.005 * 48000);
            check(del->frames() == want, L"deleteRange shortens by the range plus the crossfade",
                  std::to_wstring(del->frames()) + L" vs " + std::to_wstring(want));
            // The level across the splice must not collapse, which is how a bad
            // overlap or an off-by-one would show up. The window is deliberately
            // wide: the two sides here are the *same* 220 Hz tone a whole number
            // of cycles apart, so they add coherently and equal-power weights
            // give up to +3 dB (0.354 -> 0.5). Real splices join unrelated room
            // tone, which is the case equal-power is chosen for.
            const double atJoin = rms(*del, 0.396, 0.400);
            check(atJoin > 0.2 && atJoin < 0.55, L"deleteRange splice holds its level",
                  std::to_wstring(atJoin));
            check(del->channels == 2 && del->sampleRate == 48000,
                  L"deleteRange preserves format");
        }

        // --- degenerate ranges are refused rather than producing an empty clip
        check(dsp::silenceRange(*src, 100, 100) == nullptr, L"silenceRange rejects an empty range");
        check(dsp::deleteRange(*src, 100, 100) == nullptr, L"deleteRange rejects an empty range");
        check(dsp::deleteRange(*src, 0, n) == nullptr, L"deleteRange refuses to delete everything");
        // Deleting from the very start leaves no audio before the cut to fade
        // against, so it must splice cleanly instead of reading out of bounds.
        auto head = dsp::deleteRange(*src, 0, (int64_t)(0.1 * 48000));
        check(head && head->frames() == n - (int64_t)(0.1 * 48000),
              L"deleteRange at the clip start needs no crossfade",
              head ? std::to_wstring(head->frames()) : L"(null)");
        auto tailCut = dsp::deleteRange(*src, n - (int64_t)(0.1 * 48000), n);
        check(tailCut && tailCut->frames() == n - (int64_t)(0.1 * 48000),
              L"deleteRange at the clip end needs no crossfade",
              tailCut ? std::to_wstring(tailCut->frames()) : L"(null)");
    }

    // ---- timbre matching (making separately-recorded clips sound alike)
    {
        const int RATE = 48000, TWIN = 2048;
        // Noise, not tones: a continuous spectrum makes the long-term average
        // smooth, so the test measures the matching rather than the luck of
        // where harmonics happened to land between FFT bins. Deterministic LCG
        // so a failure is always reproducible.
        auto shapedNoise = [](int64_t n, double lp, double tilt) {
            auto b = std::make_shared<AudioBuffer>();
            b->sampleRate = 48000; b->channels = 1;
            b->samples.resize((size_t)n);
            uint32_t s = 12345u;
            double y = 0.0, prev = 0.0;
            for (int64_t i = 0; i < n; ++i) {
                s = s * 1664525u + 1013904223u;
                const double w = (double)(int32_t)(s >> 1) / 1073741824.0 - 1.0;
                // One-pole low-pass: a falling spectrum, roughly speech-shaped.
                y = lp * y + (1.0 - lp) * w;
                // First-order high-frequency emphasis: a smooth, known tilt --
                // this is the "different recording conditions" being simulated.
                const double v = y - tilt * prev;
                prev = y;
                b->samples[(size_t)i] = (float)(0.4 * v);
            }
            return b;
        };
        const int64_t N = 3 * RATE;
        auto clipA = shapedNoise(N, 0.7, 0.0);    // the reference tone colour
        auto clipB = shapedNoise(N, 0.7, 0.6);    // same source, noticeably brighter

        // RMS of the de-meaned dB difference between two profiles over the band
        // that carries speech. De-meaned because a broadband offset is loudness,
        // which timbre matching deliberately does not touch.
        auto curveRms = [&](const dsp::TimbreProfile& a, const dsp::TimbreProfile& b) {
            if (!a.valid() || !b.valid()) return 999.0;
            const double toDb = 10.0 / std::log(10.0);
            const int k0 = 100 * TWIN / RATE, k1 = std::min<int>(10000 * TWIN / RATE,
                                                                 (int)a.logPower.size() - 1);
            double s = 0; int c = 0;
            for (int k = k0; k <= k1; ++k) { s += (b.logPower[k] - a.logPower[k]) * toDb; ++c; }
            const double m = c ? s / c : 0.0;
            double q = 0;
            for (int k = k0; k <= k1; ++k) {
                const double d = (b.logPower[k] - a.logPower[k]) * toDb - m; q += d * d;
            }
            return c ? std::sqrt(q / c) : 999.0;
        };

        dsp::TimbreProfile pa = dsp::computeTimbreProfile(*clipA);
        dsp::TimbreProfile pb = dsp::computeTimbreProfile(*clipB);
        check(pa.valid() && pb.valid() && pa.sampleRate == RATE,
              L"timbre: profiles measured from both clips");
        check((int)pa.logPower.size() == TWIN / 2 + 1, L"timbre: profile covers bins 0..Nyquist",
              std::to_wstring(pa.logPower.size()));
        const double diffBefore = curveRms(pa, pb);
        check(diffBefore > 2.0, L"timbre: the two takes really do differ in tone",
              std::to_wstring(diffBefore) + L" dB rms");

        // --- the point of the whole thing: filtering B toward A's spectrum
        //     should collapse that difference.
        dsp::TimbreMatchOptions opt;   // defaults: 12 dB clamp, 1/2-octave smoothing
        opt.maxCorrectionDb = 24.0f;
        std::vector<float> curve;
        auto fixed = timbreMatched(*clipB, pa, opt, &curve);
        check(fixed != nullptr, L"timbre: matchTimbre returned a buffer");
        if (fixed) {
            const double diffAfter = curveRms(pa, dsp::computeTimbreProfile(*fixed));
            check(diffAfter < diffBefore * 0.25,
                  L"timbre: matching pulls a clip onto the reference spectrum",
                  std::to_wstring(diffBefore) + L" -> " + std::to_wstring(diffAfter) + L" dB rms");
            check(fixed->frames() == N && fixed->channels == 1 && fixed->sampleRate == RATE,
                  L"timbre: matching preserves length and format");
            check(curve.size() == pa.logPower.size(),
                  L"timbre: the applied curve is reported per bin");
            // A pure tone-colour change: the correction must not smuggle in a
            // level change, or this would quietly double as a normalizer.
            const double lb = dsp::speechLoudness(*clipB), lf = dsp::speechLoudness(*fixed);
            check(lb > 0 && lf > 0 && std::fabs(20.0 * std::log10(lf / lb)) < 1.5,
                  L"timbre: matching keeps the clip's loudness",
                  std::to_wstring(20.0 * std::log10(lf / std::max(1e-12, lb))) + L" dB");
        }

        // --- matching a clip to its own spectrum must be a no-op, which also
        //     pins that the STFT filter reconstructs the signal exactly.
        auto same = timbreMatched(*clipA, pa, opt);
        check(same != nullptr, L"timbre: matching a clip to itself returns a buffer");
        if (same && same->frames() == N) {
            double worst = 0.0;
            for (size_t i = 0; i < same->samples.size(); ++i)
                worst = std::max(worst, (double)std::fabs(same->samples[i] - clipA->samples[i]));
            check(worst < 1e-3, L"timbre: matching a clip to its own spectrum changes nothing",
                  std::to_wstring(worst));
        }

        // --- the real workflow: pull both clips onto their common average and
        //     they should end up sounding like each other, not like either one.
        dsp::TimbreProfile avg = dsp::averageTimbre({ pa, pb });
        check(avg.valid() && avg.count == 2 && avg.sampleRate == RATE,
              L"timbre: averageTimbre pooled both profiles");
        if (avg.valid()) {
            double worst = 0.0;
            for (size_t k = 0; k < avg.logPower.size(); ++k)
                worst = std::max(worst, (double)std::fabs(
                    avg.logPower[k] - 0.5f * (pa.logPower[k] + pb.logPower[k])));
            check(worst < 1e-4, L"timbre: the average is the per-bin mean of the log spectra",
                  std::to_wstring(worst));
            auto ma = timbreMatched(*clipA, avg, opt);
            auto mb = timbreMatched(*clipB, avg, opt);
            check(ma && mb, L"timbre: both clips matched to the average");
            if (ma && mb) {
                const double conv = curveRms(dsp::computeTimbreProfile(*ma),
                                             dsp::computeTimbreProfile(*mb));
                check(conv < diffBefore * 0.25,
                      L"timbre: clips matched to the average converge on each other",
                      std::to_wstring(diffBefore) + L" -> " + std::to_wstring(conv) + L" dB rms");

                // --- the residual measure the result dialog reports. It has to
                //     agree with the convergence above, or the number shown to
                //     the user is not a measure of the thing that was done.
                const double resBefore = dsp::timbreDistanceDb(pa, pb);
                const double resAfter = dsp::timbreDistanceDb(dsp::computeTimbreProfile(*ma),
                                                              dsp::computeTimbreProfile(*mb));
                check(resBefore > 2.0, L"timbre distance: the unmatched takes measure far apart",
                      std::to_wstring(resBefore) + L" dB");
                check(resAfter >= 0.0 && resAfter < resBefore * 0.25,
                      L"timbre distance: matching collapses the measured distance",
                      std::to_wstring(resBefore) + L" -> " + std::to_wstring(resAfter) + L" dB");
            }
        }

        // --- the correction must not chase the noise floor at the edges of the
        //     spectrum. Two takes identical in the speech band but differing
        //     wildly below it -- one with a fan or a DC offset, which is the
        //     common case -- must produce essentially no correction at all. Left
        //     unweighted this asked for 20+ dB at 30 Hz and reported that as the
        //     "largest correction applied", which is both useless and alarming.
        {
            auto rumbly = std::make_shared<AudioBuffer>(*clipA);
            const double w = 2.0 * 3.14159265358979323846 * 30.0 / RATE;
            for (int64_t i = 0; i < N; ++i)
                rumbly->samples[(size_t)i] += (float)(0.3 * std::sin(w * (double)i));
            dsp::TimbreProfile pr = dsp::computeTimbreProfile(*rumbly);
            std::vector<float> curve;
            dsp::TimbreMatchOptions o; o.maxCorrectionDb = 24.0f;
            auto fixedRumble = timbreMatched(*clipA, pr, o, &curve);
            check(fixedRumble != nullptr, L"timbre band: matched against a rumbly reference");
            if (fixedRumble) {
                const double binHz = dsp::timbreBinHz(RATE);
                double worst = 0.0, worstAt = 0.0;
                for (size_t k = 0; k < curve.size(); ++k)
                    if (std::fabs(curve[k]) > worst) { worst = std::fabs(curve[k]); worstAt = k * binHz; }
                check(worst < 3.0,
                      L"timbre band: 30 Hz rumble does not drive the correction",
                      std::to_wstring(worst) + L" dB at " + std::to_wstring((int)worstAt) + L" Hz");
                // Whatever correction there is must be inside the speech band.
                check(worst < 0.01 || (worstAt > 60.0 && worstAt < 14000.0),
                      L"timbre band: the largest correction lands in the speech band",
                      std::to_wstring((int)worstAt) + L" Hz");
            }
            const double binHz = dsp::timbreBinHz(RATE);
            check(std::fabs(binHz - (double)RATE / TWIN) < 1e-9,
                  L"timbre band: bin spacing is reported for naming frequencies",
                  std::to_wstring(binHz));
            // The fade itself: DC and the very top must come out untouched.
            check(curve.size() > 2 && std::fabs(curve[0]) < 1e-6,
                  L"timbre band: DC is never corrected",
                  std::to_wstring(curve.empty() ? 0.0f : curve[0]));
            check(!curve.empty() && std::fabs(curve.back()) < 1e-6,
                  L"timbre band: Nyquist is never corrected",
                  std::to_wstring(curve.empty() ? 0.0f : curve.back()));
        }

        // --- properties the residual number has to have to mean anything.
        check(dsp::timbreDistanceDb(pa, pa) < 1e-4,
              L"timbre distance: a profile is zero distance from itself",
              std::to_wstring(dsp::timbreDistanceDb(pa, pa)));
        check(std::fabs(dsp::timbreDistanceDb(pa, pb) - dsp::timbreDistanceDb(pb, pa)) < 1e-6,
              L"timbre distance: symmetric in its two arguments");
        {
            // A pure level change is loudness, not timbre: the distance must not
            // see it, or the report would call two identically-coloured takes
            // different merely because one is quieter.
            auto quiet = std::make_shared<AudioBuffer>(*clipA);
            for (float& v : quiet->samples) v *= 0.25f;
            const double d = dsp::timbreDistanceDb(pa, dsp::computeTimbreProfile(*quiet));
            check(d >= 0.0 && d < 0.2, L"timbre distance: ignores a broadband level change",
                  std::to_wstring(d) + L" dB");
        }
        check(dsp::timbreDistanceDb(pa, dsp::TimbreProfile{}) < 0.0,
              L"timbre distance: an unmeasured profile has no distance");
        {
            dsp::TimbreProfile mismatch = pb; mismatch.sampleRate = 44100;
            check(dsp::timbreDistanceDb(pa, mismatch) < 0.0,
                  L"timbre distance: profiles of different rates aren't comparable");
        }
        // A profile of another sample rate isn't comparable bin-for-bin, so it
        // must be ignored rather than averaged into nonsense.
        dsp::TimbreProfile odd = pb; odd.sampleRate = 44100;
        check(dsp::averageTimbre({ pa, odd }).count == 1,
              L"timbre: averageTimbre ignores a profile of a different rate");
        check(!dsp::averageTimbre({}).valid(), L"timbre: averaging nothing gives no profile");

        // --- the clamp is a hard limit on how far a clip may be moved
        dsp::TimbreMatchOptions tight; tight.maxCorrectionDb = 3.0f;
        std::vector<float> tightCurve;
        auto lim = timbreMatched(*clipB, pa, tight, &tightCurve);
        double biggest = 0.0;
        for (float d : tightCurve) biggest = std::max(biggest, (double)std::fabs(d));
        check(lim && biggest <= 3.0001, L"timbre: the correction respects the dB clamp",
              std::to_wstring(biggest));

        // --- refusals, rather than silently returning something wrong
        check(timbreMatched(*clipB, dsp::TimbreProfile{}, opt) == nullptr,
              L"timbre: matching against an unmeasured profile is refused");
        dsp::TimbreProfile wrongRate = pa; wrongRate.sampleRate = 44100;
        check(timbreMatched(*clipB, wrongRate, opt) == nullptr,
              L"timbre: matching across sample rates is refused");
        auto tiny = std::make_shared<AudioBuffer>();
        tiny->sampleRate = RATE; tiny->channels = 1; tiny->samples.resize(1000, 0.1f);
        check(!dsp::computeTimbreProfile(*tiny).valid(),
              L"timbre: audio shorter than one window can't be profiled");
        check(timbreMatched(*tiny, pa, opt) == nullptr,
              L"timbre: a clip too short to measure is refused");
        auto silence = std::make_shared<AudioBuffer>();
        silence->sampleRate = RATE; silence->channels = 1; silence->samples.assign(RATE, 0.0f);
        check(!dsp::computeTimbreProfile(*silence).valid(),
              L"timbre: silence has no tone colour to measure");
    }

    // ---- matching clips to each other (match.h): which clips, volume, timbre
    {
        const int RATE = 48000;
        // A one-second 220 Hz sine whose peak is known: `amp`, or `spike` at one sample.
        auto tone = [](double amp, double spike) {
            auto b = std::make_shared<AudioBuffer>();
            b->sampleRate = 48000; b->channels = 1;
            b->samples.resize(48000);
            for (int i = 0; i < 48000; ++i)
                b->samples[(size_t)i] = (float)(amp * std::sin(2.0 * 3.14159265358979 * 220.0 * i / 48000.0));
            if (spike > 0.0) b->samples[24000] = (float)spike;
            return b;
        };
        auto slice = [](const AudioBuffer& src, int64_t f0, int64_t f1) {
            auto b = std::make_shared<AudioBuffer>();
            b->sampleRate = src.sampleRate; b->channels = src.channels;
            b->samples.assign(src.samples.begin() + f0 * src.channels,
                              src.samples.begin() + f1 * src.channels);
            return b;
        };
        auto dB = [](double x) { return 20.0 * std::log10(x); };
        auto num = [](double v) { wchar_t b[32]; swprintf(b, 32, L"%.3f", v); return std::wstring(b); };
        auto gainOf = [](const Document& d, int id) {
            const Clip* c = d.project().findClip(id); return c ? c->gain : -1.0f;
        };

        // --- which clips a command involves
        {
            Document d; d.init(RATE);
            const int a = d.addClip(L"a", tiltedNoise(0.2, 0.0, 1.0, 1), L"", L"add");
            const int b = d.addClip(L"b", tiltedNoise(0.2, 0.0, 1.0, 2), L"", L"add");
            const int c = d.addClip(L"c", tiltedNoise(0.2, 0.0, 1.0, 3), L"", L"add");   // on no track
            auto none = std::make_shared<AudioBuffer>(); none->sampleRate = RATE; none->channels = 1;
            const int e = d.addClip(L"empty", none, L"", L"add");
            const int t1 = d.project().tracks[0].id;
            const int t2 = d.addTrack();
            d.placeClip(t1, a, 0, L"p");
            d.placeClip(t1, b, RATE, L"p");
            d.placeClip(t1, a, 2 * RATE, L"p");   // the same clip a second time
            d.placeClip(t1, e, 3 * RATE, L"p");
            d.placeClip(t2, b, 0, L"p");
            const Project& p = d.project();

            const match::ClipSet ts = match::trackSet(p, t1);
            check(ts.size() == 2 && ts.ids[0] == a && ts.ids[1] == b,
                  L"match sets: a track counts a clip placed twice once, and skips one with no audio",
                  std::to_wstring(ts.size()) + L" clips");
            check(ts.usable() && !ts.single() && ts.changeCount() == 2 && ts.poolCount() == 2,
                  L"match sets: in a set every clip is matched, and every clip is in the average");
            const match::ClipSet tl = match::timelineSet(p);
            check(tl.size() == 2 && tl.indexOf(c) < 0,
                  L"match sets: all tracks leaves out a clip that is on no track");
            const match::ClipSet lib = match::librarySet(p);
            check(lib.size() == 3 && lib.indexOf(c) >= 0 && lib.indexOf(e) < 0,
                  L"match sets: the whole project is every clip with audio");
            const match::ClipSet one = match::clipToTrack(p, b, t1);
            check(one.single() && one.usable() && one.size() == 2 && one.ids[0] == b &&
                  one.change[0] && !one.pool[0] && one.pool[1] && !one.change[1],
                  L"match sets: one clip to the rest of its track changes only it, and keeps it "
                  L"out of its own average");
            check(one.referenceFor(a) == 1 && one.referenceFor(b) == -1 && one.referenceFor(c) == -1,
                  L"match sets: a remembered standard is found by id in the pool, and never "
                  L"means the clip being matched or one outside the set");
            check(!match::clipToTrack(p, b, t2).usable(),
                  L"match sets: a clip alone on its track has nothing to be matched to");
            check(!match::trackSet(p, t2).usable(), L"match sets: one distinct clip is not a set");
            check(match::clipToLibrary(p, c).poolCount() == 2,
                  L"match sets: one clip to the others compares it with every other clip");
        }

        // --- volume: a set, to its average; then to a standard
        {
            Document d; d.init(RATE);
            const int q = d.addClip(L"quiet", tiltedNoise(0.05, 0.0, 2.0, 7), L"", L"add");
            const int m = d.addClip(L"mid", tiltedNoise(0.10, 0.0, 2.0, 7), L"", L"add");
            const int l = d.addClip(L"loud", tiltedNoise(0.20, 0.0, 2.0, 7), L"", L"add");
            const int t1 = d.project().tracks[0].id;
            d.placeClip(t1, q, 0, L"p");
            d.placeClip(t1, m, 2 * RATE, L"p");
            d.placeClip(t1, l, 4 * RATE, L"p");
            const match::ClipSet s = match::trackSet(d.project(), t1);

            // The geometric mean of 0.05, 0.1 and 0.2 is 0.1: gains 2, 1 and 1/2.
            const match::VolumeResult r = match::matchVolume(d.project(), s, -1);
            check(r.ok() && std::fabs(r.newGain[0] - 2.0f) < 1e-3f && r.newGain[1] == 1.0f &&
                  std::fabs(r.newGain[2] - 0.5f) < 1e-3f,
                  L"match volume: a set is matched to the geometric mean of its speech levels",
                  num(r.newGain[0]) + L", " + num(r.newGain[1]) + L", " + num(r.newGain[2]));
            check(r.changed == 2 && r.gains.size() == 2,
                  L"match volume: a clip already at the target keeps its volume exactly",
                  std::to_wstring(r.changed) + L" changed");
            check(r.before.valid() && std::fabs(r.before.db - dB(4.0)) < 0.05 &&
                  r.before.a == 2 && r.before.b == 0,
                  L"match volume: the spread before names the loudest and the quietest",
                  num(r.before.db) + L" dB");
            check(r.after.valid() && r.after.db < 0.01, L"match volume: afterwards they measure the same",
                  num(r.after.db) + L" dB");
            check(r.held.empty() && r.overFullScale.empty() && r.trackGains.empty() && r.unmeasured == 0,
                  L"match volume: an ordinary match has nothing to warn about");

            check(d.setClipGains(r.gains, L"match") && d.undoDesc() == L"match" &&
                  std::fabs(gainOf(d, q) - 2.0f) < 1e-3f && std::fabs(gainOf(d, l) - 0.5f) < 1e-3f,
                  L"match volume: the volumes are committed together, as one undo step");
            const match::VolumeResult again = match::matchVolume(d.project(), s, -1);
            check(again.ok() && again.changed == 0 && !d.setClipGains(again.gains, L"again") &&
                  d.undoDesc() == L"match",
                  L"match volume: matching clips that already match changes nothing and adds no step",
                  std::to_wstring(again.changed) + L" changed");
            d.undo();
            check(gainOf(d, q) == 1.0f && gainOf(d, m) == 1.0f && gainOf(d, l) == 1.0f,
                  L"match volume: one undo puts every volume back");

            // The standard is matched as it is heard, at the volume it has, and keeps it.
            d.setClipGain(l, 1.5f, L"vol");
            const match::VolumeResult rr = match::matchVolume(d.project(), s, s.indexOf(l));
            bool refTouched = false;
            for (const auto& g : rr.gains) if (g.first == l) refTouched = true;
            check(rr.ok() && std::fabs(rr.newGain[0] - 6.0f) < 1e-2f && std::fabs(rr.newGain[1] - 3.0f) < 1e-2f &&
                  rr.newGain[2] == 1.5f && !refTouched,
                  L"match volume: matched to a standard at its own volume, which it keeps",
                  num(rr.newGain[0]) + L", " + num(rr.newGain[1]) + L", " + num(rr.newGain[2]));
        }

        // --- volume: one clip to the rest of its track
        {
            Document d; d.init(RATE);
            const int subj = d.addClip(L"subject", tiltedNoise(0.05, 0.0, 2.0, 5), L"", L"add");
            const int o1 = d.addClip(L"o1", tiltedNoise(0.10, 0.0, 2.0, 5), L"", L"add");
            const int o2 = d.addClip(L"o2", tiltedNoise(0.40, 0.0, 2.0, 5), L"", L"add");
            const int t1 = d.project().tracks[0].id;
            d.placeClip(t1, o1, 0, L"p");
            d.placeClip(t1, subj, 2 * RATE, L"p");
            d.placeClip(t1, o2, 4 * RATE, L"p");
            const match::ClipSet one = match::clipToTrack(d.project(), subj, t1);
            const match::VolumeResult r = match::matchVolume(d.project(), one, -1);
            // The others' geometric mean is 0.2, so 4x. Counting the subject in its own
            // average would give (0.05 * 0.1 * 0.4)^(1/3) = 0.126, i.e. 2.5x.
            check(r.ok() && r.gains.size() == 1 && r.gains[0].first == subj &&
                  std::fabs(r.gains[0].second - 4.0f) < 1e-2f,
                  L"match volume: one clip to the rest moves only that clip, to the others' average",
                  r.gains.empty() ? L"no change" : num(r.gains[0].second));
            check(r.before.valid() && std::fabs(r.before.db - dB(4.0)) < 0.05 && r.after.valid() &&
                  r.after.db < 0.01,
                  L"match volume: one clip to the rest reports its own distance from the target",
                  num(r.before.db) + L" -> " + num(r.after.db) + L" dB");
            (void)o2;
        }

        // --- volume: what it has to warn about
        {
            Document d; d.init(RATE);
            auto quiet = std::make_shared<AudioBuffer>();
            quiet->sampleRate = RATE; quiet->channels = 1; quiet->samples.assign(RATE, 0.0f);
            const int z = d.addClip(L"silent", quiet, L"", L"add");
            const int faint = d.addClip(L"faint", tiltedNoise(0.001, 0.0, 2.0, 9), L"", L"add");
            const int ref = d.addClip(L"ref", tiltedNoise(0.1, 0.0, 2.0, 9), L"", L"add");
            const match::ClipSet s = match::librarySet(d.project());
            const match::VolumeResult r = match::matchVolume(d.project(), s, s.indexOf(ref));
            bool zTouched = false;
            for (const auto& g : r.gains) if (g.first == z) zTouched = true;
            check(r.ok() && r.unmeasured == 1 && !r.measured[s.indexOf(z)] && !zTouched,
                  L"match volume: a silent clip is left alone, and counted");
            const int fi = s.indexOf(faint);
            check(r.held.size() == 1 && r.held[0] == fi && r.newGain[fi] == match::kMaxMatchGain,
                  L"match volume: a clip needing more than +24 dB is held at the limit and reported",
                  num(r.newGain[fi]));
            check(r.after.valid() && std::fabs(r.after.db - (40.0 - dB(match::kMaxMatchGain))) < 0.1,
                  L"match volume: ...and the spread afterwards says how far short it stopped",
                  num(r.after.db) + L" dB");
        }
        {
            Document d; d.init(RATE);
            // "full" is a 0.9 sine; "spiky" a 0.3 sine with one 0.6 sample. Matching
            // spiky up to full's level is about 3x, which takes the spike to ~1.8.
            const int full = d.addClip(L"full", tone(0.9, 0.0), L"", L"add");
            const int spiky = d.addClip(L"spiky", tone(0.3, 0.6), L"", L"add");
            const int other = d.addClip(L"other", tone(0.6, 0.0), L"", L"add");
            const int t1 = d.project().tracks[0].id;
            const int t2 = d.addTrack();
            d.placeClip(t1, full, 0, L"p");
            d.placeClip(t1, spiky, RATE, L"p");
            d.placeClip(t2, other, 0, L"p");
            const match::ClipSet one = match::clipToTrack(d.project(), spiky, t1);
            const match::VolumeResult r = match::matchVolume(d.project(), one, -1);
            const double expect = dB(0.6 * 3.0);
            check(r.overFullScale.size() == 1 && r.overFullScale[0].index == 0 &&
                  r.overFullScale[0].inMix && std::fabs(r.overFullScale[0].db - expect) < 0.3,
                  L"match volume: a peak pushed past full scale is reported, by how much",
                  r.overFullScale.empty() ? L"none" : num(r.overFullScale[0].db) + L" dB");
            // Its card and Export clip play it at its own volume, so a quiet track
            // keeps the mix clean but not those.
            d.setTrackGain(t1, 0.25f, L"track down");
            const match::VolumeResult r2 = match::matchVolume(d.project(), one, -1);
            check(r2.overFullScale.size() == 1 && !r2.overFullScale[0].inMix,
                  L"match volume: ...on its own as well as in the mix, which its track decides");
            // The mix volume multiplies in on top of the track's, so turning it up
            // takes the mix back over.
            d.setMixGain(4.0f, L"mix up");
            const match::VolumeResult r3 = match::matchVolume(d.project(), one, -1);
            check(r3.overFullScale.size() == 1 && r3.overFullScale[0].inMix,
                  L"match volume: ...and the mix volume counts in the mix, on top of the track's");
            d.setMixGain(1.0f, L"mix back");

            // Track volume applies on top, so differing tracks are worth a word.
            const match::ClipSet tl = match::timelineSet(d.project());
            d.setTrackGain(t2, 0.7f, L"t2");
            check(match::matchVolume(d.project(), tl, -1).trackGains.size() == 2,
                  L"match volume: clips on tracks at different volumes are pointed out");
            d.setTrackGain(t1, 0.7f, L"t1");
            check(match::matchVolume(d.project(), tl, -1).trackGains.empty(),
                  L"match volume: ...and tracks at the same volume are not");
        }

        // --- volume: limits never push a clip outward; only raised clips can clip;
        //     and when nothing can be matched, the reason names the right clip
        {
            Document d; d.init(RATE);
            // "hand" is a loud take turned down to 2% by hand -- below the -26 dB
            // limit -- which puts it exactly level with "low".
            const int low = d.addClip(L"low", tiltedNoise(0.02, 0.0, 2.0, 31), L"", L"add");
            const int hand = d.addClip(L"hand", tiltedNoise(1.0, 0.0, 2.0, 31), L"", L"add");
            d.setClipGain(hand, 0.02f, L"vol");
            const match::ClipSet s = match::librarySet(d.project());
            const match::VolumeResult r = match::matchVolume(d.project(), s, -1);
            check(r.ok() && r.changed == 0 && r.newGain[s.indexOf(hand)] == 0.02f,
                  L"match volume: a clip set below the -26 dB limit by hand and already level "
                  L"is not pushed back up to the limit",
                  num(r.newGain[s.indexOf(hand)]));
            (void)low;
        }
        {
            Document d; d.init(RATE);
            // A standard that already peaks over full scale, and a clip raised to it
            // that stays under: the match turned nothing over, so nothing is reported.
            const int hot = d.addClip(L"hot", tone(0.9, 1.5), L"", L"add");
            const int soft = d.addClip(L"soft", tone(0.3, 0.0), L"", L"add");
            const match::ClipSet s = match::librarySet(d.project());
            const match::VolumeResult r = match::matchVolume(d.project(), s, s.indexOf(hot));
            check(r.ok() && r.changed == 1 && r.overFullScale.empty(),
                  L"match volume: a clip the match didn't turn up is never reported as pushed "
                  L"over full scale", std::to_wstring(r.overFullScale.size()) + L" reported");
            (void)soft;
        }
        {
            Document d; d.init(RATE);
            auto hush = [&]() {
                auto b = std::make_shared<AudioBuffer>();
                b->sampleRate = RATE; b->channels = 1; b->samples.assign(2 * RATE, 0.0f);
                return b;
            };
            const int speak = d.addClip(L"speaks", tiltedNoise(0.1, 0.0, 2.0, 41), L"", L"add");
            const int q1 = d.addClip(L"q1", hush(), L"", L"add");
            const int q2 = d.addClip(L"q2", hush(), L"", L"add");
            const int t1 = d.project().tracks[0].id;
            d.placeClip(t1, speak, 0, L"p");
            d.placeClip(t1, q1, 2 * RATE, L"p");
            d.placeClip(t1, q2, 4 * RATE, L"p");
            const Project& p = d.project();
            check(match::matchVolume(p, match::clipToTrack(p, speak, t1), -1).failure ==
                      match::Failure::Pool,
                  L"match volume: a clip whose track-mates are all silent blames them, not it");
            check(match::matchVolume(p, match::clipToTrack(p, q1, t1), -1).failure ==
                      match::Failure::Subject,
                  L"match volume: a silent clip matched to the rest blames itself");
            const match::ClipSet all = match::trackSet(p, t1);
            check(match::matchVolume(p, all, all.indexOf(q2)).failure == match::Failure::Reference,
                  L"match volume: a silent standard is named as the problem");
            const match::VolumeResult alone = match::matchVolume(p, all, all.indexOf(speak));
            check(alone.failure == match::Failure::Alone && alone.gains.empty(),
                  L"match volume: a set with one measurable clip is not reported as matched");
            check(match::matchTimbre(p, all, -1, dsp::TimbreMatchOptions{}).failure ==
                      match::Failure::Alone,
                  L"match timbre: nor is one with one measurable clip filtered towards itself");
        }
        {
            Document d; d.init(RATE);
            // One clip at another rate at the head of a track must not exclude the
            // ones after it: the set works at the rate most of it shares.
            auto odd = tiltedNoise(0.4, 0.0, 3.0, 51); odd->sampleRate = 44100;
            const int o = d.addClip(L"odd", odd, L"", L"add");
            const int t1 = d.project().tracks[0].id;
            d.placeClip(t1, o, 0, L"p");
            for (int k = 0; k < 3; ++k) {
                const int c = d.addClip(L"c" + std::to_wstring(k),
                                        tiltedNoise(0.4, 0.3 * k, 3.0, 52 + k), L"", L"add");
                d.placeClip(t1, c, (k + 1) * 4 * RATE, L"p");
            }
            const match::ClipSet s = match::trackSet(d.project(), t1);
            const match::TimbreResult r = match::matchTimbre(d.project(), s, -1,
                                                             dsp::TimbreMatchOptions{});
            check(r.ok() && r.rate == RATE && r.mismatched == 1 && r.otherRate[0] &&
                  r.updates.size() == 3,
                  L"match timbre: a set works at the rate most of its clips share",
                  std::to_wstring(r.rate) + L" Hz, " + std::to_wstring(r.updates.size()) + L" filtered");
            check(match::matchTimbre(d.project(), s, 0, dsp::TimbreMatchOptions{}).failure ==
                      match::Failure::Reference,
                  L"match timbre: a standard at another rate is named as the problem");
        }

        // --- timbre: one clip to the rest, a standard left alone, one EQ per clip
        {
            Document d; d.init(RATE);
            const int a1 = d.addClip(L"a1", tiltedNoise(0.4, 0.0, 3.0, 11), L"", L"add");
            const int a2 = d.addClip(L"a2", tiltedNoise(0.4, 0.0, 3.0, 12), L"", L"add");
            const int br = d.addClip(L"bright", tiltedNoise(0.4, 0.6, 3.0, 13), L"", L"add");
            const dsp::TimbreMatchOptions opt;

            const match::ClipSet one = match::clipToLibrary(d.project(), br);
            const match::TimbreResult r = match::matchTimbre(d.project(), one, -1, opt);
            check(r.ok() && r.updates.size() == 1 && r.updates[0].clipId == br,
                  L"match timbre: one clip to the rest filters only that clip",
                  std::to_wstring(r.updates.size()) + L" filtered");
            check(r.before.valid() && r.before.db > 2.0 && r.after.valid() && r.after.db < 0.5,
                  L"match timbre: ...onto the others' average, and says how close it got",
                  num(r.before.db) + L" -> " + num(r.after.db) + L" dB");

            const match::ClipSet all = match::librarySet(d.project());
            const match::TimbreResult rr = match::matchTimbre(d.project(), all, all.indexOf(a1), opt);
            bool refTouched = false;
            for (const auto& u : rr.updates) if (u.clipId == a1) refTouched = true;
            check(rr.ok() && rr.updates.size() == 2 && !refTouched,
                  L"match timbre: the standard is not run through the filter at all",
                  std::to_wstring(rr.updates.size()) + L" filtered");
            check(rr.before.valid() && rr.after.valid() && rr.after.db < rr.before.db && rr.after.db < 0.5,
                  L"match timbre: a set matched to a standard ends up close to it",
                  num(rr.before.db) + L" -> " + num(rr.after.db) + L" dB");
            (void)a2;

            // One EQ curve for the whole clip: a take whose tone changes halfway
            // through still changes halfway through afterwards. The control proves
            // the measure can tell: EQ'ing each half on its own -- an EQ that followed
            // the clip along -- flattens the difference.
            auto twoTone = std::make_shared<AudioBuffer>(*tiltedNoise(0.4, 0.0, 2.0, 21));
            const auto brightHalf = tiltedNoise(0.4, 0.6, 2.0, 22);
            twoTone->samples.insert(twoTone->samples.end(), brightHalf->samples.begin(),
                                    brightHalf->samples.end());
            const int tt = d.addClip(L"two-tone", twoTone, L"", L"add");
            const match::ClipSet ts = match::clipToLibrary(d.project(), tt);
            const match::TimbreResult rt = match::matchTimbre(d.project(), ts, ts.indexOf(a1), opt);
            if (rt.ok() && rt.updates.size() == 1) {
                const AudioBuffer& outB = *rt.updates[0].heard;
                const int64_t h = 2 * RATE, e2 = 4 * RATE;
                auto halves = [&](const AudioBuffer& b) {
                    return dsp::timbreDistanceDb(dsp::computeTimbreProfile(*slice(b, 0, h)),
                                                 dsp::computeTimbreProfile(*slice(b, h, e2)));
                };
                const double dIn = halves(*twoTone), dOut = halves(outB);
                const dsp::TimbreProfile target = dsp::computeTimbreProfile(*d.project().findClip(a1)->buffer);
                auto first = timbreMatched(*slice(*twoTone, 0, h), target, opt);
                auto second = timbreMatched(*slice(*twoTone, h, e2), target, opt);
                const double dAdaptive = (first && second)
                    ? dsp::timbreDistanceDb(dsp::computeTimbreProfile(*first),
                                            dsp::computeTimbreProfile(*second)) : -1.0;
                check(dIn > 2.0 && std::fabs(dOut - dIn) < 0.3,
                      L"match timbre: one EQ for the whole clip -- a tone change inside a take survives",
                      num(dIn) + L" dB between the halves before, " + num(dOut) + L" after");
                check(dAdaptive >= 0.0 && dAdaptive < dIn / 3.0,
                      L"match timbre: (control) EQ'ing each half separately would have flattened it",
                      num(dAdaptive) + L" dB");
            } else {
                check(false, L"match timbre: one EQ for the whole clip -- a tone change inside a take survives",
                      L"the two-tone clip was not matched");
            }
        }
    }

    // ---- exporting a clip carries its volume
    // The volume is part of the edit: it is what the card plays and what a volume
    // match sets. Exporting without it hands back the clip as it was before the match.
    {
        Document d; d.init(rate);
        auto src = makeSine(rate, 1.0, 440.0);   // stereo, amplitude 0.5
        const int id = d.addClip(L"x", src, L"", L"add");
        check(d.exportAudio(id) == src,
              L"clip export: at 100% volume the clip's own audio is written, uncopied");
        d.setClipGain(id, 1.5f, L"vol");
        auto louder = d.exportAudio(id);
        double worst = 0.0;
        if (louder && louder->samples.size() == src->samples.size())
            for (size_t i = 0; i < src->samples.size(); ++i)
                worst = std::max(worst, std::fabs((double)louder->samples[i] - 1.5 * src->samples[i]));
        check(louder && louder->samples.size() == src->samples.size() && worst < 1e-6,
              L"clip export: the clip's volume is applied, so a matched volume survives export",
              L"worst error " + std::to_wstring(worst));
        auto part = d.exportAudio(id, 1000, 3000);
        check(part && part->frames() == 2000 && part->channels == 2 &&
              std::fabs(part->samples[0] - 1.5f * src->samples[2000]) < 1e-6f,
              L"clip export: a selection is that range of the clip, at the clip's volume");
        auto none = d.exportAudio(id, 5000, 5000);
        check(none && none->frames() == 0 && d.exportAudio(id + 999) == nullptr,
              L"clip export: an empty range is empty, and a missing clip is refused");
        check(d.project().findClip(id)->buffer == src,
              L"clip export: exporting leaves the clip's own audio untouched");
    }

    // ---- ids are never handed out twice in a session
    // Undo restores a whole Project, counters included; anything still holding an id
    // (the remembered matching standard) must not come to mean an unrelated clip.
    {
        Document d; d.init(rate);
        const int a = d.addClip(L"a", makeSine(rate, 0.1, 300.0), L"", L"add a");
        const int b = d.addClip(L"b", makeSine(rate, 0.1, 300.0), L"", L"add b");
        d.undo();   // b is gone again
        const int c = d.addClip(L"c", makeSine(rate, 0.1, 300.0), L"", L"add c");
        check(c != a && c != b, L"ids: a clip added after undoing another doesn't take its id",
              L"a=" + std::to_wstring(a) + L" b=" + std::to_wstring(b) + L" c=" + std::to_wstring(c));
        d.gotoHistory(0);   // all the way back, past every add
        const int e = d.addClip(L"e", makeSine(rate, 0.1, 300.0), L"", L"add e");
        const int t2 = d.addTrack();
        d.undo();
        const int t3 = d.addTrack();
        check(e != a && e != b && e != c && t3 != t2,
              L"ids: nor after jumping back through History, and tracks the same",
              L"e=" + std::to_wstring(e) + L" t2=" + std::to_wstring(t2) + L" t3=" + std::to_wstring(t3));

        // A clip added and undone before saving is still in the stored history, so a
        // project reopened from that file must not hand its id out either.
        Document s; s.init(rate);
        std::wstring proj = dir + L"\\_selftest_ids.acep";
        s.addClip(L"keep", makeSine(rate, 0.1, 300.0), L"", L"add keep");
        const int gone = s.addClip(L"gone", makeSine(rate, 0.1, 300.0), L"", L"add gone");
        s.undo();
        const bool saved = s.saveProject(proj);
        Document r;
        const bool loaded = saved && r.loadProject(proj);
        const int fresh = loaded ? r.addClip(L"new", makeSine(rate, 0.1, 300.0), L"", L"add") : -1;
        check(loaded && fresh != gone, L"ids: a reopened project doesn't reuse an id its history holds",
              L"gone=" + std::to_wstring(gone) + L" new=" + std::to_wstring(fresh));
        DeleteFileW(proj.c_str());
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

    // ---- setting a volume: one undo step when it moves, none when it doesn't
    // A click on a slider that leaves it where it was, or OK on a volume typed in
    // unchanged, is not an edit, and must not leave a do-nothing step in the history.
    {
        Document d; d.init(rate);
        const int c = d.addClip(L"c", makeSine(rate, 0.2, 300.0), L"", L"add");
        const int t = d.project().tracks[0].id;
        int s0 = 0, s1 = 0, s2 = 0, u = 0;
        d.historyCounts(s0, u);
        const bool same = !d.setClipGain(c, 1.0f, L"x") && !d.setTrackGain(t, 1.0f, L"x") &&
                          !d.setMixGain(1.0f, L"x");
        d.historyCounts(s1, u);
        check(same && s1 == s0, L"volume: setting a volume to what it already is records no step");
        const bool moved = d.setClipGain(c, 2.0f, L"clip") && d.setTrackGain(t, 0.5f, L"track") &&
                           d.setMixGain(0.25f, L"mix");
        d.historyCounts(s2, u);
        check(moved && s2 == s0 + 3 && d.undoDesc() == L"mix",
              L"volume: a clip's, a track's and the mix's volume are each one step");
        check(d.setTrackGain(t, 99.0f, L"big") && d.project().findTrack(t)->gain == kMaxClipGain &&
              !d.setMixGain(std::nanf(""), L"nan") && d.project().mixGain == 0.25f &&
              !d.setClipGain(c + 999, 0.5f, L"none"),
              L"volume: held to the limit; no volume at all, or no such clip, is refused");
        check(!d.setClipGains({ { c, std::nanf("") } }, L"nan match") && d.project().findClip(c)->gain == 2.0f,
              L"volume: a match's commit refuses no volume at all too, rather than making it +24 dB",
              std::to_wstring(d.project().findClip(c)->gain));
        d.undo(); d.undo();
        check(d.project().mixGain == 1.0f && d.project().findTrack(t)->gain == 0.5f &&
              d.project().findClip(c)->gain == 2.0f,
              L"volume: undo takes the mix volume back like any other");
    }

    // ---- the mix volume: in the mixdown, and in the project file
    {
        auto peakOf = [](const AudioBufferPtr& b) {
            float m = 0.0f;
            if (b) for (float v : b->samples) m = std::max(m, std::fabs(v));
            return m;
        };
        auto readAll = [](const std::wstring& path) {
            std::vector<char> bytes;
            if (FILE* f = _wfopen(path.c_str(), L"rb")) {
                char buf[65536]; size_t n;
                while ((n = fread(buf, 1, sizeof buf, f)) > 0) bytes.insert(bytes.end(), buf, buf + n);
                fclose(f);
            }
            return bytes;
        };
        auto holds = [](const std::vector<char>& b, const char* tag) {
            return std::search(b.begin(), b.end(), tag, tag + 4) != b.end();
        };
        auto num = [](double v) { wchar_t b[32]; swprintf(b, 32, L"%.4g", v); return std::wstring(b); };

        Document d; d.init(rate);
        const int c = d.addClip(L"c", makeSine(rate, 0.5, 440.0), L"", L"add");
        const int t = d.project().tracks[0].id;
        d.placeClip(t, c, 0, L"place");
        const float p100 = peakOf(d.renderMix());
        d.setMixGain(0.5f, L"mix");
        const float p50 = peakOf(d.renderMix());
        check(p100 > 0.3f && std::fabs(p50 - 0.5f * p100) < 1e-5f,
              L"mix volume: the mixdown is at the mix volume", num(p50) + L" of " + num(p100));
        d.setClipGain(c, 4.0f, L"loud clip");
        d.setTrackGain(t, 2.0f, L"loud track");
        const float over = peakOf(d.renderMix());
        check(std::fabs(over - p100 * 4.0f * 2.0f * 0.5f) < 1e-4f,
              L"mix volume: clip x track x mix, and not clamped, so how far past full scale can be said",
              num(over));
        check(std::fabs(peakOf(d.exportAudio(c)) - p100 * 4.0f) < 1e-4f,
              L"mix volume: a clip exported on its own is at its own volume, not the mix's");

        std::wstring proj = dir + L"\\_selftest_mix.acep";
        Document r;
        const bool loaded = d.saveProject(proj) && r.loadProject(proj);
        check(loaded && r.project().mixGain == 0.5f, L"mix volume: a saved project reopens at its mix volume");
        if (loaded) {
            r.undo(); r.undo();   // the two loud steps: back to just after "mix"
            const float atMix = r.project().mixGain;
            r.undo();             // before it
            check(atMix == 0.5f && r.project().mixGain == 1.0f,
                  L"mix volume: ...and its history holds the volume each step had",
                  num(atMix) + L" then " + num(r.project().mixGain));
        }
        // Builds from before the mix volume look for the EQ footer in the last 12 bytes
        // only, so with both sections in a file the EQs' must still be last.
        auto flat = std::make_shared<const std::vector<float>>((size_t)dsp::timbreBins(), 3.0f);
        d.applyMatch({ { c, flat, nullptr } }, {}, L"eq");
        Document r2;
        const bool both = d.saveProject(proj) && r2.loadProject(proj);
        const std::vector<char> bytes = readAll(proj);
        const bool eqLast = bytes.size() > 4 && memcmp(bytes.data() + bytes.size() - 4, "ACEQ", 4) == 0;
        check(both && eqLast && holds(bytes, "ACMX") && r2.project().mixGain == 0.5f &&
              r2.project().findClip(c) && r2.project().findClip(c)->hasEq(),
              L"mix volume: saved beside the EQs, which stay last where older builds look for them");
        // A section a later build adds after them, with a tag this build doesn't know,
        // is stepped over: what this build knows behind it is still found.
        {
            std::vector<char> grown = bytes;
            const int64_t start = (int64_t)grown.size();
            const char body[] = "ACZZ" "\x01\x02\x03\x04\x05\x06\x07\x08";
            grown.insert(grown.end(), body, body + 12);
            const char* at = reinterpret_cast<const char*>(&start);
            grown.insert(grown.end(), at, at + 8);
            grown.insert(grown.end(), { 'A', 'C', 'Z', 'Z' });
            bool wrote = false;
            if (FILE* fw = _wfopen(proj.c_str(), L"wb")) {
                wrote = fwrite(grown.data(), 1, grown.size(), fw) == grown.size();
                fclose(fw);
            }
            Document r4;
            const bool ok = wrote && r4.loadProject(proj);
            check(ok && r4.project().mixGain == 0.5f && r4.project().findClip(c) &&
                  r4.project().findClip(c)->hasEq(),
                  L"mix volume: a later build's section after the EQs is stepped over, not taken for the end");
        }
        // Saved without history, the mix volume is still the project's.
        Document r3;
        check(d.saveProject(proj, false) && r3.loadProject(proj) && r3.project().mixGain == 0.5f,
              L"mix volume: a project saved without its history keeps its mix volume");

        // A project that never had a mix volume other than 100% is written exactly as
        // before the mix volume existed: no section for it.
        {
            Document plain; plain.init(rate);
            plain.addClip(L"p", makeSine(rate, 0.1, 300.0), L"", L"add");
            const bool ok = plain.saveProject(proj);
            check(ok && !holds(readAll(proj), "ACMX"),
                  L"mix volume: a project at 100% throughout has no mix section, as earlier builds wrote it");
        }
        // A damaged section is ignored whole: read wrong, a volume could be anything,
        // and 0 would silence the project. Its count, 16 bytes from the end of a file
        // ending in it, made to disagree with its length.
        {
            Document m; m.init(rate);
            m.addClip(L"m", makeSine(rate, 0.1, 300.0), L"", L"add");
            m.setMixGain(0.5f, L"mix");
            bool wrecked = false;
            if (m.saveProject(proj, false)) {
                if (FILE* fw = _wfopen(proj.c_str(), L"r+b")) {
                    const int32_t bogus = 5;
                    wrecked = _fseeki64(fw, -16, SEEK_END) == 0 && fwrite(&bogus, 4, 1, fw) == 1;
                    fclose(fw);
                }
            }
            Document w;
            const bool wl = wrecked && w.loadProject(proj);
            check(wl && w.project().mixGain == 1.0f && w.project().library.size() == 1,
                  L"mix volume: a damaged mix section costs the mix volume, never the project",
                  !wrecked ? L"couldn't set up" : !wl ? L"didn't load" : num(w.project().mixGain));
        }
        DeleteFileW(proj.c_str());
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

        BufferSource s(buf, 0, 4800, 1.0f);
        s.render(out.data(), 480);
        const bool before = all(0.5f);
        s.setGain(0.5f);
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
        BufferSource one(buf, 0, 4800, 1.0f);
        one.setGain(0.5f);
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
        BufferSource paused(buf, 0, 4800, 1.0f);
        paused.render(out.data(), 480);
        paused.setGain(0.5f, true);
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

    // ---- a new clip cut from a take keeps the take's volume
    // Its volume is part of how the take sounds -- set by hand or by a match -- so a
    // sentence cut out of it must not come out 12 dB quieter than it played.
    {
        Document d; d.init(rate);
        auto src = makeSine(rate, 1.0, 440.0);
        const int take = d.addClip(L"take", src, L"", L"add");
        d.setClipGain(take, 4.0f, L"vol");
        const int cut = d.addClipFromRange(take, 1000, 5000, L"take (clip)", L"new clip");
        const Clip* c = d.project().findClip(cut);
        check(c && c->gain == 4.0f && c->frames() == 4000 && c->buffer &&
              c->buffer->samples[0] == src->samples[2000] && c->peaks,
              L"new clip from a selection: that range of the take, at the take's volume",
              c ? L"gain " + std::to_wstring(c->gain) : L"no clip");
        check(d.undoDesc() == L"new clip" && d.project().findClip(take)->buffer == src,
              L"new clip from a selection: one undo step, the take itself untouched");
        check(d.addClipFromRange(take, 5000, 5000, L"x", L"x") == -1 &&
              d.addClipFromRange(take + 999, 0, 10, L"x", L"x") == -1 &&
              d.undoDesc() == L"new clip",
              L"new clip from a selection: an empty range or a missing clip adds nothing");
    }

    // ---- K-weighted speech loudness (ITU-R BS.1770)
    // Volume matching measures what the ear hears as loud: a close-miked take's
    // extra low end, rumble and DC offset must not count as loudness.
    {
        double sh[5], hp[5];
        dsp::kWeighting(48000, sh, hp);
        // ITU-R BS.1770-4, tables 1 and 2 (48 kHz).
        const double specSh[5] = { 1.53512485958697, -2.69169618940638, 1.19839281085285,
                                   -1.69065929318241, 0.73248077421585 };
        const double specHp[5] = { 1.0, -2.0, 1.0, -1.99004745483398, 0.99007225036621 };
        double worst = 0.0;
        for (int i = 0; i < 5; ++i)
            worst = std::max({ worst, std::fabs(sh[i] - specSh[i]), std::fabs(hp[i] - specHp[i]) });
        check(worst < 1e-8, L"K-weighting: 48 kHz coefficients are the standard's",
              L"worst difference " + std::to_wstring(worst));
        const double g48 = dsp::kWeightingGainDb(48000, 997.0), g44 = dsp::kWeightingGainDb(44100, 997.0);
        check(std::fabs(g48 - 0.691) < 0.02 && std::fabs(g44 - 0.691) < 0.02,
              L"K-weighting: +0.691 dB at 997 Hz at 48 and 44.1 kHz alike",
              std::to_wstring(g48) + L" / " + std::to_wstring(g44) + L" dB");

        auto toneAt = [&](double hz, double amp, double dc) {
            auto b = std::make_shared<AudioBuffer>();
            b->sampleRate = rate; b->channels = 2;
            const int64_t n = rate * 2;
            b->samples.resize((size_t)n * 2);
            for (int64_t i = 0; i < n; ++i) {
                const float v = (float)(dc + amp * std::sin(2.0 * 3.14159265358979 * hz * i / rate));
                b->samples[(size_t)i * 2] = v; b->samples[(size_t)i * 2 + 1] = v;
            }
            return b;
        };
        const double hi = dsp::speechLoudness(*toneAt(4000.0, 0.3, 0.0));
        const double lo = dsp::speechLoudness(*toneAt(300.0, 0.3, 0.0));
        const double measured = 20.0 * std::log10(hi / lo);
        const double expected = dsp::kWeightingGainDb(rate, 4000.0) - dsp::kWeightingGainDb(rate, 300.0);
        check(expected > 3.0 && std::fabs(measured - expected) < 0.1,
              L"K-weighting: a 4 kHz tone measures louder than an equal 300 Hz one, by the filter's response",
              std::to_wstring(measured) + L" dB, expected " + std::to_wstring(expected));
        const double clean = dsp::speechLoudness(*toneAt(500.0, 0.3, 0.0));
        const double offset = dsp::speechLoudness(*toneAt(500.0, 0.3, 0.3));
        const double dcDb = 20.0 * std::log10(offset / clean);
        check(std::fabs(dcDb) < 0.2, L"K-weighting: a DC offset doesn't count as loudness",
              std::to_wstring(dcDb) + L" dB");
    }

    // ---- clips that share a name can be told apart in matching's lists
    {
        Document d; d.init(rate);
        const int a = d.addClip(L"take", makeSine(rate, 1.0, 300.0), L"", L"add");
        const int b = d.addClip(L"take", makeSine(rate, 1.0, 300.0), L"", L"add");
        const int c = d.addClip(L"other", makeSine(rate, 1.0, 300.0), L"", L"add");
        d.placeClip(d.project().tracks[0].id, a, rate * 3 / 2, L"p");   // 1.5 s in
        const match::ClipSet s = match::librarySet(d.project());
        const std::wstring na = s.names[(size_t)s.indexOf(a)], nb = s.names[(size_t)s.indexOf(b)];
        check(na == L"take (Track 1, 0:01.5)" && nb == L"take (library #2)" &&
              s.names[(size_t)s.indexOf(c)] == L"other",
              L"match sets: repeated names say where each clip is; unique names stay plain",
              na + L" / " + nb);
        const match::ClipSet one = match::clipToLibrary(d.project(), b);
        check(one.what == L"'take (library #2)'",
              L"match sets: ...including in what a one-clip match says it changed", one.what);
    }

    // ---- the timbre EQ is a setting on the clip, not rewritten audio
    // A match stores one curve per clip and plays the clip through it, so a later
    // match replaces the curve instead of stacking on it, edits keep it, it can come
    // off exactly, and undo, redo and the project file all carry it.
    {
        auto maxDiff = [](const AudioBuffer& x, const AudioBuffer& y) {
            if (x.samples.size() != y.samples.size()) return 1e9;
            double m = 0.0;
            for (size_t i = 0; i < x.samples.size(); ++i)
                m = std::max(m, std::fabs((double)x.samples[i] - y.samples[i]));
            return m;
        };
        auto num = [](double v) { wchar_t b[32]; swprintf(b, 32, L"%.4g", v); return std::wstring(b); };

        Document d; d.init(48000);
        const int a = d.addClip(L"ref", tiltedNoise(0.4, 0.0, 3.0, 61), L"", L"add");
        const int b = d.addClip(L"bright", tiltedNoise(0.4, 0.6, 3.0, 62), L"", L"add");
        const AudioBufferPtr bOwn = d.project().findClip(b)->buffer;
        const match::ClipSet one = match::clipToLibrary(d.project(), b);
        const match::TimbreResult r = match::matchTimbre(d.project(), one, one.indexOf(a), dsp::TimbreMatchOptions{});
        const bool got = r.ok() && r.updates.size() == 1 && r.updates[0].eq && r.updates[0].heard;
        check(got, L"timbre EQ: a match produces a curve and the clip's audio through it");
        if (got) {
            const EqCurve curve = r.updates[0].eq;
            auto again = dsp::applyEq(*bOwn, *curve);
            check(again && maxDiff(*again, *r.updates[0].heard) < 1e-5,
                  L"timbre EQ: the stored curve, applied to the clip, gives exactly what the match designed",
                  again ? num(maxDiff(*again, *r.updates[0].heard)) : L"null");

            check(d.applyMatch(r.updates, {}, L"match") && d.undoDesc() == L"match",
                  L"timbre EQ: the match is one undo step");
            const Clip* cb = d.project().findClip(b);
            check(cb->buffer == bOwn && cb->hasEq() && cb->heard() == r.updates[0].heard,
                  L"timbre EQ: the clip's own audio is left alone; it plays through the EQ");
            // (cb is not used past here: the edits below replace the library vector.)
            check(d.exportAudio(b) == cb->heard(),
                  L"timbre EQ: exporting the clip carries its EQ");

            // Matching again designs from the clip's own audio, so it lands on the
            // same curve. Designing from what it sounds like now would find almost
            // nothing left to correct, and the result would be a second EQ on top.
            const match::ClipSet one2 = match::clipToLibrary(d.project(), b);
            const match::TimbreResult r2 = match::matchTimbre(d.project(), one2, one2.indexOf(a), dsp::TimbreMatchOptions{});
            double drift = 1e9;
            if (r2.ok() && r2.updates.size() == 1 && r2.updates[0].eq) {
                drift = 0.0;
                for (size_t k = 0; k < curve->size(); ++k)
                    drift = std::max(drift, (double)std::fabs((*r2.updates[0].eq)[k] - (*curve)[k]));
            }
            check(drift < 0.05, L"timbre EQ: matching again replaces the EQ -- the same curve, not a second one on top",
                  num(drift) + L" dB apart");

            // Edits work on the clip's own audio and keep the EQ on top of it.
            auto edited = dsp::silenceRange(*bOwn, 1000, 9000);
            d.replaceClipBuffers({ { b, edited } }, L"edit");
            const Clip* ce = d.project().findClip(b);
            auto expect = dsp::applyEq(*edited, *curve);
            check(ce->buffer == edited && ce->eq == curve && expect && maxDiff(*ce->heard(), *expect) < 1e-6,
                  L"timbre EQ: an edit keeps the EQ, applied to the edited audio");
            d.undo();   // back to just the match

            const int cut = d.addClipFromRange(b, 2000, 50000, L"cut", L"cut");
            check(d.project().findClip(cut)->eq == curve,
                  L"timbre EQ: a new clip cut from an EQ'd take keeps the EQ");
            d.undo();

            // A project file carries the EQ, now and in the history.
            std::wstring proj = dir + L"\\_selftest_eq.acep";
            const bool saved = d.saveProject(proj);
            Document r3;
            const bool loaded = saved && r3.loadProject(proj);
            const Clip* lb = loaded ? r3.project().findClip(b) : nullptr;
            double curveErr = 1e9;
            if (lb && lb->eq) {
                curveErr = 0.0;
                for (size_t k = 0; k < curve->size(); ++k)
                    curveErr = std::max(curveErr, (double)std::fabs((*lb->eq)[k] - (*curve)[k]));
            }
            check(lb && curveErr == 0.0 && lb->heard() != lb->buffer &&
                      maxDiff(*lb->heard(), *r.updates[0].heard) < 1e-6,
                  L"timbre EQ: a saved project reopens with the EQ on, sounding the same",
                  lb ? num(curveErr) : L"no clip");
            if (loaded) {
                r3.undo();   // to before the match: the history's own copy of the clip
                const Clip* u = r3.project().findClip(b);
                check(u && !u->hasEq() && u->heard() == u->buffer,
                      L"timbre EQ: undo after reopening takes the EQ off");
                r3.redo(r3.defaultRedoBranch());
                const Clip* rr = r3.project().findClip(b);
                check(rr && rr->hasEq() && rr->eqBuffer && maxDiff(*rr->heard(), *r.updates[0].heard) < 1e-6,
                      L"timbre EQ: ...and redo puts it back, rendered");
            }
            // A history that can't be read must cost only the history: the EQ section
            // is found from its footer, not by reading on past a trailer whose length
            // is then unknown. Saved without history the section starts where the
            // history trailer would; so that offset, in a file *with* history, is
            // inside the trailer, and wrecking bytes there wrecks the history only.
            {
                std::wstring flatProj = dir + L"\\_selftest_eq_flat.acep";
                int64_t histStart = -1;
                if (d.saveProject(flatProj, false)) {
                    if (FILE* ff = _wfopen(flatProj.c_str(), L"rb")) {
                        _fseeki64(ff, -12, SEEK_END);
                        fread(&histStart, 8, 1, ff);
                        fclose(ff);
                    }
                }
                bool wrecked = false;
                if (histStart > 0 && d.saveProject(proj, true)) {
                    if (FILE* fw = _wfopen(proj.c_str(), L"r+b")) {
                        std::vector<unsigned char> junk(64, 0xEE);
                        wrecked = _fseeki64(fw, histStart, SEEK_SET) == 0 &&
                                  fwrite(junk.data(), 1, junk.size(), fw) == junk.size();
                        fclose(fw);
                    }
                }
                Document w;
                const bool wl = wrecked && w.loadProject(proj);
                const Clip* wb = wl ? w.project().findClip(b) : nullptr;
                check(wb && wb->hasEq() && !w.canUndo(),
                      L"timbre EQ: a project whose history can't be read keeps its clips' EQs",
                      !wrecked ? L"couldn't set up" : !wb ? L"didn't load" :
                      std::wstring(wb->hasEq() ? L"EQ kept" : L"EQ lost") + (w.canUndo() ? L", history read" : L""));
                DeleteFileW(flatProj.c_str());
            }
            DeleteFileW(proj.c_str());

            // Taking it off is exact: the clip is what it was before the match.
            check(d.applyMatch({ { b, nullptr, nullptr } }, {}, L"off") &&
                      d.project().findClip(b)->heard() == bOwn && !d.project().findClip(b)->hasEq(),
                  L"timbre EQ: removing the EQ gives back the clip's own audio, exactly");
            d.undo();
            check(d.project().findClip(b)->hasEq(), L"timbre EQ: ...and undoing that puts the EQ back");
        }

        // Volume matching hears the EQ: a flat +6 dB curve makes a clip 6 dB louder.
        Document v; v.init(48000);
        const int x = v.addClip(L"x", tiltedNoise(0.1, 0.0, 2.0, 71), L"", L"add");
        const int y = v.addClip(L"y", tiltedNoise(0.1, 0.0, 2.0, 71), L"", L"add");
        auto flat = std::make_shared<const std::vector<float>>((size_t)dsp::timbreBins(), 6.0f);
        v.applyMatch({ { y, flat, nullptr } }, {}, L"eq");
        const match::ClipSet vs = match::librarySet(v.project());
        const match::VolumeResult vr = match::matchVolume(v.project(), vs, vs.indexOf(x));
        const double diff = vr.ok() ? 20.0 * std::log10(vr.newGain[(size_t)vs.indexOf(x)] /
                                                       vr.newGain[(size_t)vs.indexOf(y)]) : 0.0;
        check(vr.ok() && std::fabs(diff - 6.0) < 0.1,
              L"timbre EQ: volume matching measures a clip through its EQ", num(diff) + L" dB");
    }

    // ---- matching from a chosen set of tracks (the dialogs' tick-list)
    {
        Document d; d.init(rate);
        const int a = d.addClip(L"a", makeSine(rate, 1.0, 300.0), L"", L"add");
        const int b = d.addClip(L"b", makeSine(rate, 1.0, 300.0), L"", L"add");
        const int c = d.addClip(L"c", makeSine(rate, 1.0, 300.0), L"", L"add");
        const int m = d.addClip(L"music", makeSine(rate, 1.0, 300.0), L"", L"add");
        const int nar = d.project().tracks[0].id;
        d.renameTrack(nar, L"Narration");
        const int pick = d.addTrack(); d.renameTrack(pick, L"Pickups");
        const int mus = d.addTrack(); d.renameTrack(mus, L"Music");
        d.placeClip(nar, a, 0, L"p"); d.placeClip(nar, b, rate, L"p");
        d.placeClip(pick, c, 0, L"p");
        d.placeClip(mus, m, 0, L"p");
        const Project& p = d.project();
        const match::ClipSet two = match::tracksSet(p, { nar, pick });
        check(two.size() == 3 && two.indexOf(m) < 0 &&
              two.label == L"the clips on tracks 'Narration' and 'Pickups' (3 clips)",
              L"match tracks: ticking two tracks of three leaves the third out", two.label);
        const match::ClipSet all = match::tracksSet(p, { mus, nar, pick });
        check(all.size() == 4 && all.ids[0] == a && all.label == L"the clips on all tracks (4 clips)",
              L"match tracks: every track ticked is all tracks, in the project's order", all.label);
        const match::ClipSet one = match::clipToTracks(p, a, { nar, pick });
        check(one.single() && one.poolCount() == 2 && one.indexOf(m) < 0 &&
              one.others == L"the other 2 clips on tracks 'Narration' and 'Pickups'",
              L"match tracks: one clip to the rest of the ticked tracks", one.others);
        check(!match::tracksSet(p, {}).usable() && !match::clipToTracks(p, a, {}).usable(),
              L"match tracks: with nothing ticked there is nothing to match");
    }

    // ---- matching timbre and volume in one step
    // The volumes have to be measured through the new EQs. With "keep loudness" off
    // an EQ moves a clip's level, so volumes measured before it would be off by that.
    {
        Document d; d.init(48000);
        const int dark = d.addClip(L"dark", tiltedNoise(0.1, 0.0, 3.0, 81), L"", L"add");
        const int bright = d.addClip(L"bright", tiltedNoise(0.3, 0.6, 3.0, 82), L"", L"add");
        dsp::TimbreMatchOptions opt; opt.preserveLoudness = false;
        const match::ClipSet s = match::librarySet(d.project());
        const match::TimbreResult r = match::matchTimbre(d.project(), s, s.indexOf(dark), opt);
        const match::VolumeResult vr = match::matchVolumeWithEq(d.project(), s, s.indexOf(dark), r.updates);
        const bool applied = r.ok() && vr.ok() && d.applyMatch(r.updates, vr.gains, L"both");
        const match::VolumeResult after = match::matchVolume(d.project(), s, s.indexOf(dark));
        check(applied && d.project().findClip(bright)->hasEq() && after.ok() && after.changed == 0,
              L"timbre and volume: volumes measured through the new EQs leave the clips matched",
              after.ok() ? std::to_wstring(after.changed) + L" still to change" : L"no result");
        d.undo();
        const Clip* b = d.project().findClip(bright);
        check(b && !b->hasEq() && b->gain == 1.0f,
              L"timbre and volume: one undo takes back both the EQ and the volume");
    }

    // ---- where the project stands in its history (said after every undo and redo)
    {
        Document d; d.init(rate);
        Document::HistoryPosition p = d.historyPosition();
        check(p.steps == 0 && p.undone == 0 && p.nextUndo.empty() && p.nextRedo.empty(),
              L"history position: a new project has no steps and nothing to undo or redo");
        d.addClip(L"a", makeSine(rate, 0.1, 300.0), L"", L"one");
        d.addClip(L"b", makeSine(rate, 0.1, 300.0), L"", L"two");
        d.addClip(L"c", makeSine(rate, 0.1, 300.0), L"", L"three");
        p = d.historyPosition();
        check(p.steps == 3 && p.undone == 0 && p.nextUndo == L"three" && p.nextRedo.empty(),
              L"history position: at the latest step, undo would take out the last edit");
        d.undo(); d.undo();
        p = d.historyPosition();
        check(p.steps == 3 && p.undone == 2 && p.nextUndo == L"one" && p.nextRedo == L"two",
              L"history position: two undos back, it counts them and names the next undo and redo",
              std::to_wstring(p.undone) + L" undone, next undo '" + p.nextUndo + L"', next redo '" + p.nextRedo + L"'");
        d.addClip(L"d", makeSine(rate, 0.1, 300.0), L"", L"branch");
        d.undo();
        p = d.historyPosition();
        check(p.redoChoices == 2 && p.undone == 1,
              L"history position: a fork says redo will ask which", std::to_wstring(p.redoChoices) + L" choices");
    }

    // ---- the EQ and the history: renders shared, not redone; degraded files
    {
        auto maxDiff = [](const AudioBuffer& x, const AudioBuffer& y) {
            if (x.samples.size() != y.samples.size()) return 1e9;
            double m = 0.0;
            for (size_t i = 0; i < x.samples.size(); ++i)
                m = std::max(m, std::fabs((double)x.samples[i] - y.samples[i]));
            return m;
        };
        auto flatEq = [](float db) {
            return std::make_shared<const std::vector<float>>((size_t)dsp::timbreBins(), db);
        };

        // A history state read back from a file has its curves but not their renders.
        // Visiting it must reuse the render the state being left already holds, for a
        // clip that is the same in both: re-filtering every EQ'd clip on every first
        // undo after reopening stalls a long project for seconds.
        {
            Document d; d.init(48000);
            const int a = d.addClip(L"a", tiltedNoise(0.2, 0.3, 2.0, 91), L"", L"add a");
            d.applyMatch({ { a, flatEq(3.0f), nullptr } }, {}, L"eq a");
            d.addClip(L"b", tiltedNoise(0.2, 0.0, 2.0, 92), L"", L"add b");
            std::wstring proj = dir + L"\\_selftest_eq_hist.acep";
            Document r;
            const bool ok = d.saveProject(proj) && r.loadProject(proj);
            const Clip* before = ok ? r.project().findClip(a) : nullptr;
            const AudioBuffer* render = before ? before->eqBuffer.get() : nullptr;
            if (ok) r.undo();   // to "eq a": a is the same clip, same curve
            const Clip* after = ok ? r.project().findClip(a) : nullptr;
            check(render && after && after->eqBuffer.get() == render,
                  L"timbre EQ: visiting a reopened history state reuses the render a clip already has");
            DeleteFileW(proj.c_str());
        }

        // A pre-rendered EQ is only taken for the audio it was rendered from.
        {
            Document d; d.init(48000);
            const int a = d.addClip(L"a", tiltedNoise(0.2, 0.0, 2.0, 93), L"", L"add");
            const AudioBufferPtr other = tiltedNoise(0.2, 0.6, 2.0, 94);   // same length
            const EqCurve curve = flatEq(-4.0f);
            const AudioBufferPtr wrong = dsp::applyEq(*other, *curve);
            d.applyMatch({ { a, curve, wrong, other } }, {}, L"eq");
            const Clip* c = d.project().findClip(a);
            auto right = dsp::applyEq(*c->buffer, *curve);
            check(c->eqBuffer != wrong && right && maxDiff(*c->heard(), *right) < 1e-6,
                  L"timbre EQ: a render made from other audio is not adopted, the clip's own is made");
        }

        // A history state stored by name only, between ones that are stored, keeps its
        // place in the EQ section: the states either side still get their own EQs.
        {
            Document d; d.init(48000);
            const int a = d.addClip(L"a", tiltedNoise(0.2, 0.0, 2.0, 95), L"", L"add a");
            const int b = d.addClip(L"b", tiltedNoise(0.2, 0.0, 2.0, 96), L"", L"add b");
            d.replaceClipBuffers({ { b, dsp::silenceRange(*d.project().findClip(b)->buffer, 0, 4000) } },
                                 L"edit b");   // what came before now refers to superseded audio
            d.applyMatch({ { a, flatEq(5.0f), nullptr } }, {}, L"eq a");
            d.renameClip(a, L"a2");
            const int64_t budget = Document::historyBudgetBytes();
            Document::setHistoryBudgetBytes(1);   // superseded audio can't be stored
            std::wstring proj = dir + L"\\_selftest_eq_nameonly.acep";
            const bool saved = d.saveProject(proj);
            const int dropped = d.lastSaveHistoryDropped();
            Document::setHistoryBudgetBytes(budget);
            Document r;
            const bool ok = saved && r.loadProject(proj);
            const bool liveEq = ok && r.project().findClip(a)->hasEq();
            if (ok) r.undo();   // "eq a": stored, with a's EQ
            const bool histEq = ok && r.project().findClip(a) && r.project().findClip(a)->hasEq();
            if (ok) r.undo();   // "edit b": stored, before the EQ
            const bool before = ok && r.project().findClip(a) && !r.project().findClip(a)->hasEq();
            check(dropped > 0 && liveEq && histEq && before && !r.canUndo(),
                  L"timbre EQ: with a history state stored by name only, the stored ones keep their EQs",
                  L"dropped " + std::to_wstring(dropped));
            DeleteFileW(proj.c_str());
        }

        // A curve of the wrong size can't be applied: dropped on load, the rest kept.
        {
            Document d; d.init(48000);
            const int a = d.addClip(L"a", tiltedNoise(0.2, 0.0, 2.0, 97), L"", L"add a");
            const int b = d.addClip(L"b", tiltedNoise(0.2, 0.0, 2.0, 98), L"", L"add b");
            d.applyMatch({ { b, flatEq(2.0f), nullptr } }, {}, L"eq b");
            d.project().findClip(a)->eq = std::make_shared<const std::vector<float>>(10, 3.0f);
            std::wstring proj = dir + L"\\_selftest_eq_badcurve.acep";
            Document r;
            const bool ok = d.saveProject(proj, false) && r.loadProject(proj);
            check(ok && !r.project().findClip(a)->hasEq() && r.project().findClip(b)->hasEq() &&
                      r.project().findClip(a)->heard() == r.project().findClip(a)->buffer,
                  L"timbre EQ: a curve of the wrong size is dropped on load; the other clips keep theirs");
            DeleteFileW(proj.c_str());
        }
    }

    // ---- matching's labels: empty tracks aren't named; times round across minutes
    {
        Document d; d.init(rate);
        const int a = d.addClip(L"take", makeSine(rate, 1.0, 300.0), L"", L"add");
        const int b = d.addClip(L"take", makeSine(rate, 1.0, 300.0), L"", L"add");
        const int nar = d.project().tracks[0].id;
        d.renameTrack(nar, L"Narration");
        d.addTrack(); d.addTrack();   // empty
        d.placeClip(nar, a, (int64_t)(59.97 * rate), L"p");
        d.placeClip(nar, b, 0, L"p");
        const match::ClipSet all = match::timelineSet(d.project());
        check(all.label == L"track 'Narration' (2 clips)",
              L"match tracks: 'all tracks' with one track holding clips names that track, not the empty ones",
              all.label);
        check(all.names[(size_t)all.indexOf(a)] == L"take (Narration, 1:00.0)" &&
              all.names[(size_t)all.indexOf(b)] == L"take (Narration, 0:00.0)",
              L"match sets: a place at 59.97 s reads 1:00.0, not 0:60.0",
              all.names[(size_t)all.indexOf(a)]);
        int steps = -1, undone = -1;
        d.undo();
        d.historyCounts(steps, undone);
        const Document::HistoryPosition hp = d.historyPosition();
        check(steps == hp.steps && undone == hp.undone && undone == 1,
              L"history position: the cheap counts agree with the full position",
              std::to_wstring(steps) + L" / " + std::to_wstring(undone));
    }

    // ---- what the app opens when started with files (launch.h)
    {
        const launch::Request r = launch::parse({ L"take 1.wav", L"--selftest", L"Show.ACEP",
                                                  L"b.mp3", L"other.acep", L"" });
        check(r.projects.size() == 2 && r.projects[0] == L"Show.ACEP" && r.projects[1] == L"other.acep" &&
              r.audio.size() == 2 && r.audio[0] == L"take 1.wav" && r.audio[1] == L"b.mp3",
              L"launch: .acep files (any case) are projects in order, other files are clips, switches skipped");
        check(!launch::isProjectPath(L".acep.wav") && launch::isProjectPath(L"x.acep") &&
              !launch::isProjectPath(L"acep") && launch::parse({}).projects.empty(),
              L"launch: the extension test");
        // A project is recognised by its contents too: reached by an 8.3 short name or
        // kept under another name, it is still a project, not audio to decode.
        const std::wstring bak = dir + L"\\_selftest_launch.acep.bak";
        const std::wstring wav = dir + L"\\_selftest_launch.wav";
        if (FILE* f = _wfopen(bak.c_str(), L"wb")) { fwrite("ACEP", 1, 4, f); fclose(f); }
        if (FILE* f = _wfopen(wav.c_str(), L"wb")) { fwrite("RIFF", 1, 4, f); fclose(f); }
        check(launch::looksLikeProject(bak) && !launch::looksLikeProject(wav) &&
              launch::looksLikeProject(dir + L"\\_selftest_missing.acep"),
              L"launch: a project is told by its contents, or by its extension when it can't be read");
        const launch::Request byContent = launch::parse({ bak, wav }, launch::looksLikeProject);
        check(byContent.projects.size() == 1 && byContent.audio.size() == 1,
              L"launch: ...and parse uses whatever test it is given");
        DeleteFileW(bak.c_str()); DeleteFileW(wav.c_str());
        check(launch::isFileArg(L"a.wav") && !launch::isFileArg(L"--selftest") && !launch::isFileArg(L""),
              L"launch: switches and empty arguments are not files");

        // A request that came in as the window closed is handed to a fresh copy on its
        // command line, and must arrive as the same files: spaces, a drive's root (a
        // trailing backslash before the closing quote), quotes, backslashes before one.
        const std::vector<std::wstring> awkward = { L"C:\\My Takes\\take 1.wav", L"D:\\",
                                                   L"say \"hi\".acep", L"x\\\\\"y", L"" };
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
        const std::wstring proj = dir + L"\\_selftest_caf\u00E9.acep";
        const std::wstring upper = dir + L"\\_SELFTEST_CAF\u00C9.ACEP";
        const std::wstring link = dir + L"\\_selftest_link.acep";
        const std::wstring other = dir + L"\\_selftest_other.acep";
        DeleteFileW(link.c_str());
        if (FILE* f = _wfopen(proj.c_str(), L"wb")) { fwrite("ACEP", 1, 4, f); fclose(f); }
        if (FILE* f = _wfopen(other.c_str(), L"wb")) { fwrite("ACEP", 1, 4, f); fclose(f); }
        const bool linked = CreateHardLinkW(link.c_str(), proj.c_str(), nullptr) != FALSE;
        check(linked && launch::sameFile(proj, link) && launch::sameFile(proj, upper) &&
                  !launch::sameFile(proj, other),
              L"launch: the open project reached by another name or case is the same file; another isn't");
        check(launch::sameFile(dir + L"\\_selftest_gone_\u00E9.acep", dir + L"\\_SELFTEST_GONE_\u00C9.ACEP") &&
                  !launch::sameFile(dir + L"\\_selftest_gone_1.acep", dir + L"\\_selftest_gone_2.acep"),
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
        const std::vector<std::wstring> files = { L"C:\\Takes\\show.acep", L"D:\\b 2.wav" };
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
        check(folders::parentOf(L"D:\\audio\\show.acep") == L"D:\\audio" &&
              folders::parentOf(L"D:\\show.acep") == L"D:\\" &&
              folders::parentOf(L"\\\\server\\share\\show.acep") == L"\\\\server\\share" &&
              folders::parentOf(L"show.acep").empty(),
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

        const std::wstring key = L"Software\\AudioClipEditorSelftest\\Folders";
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
    }

    // ---- double-click opens projects here (assoc.h), against a scratch registry
    // root so the test never touches the user's real file associations
    {
        const std::wstring top = L"Software\\AudioClipEditorSelftest";
        const std::wstring root = top + L"\\Classes";
        RegDeleteTreeW(HKEY_CURRENT_USER, top.c_str());
        const std::wstring exe = L"C:\\Apps\\Audio Clip Editor\\AudioClipEditor.exe";
        check(!assoc::projectsOpenWith(root, exe), L"assoc: nothing registered to begin with");
        check(assoc::registerProjects(root, exe) && assoc::projectsOpenWith(root, exe) &&
                  !assoc::projectsOpenWith(root, L"D:\\elsewhere\\AudioClipEditor.exe"),
              L"assoc: registering makes .acep open with this copy, and only this copy");
        check(assoc::openCommand(exe) == L"\"" + exe + L"\" \"%1\"",
              L"assoc: the open command quotes the program and the file", assoc::openCommand(exe));
        check(assoc::unregisterProjects(root) && !assoc::projectsOpenWith(root, exe),
              L"assoc: unregistering stops it");
        HKEY k = nullptr;
        const bool extGone = RegOpenKeyExW(HKEY_CURRENT_USER, (root + L"\\.acep").c_str(), 0,
                                           KEY_READ, &k) == ERROR_FILE_NOT_FOUND;
        if (k) RegCloseKey(k);
        check(extGone, L"assoc: ...and leaves no empty keys behind");

        // Another app claims .acep after we registered: unregistering must not undo
        // its claim.
        assoc::registerProjects(root, exe);
        HKEY e = nullptr;
        RegCreateKeyExW(HKEY_CURRENT_USER, (root + L"\\.acep").c_str(), 0, nullptr, 0,
                        KEY_SET_VALUE, nullptr, &e, nullptr);
        const std::wstring theirs = L"SomeOtherApp.Document";
        if (e) {
            RegSetValueExW(e, nullptr, 0, REG_SZ, (const BYTE*)theirs.c_str(),
                           (DWORD)((theirs.size() + 1) * sizeof(wchar_t)));
            RegCloseKey(e);
        }
        assoc::unregisterProjects(root);
        wchar_t buf[256]{}; DWORD size = sizeof(buf);
        const bool kept = RegGetValueW(HKEY_CURRENT_USER, (root + L"\\.acep").c_str(), nullptr,
                                       RRF_RT_REG_SZ, nullptr, buf, &size) == ERROR_SUCCESS &&
                          theirs == buf;
        HKEY pk = nullptr;
        const bool progGone = RegOpenKeyExW(HKEY_CURRENT_USER,
                                            (root + L"\\" + assoc::kProgId).c_str(), 0,
                                            KEY_READ, &pk) == ERROR_FILE_NOT_FOUND;
        if (pk) RegCloseKey(pk);
        check(kept && progGone,
              L"assoc: unregistering leaves another app's claim on .acep alone, and removes ours");

        // .acep already opened with something before we registered: unregistering
        // hands it back rather than leaving .acep with no handler. Registering twice
        // must not forget the original.
        RegDeleteTreeW(HKEY_CURRENT_USER, top.c_str());
        const std::wstring before = L"EarlierApp.Document";
        RegSetKeyValueW(HKEY_CURRENT_USER, (root + L"\\.acep").c_str(), nullptr, REG_SZ,
                        before.c_str(), (DWORD)((before.size() + 1) * sizeof(wchar_t)));
        const bool reg2 = assoc::registerProjects(root, exe) && assoc::registerProjects(root, exe);
        wchar_t iconValue[512]{}; DWORD isize = sizeof(iconValue);
        const bool iconRegistered =
            RegGetValueW(HKEY_CURRENT_USER, (root + L"\\" + assoc::kProgId + L"\\DefaultIcon").c_str(),
                         nullptr, RRF_RT_REG_SZ, nullptr, iconValue, &isize) == ERROR_SUCCESS &&
            assoc::projectIcon(exe) == iconValue;
        const bool unreg2 = assoc::unregisterProjects(root);
        wchar_t back[256]{}; DWORD bsize = sizeof(back);
        const bool restored = RegGetValueW(HKEY_CURRENT_USER, (root + L"\\.acep").c_str(), nullptr,
                                           RRF_RT_REG_SZ, nullptr, back, &bsize) == ERROR_SUCCESS &&
                              before == back;
        check(reg2 && unreg2 && restored,
              L"assoc: unregistering hands .acep back to what it opened with before", back);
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

    mfio::shutdown();
    return fail == 0 ? 0 : 1;
}
