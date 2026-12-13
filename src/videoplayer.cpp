#include "videoplayer.h"
#include "timebase.h"
#include <objbase.h>
#include <algorithm>

namespace {
// How far ahead playback decodes: a few frames, enough to ride out a slow one.
constexpr size_t kAheadFrames = 6;
// No more than this ahead of the playhead, whatever the frame count (a still or a
// long gap is one entry).
constexpr int64_t kAheadTime = kRate / 2;
// Files kept open at once. Each holds a decoder; a timeline cutting between many
// files reopens the oldest when it comes back to it.
constexpr size_t kMaxOpen = 6;
}

VideoPlayer::VideoPlayer() = default;
VideoPlayer::~VideoPlayer() { stop(); }

void VideoPlayer::start(HWND notify, UINT msg) {
    if (thread_.joinable()) return;
    notify_ = notify;
    msg_ = msg;
    quit_ = false;
    thread_ = std::thread([this] { run(); });
}

void VideoPlayer::stop() {
    {
        std::lock_guard<std::mutex> lk(mtx_);
        quit_ = true;
    }
    cv_.notify_all();
    if (thread_.joinable()) thread_.join();
    readers_.clear();
}

void VideoPlayer::show(PicturePtr pic, int64_t t, bool playing) {
    {
        std::lock_guard<std::mutex> lk(mtx_);
        // Asked again for exactly what is shown (a repaint): nothing to do.
        if (pic == pic_ && t == target_ && playing == playing_) return;
        pic_ = std::move(pic);
        target_ = t;
        playing_ = playing;
        ++request_;
        queue_.clear();
    }
    cv_.notify_all();
}

void VideoPlayer::setBox(int w, int h) {
    {
        std::lock_guard<std::mutex> lk(mtx_);
        w = std::max(16, w); h = std::max(16, h);
        if (w == boxW_ && h == boxH_) return;
        boxW_ = w; boxH_ = h;
        ++boxGen_;
        ++request_;            // what is shown is decoded again, at the new size
        queue_.clear();
    }
    cv_.notify_all();
}

media::FramePtr VideoPlayer::frameFor(int64_t t, bool* exact) {
    bool wake = false;
    std::lock_guard<std::mutex> lk(mtx_);
    if (playing_ && t != target_) { target_ = t; wake = true; }
    // Frames whose time has passed make room for more. The last of them is still the
    // newest picture there is, so it shows until the next is out: a decoder slower than
    // the video drops frames rather than freezing on the one shown before. (Paused, the
    // one frame queued is for the time asked for last, and stays until the next is out.)
    while (queue_.size() > 1 && queue_[1].start <= t) { queue_.pop_front(); wake = true; }
    if (!queue_.empty() && queue_.front().end <= t && playing_) {
        lastShown_ = queue_.front().frame;
        queue_.pop_front(); wake = true;
    }
    bool ok = false;
    if (!queue_.empty() && queue_.front().start <= t && t < queue_.front().end) {
        lastShown_ = queue_.front().frame;
        ok = queue_.front().exact;
    }
    if (exact) *exact = ok;
    if (wake) cv_.notify_all();
    return lastShown_;
}

std::wstring VideoPlayer::problem(int sourceId, const std::wstring& path) const {
    std::lock_guard<std::mutex> lk(mtx_);
    auto it = problems_.find(sourceId);
    return it == problems_.end() || it->second.path != path ? std::wstring() : it->second.why;
}

void VideoPlayer::reload(int sourceId) {
    {
        std::lock_guard<std::mutex> lk(mtx_);
        forget_.insert(sourceId);
        problems_.erase(sourceId);
        ++request_;
        queue_.clear();
    }
    cv_.notify_all();
}

