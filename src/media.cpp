#include "media.h"
#include "mp4.h"
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <d3d11_4.h>
#include <wincodec.h>
#include <propvarutil.h>
#include <wrl/client.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>

using Microsoft::WRL::ComPtr;

namespace media {

// ------------------------------------------------------------ the shared GPU device
namespace {
std::mutex g_mtx;
ComPtr<ID3D11Device> g_device;
ComPtr<IMFDXGIDeviceManager> g_manager;
bool g_hw = false;

ComPtr<IMFDXGIDeviceManager> manager() {
    std::lock_guard<std::mutex> lk(g_mtx);
    return g_manager;
}
} // namespace

void startup() {
    std::lock_guard<std::mutex> lk(g_mtx);
    if (g_manager) return;
    static const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0,
                                                D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0 };
    ComPtr<ID3D11Device> dev;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                 D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                 levels, ARRAYSIZE(levels), D3D11_SDK_VERSION, &dev, nullptr, nullptr)))
        return;
    // Every reader's decoder and video processor share this device, from several
    // threads at once (the loader, the player, an export).
    ComPtr<ID3D11Multithread> mt;
    if (SUCCEEDED(dev.As(&mt))) mt->SetMultithreadProtected(TRUE);
    UINT token = 0;
    ComPtr<IMFDXGIDeviceManager> mgr;
    if (FAILED(MFCreateDXGIDeviceManager(&token, &mgr)) || FAILED(mgr->ResetDevice(dev.Get(), token)))
        return;
    g_device = dev;
    g_manager = mgr;
    g_hw = true;
}

void shutdown() {
    std::lock_guard<std::mutex> lk(g_mtx);
    g_manager.Reset();
    g_device.Reset();
    g_hw = false;
}

bool hardwareDecoding() {
    std::lock_guard<std::mutex> lk(g_mtx);
    return g_hw;
}

// ------------------------------------------------------------ sizes and pixels
void fitSize(int w, int h, int boxW, int boxH, bool upscale, int& outW, int& outH) {
    w = std::max(1, w); h = std::max(1, h);
    boxW = std::max(2, boxW); boxH = std::max(2, boxH);
    double s = std::min((double)boxW / w, (double)boxH / h);
    if (!upscale) s = std::min(s, 1.0);
    outW = std::max(2, (int)std::floor(w * s / 2.0 + 0.5) * 2);
    outH = std::max(2, (int)std::floor(h * s / 2.0 + 0.5) * 2);
    // Rounding to even may step one pixel past the box; step back inside it.
    if (outW > boxW) outW = std::max(2, boxW & ~1);
    if (outH > boxH) outH = std::max(2, boxH & ~1);
}

// Area-averaging along one axis: each output sample is the mean of the input it
// covers, with fractional weights at the ends. Exact for any ratio >= 1.
static void boxAxis(const float* in, int inN, int inStride, float* out, int outN, int outStride,
                    int channels) {
    const double ratio = (double)inN / outN;
    for (int o = 0; o < outN; ++o) {
        const double a = o * ratio, b = (o + 1) * ratio;
        int i0 = (int)std::floor(a), i1 = std::min(inN, (int)std::ceil(b));
        double acc[4] = { 0, 0, 0, 0 }, wsum = 0;
        for (int i = i0; i < i1; ++i) {
            const double w = std::min(b, (double)i + 1) - std::max(a, (double)i);
            if (w <= 0) continue;
            for (int c = 0; c < channels; ++c) acc[c] += w * in[i * inStride + c];
            wsum += w;
        }
        for (int c = 0; c < channels; ++c) out[o * outStride + c] = (float)(wsum > 0 ? acc[c] / wsum : 0);
    }
}
static void linearAxis(const float* in, int inN, int inStride, float* out, int outN, int outStride,
                       int channels) {
    for (int o = 0; o < outN; ++o) {
        double x = (o + 0.5) * inN / outN - 0.5;
        x = std::max(0.0, std::min((double)inN - 1, x));
        const int i = std::min(inN - 1, (int)x);
        const int j = std::min(inN - 1, i + 1);
        const float f = (float)(x - i);
        for (int c = 0; c < channels; ++c)
            out[o * outStride + c] = in[i * inStride + c] * (1 - f) + in[j * inStride + c] * f;
    }
}

