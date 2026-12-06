#include "engine.h"
#include <windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <avrt.h>
#include <mmreg.h>
#include <ksmedia.h>
#include <wrl/client.h>
#include <initguid.h>   // so the next one defines PKEY_Device_FriendlyName here
#include <functiondiscoverykeys_devpkey.h>
#include <future>
#include <thread>
#include <mutex>
#include <atomic>
#include <algorithm>
#include <cmath>
#include <cstring>

using Microsoft::WRL::ComPtr;

// ---------------- TimelineSource ----------------
TimelineSource::TimelineSource(std::vector<TimelineSegment> segs, int64_t totalFrames)
    : segs_(std::move(segs)), gains_(new LiveGain[segs_.size()]), total_(totalFrames) {
    for (size_t i = 0; i < segs_.size(); ++i) {
        gains_[i].set(segs_[i].gain, true);   // starts at its volume, not ramping up to it
        gains_[i].begin();
    }
}

int TimelineSource::render(float* out, int frames) {
    if (pos_ >= total_) return 0;
    int n = (int)std::min<int64_t>(frames, total_ - pos_);
    std::memset(out, 0, sizeof(float) * 2 * n);
    for (size_t si = 0; si < segs_.size(); ++si) {
        const TimelineSegment& seg = segs_[si];
        LiveGain& lg = gains_[si];
        lg.begin();
        int64_t segEnd = seg.timelineStart + seg.length;
        int64_t a = std::max(pos_, seg.timelineStart);
        int64_t b = std::min<int64_t>(pos_ + n, segEnd);
        // A segment silent in this call takes a new volume at once: nothing is
        // playing that a step could click.
        if (a >= b || !seg.buf) { lg.snap(); continue; }
        const bool steady = lg.steady();
        const float flat = lg.value();
        const int ch = seg.buf->channels;
        const float* s = seg.buf->samples.data();
        const int64_t have = seg.buf->frames();
        for (int64_t p = a; p < b; ++p) {
            const int64_t into = p - seg.timelineStart;
            const int64_t src = seg.bufStart + into;
            const int oi = (int)(p - pos_);
            float g = steady ? flat : lg.next();
            // A source's sound may end before its pictures do: past it is silence.
            if (src < 0 || src >= have) continue;
            if (into < seg.fadeIn) g *= (float)(into + 1) / (float)(seg.fadeIn + 1);
            const int64_t left = seg.length - into;
            if (left <= seg.fadeOut) g *= (float)left / (float)(seg.fadeOut + 1);
            const float* fr = s + src * ch;
            out[oi * 2]     += fr[0] * g;
            out[oi * 2 + 1] += (ch > 1 ? fr[1] : fr[0]) * g;
        }
    }
    // Clamped to full scale (overlaps and volumes past 100% can go over), and how far
    // it went over noted (peak()).
    for (int i = 0; i < n * 2; ++i) {
        peak_ = std::max(peak_, std::fabs(out[i]));
        out[i] = std::max(-1.0f, std::min(1.0f, out[i]));
    }
    pos_ += n;
    return n;
}

