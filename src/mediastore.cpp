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

bool SourceMedia::frameEdges(int64_t f, int64_t& start, int64_t& next) const {
    if (frameStarts.size() < 2) return false;
    auto it = std::upper_bound(frameStarts.begin(), frameStarts.end(), f);
    if (it == frameStarts.begin()) {
        // Before the first frame. Pictures that start late: the stretch from the start
        // is a frame of its own (the first picture shows there), so a step on lands on
        // the first; otherwise (a time before 0) the first.
        if (frameStarts[0] > 0 && f >= 0) { start = 0; next = frameStarts[0]; }
        else { start = frameStarts[0]; next = frameStarts[1]; }
        return true;
    }
    start = *(it - 1);
    // Past the last frame's start (there are at least two): it lasts as long as the
    // one before it did -- and after that there is no frame (the sound may run on).
    next = it != frameStarts.end() ? *it : start + (start - *(it - 2));
    if (next <= start) next = start + 1;
    return f < next;
}

MediaStore::MediaStore() = default;
MediaStore::~MediaStore() { stop(); }

void MediaStore::start(HWND notify, UINT msg) {
    if (threads_[kSound].joinable()) return;
    notify_ = notify;
    msg_ = msg;
    quit_ = false;
    threads_[kSound] = std::thread([this] { run(kSound); });
    threads_[kPictures] = std::thread([this] { run(kPictures); });
}

void MediaStore::stop() {
    {
        std::lock_guard<std::mutex> lk(mtx_);
        quit_ = true;
        ++generation_;
        for (auto& j : jobs_) j.clear();
        checks_.clear();
    }
    cv_.notify_all();
    for (auto& t : threads_) if (t.joinable()) t.join();
}

const SourceMedia* MediaStore::get(int sourceId) const {
    auto it = media_.find(sourceId);
    return it == media_.end() ? nullptr : &it->second;
}

void MediaStore::request(const Source& s, bool reload) {
    if (!reload && media_.count(s.id)) return;
    media_[s.id] = SourceMedia{};   // Loading, nothing yet
    const uint64_t serial = serials_[s.id] = nextSerial_++;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        // A reload replaces any read of the same source still waiting.
        auto unqueue = [&](std::deque<Job>& q) {
            q.erase(std::remove_if(q.begin(), q.end(), [&](const Job& j) { return j.sourceId == s.id; }), q.end());
        };
        for (auto& jobs : jobs_) {
            unqueue(jobs);
            jobs.push_back({ s.id, s.path, generation_, serial });
        }
        unqueue(checks_);
        checks_.push_back({ s.id, s.path, generation_, serial });
    }
    cv_.notify_all();
}

void MediaStore::clear() {
    {
        std::lock_guard<std::mutex> lk(mtx_);
        ++generation_;
        for (auto& j : jobs_) j.clear();
        checks_.clear();
        done_.clear();
    }
    media_.clear();
    serials_.clear();
}

