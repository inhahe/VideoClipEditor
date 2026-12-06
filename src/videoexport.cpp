#include "videoexport.h"
#include "encoder.h"
#include "timebase.h"
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <codecapi.h>
#include <objbase.h>
#include <wrl/client.h>
#include <algorithm>
#include <cmath>
#include <cstring>

using Microsoft::WRL::ComPtr;

namespace vexport {

int suggestedKbps(int width, int height, int fpsNum, int fpsDen, int quality) {
    static const double bpp[] = { 0.07, 0.12, 0.2 };
    const double fps = (fpsNum > 0 && fpsDen > 0) ? (double)fpsNum / fpsDen : 30.0;
    const double kbps = width * (double)height * fps * bpp[std::max(0, std::min(2, quality))] / 1000.0;
    // Round to a figure people would type, within what H.264 levels allow.
    int k = (int)std::lround(kbps / 500.0) * 500;
    return std::max(1000, std::min(150000, k));
}

void fitEncoder(int& w, int& h) {
    w = std::max(2, w); h = std::max(2, h);
    auto fits = [](int a, int b) {
        return a <= 4096 && b <= 4096 && (int64_t)((a + 15) / 16) * ((b + 15) / 16) <= 36864;
    };
    if (fits(w & ~1, h & ~1)) { w &= ~1; h &= ~1; return; }
    // Scaled to the nearer limit, then down in small steps until the even sizes fit.
    double s = std::min({ 4096.0 / w, 4096.0 / h, std::sqrt(36864.0 * 256.0 / ((double)w * h)) });
    for (;; s *= 0.995) {
        const int a = std::max(2, (int)(w * s) & ~1), b = std::max(2, (int)(h * s) & ~1);
        if (fits(a, b)) { w = a; h = b; return; }
    }
}

// ---------------------------------------------------------------- VideoWriter
struct VideoWriter::Impl {
    ComPtr<IMFSinkWriter> w;
    DWORD vs = 0, as = 0;
    Options o;
    std::wstring path;               // where the file goes
    std::wstring tmp;                // where it is written until finished: its scratch file
    std::vector<int16_t> pcm;

    bool tryOpen(bool hardware, bool profile, std::wstring* err) {
        w.Reset();
        ComPtr<IMFAttributes> a;
        MFCreateAttributes(&a, 3);
        a->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, hardware ? TRUE : FALSE);
        a->SetGUID(MF_TRANSCODE_CONTAINERTYPE, MFTranscodeContainerType_MPEG4);
        HRESULT hr = MFCreateSinkWriterFromURL(tmp.c_str(), nullptr, a.Get(), &w);
        if (FAILED(hr)) {
            if (err) *err = L"The file can't be created there (is the folder writable, or the file open elsewhere?).";
            return false;
        }
        ComPtr<IMFMediaType> vo, vi;
        MFCreateMediaType(&vo);
        vo->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        vo->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
        vo->SetUINT32(MF_MT_AVG_BITRATE, (UINT32)std::max(100, o.videoKbps) * 1000u);
        vo->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        MFSetAttributeSize(vo.Get(), MF_MT_FRAME_SIZE, (UINT32)o.width, (UINT32)o.height);
        MFSetAttributeRatio(vo.Get(), MF_MT_FRAME_RATE, (UINT32)o.fpsNum, (UINT32)o.fpsDen);
        MFSetAttributeRatio(vo.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        if (profile) vo->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_High);
        if (o.keyframeSpacing > 0) vo->SetUINT32(MF_MT_MAX_KEYFRAME_SPACING, (UINT32)o.keyframeSpacing);
        if (FAILED(w->AddStream(vo.Get(), &vs))) {
            if (err) *err = L"Windows' H.264 encoder won't take this size or frame rate.";
            return false;
        }
        MFCreateMediaType(&vi);
        vi->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        vi->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
        vi->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        MFSetAttributeSize(vi.Get(), MF_MT_FRAME_SIZE, (UINT32)o.width, (UINT32)o.height);
        MFSetAttributeRatio(vi.Get(), MF_MT_FRAME_RATE, (UINT32)o.fpsNum, (UINT32)o.fpsDen);
        MFSetAttributeRatio(vi.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        // Top-down rows, as the frames are kept (a positive stride); RGB in Media
        // Foundation is otherwise taken as bottom-up, and the video comes out upside down.
        vi->SetUINT32(MF_MT_DEFAULT_STRIDE, (UINT32)(o.width * 4));
        if (FAILED(w->SetInputMediaType(vs, vi.Get(), nullptr))) {
            if (err) *err = L"The H.264 encoder won't take pictures in this size.";
            return false;
        }
        if (o.audio) {
            ComPtr<IMFMediaType> ao, ai;
            MFCreateMediaType(&ao);
            ao->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
            ao->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
            ao->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
            ao->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, 48000);
            ao->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
            static const int kRates[] = { 96, 128, 160, 192 };
            int kb = 192;
            for (int r : kRates) if (o.audioKbps >= r) kb = r;
            if (o.audioKbps < 96) kb = 96;
            ao->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, (UINT32)kb * 125u);
            if (FAILED(w->AddStream(ao.Get(), &as))) {
                if (err) *err = L"Windows' AAC encoder isn't available.";
                return false;
            }
            MFCreateMediaType(&ai);
            ai->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
            ai->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
            ai->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
            ai->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, 48000);
            ai->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
            ai->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, 4);
            ai->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 48000 * 4);
            if (FAILED(w->SetInputMediaType(as, ai.Get(), nullptr))) {
                if (err) *err = L"The AAC encoder won't take the sound.";
                return false;
            }
        }
        if (FAILED(w->BeginWriting())) {
            if (err) *err = L"The encoder couldn't be started.";
            return false;
        }
        return true;
    }
};