// ---------------- PlaybackEngine ----------------
// Told by Windows when the default output device changes (headphones plugged in, a
// choice in Settings). Windows calls it on a thread of its own, which must not block,
// so it only raises the flag and wakes the audio thread, which does the moving.
class DeviceNotifier : public IMMNotificationClient {
public:
    DeviceNotifier(std::atomic<bool>* changed, HANDLE wake) : changed_(changed), wake_(wake) {}
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&refs_); }
    ULONG STDMETHODCALLTYPE Release() override {
        const LONG left = InterlockedDecrement(&refs_);
        if (left == 0) delete this;
        return (ULONG)left;
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (iid == __uuidof(IUnknown) || iid == __uuidof(IMMNotificationClient)) {
            *out = static_cast<IMMNotificationClient*>(this);
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole role, LPCWSTR) override {
        if (flow == eRender && role == eConsole) {   // the one openStream opens
            changed_->store(true);
            SetEvent(wake_);
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override { return S_OK; }
private:
    LONG refs_ = 1;
    std::atomic<bool>* changed_;
    HANDLE wake_;
};

struct PlaybackEngine::Impl {
    // The device's COM objects (and `clock` below): created, used and released on the
    // audio thread only (threadMain), which is in the multithreaded apartment.
    ComPtr<IMMDeviceEnumerator> enumr;
    ComPtr<IMMDevice> device;
    ComPtr<IAudioClient> client;
    ComPtr<IAudioRenderClient> render;
    WAVEFORMATEX* mix = nullptr;    // CoTaskMem
    HANDLE hEvent = nullptr;
    UINT32 bufferFrames = 0;

    // Registered with `enumr` for its life: raises `defaultChanged` when the default
    // output device changes. renderLoop then moves to it -- if it is another device:
    // losing the one in use raises it too, and by then the loop may already have.
    ComPtr<IMMNotificationClient> notifier;
    std::atomic<bool> defaultChanged{ false };
    // Set by reopenDevice(): renderLoop opens the default device again, even if it is
    // the one in use.
    std::atomic<bool> reopenAsked{ false };

    std::thread thread;
    std::atomic<bool> running{ false };
    // Set once by the audio thread when it has started: empty if it runs (with a device
    // or waiting for one), else why it can't. init waits on it.
    std::promise<std::wstring> opened;

    std::mutex mtx;
    // Under the lock, for deviceStatus(): whether a stream is open and on what, or why
    // not.
    PlaybackEngine::DeviceStatus status;
    // The audio thread's own copy of status.none: renderLoop waits longer for a device
    // when there is none at all, since Windows' notification says when one appears.
    bool waitingForAny = false;
    std::shared_ptr<IPlaybackSource> source;
    bool paused = true;
    bool drained = false;

    std::vector<float> mixbuf;      // stereo scratch

    // The silent clock, for when there is no device to play to (advanceSilently): the
    // QPC tick the source was last moved on at, valid while `silentArmed`.
    bool deviceless = false;        // init(.., false): never open a device
    bool silentArmed = false;
    int64_t silentLast = 0;
    std::vector<float> silentBuf;

    // The open device's format, as deviceFormatOf read it; the audio thread's alone.
    DeviceFormat fmt;

    // resampler (source/project rate -> device rate), active only when they differ
    bool rsActive = false;
    double rsRatio = 1.0;           // source frames advanced per output frame
    double rsFrac = 0.0;
    bool rsPrimed = false;
    float rsPrev[2]{ 0, 0 }, rsNext[2]{ 0, 0 };

    void resetRs() { rsPrimed = false; rsFrac = 0.0; }

    // ---- where the audio you can actually *hear* is --------------------------
    // A source's own position() is the *render* position: how many frames have
    // been pushed into the WASAPI buffer. It is wrong for a playhead in two
    // ways. It jumps forward by a whole chunk on each audio-thread wakeup rather
    // than advancing continuously, and it leads what is coming out of the
    // speakers by the whole buffer depth (~30 ms here). So the playhead both
    // stuttered and ran early.
    //
    // Instead, keep a short history mapping "device frames written" to "source
    // frames consumed", and ask IAudioClock how far the device has actually
    // played. The clock is sampled on the audio thread (it is a COM object owned
    // by this apartment, and this keeps the UI thread off it entirely) together
    // with its own QPC timestamp, so a reader can extrapolate to the present
    // moment -- without that the answer would still only change once per device
    // period and the playhead would still visibly step.
    ComPtr<IAudioClock> clock;
    UINT64 clockFreq = 0;                 // 0 when the clock is unavailable
    UINT64 clkPos = 0, clkQpc = 0;        // last clock sample (units of clockFreq / 100 ns)

    RenderTimeline heard;                 // device frames played -> source frames heard

    // Why the last position() answered what it did. Diagnostic only; written
    // under the lock by position(), read by the selftest when the playhead
    // checks fail. See "playback position" in selftest.cpp.
    mutable PlaybackEngine::PosDiag diag{};

    // Device frames played, extrapolated from the last clock sample to now.
    bool devicePlayed(int deviceRate, int64_t& out) const {
        // Nor before the first reading of a stream's clock: extrapolating from a
        // timestamp of 0 would put the device up to 100 ms ahead of anything played.
        if (clockFreq == 0 || clkQpc == 0) return false;
        double sec = (double)clkPos / (double)clockFreq;
        LARGE_INTEGER f, n;
        if (QueryPerformanceFrequency(&f) && f.QuadPart && QueryPerformanceCounter(&n)) {
            // IAudioClock reports its timestamp in 100 ns units, the counter in
            // QPF ticks.
            const double now100ns = (double)n.QuadPart * 1e7 / (double)f.QuadPart;
            // Never extrapolate backwards, and never further than one buffer:
            // if the audio thread has stalled, freezing the playhead is far
            // better than letting it run away from the sound.
            const double ahead = std::min(std::max((now100ns - (double)clkQpc) / 1e7, 0.0), 0.100);
            sec += ahead;
        }
        out = (int64_t)(sec * deviceRate);
        return true;
    }

    // Pull one stereo source frame; false when the source is drained.
    bool pullSrcFrame(float o[2]) {
        float tmp[2];
        if (!source || source->render(tmp, 1) < 1) return false;
        o[0] = tmp[0]; o[1] = tmp[1];
        return true;
    }
    // Linear-resample the source into `frames` device frames. Returns frames
    // produced; fewer than requested means the source drained.
    int renderResampled(float* out, int frames) {
        if (!rsPrimed) {
            if (!pullSrcFrame(rsPrev)) return 0;
            if (!pullSrcFrame(rsNext)) { rsNext[0] = rsPrev[0]; rsNext[1] = rsPrev[1]; }
            rsFrac = 0.0; rsPrimed = true;
        }
        int produced = 0;
        for (int i = 0; i < frames; ++i) {
            out[i * 2]     = rsPrev[0] + (float)rsFrac * (rsNext[0] - rsPrev[0]);
            out[i * 2 + 1] = rsPrev[1] + (float)rsFrac * (rsNext[1] - rsPrev[1]);
            ++produced;
            rsFrac += rsRatio;
            bool ended = false;
            while (rsFrac >= 1.0) {
                rsFrac -= 1.0;
                rsPrev[0] = rsNext[0]; rsPrev[1] = rsNext[1];
                if (!pullSrcFrame(rsNext)) { ended = true; break; }
            }
            if (ended) return produced;
        }
        return produced;
    }
};

PlaybackEngine::PlaybackEngine() = default;
PlaybackEngine::~PlaybackEngine() { shutdown(); }

bool PlaybackEngine::init(std::wstring* err, bool openDevice) {
    d_ = std::make_unique<Impl>();
    d_->deviceless = !openDevice;
    d_->hEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!d_->hEvent) {
        if (err) *err = L"Could not create the audio event.";
        shutdown();
        return false;
    }
    std::future<std::wstring> opened = d_->opened.get_future();
    d_->running = true;
    d_->thread = std::thread([this] { threadMain(); });
    // Waiting here also publishes what the thread set up (sampleRate_, the format)
    // to this one.
    const std::wstring why = opened.get();
    if (why.empty()) return true;
    if (err) *err = why;
    shutdown();
    return false;
}

std::wstring PlaybackEngine::openEnumerator() {
    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
        __uuidof(IMMDeviceEnumerator), (void**)d_->enumr.GetAddressOf());
    if (FAILED(hr)) return L"No audio device enumerator.";
    // Without it a device that goes away is still noticed (renderLoop); only a new
    // default output wouldn't be followed.
    d_->notifier.Attach(new DeviceNotifier(&d_->defaultChanged, d_->hEvent));
    if (FAILED(d_->enumr->RegisterEndpointNotificationCallback(d_->notifier.Get())))
        d_->notifier.Reset();
    return std::wstring();
}

