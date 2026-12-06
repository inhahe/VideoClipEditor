#include "mediastore.h"
#include "decoder.h"
#include "timebase.h"
#include <objbase.h>
#include <algorithm>
#include <chrono>

const media::Frame* SourceMedia::thumbAt(int64_t f) const {
    if (thumbs.empty()) return nullptr;
    const int64_t t = tb::toHns(f);
    auto it = std::lower_bound(thumbs.begin(), thumbs.end(), t,
                               [](const media::FramePtr& a, int64_t v) { return a->pts < v; });
    if (it == thumbs.end()) return thumbs.back().get();
    if (it == thumbs.begin()) return it->get();
    auto before = it - 1;
    return (t - (*before)->pts <= (*it)->pts - t) ? before->get() : it->get();
}

MediaStore::MediaStore() = default;
MediaStore::~MediaStore() { stop(); }

void MediaStore::start(HWND notify, UINT msg) {
    if (thread_.joinable()) return;
    notify_ = notify;
    msg_ = msg;
    quit_ = false;
    thread_ = std::thread([this] { run(); });
}

void MediaStore::stop() {
    {
        std::lock_guard<std::mutex> lk(mtx_);
        quit_ = true;
        ++generation_;
        jobs_.clear();
    }
    cv_.notify_all();
    if (thread_.joinable()) thread_.join();
}

const SourceMedia* MediaStore::get(int sourceId) const {
    auto it = media_.find(sourceId);
    return it == media_.end() ? nullptr : &it->second;
}

void MediaStore::request(const Source& s, bool reload) {
    if (!reload && media_.count(s.id)) return;
    media_[s.id] = SourceMedia{};   // Loading, nothing yet
    {
        std::lock_guard<std::mutex> lk(mtx_);
        // A reload replaces any read of the same source still waiting.
        jobs_.erase(std::remove_if(jobs_.begin(), jobs_.end(),
                                   [&](const Job& j) { return j.sourceId == s.id; }), jobs_.end());
        jobs_.push_back({ s.id, s.path, generation_ });
    }
    cv_.notify_all();
}

void MediaStore::clear() {
    {
        std::lock_guard<std::mutex> lk(mtx_);
        ++generation_;
        jobs_.clear();
        done_.clear();
    }
    media_.clear();
}

bool MediaStore::busy() const {
    std::lock_guard<std::mutex> lk(mtx_);
    return working_ || !jobs_.empty();
}

bool MediaStore::drain() {
    std::deque<Result> got;
    uint64_t gen;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        got.swap(done_);
        gen = generation_;
    }
    bool changed = false;
    for (Result& r : got) {
        if (r.generation != gen) continue;   // from before a clear()
        auto it = media_.find(r.sourceId);
        if (it == media_.end()) continue;
        SourceMedia& m = it->second;
        changed = true;
        if (r.failed) {
            m.state = SourceMedia::State::Failed;
            m.error = r.error;
            m.audioDone = m.thumbsDone = true;
            continue;
        }
        if (r.hasAudio) {
            m.audio = r.audio;
            m.peaks = r.peaks;
            m.audioDone = true;
        }
        m.thumbs.insert(m.thumbs.end(), r.thumbs.begin(), r.thumbs.end());
        if (r.thumbsDone) m.thumbsDone = true;
        if (m.audioDone && m.thumbsDone) m.state = SourceMedia::State::Ready;
    }
    return changed;
}

bool MediaStore::cancelled(uint64_t generation) const {
    std::lock_guard<std::mutex> lk(mtx_);
    return quit_ || generation != generation_;
}

void MediaStore::post(Result&& r) {
    {
        std::lock_guard<std::mutex> lk(mtx_);
        if (r.generation != generation_) return;
        done_.push_back(std::move(r));
    }
    if (notify_) PostMessageW(notify_, msg_, 0, 0);
}

void MediaStore::run() {
    // WIC (stills) needs COM on this thread; Media Foundation works in either apartment.
    const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    for (;;) {
        Job job;
        {
            std::unique_lock<std::mutex> lk(mtx_);
            working_ = false;
            cv_.wait(lk, [&] { return quit_ || !jobs_.empty(); });
            if (quit_) break;
            job = jobs_.front();
            jobs_.pop_front();
            working_ = true;
        }
        work(job);
    }
    if (SUCCEEDED(co)) CoUninitialize();
}

void MediaStore::work(const Job& job) {
    auto result = [&] { Result r; r.sourceId = job.sourceId; r.generation = job.generation; return r; };
    const media::Info info = media::probe(job.path);
    if (!info.ok) {
        Result r = result();
        r.failed = true;
        r.error = info.error;
        post(std::move(r));
        return;
    }
    // The sound first: it is quick, and it is what the waveform and playback need.
    {
        Result r = result();
        r.hasAudio = true;
        if (info.hasAudio) {
            std::wstring err;
            r.audio = mfio::decodeFile(job.path, kRate, &err, info.audioOffsetHns);
            if (r.audio) {
                auto pc = std::make_shared<PeakCache>();
                pc->build(*r.audio);
                r.peaks = pc;
            }
        }
        r.thumbsDone = !info.hasVideo;
        if (cancelled(job.generation)) return;
        post(std::move(r));
    }
    if (!info.hasVideo) return;

    media::Reader rd;
    std::wstring err;
    if (!rd.open(job.path, kThumbW, kThumbH, &err)) {
        Result r = result();
        r.failed = true;
        r.error = err;
        post(std::move(r));
        return;
    }
    if (info.still) {
        Result r = result();
        if (media::FramePtr f = rd.frameAt(0)) {
            auto copy = std::make_shared<media::Frame>(*f);
            copy->pts = 0;
            r.thumbs.push_back(copy);
        }
        r.thumbsDone = true;
        post(std::move(r));
        return;
    }
    // A thumbnail every half second, or 300 across the whole file if that is
    // sparser -- each is a seek to the key frame before it (Reader::keyFrameAt), so a
    // file whose key frames are further apart gets fewer, distinct ones.
    const int64_t dur = std::max<int64_t>(1, info.durationHns);
    const int64_t step = std::max<int64_t>(5000000, dur / 300);
    Result batch = result();
    auto last = std::chrono::steady_clock::now();
    int64_t lastPts = INT64_MIN;
    for (int64_t t = 0; t < dur; t += step) {
        if (cancelled(job.generation)) return;
        media::FramePtr f = rd.keyFrameAt(t);
        if (!f) continue;
        if (f->pts > lastPts) {
            batch.thumbs.push_back(f);
            lastPts = f->pts;
        }
        // Handed over a few at a time, so a card fills in as they come.
        const auto now = std::chrono::steady_clock::now();
        if (now - last > std::chrono::milliseconds(250) && !batch.thumbs.empty()) {
            post(std::move(batch));
            batch = result();
            last = now;
        }
    }
    batch.thumbsDone = true;
    post(std::move(batch));
}