void VideoPlayer::forgetAll() {
    {
        std::lock_guard<std::mutex> lk(mtx_);
        forgetAll_ = true;
        forget_.clear();
        problems_.clear();
        // The picture too: it is the old project's, and decoding it again would
        // reopen the files just closed. The window shows the new one's when it has one.
        pic_.reset();
        lastShown_.reset();
        ++request_;
        queue_.clear();
    }
    cv_.notify_all();
}

void VideoPlayer::dropForgotten() {
    std::set<int> ids;
    bool all;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        ids.swap(forget_);
        all = forgetAll_;
        forgetAll_ = false;
    }
    if (all) { readers_.clear(); return; }
    std::erase_if(readers_, [&](const Open& o) { return ids.count(o.sourceId) != 0; });
}

media::Reader* VideoPlayer::reader(int sourceId, const std::wstring& path) {
    uint64_t box; int bw, bh;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        box = boxGen_; bw = boxW_; bh = boxH_;
    }
    if (box != readersBox_) { readers_.clear(); readersBox_ = box; }
    for (auto it = readers_.begin(); it != readers_.end(); ++it) {
        if (it->sourceId != sourceId) continue;
        if (it->path != path) { readers_.erase(it); break; }   // the id names another file now
        Open o = std::move(*it);
        readers_.erase(it);
        readers_.push_back(std::move(o));   // most recently used at the back
        return readers_.back().rd.get();
    }
    auto rd = std::make_unique<media::Reader>();
    std::wstring err;
    const bool ok = rd->open(path, bw, bh, &err);
    {
        std::lock_guard<std::mutex> lk(mtx_);
        if (ok) problems_.erase(sourceId);
        else problems_[sourceId] = { path, err };
    }
    // A file that won't open is remembered as such (a null reader) until the box
    // changes, its source is reloaded or names another path, or it is pushed out by
    // others -- rather than tried again every frame.
    if (readers_.size() >= kMaxOpen) readers_.pop_front();
    readers_.push_back({ sourceId, path, ok ? std::move(rd) : nullptr });
    return readers_.back().rd.get();
}

VideoPlayer::Out VideoPlayer::produce(const Picture& pic, int64_t t, bool quick) {
    Out o;
    const plan::VideoSpan* span = plan::at(pic.spans, t);
    // At the very end -- where a played-out timeline rests -- the last frame stays
    // up rather than the picture going black.
    if (!span && t >= pic.length && !pic.spans.empty() && pic.spans.back().end >= pic.length &&
        pic.spans.back().end > pic.spans.back().start) {
        Out last = produce(pic, pic.spans.back().end - 1, quick);
        last.start = std::min(last.start, t);
        last.end = std::max(last.end, t + 1);
        return last;
    }
    if (!span) {
        // Black until the next span starts.
        int64_t next = std::max(pic.length, t + 1);
        for (const plan::VideoSpan& s : pic.spans)
            if (s.start > t) { next = std::min(next, s.start); break; }
        o.start = t; o.end = next;
        return o;
    }
    auto p = pic.paths.find(span->sourceId);
    media::Reader* rd = p == pic.paths.end() ? nullptr : reader(span->sourceId, p->second);
    o.start = t; o.end = span->end;
    if (!rd) return o;
    const int64_t src = tb::toHns(span->srcFrame(t));
    if (quick && rd->reachable(src)) quick = false;   // the exact frame is as near
    media::FramePtr f = quick ? rd->keyFrameAt(src) : rd->frameAt(src);
    if (!f) return o;
    o.frame = f;
    if (span->still) { o.start = span->start; o.end = span->end; return o; }
    int64_t fs = span->start + (tb::fromHns(f->pts) - span->srcAt);
    int64_t fe = f->dur > 0 ? fs + std::max<int64_t>(1, tb::fromHns(f->dur)) : t + 1;
    if (quick) {
        // The key frame is the frame for t only where it starts at t: how long it lasts
        // is known once the frame after it has been read -- a duration a file stores may
        // be the nominal one, short of the next frame -- and that read is the exact pass,
        // one frame on from here.
        o.exact = fs == t;
    } else {
        // Until the next frame starts, which the reader has read to know which frame
        // this is; the source's last frame holds to the span's end.
        const int64_t until = rd->shownUntil();
        if (until == INT64_MAX) fe = span->end;
        else if (until != INT64_MIN) fe = span->start + (tb::fromHns(until) - span->srcAt);
        o.exact = true;
    }
    o.start = std::max(span->start, std::min(fs, t));
    o.end = std::min(span->end, std::max(fe, t + 1));
    return o;
}