std::wstring PlaybackEngine::openStream(bool& none) {
    none = false;
    HRESULT hr = d_->enumr->GetDefaultAudioEndpoint(eRender, eConsole, &d_->device);
    if (FAILED(hr)) {
        none = hr == E_NOTFOUND;
        return L"No default audio output device.";
    }

    hr = d_->device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
        (void**)d_->client.GetAddressOf());
    if (FAILED(hr)) return L"Could not activate audio client.";

    // Its name, for what the user is told: where the sound goes, or why it can't.
    std::wstring name;
    ComPtr<IPropertyStore> props;
    if (SUCCEEDED(d_->device->OpenPropertyStore(STGM_READ, props.GetAddressOf()))) {
        PROPVARIANT v;
        PropVariantInit(&v);
        if (SUCCEEDED(props->GetValue(PKEY_Device_FriendlyName, &v)) && v.vt == VT_LPWSTR && v.pwszVal)
            name = v.pwszVal;
        PropVariantClear(&v);
    }

    // A failure from here on is said with the device's name after it: the reason first,
    // so a toast too narrow for both keeps what went wrong.
    auto failed = [&](const std::wstring& why) {
        return name.empty() ? why : why + L" (" + name + L")";
    };

    hr = d_->client->GetMixFormat(&d_->mix);
    if (FAILED(hr)) return failed(L"Could not get the device's mix format");

    // Windows mixes in 32-bit float, so that is what a shared stream is all but always
    // given; a format this can't write is said, not written in the wrong width. The
    // format is the audio thread's alone (renderLoop), so it needs no lock.
    WAVEFORMATEX* wf = d_->mix;
    d_->fmt = deviceFormatOf(*wf);
    if (!d_->fmt.ok) return failed(L"This app can't play to its format: " + d_->fmt.problem);
    const int rate = (int)wf->nSamplesPerSec;

    REFERENCE_TIME dur = 30 * 10000; // 30 ms
    hr = d_->client->Initialize(AUDCLNT_SHAREMODE_SHARED,
        AUDCLNT_STREAMFLAGS_EVENTCALLBACK, dur, 0, wf, nullptr);
    if (FAILED(hr)) return failed(L"Could not initialize the audio client");

    // Without it renderLoop would only wake on its 200 ms timeout, far slower than the
    // 30 ms buffer drains: playback would stutter without a word.
    if (FAILED(d_->client->SetEventHandle(d_->hEvent))) return failed(L"Could not set the audio event");

    hr = d_->client->GetBufferSize(&d_->bufferFrames);
    if (FAILED(hr)) return failed(L"Could not get the buffer size");

    hr = d_->client->GetService(__uuidof(IAudioRenderClient),
        (void**)d_->render.GetAddressOf());
    if (FAILED(hr)) return failed(L"Could not get the render client");

    // Optional: without it position() falls back to the render position, which
    // is what it always used to report -- less smooth, but playback still works.
    UINT64 clockFreq = 0;
    if (SUCCEEDED(d_->client->GetService(__uuidof(IAudioClock),
                                         (void**)d_->clock.GetAddressOf()))) {
        if (FAILED(d_->clock->GetFrequency(&clockFreq))) clockFreq = 0;
    }

    d_->mixbuf.resize((size_t)d_->bufferFrames * 2);
    {
        // What the UI thread reads as well -- the rate, the resampler, the clock, the
        // heard timeline and where the sound goes -- under the lock: on a reopen it may
        // be asking right now.
        std::lock_guard<std::mutex> lk(d_->mtx);
        sampleRate_ = rate;
        d_->rsActive = (srcRate_ > 0 && srcRate_ != rate);
        d_->rsRatio = (srcRate_ > 0) ? (double)srcRate_ / (double)rate : 1.0;
        d_->resetRs();
        d_->clockFreq = clockFreq;
        d_->clkPos = d_->clkQpc = 0;
        // This device's clock starts from 0; what plays next carries on from where the
        // source is.
        d_->heard.restartDevice(d_->source ? d_->source->position() : 0);
        d_->status.open = true;
        d_->status.name = name;
    }
    if (FAILED(d_->client->Start())) return L"Could not start the audio stream.";
    return std::wstring();
}

