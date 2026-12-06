#pragma once
// The folders the project dialogs start in, and the one remembered between sessions;
// and whether two paths are one file.
#include "launch.h"
#include <windows.h>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

namespace folders {

// The folder `path` is in, without a trailing separator -- except a drive's root,
// "D:\", whose separator is the folder ("D:" alone means the drive's current folder,
// which is something else). Empty for a bare file name, and for a network share's
// root, "\\server\share": nothing above that is a folder ("\\server" isn't, and
// "\" would be the current drive's root).
inline std::wstring parentOf(const std::wstring& path) {
    const size_t s = path.find_last_of(L"\\/");
    if (s == std::wstring::npos) return std::wstring();
    auto sep = [](wchar_t c) { return c == L'\\' || c == L'/'; };
    if (path.size() > 2 && sep(path[0]) && sep(path[1])) {
        const size_t server = path.find_first_of(L"\\/", 2);   // the separator after "\\server"
        if (server == std::wstring::npos || s <= server) return std::wstring();
    }
    if (s > 0 && path[s - 1] == L':') return path.substr(0, s + 1);
    return path.substr(0, s);
}

// Files are replaced by way of a scratch file beside them, moved into place once
// complete, so a write that fails part way leaves whatever was at the path as it was.
// The scratch file for `path`: its name with "." + `what` before the extension (which a
// writer may tell the format by). It is the writer's own and is overwritten -- what a
// crash left there is reclaimed by the next write; work that is finished but couldn't
// be moved into place is given a name of its own instead (mfio::finishExport).
inline std::wstring scratchBeside(const std::wstring& path, const wchar_t* what) {
    const size_t slash = path.find_last_of(L"\\/");
    const size_t dot = path.find_last_of(L'.');
    const size_t at = dot != std::wstring::npos && (slash == std::wstring::npos || dot > slash + 1) ? dot : path.size();
    return path.substr(0, at) + L"." + what + path.substr(at);
}
// Move the finished `scratch` to `path`, replacing what is there. False if it can't be
// (the file at `path` open in another program, say); `scratch` is then as it was.
inline bool moveIntoPlace(const std::wstring& scratch, const std::wstring& path) {
    return MoveFileExW(scratch.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE;
}

// Whether `a` and `b` are one path: the same full path (GetFullPathName: "." and ".."
// resolved, separators made one kind), case aside. Touches no file.
inline bool samePath(const std::wstring& a, const std::wstring& b) {
    auto full = [](const std::wstring& p) {
        wchar_t buf[2048];
        const DWORD n = GetFullPathNameW(p.c_str(), 2048, buf, nullptr);
        return n > 0 && n < 2048 ? std::wstring(buf, n) : p;
    };
    return CompareStringOrdinal(full(a).c_str(), -1, full(b).c_str(), -1, TRUE) == CSTR_EQUAL;
}

// `dir` if it is a folder that exists, else the nearest folder above it that does --
// a project folder since renamed or deleted still starts a dialog as near to it as
// there is -- or empty when none does (a drive or share that isn't there any more).
inline std::wstring nearestExisting(std::wstring dir) {
    while (!dir.empty()) {
        const DWORD a = GetFileAttributesW(dir.c_str());
        if (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY)) return dir;
        const std::wstring up = parentOf(dir);
        if (up == dir) break;   // a root that isn't there
        dir = up;
    }
    return std::wstring();
}

// Each of `jobs` run on a thread of its own, and at most `timeoutMs` waited for them
// all: a file on a share whose server has gone away answers only when the network gives
// up, seconds later, and these are asked while the window waits. A result not ready in
// time comes back empty; its thread finishes on its own and the answer is dropped.
template <class T>
std::vector<std::optional<T>> allWithin(std::vector<std::function<T()>> jobs, unsigned timeoutMs) {
    struct Shared {
        std::mutex m;
        std::condition_variable cv;
        std::vector<std::optional<T>> out;
        size_t left = 0;
    };
    auto sh = std::make_shared<Shared>();   // outlives this call if a job does
    sh->out.resize(jobs.size());
    sh->left = jobs.size();
    for (size_t i = 0; i < jobs.size(); ++i)
        std::thread([sh, i, job = std::move(jobs[i])] {
            T r = job();
            std::lock_guard<std::mutex> lk(sh->m);
            sh->out[i] = std::move(r);
            if (--sh->left == 0) sh->cv.notify_one();
        }).detach();
    std::unique_lock<std::mutex> lk(sh->m);
    sh->cv.wait_for(lk, std::chrono::milliseconds(timeoutMs), [&] { return sh->left == 0; });
    return sh->out;
}

// nearestExisting, given at most `timeoutMs` to answer; empty if it takes longer. A
// folder on a network share whose server has gone away answers each probe only when
// the network gives up on it, seconds later, and this is asked on the way to opening
// a dialog: the window would hang meanwhile. The probe goes on in the background and
// its answer is dropped.
inline std::wstring nearestExistingWithin(const std::wstring& dir, unsigned timeoutMs) {
    if (dir.empty()) return std::wstring();
    return allWithin<std::wstring>({ [dir] { return nearestExisting(dir); } }, timeoutMs)[0].value_or(L"");
}

// launch::fileIdentity of each of `paths`, with at most `timeoutMs` to answer (allWithin):
// asked a drive or share at a time, each on a thread of its own, so a share whose
// server has gone away holds up only its own paths. Those not answered in time come
// back unknown.
inline std::vector<launch::FileIdentity> fileIdentitiesWithin(const std::vector<std::wstring>& paths,
                                                              unsigned timeoutMs) {
    // "C:" or "\\server\share", case aside; "" for what is neither.
    auto rootOf = [](const std::wstring& p) {
        std::wstring r;
        if (p.size() >= 2 && p[1] == L':') r = p.substr(0, 2);
        else if (p.size() > 2 && (p[0] == L'\\' || p[0] == L'/') && (p[1] == L'\\' || p[1] == L'/')) {
            const size_t server = p.find_first_of(L"\\/", 2);
            const size_t share = server == std::wstring::npos ? server : p.find_first_of(L"\\/", server + 1);
            r = p.substr(0, share);
        }
        for (wchar_t& c : r) c = (wchar_t)towlower(c);
        return r;
    };
    std::vector<std::wstring> roots;
    std::vector<std::vector<size_t>> members;
    for (size_t i = 0; i < paths.size(); ++i) {
        const std::wstring r = rootOf(paths[i]);
        size_t k = 0;
        while (k < roots.size() && roots[k] != r) ++k;
        if (k == roots.size()) { roots.push_back(r); members.emplace_back(); }
        members[k].push_back(i);
    }
    std::vector<std::function<std::vector<launch::FileIdentity>()>> jobs;
    for (const std::vector<size_t>& m : members) {
        std::vector<std::wstring> mine;
        for (size_t i : m) mine.push_back(paths[i]);
        jobs.push_back([mine] {
            std::vector<launch::FileIdentity> ids;
            for (const std::wstring& p : mine) ids.push_back(launch::fileIdentity(p));
            return ids;
        });
    }
    const auto answers = allWithin(std::move(jobs), timeoutMs);
    std::vector<launch::FileIdentity> out(paths.size());
    for (size_t k = 0; k < members.size(); ++k)
        if (answers[k])
            for (size_t j = 0; j < members[k].size(); ++j) out[members[k][j]] = (*answers[k])[j];
    return out;
}

// The folder of the last project opened or saved, kept as `value` under
// HKEY_CURRENT_USER\<key> so the next session starts there too. Empty if none was
// ever stored or it can't be read.
inline std::wstring remembered(const std::wstring& key, const wchar_t* value) {
    DWORD bytes = 0;
    if (RegGetValueW(HKEY_CURRENT_USER, key.c_str(), value, RRF_RT_REG_SZ, nullptr, nullptr, &bytes)
            != ERROR_SUCCESS || bytes < sizeof(wchar_t))
        return std::wstring();
    std::wstring s(bytes / sizeof(wchar_t), L'\0');
    if (RegGetValueW(HKEY_CURRENT_USER, key.c_str(), value, RRF_RT_REG_SZ, nullptr, &s[0], &bytes)
            != ERROR_SUCCESS)
        return std::wstring();
    s.resize(wcsnlen(s.c_str(), s.size()));   // the stored terminator, and any slack
    return s;
}
inline void remember(const std::wstring& key, const wchar_t* value, const std::wstring& dir) {
    HKEY k;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, key.c_str(), 0, nullptr, 0, KEY_SET_VALUE, nullptr, &k, nullptr)
            != ERROR_SUCCESS)
        return;
    RegSetValueExW(k, value, 0, REG_SZ, (const BYTE*)dir.c_str(), (DWORD)((dir.size() + 1) * sizeof(wchar_t)));
    RegCloseKey(k);
}

}  // namespace folders