VideoWriter::VideoWriter() : d_(std::make_unique<Impl>()) {}
VideoWriter::~VideoWriter() = default;

bool VideoWriter::open(const std::wstring& path, const Options& o, std::wstring* err) {
    d_->o = o;
    d_->o.width = std::max(2, o.width & ~1);
    d_->o.height = std::max(2, o.height & ~1);
    if (d_->o.fpsNum <= 0 || d_->o.fpsDen <= 0) { d_->o.fpsNum = 30; d_->o.fpsDen = 1; }
    d_->path = path;
    d_->tmp = mfio::exportScratch(path);
    // The graphics card's encoder first; then, if it won't have this, Windows' own --
    // with the High profile, then without (an encoder that refuses a profile has
    // refused only that).
    std::wstring e;
    if (d_->tryOpen(true, true, &e) || d_->tryOpen(false, true, &e) || d_->tryOpen(false, false, &e))
        return true;
    d_->w.Reset();
    DeleteFileW(d_->tmp.c_str());
    if (err) *err = e;
    return false;
}

bool VideoWriter::writeVideo(const uint32_t* px, int64_t timeHns, int64_t durHns) {
    if (!d_->w) return false;
    const DWORD bytes = (DWORD)d_->o.width * d_->o.height * 4;
    ComPtr<IMFMediaBuffer> b;
    ComPtr<IMFSample> s;
    if (FAILED(MFCreateMemoryBuffer(bytes, &b))) return false;
    BYTE* p = nullptr;
    if (FAILED(b->Lock(&p, nullptr, nullptr))) return false;
    std::memcpy(p, px, bytes);
    b->Unlock();
    b->SetCurrentLength(bytes);
    if (FAILED(MFCreateSample(&s))) return false;
    s->AddBuffer(b.Get());
    s->SetSampleTime(timeHns);
    s->SetSampleDuration(durHns);
    return SUCCEEDED(d_->w->WriteSample(d_->vs, s.Get()));
}

bool VideoWriter::writeAudio(const float* stereo, int frames, int64_t timeHns) {
    if (!d_->w || !d_->o.audio || frames <= 0) return d_->w != nullptr;
    d_->pcm.resize((size_t)frames * 2);
    for (size_t i = 0; i < d_->pcm.size(); ++i) {
        const float v = std::max(-1.0f, std::min(1.0f, stereo[i]));
        d_->pcm[i] = (int16_t)std::lround(v * 32767.0f);
    }
    const DWORD bytes = (DWORD)frames * 4;
    ComPtr<IMFMediaBuffer> b;
    ComPtr<IMFSample> s;
    if (FAILED(MFCreateMemoryBuffer(bytes, &b))) return false;
    BYTE* p = nullptr;
    if (FAILED(b->Lock(&p, nullptr, nullptr))) return false;
    std::memcpy(p, d_->pcm.data(), bytes);
    b->Unlock();
    b->SetCurrentLength(bytes);
    if (FAILED(MFCreateSample(&s))) return false;
    s->AddBuffer(b.Get());
    s->SetSampleTime(timeHns);
    s->SetSampleDuration((LONGLONG)frames * 10000000LL / 48000);
    return SUCCEEDED(d_->w->WriteSample(d_->as, s.Get()));
}

bool VideoWriter::finish(std::wstring* err, std::wstring* keptAs) {
    if (!d_->w) return false;
    const HRESULT hr = d_->w->Finalize();
    d_->w.Reset();
    if (FAILED(hr)) {
        if (err) *err = L"The file couldn't be finished (is the disk full?).";
        DeleteFileW(d_->tmp.c_str());
        return false;
    }
    return mfio::finishExport(d_->tmp, d_->path, keptAs, err);
}

void VideoWriter::abandon() {
    if (!d_->w) return;
    d_->w.Reset();   // the sink writer closes its file when released
    DeleteFileW(d_->tmp.c_str());
}

// ---------------------------------------------------------------- render
// The picture size an export writes: even, as the encoder works in 2x2 blocks.
static void frameSize(const Options& o, int& W, int& H) { W = std::max(2, o.width & ~1); H = std::max(2, o.height & ~1); }