// What the last attempt to open a stream came to, for deviceStatus(): opened, no device
// at all, or a problem with the one there is.
void PlaybackEngine::noteOpen(const std::wstring& why, bool none) {
    d_->waitingForAny = !why.empty() && none;
    std::lock_guard<std::mutex> lk(d_->mtx);
    d_->status.none = d_->waitingForAny;
    d_->status.problem = why.empty() || none ? std::wstring() : why;
}

// The endpoint id of the device a stream is open on; empty when none is.
std::wstring PlaybackEngine::currentDeviceId() {
    if (!d_->client || !d_->device) return std::wstring();
    LPWSTR id = nullptr;
    std::wstring s;
    if (SUCCEEDED(d_->device->GetId(&id)) && id) s = id;
    CoTaskMemFree(id);
    return s;
}

// Calls a callback outside the lock that guards it: it posts to the UI thread, which may
// be setting one right now.
void PlaybackEngine::fire(std::function<void()> PlaybackEngine::* which) {
    std::function<void()> cb;
    {
        std::lock_guard<std::mutex> lk(cbMtx_);
        cb = this->*which;
    }
    if (cb) cb();
}

// Undoes openStream, however far it got.
void PlaybackEngine::closeStream() {
    {
        // The playhead stops following this device's clock (position() falls back to
        // the render position) until another is open.
        std::lock_guard<std::mutex> lk(d_->mtx);
        d_->clockFreq = 0;
        d_->status.open = false;
        d_->status.name.clear();
        // A device that played: the silent clock takes over from here afresh -- its last
        // tick, from before the device, would make up the whole time it played at once.
        // (Without one -- a retry while none will open -- the silent clock runs on.)
        if (d_->client) d_->silentArmed = false;
    }
    if (d_->client) d_->client->Stop();
    d_->clock.Reset();
    d_->render.Reset();
    d_->client.Reset();
    d_->device.Reset();
    if (d_->mix) { CoTaskMemFree(d_->mix); d_->mix = nullptr; }
}

void PlaybackEngine::closeEnumerator() {
    if (d_->enumr && d_->notifier) d_->enumr->UnregisterEndpointNotificationCallback(d_->notifier.Get());
    d_->notifier.Reset();
    d_->enumr.Reset();
}

// Play on whatever the default output is now. If there is none (the last device just
// went away, or there was none to begin with), or it won't open, the stream stays closed
// and renderLoop tries again when it next wakes. The device callback hears only of a
// change of device: another, none, or one again -- not of the same one reopened (a
// format change, the audio service restarting), nor of each retry while there is none.
void PlaybackEngine::reopenStream() {
    const std::wstring before = currentDeviceId();
    if (d_->client) keepHeardPosition();
    closeStream();
    bool none = false;
    const std::wstring why = openStream(none);
    if (!why.empty()) closeStream();
    noteOpen(why, none);
    if (currentDeviceId() != before) fire(&PlaybackEngine::deviceCb_);
}