FramePtr scaled(const Frame& src, int w, int h) {
    auto out = std::make_shared<Frame>();
    out->w = std::max(1, w); out->h = std::max(1, h);
    out->pts = src.pts; out->dur = src.dur;
    out->px.assign((size_t)out->w * out->h, 0xFF000000u);
    if (src.w <= 0 || src.h <= 0 || src.px.empty()) return out;
    if (src.w == out->w && src.h == out->h) { out->px = src.px; return out; }
    // Separable: rows first into a float buffer (3 channels), then columns.
    std::vector<float> inF((size_t)src.w * src.h * 3), rowsF((size_t)out->w * src.h * 3),
                       outF((size_t)out->w * out->h * 3);
    for (size_t i = 0; i < (size_t)src.w * src.h; ++i) {
        const uint32_t p = src.px[i];
        inF[i * 3] = (float)(p & 0xFF); inF[i * 3 + 1] = (float)((p >> 8) & 0xFF);
        inF[i * 3 + 2] = (float)((p >> 16) & 0xFF);
    }
    for (int y = 0; y < src.h; ++y) {
        const float* in = &inF[(size_t)y * src.w * 3];
        float* o = &rowsF[(size_t)y * out->w * 3];
        if (out->w <= src.w) boxAxis(in, src.w, 3, o, out->w, 3, 3);
        else linearAxis(in, src.w, 3, o, out->w, 3, 3);
    }
    for (int x = 0; x < out->w; ++x) {
        const float* in = &rowsF[(size_t)x * 3];
        float* o = &outF[(size_t)x * 3];
        if (out->h <= src.h) boxAxis(in, src.h, out->w * 3, o, out->h, out->w * 3, 3);
        else linearAxis(in, src.h, out->w * 3, o, out->h, out->w * 3, 3);
    }
    for (size_t i = 0; i < out->px.size(); ++i) {
        auto c8 = [&](int k) { return (uint32_t)std::max(0, std::min(255, (int)(outF[i * 3 + k] + 0.5f))); };
        out->px[i] = 0xFF000000u | (c8(2) << 16) | (c8(1) << 8) | c8(0);
    }
    return out;
}

void blitFit(const Frame& src, uint32_t* dst, int dw, int dh) {
    if (src.w <= 0 || src.h <= 0 || dw <= 0 || dh <= 0) return;
    int fw, fh;
    fitSize(src.w, src.h, dw, dh, true, fw, fh);
    // fitSize rounds to even; a frame already the right size for one axis keeps it.
    if (std::abs(fw - src.w) <= 1 && std::abs(fh - src.h) <= 1 && src.w <= dw && src.h <= dh) {
        fw = src.w; fh = src.h;
    }
    FramePtr hold;
    const Frame* f = &src;
    if (fw != src.w || fh != src.h) { hold = scaled(src, fw, fh); f = hold.get(); }
    const int x0 = (dw - f->w) / 2, y0 = (dh - f->h) / 2;
    for (int y = 0; y < f->h; ++y) {
        const int dy = y0 + y;
        if (dy < 0 || dy >= dh) continue;
        const int sx0 = std::max(0, -x0), sx1 = std::min(f->w, dw - x0);
        if (sx1 <= sx0) continue;
        std::memcpy(dst + (size_t)dy * dw + x0 + sx0, f->px.data() + (size_t)y * f->w + sx0,
                    (size_t)(sx1 - sx0) * 4);
    }
}

// The stored frame turned `deg` degrees clockwise (0, 90, 180, 270).
static FramePtr rotated(const Frame& in, int deg) {
    auto out = std::make_shared<Frame>();
    out->pts = in.pts; out->dur = in.dur;
    const bool swap = deg == 90 || deg == 270;
    out->w = swap ? in.h : in.w;
    out->h = swap ? in.w : in.h;
    out->px.resize((size_t)out->w * out->h);
    for (int y = 0; y < in.h; ++y) {
        const uint32_t* row = in.px.data() + (size_t)y * in.w;
        for (int x = 0; x < in.w; ++x) {
            int nx, ny;
            switch (deg) {
            case 90:  nx = in.h - 1 - y; ny = x; break;
            case 180: nx = in.w - 1 - x; ny = in.h - 1 - y; break;
            case 270: nx = y; ny = in.w - 1 - x; break;
            default:  nx = x; ny = y; break;
            }
            out->px[(size_t)ny * out->w + nx] = row[x];
        }
    }
    return out;
}

// ------------------------------------------------------------ probing
// Media Foundation's rotation attribute names how far the stored picture turns,
// clockwise, to stand upright: a phone clip tagged by ffmpeg's -display_rotation 90
// (a quarter turn counter-clockwise) reads 270. Checked against ffmpeg's own
// autorotation, corner markers and all, while this was written.
static int uprightTurn(UINT32 mfRotation) {
    switch (mfRotation) {
    case 90: return 90;
    case 180: return 180;
    case 270: return 270;
    default: return 0;
    }
}