std::map<int, std::wstring> unreadablePictures(const Job& job, const std::atomic<bool>* cancel,
                                               std::atomic<double>* progress) {
    int W, H;
    frameSize(job.opts, W, H);
    std::vector<int> ids;
    for (const plan::VideoSpan& s : job.video)
        if (std::find(ids.begin(), ids.end(), s.sourceId) == ids.end()) ids.push_back(s.sourceId);
    std::map<int, std::wstring> out;
    for (size_t i = 0; i < ids.size(); ++i) {
        if (cancel && cancel->load()) break;
        auto p = job.paths.find(ids[i]);
        media::Reader rd;
        std::wstring why;
        if (p == job.paths.end()) out[ids[i]] = L"Its file isn't known.";
        else if (!rd.open(p->second, W, H, &why, true)) out[ids[i]] = why.empty() ? L"It can't be decoded." : why;
        if (progress) progress->store((double)(i + 1) / (double)ids.size());
    }
    return out;
}

bool render(const Job& job, const std::atomic<bool>* cancel, std::atomic<double>* progress,
            std::wstring* err, Report* report) {
    const Options& o = job.opts;
    if (job.length <= 0) { if (err) *err = L"There is nothing to export."; return false; }
    VideoWriter vw;
    if (!vw.open(job.path, o, err)) return false;
    int W, H;
    frameSize(o, W, H);
    const int num = o.fpsNum > 0 ? o.fpsNum : 30, den = o.fpsDen > 0 ? o.fpsDen : 1;

    // Files opened as they are needed, the least recently used closed past a few.
    struct Open { int id; std::unique_ptr<media::Reader> rd; };
    std::vector<Open> open;
    auto reader = [&](int id) -> media::Reader* {
        for (size_t i = 0; i < open.size(); ++i)
            if (open[i].id == id) {
                Open o2 = std::move(open[i]);
                open.erase(open.begin() + (ptrdiff_t)i);
                open.push_back(std::move(o2));
                return open.back().rd.get();
            }
        auto p = job.paths.find(id);
        std::unique_ptr<media::Reader> rd;
        if (p != job.paths.end()) {
            rd = std::make_unique<media::Reader>();
            // Decoded at the export's size, a smaller picture enlarged by the reader's
            // video processor: blitFit would otherwise scale every frame in software.
            if (!rd->open(p->second, W, H, nullptr, true)) {
                rd.reset();
                if (report && std::find(report->unreadable.begin(), report->unreadable.end(), id) ==
                                  report->unreadable.end())
                    report->unreadable.push_back(id);
            }
        }
        if (open.size() >= 6) open.erase(open.begin());
        open.push_back({ id, std::move(rd) });
        return open.back().rd.get();
    };

    TimelineSource mix(job.audio, job.length);
    std::vector<uint32_t> canvas((size_t)W * H);
    std::vector<float> sound;
    const int64_t frames = tb::gridIndex(job.length - 1, num, den) + 1;
    for (int64_t n = 0; n < frames; ++n) {
        if (cancel && cancel->load()) { vw.abandon(); if (err) *err = L"Cancelled."; return false; }
        const int64_t t0 = tb::gridStart(n, num, den), t1 = tb::gridStart(n + 1, num, den);
        std::fill(canvas.begin(), canvas.end(), 0xFF000000u);
        if (const plan::VideoSpan* s = plan::at(job.video, t0)) {
            if (media::Reader* rd = reader(s->sourceId))
                if (media::FramePtr f = rd->frameAt(tb::toHns(s->srcFrame(t0))))
                    media::blitFit(*f, canvas.data(), W, H);
        }
        const int64_t h0 = (int64_t)std::llround((double)n * 1e7 * den / num);
        const int64_t h1 = (int64_t)std::llround((double)(n + 1) * 1e7 * den / num);
        if (!vw.writeVideo(canvas.data(), h0, h1 - h0)) {
            vw.abandon();
            if (err) *err = L"The encoder stopped taking pictures.";
            return false;
        }
        if (o.audio) {
            const int64_t a = std::min(t1, job.length) - t0;
            if (a > 0) {
                sound.assign((size_t)a * 2, 0.0f);
                const int got = mix.render(sound.data(), (int)a);
                if (got < a) std::fill(sound.begin() + (ptrdiff_t)got * 2, sound.end(), 0.0f);
                if (!vw.writeAudio(sound.data(), (int)a, tb::toHns(t0))) {
                    vw.abandon();
                    if (err) *err = L"The encoder stopped taking sound.";
                    return false;
                }
            }
        }
        if (progress) progress->store((double)(n + 1) / (double)frames);
    }
    if (report) report->peak = mix.peak();
    return vw.finish(err, report ? &report->keptAs : nullptr);
}

// ---------------------------------------------------------------- Exporter
Exporter::~Exporter() { cancel(); join(); }

void Exporter::start(Job job) {
    join();
    running_ = true; cancel_ = false; progress_ = 0.0; ok_ = false; err_.clear(); report_ = Report{};
    thread_ = std::thread([this, job = std::move(job)] {
        const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        std::wstring e;
        Report rep;
        const bool ok = render(job, &cancel_, &progress_, &e, &rep);
        ok_ = ok; err_ = e; report_ = std::move(rep);
        if (SUCCEEDED(co)) CoUninitialize();
        running_ = false;
    });
}

} // namespace vexport