// Before the stream goes: put the source back to what has actually been heard. The
// audio still queued in the old device's buffer (up to a buffer's worth; the selftest
// measures about 50 ms) is then played on the new one instead of being skipped, and the
// playhead doesn't jump ahead by it. Where the old device has got to is asked fresh if it
// still answers (a new default, reopenDevice); if it has gone, its last reading is taken
// as it stands -- it stopped playing when it went, so extrapolating past that reading
// would overshoot the queued audio and skip it after all.
void PlaybackEngine::keepHeardPosition() {
    UINT64 cp = 0, cq = 0;
    const bool fresh = d_->clock && SUCCEEDED(d_->clock->GetPosition(&cp, &cq));
    std::lock_guard<std::mutex> lk(d_->mtx);
    if (!d_->source || d_->drained || d_->clockFreq == 0) return;
    if (!fresh && d_->clkQpc == 0) return;   // no reading at all
    const UINT64 played = fresh ? cp : d_->clkPos;
    const int64_t devPlayed = (int64_t)((double)played / (double)d_->clockFreq * (double)sampleRate_);
    const int64_t heardPos =
        std::max<int64_t>(0, std::min(d_->heard.sourceAt(devPlayed), d_->source->position()));
    d_->source->seek(heardPos);
    d_->resetRs();
    d_->heard.reset(heardPos);
}

// Whether the stream plays to what is the default output now.
bool PlaybackEngine::onDefaultDevice() {
    if (!d_->device) return false;
    ComPtr<IMMDevice> current;
    if (FAILED(d_->enumr->GetDefaultAudioEndpoint(eRender, eConsole, current.GetAddressOf()))) return false;
    LPWSTR a = nullptr, b = nullptr;
    const bool same = SUCCEEDED(current->GetId(&a)) && SUCCEEDED(d_->device->GetId(&b)) && wcscmp(a, b) == 0;
    CoTaskMemFree(a);
    CoTaskMemFree(b);
    return same;
}

void PlaybackEngine::reopenDevice() {
    if (!d_) return;
    d_->reopenAsked = true;
    SetEvent(d_->hEvent);
}

void PlaybackEngine::noteDefaultChanged() {
    if (!d_) return;
    d_->defaultChanged = true;
    SetEvent(d_->hEvent);
}

PlaybackEngine::DeviceStatus PlaybackEngine::deviceStatus() const {
    if (!d_) return DeviceStatus{};
    std::lock_guard<std::mutex> lk(d_->mtx);
    return d_->status;
}

bool PlaybackEngine::hasDevice() const {
    if (!d_) return false;
    std::lock_guard<std::mutex> lk(d_->mtx);
    return d_->status.open;
}

void PlaybackEngine::setEndCallback(std::function<void()> cb) {
    std::lock_guard<std::mutex> lk(cbMtx_);
    endCb_ = std::move(cb);
}

void PlaybackEngine::setDeviceCallback(std::function<void()> cb) {
    std::lock_guard<std::mutex> lk(cbMtx_);
    deviceCb_ = std::move(cb);
}

void PlaybackEngine::setSourceRate(int rate) {
    if (!d_) { srcRate_ = rate; return; }   // no audio thread yet, or none any more
    std::lock_guard<std::mutex> lk(d_->mtx);
    srcRate_ = rate;
    const int dev = sampleRate_;
    d_->rsActive = (rate > 0 && rate != dev);
    d_->rsRatio = (rate > 0) ? (double)rate / (double)dev : 1.0;
    d_->resetRs();
}

void PlaybackEngine::shutdown() {
    if (!d_) return;
    d_->running = false;
    if (d_->hEvent) SetEvent(d_->hEvent);
    if (d_->thread.joinable()) d_->thread.join();   // which closes the device, on that thread
    if (d_->hEvent) CloseHandle(d_->hEvent);
    d_.reset();
}