bool MediaStore::busy() const {
    std::lock_guard<std::mutex> lk(mtx_);
    for (int l = 0; l < kLanes; ++l) if (working_[l] || !jobs_[l].empty()) return true;
    return !checks_.empty();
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
        auto sn = serials_.find(r.sourceId);
        if (it == media_.end() || sn == serials_.end() || sn->second != r.serial) continue;   // reloaded since
        SourceMedia& m = it->second;
        changed = true;
        // Either lane may find the file unreadable (both look into it), each marking
        // its own part done: the pictures failing (a codec that isn't installed) leaves
        // the sound to come, and an export to wait for it.
        if (r.failed) {
            m.state = SourceMedia::State::Failed;
            m.error = r.error;
        }
        if (r.picturesChecked) m.picturesChecked = true;
        if (r.picturesFailed) m.picturesFailed = true;
        if (r.soundDone) {
            m.audio = r.audio;
            m.peaks = r.peaks;
            m.soundError = r.soundError;
            m.audioDone = true;
        }
        if (r.replaceThumbs) m.thumbs = std::move(r.thumbs);
        else m.thumbs.insert(m.thumbs.end(), r.thumbs.begin(), r.thumbs.end());
        if (r.thumbsDone) m.thumbsDone = true;
        if (r.hasFrameStarts) m.frameStarts = std::move(r.frameStarts);
        if (m.state == SourceMedia::State::Loading && m.audioDone && m.thumbsDone)
            m.state = SourceMedia::State::Ready;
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

void MediaStore::run(Lane lane) {
    // WIC (stills) needs COM on this thread; Media Foundation works in either apartment.
    const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    for (;;) {
        Job job;
        bool check = false;
        {
            std::unique_lock<std::mutex> lk(mtx_);
            working_[lane] = false;
            const bool checks = lane == kPictures;
            cv_.wait(lk, [&] { return quit_ || !jobs_[lane].empty() || (checks && !checks_.empty()); });
            if (quit_) break;
            check = checks && !checks_.empty();
            std::deque<Job>& q = check ? checks_ : jobs_[lane];
            job = q.front();
            q.pop_front();
            working_[lane] = true;
        }
        if (lane == kSound) readSound(job);
        else if (check) checkPictures(job);
        else readPictures(job);
    }
    if (SUCCEEDED(co)) CoUninitialize();
}

void MediaStore::readSound(const Job& job) {
    Result r;
    r.sourceId = job.sourceId; r.generation = job.generation; r.serial = job.serial;
    r.soundDone = true;
    const media::Info info = media::probe(job.path);
    if (!info.ok) {   // the file can't be read: its sound neither, for the same reason
        r.failed = true;
        r.error = r.soundError = info.error;
        post(std::move(r));
        return;
    }
    if (info.hasAudio) {
        // Stopped part-way for another project: a long file's sound takes seconds.
        StillWanted wanted{ this, job.generation };
        std::wstring err;
        r.audio = mfio::decodeFile(job.path, kRate, &err, info.audioOffsetHns, StillWanted::ask, &wanted);
        if (cancelled(job.generation)) return;
        if (r.audio) {
            auto pc = std::make_shared<PeakCache>();
            pc->build(*r.audio);
            r.peaks = pc;
        } else {
            r.soundError = err.empty() ? std::wstring(L"Windows can't decode it.") : err;
        }
    }
    post(std::move(r));
}

void MediaStore::checkPictures(const Job& job) {
    Result r;
    r.sourceId = job.sourceId; r.generation = job.generation; r.serial = job.serial;
    r.picturesChecked = true;
    // Cheap -- a probe, and whether a decoder is installed -- so that checking every
    // file first holds up no one's thumbnails for long. A file that fails to decode
    // all the same is found by its thumbnails, and by an export (Exporter::unreadable).
    const media::Info info = media::probe(job.path);
    if (cancelled(job.generation)) return;
    if (!info.ok) {
        r.failed = r.picturesFailed = true;
        r.error = info.error;
    } else if (info.hasVideo && !media::decodable(info)) {
        r.failed = r.picturesFailed = true;
        r.error = L"Windows has no decoder for its video format (is the codec installed?).";
    }
    post(std::move(r));
}

void MediaStore::servePendingChecks() {
    for (;;) {
        Job job;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            if (quit_ || checks_.empty()) return;
            job = checks_.front();
            checks_.pop_front();
        }
        checkPictures(job);
    }
}