void VideoPlayer::run() {
    const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    uint64_t stillDone = 0;            // the paused request whose exact frame is out
    for (;;) {
        PicturePtr pic;
        int64_t t = 0, cursor = 0;
        bool playing = false;
        uint64_t req = 0;
        bool forgotten;
        {
            std::unique_lock<std::mutex> lk(mtx_);
            auto needsWork = [&] {
                if (quit_ || forgetAll_ || !forget_.empty()) return true;
                if (!pic_) return false;
                if (!playing_) return stillDone != request_;
                if (queue_.size() >= kAheadFrames) return false;
                const int64_t from = queue_.empty() ? target_ : queue_.back().end;
                return from < pic_->length && from < target_ + kAheadTime;
            };
            cv_.wait(lk, needsWork);
            if (quit_) break;
            forgotten = forgetAll_ || !forget_.empty();
            pic = pic_; t = target_; playing = playing_; req = request_;
            // Nothing queued has passed: frameFor drops what has as the clock moves, and a
            // frame out after its time is never queued (below). So this follows the queue,
            // or with nothing queued starts at the clock.
            cursor = queue_.empty() ? t : queue_.back().end;
        }
        // Files let go of at once, not when next something is shown: another project
        // may show nothing, and the old one's files would stay open.
        if (forgotten) { dropForgotten(); continue; }
        if (!pic) continue;
        if (!playing) {
            // The key frame first when the exact one is a seek and a decode away, so
            // scrubbing shows something at once; then the exact frame.
            Out quick = produce(*pic, t, true);
            bool newer;
            {
                std::lock_guard<std::mutex> lk(mtx_);
                newer = request_ != req;
                if (!newer) { queue_.clear(); queue_.push_back(quick); }
            }
            if (notify_) PostMessageW(notify_, msg_, 0, 0);
            if (newer) continue;
            if (!quick.exact) {
                Out exact = produce(*pic, t, false);
                std::lock_guard<std::mutex> lk(mtx_);
                if (request_ != req) continue;
                queue_.clear();
                queue_.push_back(exact);
            }
            {
                std::lock_guard<std::mutex> lk(mtx_);
                if (request_ == req) stillDone = req;
            }
            if (notify_) PostMessageW(notify_, msg_, 0, 0);
            continue;
        }
        Out o = produce(*pic, cursor, false);
        if (const int ms = slowMs_; ms > 0) Sleep((DWORD)ms);
        ++produced_;
        o.start = cursor;                          // the queue stays contiguous
        if (o.end <= cursor) o.end = cursor + 1;
        bool tell;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            if (request_ != req) continue;         // something else is shown now
            if (o.end <= target_) {
                // Out after its time: the clock passed it during the decode, and what is
                // queued before it with it. It is still the newest picture there is, so
                // it shows until the next is out, and the next is decoded for where the
                // clock is now: a decoder slower than the video drops frames rather than
                // freezing on the one shown before.
                queue_.clear();
                lastShown_ = o.frame;
                tell = true;
            } else {
                tell = queue_.empty();
                if (!tell && cursor != queue_.back().end) continue;   // the queue moved on without it
                queue_.push_back(o);
            }
        }
        if (tell && notify_) PostMessageW(notify_, msg_, 0, 0);
    }
    readers_.clear();
    if (SUCCEEDED(co)) CoUninitialize();
}