DeviceFormat deviceFormatOf(const WAVEFORMATEX& wf) {
    DeviceFormat f;
    f.channels = wf.nChannels;
    f.bits = wf.wBitsPerSample;
    bool pcm = false;
    wchar_t why[160] = L"";
    if (wf.wFormatTag == WAVE_FORMAT_IEEE_FLOAT) {
        f.isFloat = true;
    } else if (wf.wFormatTag == WAVE_FORMAT_PCM) {
        pcm = true;
    } else if (wf.wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
        // Its SubFormat lies past the plain header; one too short to hold it is not
        // read beyond its end.
        if (wf.cbSize < sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX)) {
            swprintf(why, 160, L"an extensible format description %u bytes short",
                     (unsigned)(sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX) - wf.cbSize));
        } else {
            const auto& ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE&>(wf);
            f.isFloat = ext.SubFormat == KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;
            pcm = ext.SubFormat == KSDATAFORMAT_SUBTYPE_PCM;
            if (!f.isFloat && !pcm)
                swprintf(why, 160, L"its samples are neither PCM nor float (subformat %08lX)",
                         (unsigned long)ext.SubFormat.Data1);
        }
    }
    if (why[0])
        ;   // said above
    else if (!f.isFloat && !pcm)
        swprintf(why, 160, L"its samples are neither PCM nor float (format tag %u)", (unsigned)wf.wFormatTag);
    else if (f.isFloat ? f.bits != 32 : (f.bits != 16 && f.bits != 24 && f.bits != 32))
        swprintf(why, 160, L"%d-bit %s samples", f.bits, f.isFloat ? L"float" : L"integer");
    else if (f.channels < 1)
        swprintf(why, 160, L"no channels");
    else if (wf.nBlockAlign != f.channels * (f.bits / 8))
        swprintf(why, 160, L"%u-byte frames, where %d channels of %d-bit samples take %d",
                 (unsigned)wf.nBlockAlign, f.channels, f.bits, f.channels * (f.bits / 8));
    f.problem = why;
    f.ok = f.problem.empty();
    return f;
}

bool writeDeviceFrames(void* dst, const float* stereo, int frames, const DeviceFormat& f) {
    if (!f.ok) return false;
    const int dch = f.channels, bits = f.bits;
    const bool isFloat = f.isFloat;
    auto sampleFor = [&](int i, int c) {
        const float l = stereo[i * 2], r = stereo[i * 2 + 1];
        return (dch == 1) ? 0.5f * (l + r) : (c == 0 ? l : c == 1 ? r : 0.0f);
    };
    auto clamp = [](float v) { return std::max(-1.0f, std::min(1.0f, v)); };
    // Each width is matched here too, not taken on trust from `ok`: a width this has no
    // branch for is written nothing, rather than written in another's.
    if (isFloat && bits == 32) {
        float* o = (float*)dst;
        for (int i = 0; i < frames; ++i)
            for (int c = 0; c < dch; ++c) o[i * dch + c] = sampleFor(i, c);
    } else if (isFloat) {
        return false;
    } else if (bits == 16) {
        int16_t* o = (int16_t*)dst;
        for (int i = 0; i < frames; ++i)
            for (int c = 0; c < dch; ++c) o[i * dch + c] = (int16_t)lrintf(clamp(sampleFor(i, c)) * 32767.0f);
    } else if (bits == 24) {
        // Packed: three bytes a sample, little-endian.
        uint8_t* o = (uint8_t*)dst;
        for (int i = 0; i < frames; ++i)
            for (int c = 0; c < dch; ++c) {
                const int32_t q = (int32_t)lrintf(clamp(sampleFor(i, c)) * 8388607.0f);
                uint8_t* s = o + ((size_t)i * dch + c) * 3;
                s[0] = (uint8_t)(q & 0xFF); s[1] = (uint8_t)((q >> 8) & 0xFF); s[2] = (uint8_t)((q >> 16) & 0xFF);
            }
    } else if (bits == 32) {
        int32_t* o = (int32_t*)dst;
        for (int i = 0; i < frames; ++i)
            for (int c = 0; c < dch; ++c) o[i * dch + c] = (int32_t)llrint((double)clamp(sampleFor(i, c)) * 2147483647.0);
    } else {
        return false;
    }
    return true;
}

void PlaybackEngine::threadMain() {
    const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const std::wstring why = SUCCEEDED(co) ? openEnumerator() : L"COM could not start on the audio thread.";
    // No output device, or one that won't open, isn't fatal: renderLoop waits for one
    // (and the notifier says when a new one appears). deviceStatus() tells which.
    if (why.empty() && d_->deviceless) {
        noteOpen(L"No default audio output device.", true);
    } else if (why.empty()) {
        bool none = false;
        const std::wstring failed = openStream(none);
        if (!failed.empty()) closeStream();
        noteOpen(failed, none);
    }
    const bool started = why.empty();
    d_->opened.set_value(why);   // init returns now
    if (started) {
        DWORD taskIndex = 0;
        HANDLE hTask = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIndex);
        renderLoop();
        if (hTask) AvRevertMmThreadCharacteristics(hTask);
    }
    closeStream();
    closeEnumerator();
    if (SUCCEEDED(co)) CoUninitialize();
}