void MediaStore::readPictures(const Job& job) {
    auto result = [&] {
        Result r; r.sourceId = job.sourceId; r.generation = job.generation; r.serial = job.serial;
        return r;
    };
    const media::Info info = media::probe(job.path);
    if (!info.ok || !info.hasVideo) {
        Result r = result();
        r.failed = r.picturesFailed = !info.ok;
        r.error = info.error;
        r.thumbsDone = r.picturesChecked = true;
        post(std::move(r));
        return;
    }

    media::Reader rd;
    std::wstring err;
    if (!rd.open(job.path, kThumbW, kThumbH, &err)) {
        Result r = result();
        r.failed = r.picturesFailed = true;
        r.error = err;
        r.thumbsDone = r.picturesChecked = true;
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
    // file whose key frames are further apart gets fewer, distinct ones. A time that
    // lands on the key frame the last one did isn't decoded again (KeyProbe).
    const int64_t dur = std::max<int64_t>(1, info.durationHns);
    const int64_t step = std::max<int64_t>(5000000, dur / 300);
    int targets = 0, distinct = 0;
    Result batch = result();
    auto last = std::chrono::steady_clock::now();
    double decodeMs = 0.0;   // the time the key frames decoded here took, and how many
    int decodes = 0;
    int64_t lastPts = INT64_MIN;
    media::KeyProbe probe;
    const bool probing = probe.open(job.path, info.videoOffsetHns);
    int64_t lastKey = INT64_MIN;
    for (int64_t t = 0; t < dur; t += step) {
        if (cancelled(job.generation)) return;
        servePendingChecks();
        ++targets;
        if (probing) {
            const int64_t key = probe.landsOn(t);
            if (key != INT64_MIN && key == lastKey) continue;
            lastKey = key;
        }
        const int before = rd.decodedCount();
        const auto d0 = std::chrono::steady_clock::now();
        media::FramePtr f = rd.keyFrameAt(t);
        if (rd.decodedCount() > before) {
            decodeMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - d0).count();
            decodes += rd.decodedCount() - before;
        }
        if (!f) continue;
        if (f->pts > lastPts) {
            batch.thumbs.push_back(f);
            lastPts = f->pts;
            ++distinct;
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

    // Where every frame really starts, from the file's index (no decoding).
    servePendingChecks();
    ServingChecks wanted{ this, job.generation };
    std::vector<int64_t> times = media::frameTimes(job.path, info.videoOffsetHns, ServingChecks::ask, &wanted);
    if (cancelled(job.generation)) return;
    {
        Result r = result();
        r.hasFrameStarts = true;
        r.frameStarts.reserve(times.size());
        for (int64_t h : times) r.frameStarts.push_back(tb::fromHns(h));
        post(std::move(r));
    }

    // Key frames far apart leave the filmstrip repeating itself: fewer than 70% of the
    // thumbnails asked for came out distinct. Where that is so, the thumbnails are made
    // again from the exact frames, in one pass forward through the file -- where that
    // is what it is (the step within the reader's forward reach: 7.5 minutes of video
    // at most) and costs little: under 20 s, as estimated from the key frames' own
    // decode time (which overstates it), and given up, the key frames kept, if it
    // takes longer all the same.
    constexpr double kBudgetMs = 20000.0;
    const size_t frames = times.size();
    const bool sparse = distinct * 10 < targets * 7;
    const bool cheap = decodes == 0 || decodeMs / decodes * (double)frames <= kBudgetMs;
    if (!sparse || frames == 0 || step > media::kForwardHns || !cheap) return;
    media::Reader exact;
    if (!exact.open(job.path, kThumbW, kThumbH, nullptr)) return;
    Result all = result();
    all.replaceThumbs = true;
    const auto started = std::chrono::steady_clock::now();
    for (int64_t t = 0; t < dur; t += step) {
        if (cancelled(job.generation)) return;
        servePendingChecks();
        if (std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count() > kBudgetMs)
            return;
        media::FramePtr f = exact.frameAt(t);   // decoding forward: one pass through the file
        if (f && (all.thumbs.empty() || f->pts > all.thumbs.back()->pts)) all.thumbs.push_back(f);
    }
    all.thumbsDone = true;
    if (!all.thumbs.empty()) post(std::move(all));
}