static void readVideoType(IMFMediaType* t, Info& in) {
    t->GetGUID(MF_MT_SUBTYPE, &in.videoSubtype);
    UINT32 w = 0, h = 0, n = 0, d = 0;
    MFGetAttributeSize(t, MF_MT_FRAME_SIZE, &w, &h);
    // The visible part of a frame stored a little larger than shown (1080p H.264 is
    // stored 1088 high).
    MFVideoArea area{};
    UINT32 sz = 0;
    if (SUCCEEDED(t->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, (UINT8*)&area, sizeof(area), &sz)) &&
        sz == sizeof(area) && area.Area.cx > 0 && area.Area.cy > 0) {
        w = (UINT32)area.Area.cx; h = (UINT32)area.Area.cy;
    }
    in.codedW = (int)w; in.codedH = (int)h;
    if (SUCCEEDED(MFGetAttributeRatio(t, MF_MT_PIXEL_ASPECT_RATIO, &n, &d)) && n > 0 && d > 0) {
        in.parNum = (int)n; in.parDen = (int)d;
    }
    if (SUCCEEDED(MFGetAttributeRatio(t, MF_MT_FRAME_RATE, &n, &d)) && n > 0 && d > 0) {
        in.fpsNum = (int)n; in.fpsDen = (int)d;
    }
    in.rotation = uprightTurn(MFGetAttributeUINT32(t, MF_MT_VIDEO_ROTATION, 0));
    int dw = (int)std::lround((double)in.codedW * in.parNum / in.parDen);
    int dh = in.codedH;
    if (in.rotation == 90 || in.rotation == 270) std::swap(dw, dh);
    in.width = dw; in.height = dh;
}

static ComPtr<IWICImagingFactory> wicFactory() {
    ComPtr<IWICImagingFactory> f;
    CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f));
    return f;
}

// The EXIF orientation (1..8) of a picture's first frame; 1 when it has none.
static UINT wicOrientation(IWICBitmapFrameDecode* frame) {
    ComPtr<IWICMetadataQueryReader> q;
    if (FAILED(frame->GetMetadataQueryReader(&q))) return 1;
    PROPVARIANT v; PropVariantInit(&v);
    UINT o = 1;
    if (SUCCEEDED(q->GetMetadataByName(L"System.Photo.Orientation", &v))) {
        if (v.vt == VT_UI2) o = v.uiVal;
        else if (v.vt == VT_UI4) o = v.ulVal;
    }
    PropVariantClear(&v);
    return (o >= 1 && o <= 8) ? o : 1;
}
static WICBitmapTransformOptions wicTransform(UINT orientation) {
    switch (orientation) {
    case 2: return WICBitmapTransformFlipHorizontal;
    case 3: return WICBitmapTransformRotate180;
    case 4: return WICBitmapTransformFlipVertical;
    case 5: return (WICBitmapTransformOptions)(WICBitmapTransformRotate90 | WICBitmapTransformFlipHorizontal);
    case 6: return WICBitmapTransformRotate90;
    case 7: return (WICBitmapTransformOptions)(WICBitmapTransformRotate270 | WICBitmapTransformFlipHorizontal);
    case 8: return WICBitmapTransformRotate270;
    default: return WICBitmapTransformRotate0;
    }
}

// A still picture, upright, fitted into boxW x boxH (0 = full size). Null if WIC
// can't read it; `info` is filled either way.
static FramePtr loadStill(const std::wstring& path, int boxW, int boxH, Info& info, bool enlarge = false) {
    ComPtr<IWICImagingFactory> f = wicFactory();
    if (!f) return nullptr;
    ComPtr<IWICBitmapDecoder> dec;
    if (FAILED(f->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ,
                                            WICDecodeMetadataCacheOnDemand, &dec)))
        return nullptr;
    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(dec->GetFrame(0, &frame))) return nullptr;
    UINT w = 0, h = 0;
    if (FAILED(frame->GetSize(&w, &h)) || w == 0 || h == 0) return nullptr;
    const UINT orient = wicOrientation(frame.Get());
    const bool swap = orient >= 5;
    info.ok = true; info.hasVideo = true; info.still = true;
    info.codedW = (int)w; info.codedH = (int)h;
    info.width = swap ? (int)h : (int)w; info.height = swap ? (int)w : (int)h;
    info.rotation = (orient == 6) ? 90 : (orient == 3) ? 180 : (orient == 8) ? 270 : 0;
    if (boxW < 0) return nullptr;   // probing only

    ComPtr<IWICBitmapSource> src = frame;
    ComPtr<IWICBitmapFlipRotator> rot;
    if (orient != 1 && SUCCEEDED(f->CreateBitmapFlipRotator(&rot)) &&
        SUCCEEDED(rot->Initialize(src.Get(), wicTransform(orient))))
        src = rot;
    int ow = info.width, oh = info.height;
    if (boxW > 0 && boxH > 0) fitSize(info.width, info.height, boxW, boxH, enlarge, ow, oh);
    ComPtr<IWICBitmapScaler> sc;
    if ((ow != info.width || oh != info.height) && SUCCEEDED(f->CreateBitmapScaler(&sc)) &&
        SUCCEEDED(sc->Initialize(src.Get(), (UINT)ow, (UINT)oh, WICBitmapInterpolationModeFant)))
        src = sc;
    else { ow = info.width; oh = info.height; }
    ComPtr<IWICFormatConverter> conv;
    // Premultiplied, so a transparent picture comes out as if laid over black.
    if (FAILED(f->CreateFormatConverter(&conv)) ||
        FAILED(conv->Initialize(src.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone,
                                nullptr, 0.0, WICBitmapPaletteTypeCustom)))
        return nullptr;
    auto out = std::make_shared<Frame>();
    out->w = ow; out->h = oh;
    out->px.resize((size_t)ow * oh);
    if (FAILED(conv->CopyPixels(nullptr, (UINT)ow * 4, (UINT)(out->px.size() * 4), (BYTE*)out->px.data())))
        return nullptr;
    for (uint32_t& p : out->px) p |= 0xFF000000u;
    return out;
}