// Whether `hr` says the stream's device is gone for good -- unplugged, disabled, or the
// audio service restarted -- so only a new stream on the default device will play.
static bool streamLost(HRESULT hr) {
    return hr == AUDCLNT_E_DEVICE_INVALIDATED || hr == AUDCLNT_E_SERVICE_NOT_RUNNING
#ifdef AUDCLNT_E_RESOURCES_INVALIDATED
        || hr == AUDCLNT_E_RESOURCES_INVALIDATED
#endif
        ;
}

void PlaybackEngine::advanceSilently() {
    bool endReached = false;
    {
        std::lock_guard<std::mutex> lk(d_->mtx);
        if (!d_->source || d_->paused || d_->drained) { d_->silentArmed = false; return; }
        LARGE_INTEGER now{}, f{};
        QueryPerformanceCounter(&now);
        QueryPerformanceFrequency(&f);
        if (!d_->silentArmed || f.QuadPart <= 0) { d_->silentArmed = true; d_->silentLast = now.QuadPart; return; }
        const int rate = srcRate_ > 0 ? srcRate_ : sampleRate_.load();
        int64_t want = (now.QuadPart - d_->silentLast) * rate / f.QuadPart;
        if (want <= 0) return;
        if (want > rate) {
            // A stall of more than a second (the machine asleep) isn't made up in a rush.
            want = rate;
            d_->silentLast = now.QuadPart;
        } else {
            d_->silentLast += want * f.QuadPart / rate;
        }
        d_->silentBuf.resize(2 * 4800);
        int64_t done = 0;
        while (done < want) {
            const int n = (int)std::min<int64_t>(4800, want - done);
            const int got = d_->source->render(d_->silentBuf.data(), n);
            done += got;
            if (got < n) { d_->drained = true; endReached = true; break; }
        }
        // Nothing was handed to a device: what is heard is what was rendered.
        d_->heard.reset(d_->source->position());
    }
    if (endReached) fire(&PlaybackEngine::endCb_);
}

void PlaybackEngine::renderLoop() {
    ULONGLONG lastTry = GetTickCount64();
    while (d_->running) {
        // A timeout isn't skipped: a device that has gone away stops signalling, and
        // asking the client is how that is found out. Without a stream, a device is
        // tried again now and then: with none at all, Windows' notification wakes the
        // loop when one appears, so only every 5 s besides; one that is there but won't
        // open (another program holding it exclusively) every second. Meanwhile a
        // playing source moves on in silence, woken every 10 ms (advanceSilently).
        const DWORD retry = d_->waitingForAny && d_->notifier ? 5000 : 1000;
        bool silentPlay = false;
        if (!d_->client) {
            std::lock_guard<std::mutex> lk(d_->mtx);
            silentPlay = d_->source && !d_->paused && !d_->drained;
        }
        const DWORD wait = d_->client ? 200 : (silentPlay ? 10 : retry);
        WaitForSingleObject(d_->hEvent, wait);
        if (!d_->running) break;
        const bool asked = d_->reopenAsked.exchange(false);
        const bool changed = d_->defaultChanged.exchange(false);
        if (!d_->client) {
            advanceSilently();
            const ULONGLONG now = GetTickCount64();
            if (!d_->deviceless && (asked || changed || now - lastTry >= retry)) {
                lastTry = now;
                reopenStream();
            }
            continue;
        }
        if (asked || (changed && !onDefaultDevice())) { reopenStream(); continue; }

        UINT32 padding = 0;
        HRESULT hr = d_->client->GetCurrentPadding(&padding);
        if (streamLost(hr)) { reopenStream(); continue; }
        if (FAILED(hr)) continue;
        UINT32 avail = d_->bufferFrames - padding;
        if (avail == 0) continue;

        BYTE* pData = nullptr;
        hr = d_->render->GetBuffer(avail, &pData);
        if (streamLost(hr)) { reopenStream(); continue; }
        if (FAILED(hr)) continue;

        bool endReached = false, silent = false;
        int produced = 0;
        {
            std::lock_guard<std::mutex> lk(d_->mtx);
            // Sample the clock next to the write it will be compared against, and
            // on this thread: the UI thread then never touches the COM object.
            if (d_->clockFreq) {
                UINT64 cp = 0, cq = 0;
                if (SUCCEEDED(d_->clock->GetPosition(&cp, &cq))) { d_->clkPos = cp; d_->clkQpc = cq; }
            }
            const int64_t srcBefore = d_->source ? d_->source->position() : 0;
            // A format that can't be written was refused when the device was opened.
            // Were one to get here regardless, nothing is taken from the source -- the
            // playhead holds, as for a device that is not there -- and the buffer is let
            // go as silence, never as whatever it held.
            if (d_->fmt.ok && d_->source && !d_->paused && !d_->drained) {
                produced = d_->rsActive ? d_->renderResampled(d_->mixbuf.data(), (int)avail)
                                        : d_->source->render(d_->mixbuf.data(), (int)avail);
                if (produced < (int)avail) {
                    // zero the tail
                    std::memset(d_->mixbuf.data() + produced * 2, 0,
                                sizeof(float) * 2 * (avail - produced));
                    d_->drained = true;
                    endReached = true;
                }
            } else {
                std::memset(d_->mixbuf.data(), 0, sizeof(float) * 2 * avail);
            }
            silent = !writeDeviceFrames(pData, d_->mixbuf.data(), (int)avail, d_->fmt);
            const int64_t srcAfter = d_->source ? d_->source->position() : srcBefore;
            d_->heard.push((int32_t)avail, (int32_t)(srcAfter - srcBefore), srcAfter);
        }
        d_->render->ReleaseBuffer(avail, silent ? AUDCLNT_BUFFERFLAGS_SILENT : 0);

        if (endReached) fire(&PlaybackEngine::endCb_);
    }
}

void PlaybackEngine::play(std::shared_ptr<IPlaybackSource> src, int64_t startFrame) {
    if (!d_) return;
    std::lock_guard<std::mutex> lk(d_->mtx);
    d_->source = std::move(src);
    if (d_->source) d_->source->seek(startFrame);
    d_->paused = false;
    d_->drained = false;
    d_->silentArmed = false;
    d_->resetRs();
    d_->heard.reset(d_->source ? d_->source->position() : 0);
    // Wakes the audio thread, which without a device may be waiting seconds for one:
    // the silent clock starts now. With a device it is just one more look at the buffer.
    SetEvent(d_->hEvent);
}
void PlaybackEngine::pause() {
    if (!d_) return;
    std::lock_guard<std::mutex> lk(d_->mtx);
    d_->paused = true;
}
void PlaybackEngine::resume() {
    if (!d_) return;
    std::lock_guard<std::mutex> lk(d_->mtx);
    if (d_->source && !d_->drained) d_->paused = false;
    d_->silentArmed = false;
    SetEvent(d_->hEvent);   // as play()
}
void PlaybackEngine::stop() {
    if (!d_) return;
    std::lock_guard<std::mutex> lk(d_->mtx);
    d_->source.reset();
    d_->paused = true;
    d_->drained = false;
    d_->resetRs();
    d_->heard.reset(0);
}
void PlaybackEngine::seek(int64_t frame) {
    if (!d_) return;
    std::lock_guard<std::mutex> lk(d_->mtx);
    if (d_->source) {
        d_->source->seek(frame);
        d_->drained = false;
        d_->silentArmed = false;
        d_->resetRs();
        d_->heard.reset(d_->source->position());
    }
}
bool PlaybackEngine::isPlaying() const {
    if (!d_) return false;
    std::lock_guard<std::mutex> lk(d_->mtx);
    return d_->source && !d_->paused && !d_->drained;
}
bool PlaybackEngine::isPaused() const {
    if (!d_) return false;
    std::lock_guard<std::mutex> lk(d_->mtx);
    return d_->source && d_->paused;
}
bool PlaybackEngine::hasSource() const {
    if (!d_) return false;
    std::lock_guard<std::mutex> lk(d_->mtx);
    return (bool)d_->source;
}
int64_t PlaybackEngine::position() const {
    if (!d_) return 0;
    std::lock_guard<std::mutex> lk(d_->mtx);
    if (!d_->source) return 0;
    const int64_t rendered = d_->source->position();
    int64_t devPlayed = 0;
    if (!d_->devicePlayed(sampleRate_, devPlayed)) return rendered;
    // Never report past what has been rendered: the extrapolation is a
    // prediction, and overshooting would let the playhead run off the end.
    const int64_t heard = d_->heard.sourceAt(devPlayed);
    d_->diag.devPlayed = devPlayed;
    d_->diag.heard = heard;
    d_->diag.rendered = rendered;
    d_->diag.recCount = d_->heard.recCount;
    const RenderTimeline::Write& nw =
        d_->heard.recs[(d_->heard.recHead - 1 + RenderTimeline::kRecs) % RenderTimeline::kRecs];
    d_->diag.devEnd = nw.devEnd;
    d_->diag.drained = devPlayed >= nw.devEnd;
    d_->diag.clamped = heard > rendered;
    return std::max<int64_t>(0, std::min(heard, rendered));
}
PlaybackEngine::PosDiag PlaybackEngine::posDiag() const {
    if (!d_) return PosDiag{};
    std::lock_guard<std::mutex> lk(d_->mtx);
    return d_->diag;
}
int64_t PlaybackEngine::total() const {
    if (!d_) return 0;
    std::lock_guard<std::mutex> lk(d_->mtx);
    return d_->source ? d_->source->total() : 0;
}