Info probe(const std::wstring& path) {
    Info in;
    ComPtr<IMFSourceReader> rd;
    if (SUCCEEDED(MFCreateSourceReaderFromURL(path.c_str(), nullptr, &rd))) {
        for (DWORD i = 0; i < 64; ++i) {
            ComPtr<IMFMediaType> t;
            const HRESULT hr = rd->GetNativeMediaType(i, 0, &t);
            if (hr == MF_E_INVALIDSTREAMNUMBER) break;
            if (FAILED(hr)) continue;
            GUID major{};
            t->GetGUID(MF_MT_MAJOR_TYPE, &major);
            if (major == MFMediaType_Audio) in.hasAudio = true;
            else if (major == MFMediaType_Video && !in.hasVideo) { readVideoType(t.Get(), in); in.hasVideo = true; }
        }
        PROPVARIANT v; PropVariantInit(&v);
        if (SUCCEEDED(rd->GetPresentationAttribute((DWORD)MF_SOURCE_READER_MEDIASOURCE, MF_PD_DURATION, &v))) {
            in.durationHns = (int64_t)v.uhVal.QuadPart;
            PropVariantClear(&v);
        }
        // A video stream with no size is not one anything can be shown from (cover
        // art some containers expose as a stream, say).
        if (in.hasVideo && (in.width <= 0 || in.height <= 0)) in.hasVideo = false;
        const mp4::Starts st = mp4::read(path);
        if (st.video.found) in.videoOffsetHns = st.video.offsetHns;
        if (st.audio.found) in.audioOffsetHns = st.audio.offsetHns;
        in.ok = in.hasVideo || in.hasAudio;
        if (!in.ok) in.error = L"There is no audio or video in this file that Windows can play.";
        return in;
    }
    // Not something Media Foundation plays: perhaps a picture.
    loadStill(path, -1, -1, in);
    if (in.ok) return in;
    in.error = GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES
             ? L"The file isn't there."
             : L"Windows can't play or show this file (unsupported format, or a codec that isn't installed).";
    return in;
}

bool decodable(const Info& in) {
    if (!in.hasVideo) return false;
    if (in.still) return true;   // read by WIC already, to probe it
    // Formats the reader converts without a decoder.
    static const GUID raw[] = { MFVideoFormat_RGB32, MFVideoFormat_ARGB32, MFVideoFormat_RGB24,
                                MFVideoFormat_RGB555, MFVideoFormat_RGB565, MFVideoFormat_RGB8,
                                MFVideoFormat_YUY2, MFVideoFormat_UYVY, MFVideoFormat_NV12,
                                MFVideoFormat_I420, MFVideoFormat_IYUV, MFVideoFormat_YV12,
                                MFVideoFormat_AYUV, MFVideoFormat_P010 };
    for (const GUID& g : raw) if (in.videoSubtype == g) return true;
    MFT_REGISTER_TYPE_INFO input{ MFMediaType_Video, in.videoSubtype };
    IMFActivate** found = nullptr;
    UINT32 count = 0;
    if (FAILED(MFTEnumEx(MFT_CATEGORY_VIDEO_DECODER,
                         MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_ASYNCMFT | MFT_ENUM_FLAG_HARDWARE |
                             MFT_ENUM_FLAG_SORTANDFILTER,
                         &input, nullptr, &found, &count)))
        return true;   // can't tell: let the reader find out
    for (UINT32 i = 0; i < count; ++i) found[i]->Release();
    CoTaskMemFree(found);
    return count > 0;
}

// A reader of `path`'s first video stream as stored -- no output type set, so its
// samples come compressed, nothing decoded -- or null if it has none.
static ComPtr<IMFSourceReader> openCompressedVideo(const std::wstring& path) {
    ComPtr<IMFSourceReader> rd;
    if (FAILED(MFCreateSourceReaderFromURL(path.c_str(), nullptr, &rd))) return nullptr;
    rd->SetStreamSelection((DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
    if (FAILED(rd->SetStreamSelection((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, TRUE))) return nullptr;
    return rd;
}

std::vector<int64_t> frameTimes(const std::wstring& path, int64_t videoOffsetHns,
                                bool (*keepGoing)(void*), void* ctx) {
    // An MP4's sample tables hold every frame's time: read from its index, not from
    // the frames, which would be the whole video stream read from disk -- minutes for
    // an hour of 4K on a hard disk.
    std::vector<int64_t> t = mp4::videoTimes(path);
    if (!t.empty()) {
        for (int64_t& v : t) v -= videoOffsetHns;
        std::sort(t.begin(), t.end());
        t.erase(std::unique(t.begin(), t.end()), t.end());
        return t;
    }
    const ComPtr<IMFSourceReader> rd = openCompressedVideo(path);
    if (!rd) return t;
    for (size_t n = 0;; ++n) {
        if (n % 1000 == 999 && keepGoing && !keepGoing(ctx)) break;
        DWORD flags = 0; LONGLONG ts = 0;
        ComPtr<IMFSample> s;
        if (FAILED(rd->ReadSample((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, nullptr, &flags, &ts, &s)) ||
            (flags & (MF_SOURCE_READERF_ENDOFSTREAM | MF_SOURCE_READERF_ERROR)))
            break;
        if (s) t.push_back(ts - videoOffsetHns);
    }
    // Stored in decoding order; B-frames make that another order than showing.
    std::sort(t.begin(), t.end());
    t.erase(std::unique(t.begin(), t.end()), t.end());
    return t;
}

// ------------------------------------------------------------ Reader
struct Reader::Impl {
    std::wstring path;
    Info info;
    ComPtr<IMFSourceReader> rd;
    int outW = 0, outH = 0;          // upright, what frameAt returns
    int decW = 0, decH = 0;          // what the reader delivers
    int turn = 0;                    // what is left to turn after the reader (degrees clockwise)
    LONG defaultStride = 0;          // for buffers without IMF2DBuffer
    bool softScale = false;          // the reader couldn't scale: frames come full size
    FramePtr still;

    FramePtr cur;                    // the frame last returned
    FramePtr pending;                // decoded past the last request, not yet returned
    bool eos = false;
    bool atStart = true;             // nothing read or sought since configure()
    // The time the last seek was made for. The seek landed on the last key frame
    // before it, so up to that time decoding forward is the shortest way however far
    // it is -- what lets keyFrameAt's quick answer be refined without a second seek.
    int64_t landedFor = INT64_MIN;
    int decoded = 0, seeks = 0;

    void reset() { cur.reset(); pending.reset(); eos = false; landedFor = INT64_MIN; }

    bool configure(bool useGpu, int boxW, int boxH, bool enlarge, std::wstring* err) {
        rd.Reset();
        reset();
        atStart = true;
        ComPtr<IMFAttributes> a;
        MFCreateAttributes(&a, 3);
        a->SetUINT32(MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING, TRUE);
        ComPtr<IMFDXGIDeviceManager> mgr = useGpu ? manager() : nullptr;
        if (mgr) a->SetUnknown(MF_SOURCE_READER_D3D_MANAGER, mgr.Get());
        if (FAILED(MFCreateSourceReaderFromURL(path.c_str(), a.Get(), &rd))) {
            if (err) *err = L"The file can't be opened.";
            return false;
        }
        rd->SetStreamSelection((DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
        if (FAILED(rd->SetStreamSelection((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, TRUE))) {
            if (err) *err = L"There is no video in this file.";
            return false;
        }
        ComPtr<IMFMediaType> native;
        if (FAILED(rd->GetNativeMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &native))) {
            if (err) *err = L"The video stream can't be read.";
            return false;
        }
        Info vi = info;
        readVideoType(native.Get(), vi);
        info.codedW = vi.codedW; info.codedH = vi.codedH; info.parNum = vi.parNum; info.parDen = vi.parDen;
        info.rotation = vi.rotation; info.width = vi.width; info.height = vi.height;
        if (vi.fpsNum > 0) { info.fpsNum = vi.fpsNum; info.fpsDen = vi.fpsDen; }

        fitSize(info.width, info.height, boxW, boxH, enlarge, outW, outH);

        auto setType = [&](int w, int h) -> bool {   // 0 x 0: the reader's own size
            ComPtr<IMFMediaType> t;
            MFCreateMediaType(&t);
            t->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            t->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
            t->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
            MFSetAttributeRatio(t.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
            if (w > 0) MFSetAttributeSize(t.Get(), MF_MT_FRAME_SIZE, (UINT32)w, (UINT32)h);
            return SUCCEEDED(rd->SetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, t.Get()));
        };
        // The advanced video processor stands a rotated picture upright by itself, and
        // then takes the size it is asked for as the upright one. Whether this one does
        // shows in the size it picks unasked: a quarter turn swaps it. (A half turn
        // can't be told that way; a processor that turns quarter turns turns those.)
        turn = 0;
        if (info.rotation != 0) {
            bool turns = true;
            if (setType(0, 0)) {
                ComPtr<IMFMediaType> t;
                UINT32 w = 0, h = 0;
                if (SUCCEEDED(rd->GetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, &t)))
                    MFGetAttributeSize(t.Get(), MF_MT_FRAME_SIZE, &w, &h);
                if ((info.rotation == 90 || info.rotation == 270) && w > 0 && h > 0)
                    turns = (h > w) == (info.height > info.width);
            }
            if (!turns) turn = info.rotation;
        }
        const bool swap = turn == 90 || turn == 270;
        decW = swap ? outH : outW;
        decH = swap ? outW : outH;
        softScale = false;
        if (!setType(decW, decH)) {
            if (!setType(0, 0)) {
                if (err) *err = L"The video can't be decoded (is its codec installed?).";
                return false;
            }
            softScale = true;
        }
        keepFrameTimes();
        readOutputType();
        return true;
    }

    // The advanced video processor converts frame rates: it re-times a variable-rate
    // file's frames onto its nominal rate, dropping and repeating frames to do it
    // (measured: a file of 40 ms then 20 ms frames came out every 26.7 ms, its average).
    // Frame-exact editing needs the frames as stored, so that is turned off on the
    // processor the reader put in the chain. A file of constant rate is unaffected.
    void keepFrameTimes() {
        ComPtr<IMFSourceReaderEx> ex;
        if (FAILED(rd.As(&ex))) return;
        for (DWORD i = 0; i < 16; ++i) {
            GUID cat{};
            ComPtr<IMFTransform> mft;
            if (FAILED(ex->GetTransformForStream((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, i, &cat, &mft))) break;
            ComPtr<IMFAttributes> at;
            if (cat == MFT_CATEGORY_VIDEO_PROCESSOR && SUCCEEDED(mft->GetAttributes(&at)))
                at->SetUINT32(MF_XVP_DISABLE_FRC, TRUE);
        }
    }

    void readOutputType() {
        ComPtr<IMFMediaType> t;
        if (FAILED(rd->GetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, &t))) return;
        UINT32 w = 0, h = 0;
        MFGetAttributeSize(t.Get(), MF_MT_FRAME_SIZE, &w, &h);
        if (w > 0 && h > 0) {
            if ((int)w != decW || (int)h != decH) softScale = true;
            decW = (int)w; decH = (int)h;
        }
        defaultStride = (LONG)MFGetAttributeUINT32(t.Get(), MF_MT_DEFAULT_STRIDE, 0);
        if (defaultStride == 0) {
            LONG s = 0;
            if (SUCCEEDED(MFGetStrideForBitmapInfoHeader(MFVideoFormat_RGB32.Data1, (DWORD)decW, &s)))
                defaultStride = s;
            else defaultStride = decW * 4;
        }
    }

    // One sample's pixels as an upright frame of outW x outH.
    FramePtr toFrame(IMFSample* s, int64_t pts) {
        ComPtr<IMFMediaBuffer> buf;
        if (FAILED(s->GetBufferByIndex(0, &buf))) return nullptr;
        auto f = std::make_shared<Frame>();
        f->w = decW; f->h = decH;
        f->px.resize((size_t)decW * decH);
        auto copyRows = [&](const BYTE* scan0, LONG pitch) {
            for (int y = 0; y < decH; ++y) {
                const uint32_t* row = (const uint32_t*)(scan0 + (ptrdiff_t)y * pitch);
                uint32_t* dst = f->px.data() + (size_t)y * decW;
                for (int x = 0; x < decW; ++x) dst[x] = row[x] | 0xFF000000u;
            }
        };
        ComPtr<IMF2DBuffer> b2;
        bool done = false;
        if (SUCCEEDED(buf.As(&b2))) {
            BYTE* scan0 = nullptr; LONG pitch = 0;
            if (SUCCEEDED(b2->Lock2D(&scan0, &pitch))) {
                copyRows(scan0, pitch);
                b2->Unlock2D();
                done = true;
            }
        }
        if (!done) {
            BYTE* p = nullptr; DWORD maxLen = 0, len = 0;
            if (FAILED(buf->Lock(&p, &maxLen, &len))) return nullptr;
            const LONG stride = defaultStride;
            const size_t need = (size_t)std::abs(stride) * decH;
            if (len >= need) {
                const BYTE* scan0 = stride < 0 ? p + (size_t)(-stride) * (decH - 1) : p;
                copyRows(scan0, stride);
                done = true;
            }
            buf->Unlock();
            if (!done) return nullptr;
        }
        LONGLONG dur = 0;
        s->GetSampleDuration(&dur);
        if (dur <= 0 && info.fpsNum > 0) dur = (LONGLONG)(10000000.0 * info.fpsDen / info.fpsNum);
        f->pts = pts - info.videoOffsetHns;   // the time the file shows it at
        f->dur = dur;
        FramePtr out = f;
        if (turn) out = rotated(*f, turn);
        if (softScale && (out->w != outW || out->h != outH)) out = scaled(*out, outW, outH);
        return out;
    }

    // The next frame in presentation order; null at the end or on an error.
    FramePtr readOne() {
        for (int guard = 0; guard < 10000 && !eos; ++guard) {
            DWORD flags = 0; LONGLONG ts = 0;
            ComPtr<IMFSample> s;
            const HRESULT hr = rd->ReadSample((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, nullptr,
                                              &flags, &ts, &s);
            if (FAILED(hr) || (flags & MF_SOURCE_READERF_ERROR)) { eos = true; return nullptr; }
            if (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) readOutputType();
            if (flags & MF_SOURCE_READERF_ENDOFSTREAM) { eos = true; return nullptr; }
            if (!s) continue;   // a gap in the stream
            FramePtr f = toFrame(s.Get(), ts);
            if (!f) continue;
            ++decoded;
            atStart = false;
            return f;
        }
        return nullptr;
    }

    void seek(int64_t hns) {
        PROPVARIANT v; PropVariantInit(&v);
        v.vt = VT_I8; v.hVal.QuadPart = std::max<int64_t>(0, hns + info.videoOffsetHns);
        rd->SetCurrentPosition(GUID_NULL, v);
        reset();
        atStart = false;
        landedFor = hns;
        ++seeks;
    }

    // A frame starting this little after the time asked for counts as starting at
    // it: times converted between clocks land a fraction of a millisecond either
    // side of the frame they mean.
    static constexpr int64_t kTolHns = 5000;           // 0.5 ms

    // Which frame shows at a time is only known for sure once the frame after it has
    // been read: a frame's reported duration is the nominal one, which in a variable-
    // frame-rate file (a phone's) is not where the next frame starts. So the frame
    // read past the one returned is kept (`pending`), and decides. In steady playback
    // that costs nothing extra -- the frame read ahead is the next one returned.
    //
    // Whether `cur` is known to be the frame showing at `t` without reading anything.
    bool settled(int64_t t) const {
        const int64_t tt = t + kTolHns;
        return cur && cur->pts <= tt && ((pending && tt < pending->pts) || (!pending && eos));
    }
    // Whether decoding forward from where the reader is reaches `t` more cheaply than
    // seeking: just ahead of it, or anywhere up to the time a seek was last made for.
    bool forwardTo(int64_t t) const {
        const FramePtr last = pending ? pending : cur;
        if (!last) return atStart && t < kForwardHns;   // nothing read yet: at the start
        return !eos && t + kTolHns >= last->pts && (t - last->pts < kForwardHns || t <= landedFor);
    }
    // Whether frameAt(t) needs no seek.
    bool reachable(int64_t t) const {
        if (still) return true;
        if (!rd) return false;
        if (settled(t)) return true;
        const FramePtr last = pending ? pending : cur;
        if (eos && last && t >= last->pts) return true;
        return forwardTo(t);
    }

    FramePtr frameAt(int64_t t) {
        if (still) return still;
        if (!rd) return nullptr;
        const int64_t tt = t + kTolHns;
        if (settled(t)) return cur;
        FramePtr last = pending ? pending : cur;
        // Past the last frame there is: it stays (asked again and again by a cursor
        // resting at the end, which mustn't seek every time).
        if (eos && last && t >= last->pts) { cur = last; pending.reset(); return cur; }
        FramePtr prev;
        if (forwardTo(t)) {
            prev = last;
            pending.reset();
        } else {
            // A seek lands on the key frame before the time -- usually. Some files
            // land after it; then step back further, a few times, before settling
            // for the first frame there is.
            int64_t back = 0;
            for (int attempt = 0; attempt < 4; ++attempt) {
                seek(t - back);
                FramePtr first = readOne();
                if (!first) { if (t - back <= 0) break; back = back * 2 + 10000000; continue; }
                if (first->pts <= tt || t - back <= 0 || attempt == 3) { prev = first; break; }
                back = back * 2 + 10000000;
            }
            if (!prev) return cur;
            if (prev->pts > tt) { cur = prev; return cur; }   // before the first frame: the first
        }
        for (;;) {
            FramePtr f = readOne();
            if (!f) { cur = prev; return cur; }          // the end: the last frame stays
            if (f->pts > tt) {
                if (!prev) { cur = f; return cur; }      // before the first frame: the first
                pending = f; cur = prev; return cur;
            }
            prev = f;
        }
    }
};

Reader::Reader() : d_(std::make_unique<Impl>()) {}
Reader::~Reader() = default;

bool Reader::open(const std::wstring& path, int boxW, int boxH, std::wstring* err, bool enlarge) {
    d_ = std::make_unique<Impl>();
    d_->path = path;
    d_->info = probe(path);
    if (!d_->info.ok || !d_->info.hasVideo) {
        if (err) *err = d_->info.ok ? L"There are no pictures in this file." : d_->info.error;
        return false;
    }
    if (d_->info.still) {
        Info in;
        d_->still = loadStill(path, boxW, boxH, in, enlarge);
        if (!d_->still) { if (err) *err = L"The picture can't be read."; return false; }
        d_->outW = d_->still->w; d_->outH = d_->still->h;
        return true;
    }
    // Software first. Measured while this was written, it is the faster of the two
    // here: the frames have to come back from the GPU to be drawn and encoded, and
    // that copy waits on the GPU every frame -- 4K HEVC decoded at 11 ms a frame in
    // software and 17 on the GPU, 4K H.264 at 15 and 22. The GPU is for what
    // software can't decode at all (a codec whose only decoder is hardware, as HEVC
    // is on many PCs), so a reader that fails, or opens but can't produce a frame,
    // is tried again there.
    std::wstring swErr;
    if (d_->configure(false, boxW, boxH, enlarge, &swErr) && d_->frameAt(0)) return true;
    if (hardwareDecoding() && d_->configure(true, boxW, boxH, enlarge, nullptr) && d_->frameAt(0)) return true;
    d_->rd.Reset();
    if (err) *err = swErr.empty() ? L"The video can't be decoded (is its codec installed?)." : swErr;
    return false;
}

bool Reader::isOpen() const { return d_ && (d_->rd || d_->still); }
const Info& Reader::info() const { return d_->info; }
int Reader::outW() const { return d_->outW; }
int Reader::outH() const { return d_->outH; }
FramePtr Reader::frameAt(int64_t hns) { return d_->frameAt(hns); }
bool Reader::reachable(int64_t hns) const { return d_->reachable(hns); }
FramePtr Reader::keyFrameAt(int64_t hns) {
    Impl& d = *d_;
    if (d.still) return d.still;
    if (!d.rd) return nullptr;
    // Already decoded and known to be the frame there: no seek at all.
    if (d.settled(hns)) return d.cur;
    d.seek(hns);
    FramePtr f = d.readOne();
    if (f) d.cur = f;
    return f;
}
int64_t Reader::shownUntil() const {
    const Impl& d = *d_;
    if (d.still) return INT64_MAX;
    if (!d.cur) return INT64_MIN;
    if (d.pending) return d.pending->pts;
    if (d.eos) return INT64_MAX;
    return d.cur->pts + std::max<int64_t>(1, d.cur->dur);
}
int Reader::decodedCount() const { return d_->decoded; }

// ------------------------------------------------------------ KeyProbe
struct KeyProbe::Impl {
    ComPtr<IMFSourceReader> rd;
    int64_t offset = 0;
};
KeyProbe::KeyProbe() : d_(std::make_unique<Impl>()) {}
KeyProbe::~KeyProbe() = default;

bool KeyProbe::open(const std::wstring& path, int64_t videoOffsetHns) {
    d_->offset = videoOffsetHns;
    d_->rd = openCompressedVideo(path);
    return d_->rd != nullptr;
}

int64_t KeyProbe::landsOn(int64_t hns) {
    if (!d_->rd) return INT64_MIN;
    PROPVARIANT v; PropVariantInit(&v);
    v.vt = VT_I8; v.hVal.QuadPart = std::max<int64_t>(0, hns + d_->offset);   // as Reader::seek
    if (FAILED(d_->rd->SetCurrentPosition(GUID_NULL, v))) return INT64_MIN;
    for (int i = 0; i < 8; ++i) {   // a gap in the stream may come first
        DWORD flags = 0; LONGLONG ts = 0;
        ComPtr<IMFSample> s;
        if (FAILED(d_->rd->ReadSample((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, nullptr, &flags, &ts, &s)) ||
            (flags & (MF_SOURCE_READERF_ENDOFSTREAM | MF_SOURCE_READERF_ERROR)))
            return INT64_MIN;
        if (s) return ts;
    }
    return INT64_MIN;
}
int Reader::seekCount() const { return d_->seeks; }

} // namespace media
