#include "dialogs.h"
#include "appicon.h"
#include "resource.h"
#include "volume.h"
#include <commctrl.h>
#include <commdlg.h>
#include <shellscalingapi.h>
#include <shobjidl.h>
#include <windowsx.h>
#include <wrl/client.h>
#include <algorithm>
#include <cmath>
#include <cwchar>

namespace dlg {

// ------------------------------------------------------------------ dialog layout
// These dialogs are built in code rather than from .rc resources, so they have to
// do what the dialog manager would otherwise do for them: take the system UI font
// at the target monitor's DPI, scale every coordinate by that DPI, and size things
// from *measured* text instead of from constants that only happen to fit at 100%
// scaling with one particular font. (Hardcoding both is what made the Remove
// Non-Voice dialog clip its wrapped intro paragraph and its checkbox label.)
// DlgUI is that scaffolding; every dialog below lays itself out through it.
// The monitor the pointer is on: where a dialog with no parent goes, since that is
// where the user just double-clicked.
static HMONITOR cursorMonitor() {
    POINT pt{};
    GetCursorPos(&pt);
    return MonitorFromPoint(pt, MONITOR_DEFAULTTOPRIMARY);
}

struct DlgUI {
    HINSTANCE hInst = GetModuleHandleW(nullptr);
    HWND dlg = nullptr;
    UINT dpi = 96;
    HFONT font = nullptr;
    bool ownFont = false;
    int lineH = 16;                       // one line of the UI font
    int margin = 16, gap = 12, rowGap = 10;   // scaled in the constructor

    explicit DlgUI(HWND parent) {
        UINT d = parent ? GetDpiForWindow(parent) : 0;
        if (!parent) {   // the monitor create() puts it on; monitors can differ in scale
            UINT dx = 0, dy = 0;
            if (SUCCEEDED(GetDpiForMonitor(cursorMonitor(), MDT_EFFECTIVE_DPI, &dx, &dy))) d = dx;
        }
        dpi = d ? d : 96;
        NONCLIENTMETRICSW ncm{}; ncm.cbSize = sizeof(ncm);
        if (SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0, dpi)) {
            font = CreateFontIndirectW(&ncm.lfMessageFont);
            ownFont = font != nullptr;
        }
        if (!font) font = (HFONT)GetStockObject(DEFAULT_GUI_FONT);
        lineH = measure(L"Ag").cy;
        margin = S(16); gap = S(12); rowGap = S(10);
    }
    ~DlgUI() { if (ownFont) DeleteObject(font); }
    DlgUI(const DlgUI&) = delete;
    DlgUI& operator=(const DlgUI&) = delete;

    int S(int v) const { return MulDiv(v, (int)dpi, 96); }
    int rowH()  const { return std::max(S(22), lineH + S(6)); }   // combo / checkbox row
    int editH() const { return std::max(S(22), lineH + S(8)); }   // edit box (has a border)
    int btnH()  const { return std::max(S(28), lineH + S(12)); }

    // Measured text size. wrapWidth > 0 word-wraps to that width (multi-line).
    SIZE measure(const wchar_t* text, int wrapWidth = 0) const {
        HDC dc = GetDC(nullptr);
        HFONT old = (HFONT)SelectObject(dc, font);
        RECT r{ 0, 0, wrapWidth > 0 ? wrapWidth : 0, 0 };
        DrawTextW(dc, text, -1, &r, DT_CALCRECT | DT_NOPREFIX |
                                    (wrapWidth > 0 ? DT_WORDBREAK : DT_SINGLELINE));
        SelectObject(dc, old); ReleaseDC(nullptr, dc);
        return SIZE{ r.right - r.left, r.bottom - r.top };
    }
    int textW(const wchar_t* t) const { return measure(t).cx; }
    int btnW(const wchar_t* t) const { return std::max(S(84), textW(t) + S(28)); }
    int checkW(const wchar_t* t) const { return textW(t) + S(26); }   // + box and spacing
    int comboW(const wchar_t* t) const { return textW(t) + S(38); }   // + drop-down arrow

    // Create the dialog window sized to hold `clientW` x `clientH` of content,
    // centred on the parent but kept inside its monitor's work area. With no parent
    // (a copy of the app that has no window yet), centred on the monitor the pointer
    // is on, which is where the user just double-clicked.
    HWND create(const wchar_t* cls, const wchar_t* title, HWND parent, int clientW, int clientH) {
        const DWORD style = WS_POPUP | WS_CAPTION | WS_SYSMENU, ex = WS_EX_DLGMODALFRAME;
        RECT r{ 0, 0, clientW, clientH };
        AdjustWindowRectExForDpi(&r, style, FALSE, ex, dpi);
        const int W = r.right - r.left, H = r.bottom - r.top;
        const HMONITOR mon = parent ? MonitorFromWindow(parent, MONITOR_DEFAULTTONEAREST) : cursorMonitor();
        MONITORINFO mi{}; mi.cbSize = sizeof(mi);
        const bool haveMonitor = GetMonitorInfoW(mon, &mi) != FALSE;
        RECT pr{};
        if (parent) GetWindowRect(parent, &pr);
        else if (haveMonitor) pr = mi.rcWork;
        int x = pr.left + ((pr.right - pr.left) - W) / 2;
        int y = pr.top + ((pr.bottom - pr.top) - H) / 2;
        if (haveMonitor) {
            x = std::max((int)mi.rcWork.left, std::min(x, (int)mi.rcWork.right - W));
            y = std::max((int)mi.rcWork.top, std::min(y, (int)mi.rcWork.bottom - H));
        }
        dlg = CreateWindowExW(ex, cls, title, style, x, y, W, H, parent, nullptr, hInst, nullptr);
        return dlg;
    }

    HWND ctl(const wchar_t* cls, const wchar_t* text, DWORD style,
             int x, int y, int w, int h, int id = 0, DWORD ex = 0) const {
        HWND c = CreateWindowExW(ex, cls, text, WS_CHILD | WS_VISIBLE | style,
                                 x, y, w, h, dlg, (HMENU)(INT_PTR)id, hInst, nullptr);
        if (c) SendMessageW(c, WM_SETFONT, (WPARAM)font, TRUE);
        return c;
    }
    HWND label(const wchar_t* t, int x, int y, int w, int h, DWORD style = 0) const {
        return ctl(L"STATIC", t, style, x, y, w, h);
    }
    // A label vertically centred against a control of height `h` on the same row.
    HWND rowLabel(const wchar_t* t, int x, int y, int w, int h) const {
        return label(t, x, y + (h - lineH) / 2, w, lineH);
    }
    HWND edit(const wchar_t* t, int x, int y, int w) const {
        return ctl(L"EDIT", t, WS_TABSTOP | ES_AUTOHSCROLL, x, y, w, editH(), 0, WS_EX_CLIENTEDGE);
    }
    HWND combo(int x, int y, int w, int items, int id = 0) const {
        return ctl(L"COMBOBOX", L"", WS_TABSTOP | CBS_DROPDOWNLIST | WS_VSCROLL,
                   x, y, w, rowH() + items * (lineH + S(4)), id);
    }
    HWND button(const wchar_t* t, int x, int y, int w, int h, int id, bool def = false) const {
        return ctl(L"BUTTON", t, WS_TABSTOP | (def ? BS_DEFPUSHBUTTON : 0), x, y, w, h, id);
    }
    HWND check(const wchar_t* t, int x, int y, int w) const {
        return ctl(L"BUTTON", t, WS_TABSTOP | BS_AUTOCHECKBOX, x, y, w, rowH());
    }
    HWND radio(const wchar_t* t, int x, int y, int w, bool group) const {
        return ctl(L"BUTTON", t, WS_TABSTOP | BS_AUTORADIOBUTTON | (group ? WS_GROUP : 0),
                   x, y, w, rowH());
    }
};

// ------------------------------------------------------------ "Applies to:" line
// Both effect dialogs open from a right-click menu that has already chosen *what*
// to process, so they restate it. That line is the one thing the user must be able
// to read before pressing Apply, and it is usually longer than anything else in the
// dialog, so it may widen the frame up to a limit, then wrap onto a second line;
// anything longer still is cut at the end, so what matters most goes first.
struct ScopeLine {
    std::wstring text;
    int height = 0;

    explicit ScopeLine(const std::wstring& scopeLabel) : text(L"Applies to: " + scopeLabel) {}

    // Grow `contentW` to fit the line where that is reasonable. Call before
    // anything else is measured against contentW.
    void widen(const DlgUI& ui, int& contentW) const {
        contentW = std::max(contentW, std::min(ui.textW(text.c_str()), ui.S(460)));
    }
    // Height needed at the final content width, capped at two lines -- or always
    // two, for a line that will change while the dialog is open.
    void measure(const DlgUI& ui, int contentW, bool reserveTwoLines = false) {
        height = reserveTwoLines ? ui.lineH * 2
                                 : std::min((int)ui.measure(text.c_str(), contentW).cy, ui.lineH * 2);
    }
    int step(const DlgUI& ui) const { return height + ui.S(14); }
    HWND build(const DlgUI& ui, int& y, int contentW) const {
        // Wraps onto the second line it may have. No SS_ENDELLIPSIS: that makes a
        // static single-line whatever else is set, so the second line would never
        // be used. SS_EDITCONTROL keeps a partly-visible third line from showing.
        // SS_NOPREFIX: the line quotes clip and track names, and an & in one is a
        // character to show, not a mnemonic to underline the next letter with.
        HWND lbl = ui.label(text.c_str(), ui.margin, y, contentW, height, SS_EDITCONTROL | SS_NOPREFIX);
        y += step(ui);
        return lbl;
    }
};

// `parent` may be null: a dialog of a copy of the app that has no window yet.
static void runModal(HWND hwnd, HWND parent) {
    if (parent) EnableWindow(parent, FALSE);
    ShowWindow(hwnd, SW_SHOW);
    SetForegroundWindow(hwnd);
    MSG msg;
    while (IsWindow(hwnd) && GetMessage(&msg, nullptr, 0, 0) > 0) {
        if (!IsDialogMessage(hwnd, &msg)) {
            TranslateMessage(&msg);
            DispatchMessage(&msg);
        }
    }
    if (parent) {
        EnableWindow(parent, TRUE);
        SetForegroundWindow(parent);
    }
}

// ------------------------------------------------------------------ prompt text
struct PromptState {
    std::wstring* out;
    bool ok = false;
    HWND edit = nullptr;
};

static LRESULT CALLBACK PromptProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    auto* st = (PromptState*)GetWindowLongPtrW(h, GWLP_USERDATA);
    switch (m) {
    case WM_COMMAND:
        if (LOWORD(w) == IDOK) {
            wchar_t buf[512]; GetWindowTextW(st->edit, buf, 512);
            *st->out = buf; st->ok = true; DestroyWindow(h); return 0;
        } else if (LOWORD(w) == IDCANCEL) {
            st->ok = false; DestroyWindow(h); return 0;
        }
        break;
    case WM_CLOSE: st->ok = false; DestroyWindow(h); return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

bool promptText(HWND parent, const wchar_t* title, const wchar_t* label, std::wstring& text) {
    static bool reg = false;
    HINSTANCE hInst = GetModuleHandleW(nullptr);
    if (!reg) {
        WNDCLASSW wc{}; wc.lpfnWndProc = PromptProc; wc.hInstance = hInst;
        wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
        wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
        wc.lpszClassName = L"VCE_Prompt"; RegisterClassW(&wc); reg = true;
    }
    PromptState st; st.out = &text;
    DlgUI ui(parent);

    const int contentW = std::max(ui.S(330), ui.textW(label));
    const int bw = ui.btnW(L"Cancel"), bh = ui.btnH();
    const int clientH = ui.margin + ui.lineH + ui.S(6) + ui.editH() + ui.S(18) + bh + ui.margin;
    HWND h = ui.create(L"VCE_Prompt", title, parent, ui.margin * 2 + contentW, clientH);
    SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)&st);

    int y = ui.margin;
    ui.label(label, ui.margin, y, contentW, ui.lineH);  y += ui.lineH + ui.S(6);
    st.edit = ui.edit(text.c_str(), ui.margin, y, contentW);
    y += ui.editH() + ui.S(18);
    const int right = ui.margin + contentW;
    ui.button(L"OK", right - bw * 2 - ui.S(8), y, bw, bh, IDOK, true);
    ui.button(L"Cancel", right - bw, y, bw, bh, IDCANCEL);
    SendMessageW(st.edit, EM_SETSEL, 0, -1);
    SetFocus(st.edit);

    runModal(h, parent);
    return st.ok;
}

// ------------------------------------------------------------------ open files
std::vector<std::wstring> openMediaFiles(HWND parent) {
    std::vector<std::wstring> result;
    std::vector<wchar_t> buf(65536, 0);
    OPENFILENAMEW ofn{}; ofn.lStructSize = sizeof(ofn); ofn.hwndOwner = parent;
    ofn.lpstrFilter =
        L"Video, audio and pictures\0"
        L"*.mp4;*.mov;*.m4v;*.mkv;*.avi;*.wmv;*.mts;*.m2ts;*.ts;*.3gp;*.webm;*.mpg;*.mpeg;"
        L"*.wav;*.mp3;*.m4a;*.aac;*.flac;*.wma;*.ogg;*.opus;*.aiff;*.aif;"
        L"*.png;*.jpg;*.jpeg;*.bmp;*.gif;*.tif;*.tiff;*.heic;*.webp\0"
        L"Video\0*.mp4;*.mov;*.m4v;*.mkv;*.avi;*.wmv;*.mts;*.m2ts;*.ts;*.3gp;*.webm;*.mpg;*.mpeg\0"
        L"Audio\0*.wav;*.mp3;*.m4a;*.aac;*.flac;*.wma;*.ogg;*.opus;*.aiff;*.aif\0"
        L"Pictures\0*.png;*.jpg;*.jpeg;*.bmp;*.gif;*.tif;*.tiff;*.heic;*.webp\0"
        L"All files\0*.*\0";
    ofn.lpstrFile = buf.data(); ofn.nMaxFile = (DWORD)buf.size();
    ofn.Flags = OFN_EXPLORER | OFN_ALLOWMULTISELECT | OFN_FILEMUSTEXIST | OFN_HIDEREADONLY |
                OFN_NOCHANGEDIR;
    if (!GetOpenFileNameW(&ofn)) return result;

    // Parse multiselect result.
    const wchar_t* p = buf.data();
    std::wstring dir = p; p += dir.size() + 1;
    if (*p == 0) { // single file selected (dir actually holds full path)
        result.push_back(dir);
    } else {
        while (*p) {
            std::wstring name = p; p += name.size() + 1;
            result.push_back(dir + L"\\" + name);
        }
    }
    return result;
}

// ------------------------------------------------------------------ export options
struct ExportState {
    mfio::ExportOptions* opts;
    std::wstring* path;
    std::wstring suggested;
    HWND cbFormat, cbRate, cbBits, cbBitrate, cbChannels;
    bool ok = false;
    HWND parent;
};

static const int kBitrates[] = { 96, 128, 160, 192, 256, 320 };
static const int kRates[]    = { 22050, 32000, 44100, 48000, 96000 };
static const int kBits[]     = { 16, 24, 32 };   // 32 = IEEE float (WAV only)

static void updateExportEnable(ExportState* st) {
    int fi = (int)SendMessageW(st->cbFormat, CB_GETCURSEL, 0, 0);
    bool isWav = (fi == 0);
    EnableWindow(st->cbBitrate, !isWav);   // bitrate only for compressed formats
    EnableWindow(st->cbBits, isWav);       // bit depth only for WAV
}

static LRESULT CALLBACK ExportProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    auto* st = (ExportState*)GetWindowLongPtrW(h, GWLP_USERDATA);
    switch (m) {
    case WM_COMMAND:
        if (HIWORD(w) == CBN_SELCHANGE && (HWND)l == st->cbFormat) {
            updateExportEnable(st);
            return 0;
        }
        if (LOWORD(w) == IDCANCEL) { st->ok = false; DestroyWindow(h); return 0; }
        if (LOWORD(w) == IDOK) {
            int fi = (int)SendMessageW(st->cbFormat, CB_GETCURSEL, 0, 0);
            int ri = (int)SendMessageW(st->cbRate, CB_GETCURSEL, 0, 0);
            int di = (int)SendMessageW(st->cbBits, CB_GETCURSEL, 0, 0);
            int bi = (int)SendMessageW(st->cbBitrate, CB_GETCURSEL, 0, 0);
            int ci = (int)SendMessageW(st->cbChannels, CB_GETCURSEL, 0, 0);
            mfio::ExportFormat fmt = (mfio::ExportFormat)fi;
            st->opts->format = fmt;
            st->opts->sampleRate = kRates[ri < 0 ? 3 : ri];
            st->opts->bitsPerSample = kBits[di < 0 ? 0 : di];
            st->opts->bitrateKbps = kBitrates[bi < 0 ? 3 : bi];
            st->opts->channels = (ci == 1) ? 1 : 2;

            // Save-file dialog with the matching extension.
            const wchar_t* ext = mfio::extensionFor(fmt);
            std::wstring name = st->suggested + ext;
            std::vector<wchar_t> buf(1024, 0);
            wcsncpy(buf.data(), name.c_str(), 1023);
            std::wstring filterStr = std::wstring(mfio::labelFor(fmt)) + L" (*" + ext + L")";
            std::vector<wchar_t> filter;
            auto app = [&](const std::wstring& s) { for (wchar_t c : s) filter.push_back(c); filter.push_back(0); };
            app(filterStr); app(std::wstring(L"*") + ext); filter.push_back(0);

            OPENFILENAMEW ofn{}; ofn.lStructSize = sizeof(ofn); ofn.hwndOwner = h;
            ofn.lpstrFilter = filter.data();
            ofn.lpstrFile = buf.data(); ofn.nMaxFile = 1024;
            ofn.lpstrDefExt = ext + 1; // skip dot
            ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
            if (GetSaveFileNameW(&ofn)) {
                *st->path = buf.data();
                st->ok = true;
                DestroyWindow(h);
            }
            return 0;
        }
        break;
    case WM_CLOSE: st->ok = false; DestroyWindow(h); return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

bool exportOptions(HWND parent, mfio::ExportOptions& opts, std::wstring& outPath,
                   const std::wstring& suggestedName) {
    static bool reg = false;
    HINSTANCE hInst = GetModuleHandleW(nullptr);
    if (!reg) {
        WNDCLASSW wc{}; wc.lpfnWndProc = ExportProc; wc.hInstance = hInst;
        wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
        wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
        wc.lpszClassName = L"VCE_Export"; RegisterClassW(&wc); reg = true;
    }
    ExportState st; st.opts = &opts; st.path = &outPath; st.suggested = suggestedName; st.parent = parent;
    DlgUI ui(parent);

    static const wchar_t* kRowLabels[] = { L"File type:", L"Sample rate:", L"Bit depth:",
                                           L"Bitrate:", L"Channels:" };
    int labelW = 0;
    for (auto* t : kRowLabels) labelW = std::max(labelW, ui.textW(t));
    int ctlW = ui.S(150);
    for (auto* t : { L"WAV (PCM)", L"MP3", L"AAC (.m4a)", L"Windows Media Audio",
                     L"32-bit float", L"192000 Hz", L"320 kbps", L"Stereo" })
        ctlW = std::max(ctlW, ui.comboW(t));
    const int contentW = labelW + ui.gap + ctlW;
    const int ctlX = ui.margin + labelW + ui.gap;
    const int rowH = ui.rowH(), step = rowH + ui.rowGap;
    const int bw = ui.btnW(L"Save..."), bh = ui.btnH();
    const int clientH = ui.margin + 5 * step + ui.S(8) + bh + ui.margin;

    HWND h = ui.create(L"VCE_Export", L"Save As...", parent, ui.margin * 2 + contentW, clientH);
    SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)&st);

    int y = ui.margin;
    auto row = [&](const wchar_t* t) {
        ui.rowLabel(t, ui.margin, y, labelW, rowH);
        HWND c = ui.combo(ctlX, y, ctlW, 8);
        y += step;
        return c;
    };
    st.cbFormat   = row(kRowLabels[0]);
    st.cbRate     = row(kRowLabels[1]);
    st.cbBits     = row(kRowLabels[2]);
    st.cbBitrate  = row(kRowLabels[3]);
    st.cbChannels = row(kRowLabels[4]);

    for (auto* f : { L"WAV (PCM)", L"MP3", L"AAC (.m4a)", L"Windows Media Audio" })
        SendMessageW(st.cbFormat, CB_ADDSTRING, 0, (LPARAM)f);
    for (int r : kRates) {
        std::wstring s = std::to_wstring(r) + L" Hz";
        SendMessageW(st.cbRate, CB_ADDSTRING, 0, (LPARAM)s.c_str());
    }
    for (auto* b : { L"16-bit", L"24-bit", L"32-bit float" })
        SendMessageW(st.cbBits, CB_ADDSTRING, 0, (LPARAM)b);
    for (int b : kBitrates) {
        std::wstring s = std::to_wstring(b) + L" kbps";
        SendMessageW(st.cbBitrate, CB_ADDSTRING, 0, (LPARAM)s.c_str());
    }
    SendMessageW(st.cbChannels, CB_ADDSTRING, 0, (LPARAM)L"Stereo");
    SendMessageW(st.cbChannels, CB_ADDSTRING, 0, (LPARAM)L"Mono");

    // defaults
    SendMessageW(st.cbFormat, CB_SETCURSEL, (int)opts.format, 0);
    int rIdx = 3; for (int i = 0; i < 5; ++i) if (kRates[i] == opts.sampleRate) rIdx = i;
    SendMessageW(st.cbRate, CB_SETCURSEL, rIdx, 0);
    int dIdx = 0; for (int i = 0; i < 3; ++i) if (kBits[i] == opts.bitsPerSample) dIdx = i;
    SendMessageW(st.cbBits, CB_SETCURSEL, dIdx, 0);
    int brIdx = 3; for (int i = 0; i < 6; ++i) if (kBitrates[i] == opts.bitrateKbps) brIdx = i;
    SendMessageW(st.cbBitrate, CB_SETCURSEL, brIdx, 0);
    SendMessageW(st.cbChannels, CB_SETCURSEL, opts.channels == 1 ? 1 : 0, 0);

    y += ui.S(8);
    const int right = ui.margin + contentW;
    ui.button(L"Save...", right - bw * 2 - ui.S(8), y, bw, bh, IDOK, true);
    ui.button(L"Cancel", right - bw, y, bw, bh, IDCANCEL);

    updateExportEnable(&st);
    SetFocus(st.cbFormat);
    runModal(h, parent);
    return st.ok;
}

// ------------------------------------------------------------ picture size and rate
// Shared by the export dialog and the project's format: a size, picked from a list
// or typed in, and a frame rate.
struct SizeChoice { int w, h; std::wstring label; };
struct RateChoice { int num, den; std::wstring label; };

static std::wstring sizeText(int w, int h) {
    return std::to_wstring(w) + L" × " + std::to_wstring(h);
}
static std::wstring rateText(int num, int den) {
    if (num <= 0 || den <= 0) return L"?";
    wchar_t b[32];
    if (num % den == 0) swprintf(b, 32, L"%d", num / den);
    else swprintf(b, 32, L"%.3f", (double)num / den);
    std::wstring s = b;
    if (s.find(L'.') != std::wstring::npos) {
        while (s.back() == L'0') s.pop_back();
        if (s.back() == L'.') s.pop_back();
    }
    return s;
}
// Standard sizes in the shape of `shapeW` x `shapeH` (the project's): the short side
// at 2160, 1440, 1080, 720 and 480, the long side to match -- so a portrait project
// is offered portrait sizes.
static std::vector<SizeChoice> sizesLike(int shapeW, int shapeH) {
    std::vector<SizeChoice> out;
    if (shapeW <= 0 || shapeH <= 0) { shapeW = 16; shapeH = 9; }
    const bool portrait = shapeH > shapeW;
    for (int s : { 2160, 1440, 1080, 720, 480 }) {
        int w, h;
        if (portrait) { w = s; h = (int)std::lround((double)s * shapeH / shapeW); }
        else { h = s; w = (int)std::lround((double)s * shapeW / shapeH); }
        w = std::max(2, (w + 1) & ~1); h = std::max(2, (h + 1) & ~1);
        out.push_back({ w, h, std::to_wstring(s) + L"p (" + sizeText(w, h) + L")" });
    }
    return out;
}
static std::vector<RateChoice> standardRates() {
    return { { 24000, 1001, L"23.976" }, { 24, 1, L"24" }, { 25, 1, L"25" }, { 30000, 1001, L"29.97" },
             { 30, 1, L"30" }, { 50, 1, L"50" }, { 60000, 1001, L"59.94" }, { 60, 1, L"60" } };
}

static int readInt(HWND edit, int fallback) {
    wchar_t b[32]; GetWindowTextW(edit, b, 32);
    wchar_t* end = nullptr;
    const long v = wcstol(b, &end, 10);
    return (end == b) ? fallback : (int)v;
}

// The rows a size-and-rate dialog is built of, and keeping them consistent: picking a
// size fills the boxes; typing in a box turns the list to "Custom".
struct SizeRows {
    std::vector<SizeChoice> sizes;      // after an optional "the project's" first entry
    std::vector<RateChoice> rates;
    HWND cbSize = nullptr, edW = nullptr, edH = nullptr, cbRate = nullptr;
    bool filling = false;

    void fillFromList() {
        const int i = (int)SendMessageW(cbSize, CB_GETCURSEL, 0, 0);
        if (i < 0 || i >= (int)sizes.size()) return;     // "Custom": leave the boxes
        filling = true;
        SetWindowTextW(edW, std::to_wstring(sizes[(size_t)i].w).c_str());
        SetWindowTextW(edH, std::to_wstring(sizes[(size_t)i].h).c_str());
        filling = false;
    }
    void typed() {
        if (filling) return;
        const int w = readInt(edW, 0), h = readInt(edH, 0);
        int match = (int)sizes.size();   // Custom
        for (int i = 0; i < (int)sizes.size(); ++i)
            if (sizes[(size_t)i].w == w && sizes[(size_t)i].h == h) { match = i; break; }
        SendMessageW(cbSize, CB_SETCURSEL, match, 0);
    }
    // The size and rate chosen; false (with why) when the boxes don't hold one.
    bool read(int& w, int& h, int& num, int& den, std::wstring& why) const {
        w = readInt(edW, 0); h = readInt(edH, 0);
        if (w < 16 || h < 16 || w > 8192 || h > 8192) {
            why = L"The width and height must each be between 16 and 8192 pixels.";
            return false;
        }
        w &= ~1; h &= ~1;   // the encoder works in 2x2 blocks
        const int r = (int)SendMessageW(cbRate, CB_GETCURSEL, 0, 0);
        if (r < 0 || r >= (int)rates.size()) { why = L"Pick a frame rate."; return false; }
        num = rates[(size_t)r].num; den = rates[(size_t)r].den;
        return true;
    }
    // Build the two rows at `y` (label column `labelW` wide).
    void build(const DlgUI& ui, int& y, int labelW, int contentW, int w, int h, int num, int den,
               int idSize, int idW, int idH) {
        const int rowH = ui.rowH(), step = rowH + ui.rowGap, eh = ui.editH();
        const int x = ui.margin + labelW + ui.gap;
        const int boxW = ui.S(64), timesW = ui.textW(L"×") + ui.S(12);
        const int comboW = std::max(ui.S(120), contentW - labelW - ui.gap - boxW * 2 - timesW - ui.S(12));
        ui.rowLabel(L"Size:", ui.margin, y, labelW, rowH);
        cbSize = ui.combo(x, y, comboW, 8, idSize);
        for (const SizeChoice& c : sizes) SendMessageW(cbSize, CB_ADDSTRING, 0, (LPARAM)c.label.c_str());
        SendMessageW(cbSize, CB_ADDSTRING, 0, (LPARAM)L"Custom");
        const int bx = x + comboW + ui.S(12);
        edW = ui.ctl(L"EDIT", std::to_wstring(w).c_str(), WS_TABSTOP | ES_NUMBER, bx, y + (rowH - eh) / 2,
                     boxW, eh, idW, WS_EX_CLIENTEDGE);
        ui.label(L"×", bx + boxW, y + (rowH - ui.lineH) / 2, timesW, ui.lineH, SS_CENTER);
        edH = ui.ctl(L"EDIT", std::to_wstring(h).c_str(), WS_TABSTOP | ES_NUMBER, bx + boxW + timesW,
                     y + (rowH - eh) / 2, boxW, eh, idH, WS_EX_CLIENTEDGE);
        y += step;
        ui.rowLabel(L"Frame rate:", ui.margin, y, labelW, rowH);
        cbRate = ui.combo(x, y, ui.S(140), 10);
        int pick = -1;
        for (int i = 0; i < (int)rates.size(); ++i) {
            SendMessageW(cbRate, CB_ADDSTRING, 0, (LPARAM)(rates[(size_t)i].label + L" fps").c_str());
            if (pick < 0 && (int64_t)rates[(size_t)i].num * den == (int64_t)num * rates[(size_t)i].den) pick = i;
        }
        if (pick < 0) {   // a rate not in the list (a file's own, say): offer it too
            rates.push_back({ num, den, rateText(num, den) });
            SendMessageW(cbRate, CB_ADDSTRING, 0, (LPARAM)(rateText(num, den) + L" fps").c_str());
            pick = (int)rates.size() - 1;
        }
        SendMessageW(cbRate, CB_SETCURSEL, pick, 0);
        y += step;
        typed();
    }
};

// ------------------------------------------------------------------ video export
enum { IDC_VX_SIZE = 2101, IDC_VX_W, IDC_VX_H, IDC_VX_QUALITY, IDC_VX_KBPS, IDC_VX_AUDIO };

struct VXState {
    VideoExportContext* ctx = nullptr;
    SizeRows rows;
    HWND cbQuality = nullptr, edKbps = nullptr, chAudio = nullptr, cbAudio = nullptr;
    bool fillingKbps = false;
    bool ok = false;
};
static const int kAudioKbps[] = { 96, 128, 160, 192 };

// The bit rate a quality step gives at the size and rate now in the boxes.
static void vxSuggest(VXState* st) {
    const int q = (int)SendMessageW(st->cbQuality, CB_GETCURSEL, 0, 0);
    if (q < 0 || q > 2) return;   // Custom: what was typed stands
    int w, h, num, den; std::wstring why;
    if (!st->rows.read(w, h, num, den, why)) return;
    st->fillingKbps = true;
    SetWindowTextW(st->edKbps, std::to_wstring(vexport::suggestedKbps(w, h, num, den, q)).c_str());
    st->fillingKbps = false;
}

static LRESULT CALLBACK VXProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    auto* st = (VXState*)GetWindowLongPtrW(h, GWLP_USERDATA);
    switch (m) {
    case WM_COMMAND: {
        if (!st) break;
        const int id = LOWORD(w), code = HIWORD(w);
        if (id == IDC_VX_SIZE && code == CBN_SELCHANGE) { st->rows.fillFromList(); vxSuggest(st); return 0; }
        if ((id == IDC_VX_W || id == IDC_VX_H) && code == EN_CHANGE) { st->rows.typed(); vxSuggest(st); return 0; }
        if ((HWND)l == st->rows.cbRate && code == CBN_SELCHANGE) { vxSuggest(st); return 0; }
        if (id == IDC_VX_QUALITY && code == CBN_SELCHANGE) { vxSuggest(st); return 0; }
        if (id == IDC_VX_KBPS && code == EN_CHANGE && !st->fillingKbps) {
            SendMessageW(st->cbQuality, CB_SETCURSEL, 3, 0);   // typed: Custom
            return 0;
        }
        if (id == IDC_VX_AUDIO && code == BN_CLICKED) {
            EnableWindow(st->cbAudio, SendMessageW(st->chAudio, BM_GETCHECK, 0, 0) == BST_CHECKED);
            return 0;
        }
        if (id == IDCANCEL) { DestroyWindow(h); return 0; }
        if (id == IDOK) {
            vexport::Options& o = st->ctx->opts;
            std::wstring why;
            if (!st->rows.read(o.width, o.height, o.fpsNum, o.fpsDen, why)) {
                MessageBoxW(h, why.c_str(), st->ctx->title.c_str(), MB_ICONINFORMATION);
                return 0;
            }
            const int kbps = readInt(st->edKbps, 0);
            if (kbps < 200 || kbps > 200000) {
                MessageBoxW(h, L"The bit rate must be between 200 and 200000 kbps.", st->ctx->title.c_str(),
                            MB_ICONINFORMATION);
                return 0;
            }
            o.videoKbps = kbps;
            o.audio = SendMessageW(st->chAudio, BM_GETCHECK, 0, 0) == BST_CHECKED;
            const int ai = (int)SendMessageW(st->cbAudio, CB_GETCURSEL, 0, 0);
            o.audioKbps = kAudioKbps[ai < 0 || ai > 3 ? 3 : ai];
            // Then where to.
            Microsoft::WRL::ComPtr<IFileSaveDialog> d;
            if (FAILED(CoCreateInstance(CLSID_FileSaveDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&d))))
                return 0;
            const COMDLG_FILTERSPEC types[] = { { L"MP4 video (*.mp4)", L"*.mp4" } };
            d->SetFileTypes(1, types);
            d->SetDefaultExtension(L"mp4");
            d->SetFileName((st->ctx->suggestedName + L".mp4").c_str());
            DWORD opt = 0;
            d->GetOptions(&opt);
            d->SetOptions(opt | FOS_OVERWRITEPROMPT | FOS_PATHMUSTEXIST | FOS_FORCEFILESYSTEM | FOS_NOCHANGEDIR);
            if (!st->ctx->startDir.empty()) {
                Microsoft::WRL::ComPtr<IShellItem> folder;
                if (SUCCEEDED(SHCreateItemFromParsingName(st->ctx->startDir.c_str(), nullptr, IID_PPV_ARGS(&folder))))
                    d->SetFolder(folder.Get());
            }
            if (FAILED(d->Show(h))) return 0;
            Microsoft::WRL::ComPtr<IShellItem> item;
            PWSTR p = nullptr;
            if (FAILED(d->GetResult(&item)) || FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &p))) return 0;
            st->ctx->path = p;
            CoTaskMemFree(p);
            st->ok = true;
            DestroyWindow(h);
            return 0;
        }
        break;
    }
    case WM_CLOSE: DestroyWindow(h); return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

bool videoExport(HWND parent, VideoExportContext& ctx) {
    static bool reg = false;
    HINSTANCE hInst = GetModuleHandleW(nullptr);
    if (!reg) {
        WNDCLASSW wc{}; wc.lpfnWndProc = VXProc; wc.hInstance = hInst;
        wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
        wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
        wc.lpszClassName = L"VCE_VideoExport"; RegisterClassW(&wc); reg = true;
    }
    VXState st; st.ctx = &ctx;
    DlgUI ui(parent);
    ScopeLine scope(ctx.scopeLabel);
    const vexport::Options o = ctx.opts;

    // The list: the project's own size first (when it has one), then standard sizes
    // in its shape.
    if (ctx.project.set())
        st.rows.sizes.push_back({ ctx.project.width, ctx.project.height,
                                  L"The project's (" + sizeText(ctx.project.width, ctx.project.height) + L")" });
    for (const SizeChoice& c : sizesLike(ctx.project.set() ? ctx.project.width : o.width,
                                         ctx.project.set() ? ctx.project.height : o.height))
        st.rows.sizes.push_back(c);
    st.rows.rates = standardRates();

    const int labelW = std::max({ ui.textW(L"Size:"), ui.textW(L"Frame rate:"), ui.textW(L"Quality:"),
                                  ui.textW(L"Sound:") }) + ui.S(4);
    int contentW = std::max(ui.S(460), labelW + ui.gap + ui.comboW(L"The project's (3840 × 2160)") +
                                       ui.S(12) + ui.S(64) * 2 + ui.S(30));
    scope.widen(ui, contentW);
    scope.measure(ui, contentW);
    const int rowH = ui.rowH(), step = rowH + ui.rowGap;
    const int bw = ui.btnW(L"Export…"), bh = ui.btnH();
    const int clientH = ui.margin + scope.step(ui) + 4 * step + ui.S(8) + bh + ui.margin;
    HWND h = ui.create(L"VCE_VideoExport", ctx.title.c_str(), parent, ui.margin * 2 + contentW, clientH);
    SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)&st);

    int y = ui.margin;
    scope.build(ui, y, contentW);
    st.rows.build(ui, y, labelW, contentW, o.width, o.height, o.fpsNum, o.fpsDen, IDC_VX_SIZE, IDC_VX_W, IDC_VX_H);
    const int x = ui.margin + labelW + ui.gap;
    ui.rowLabel(L"Quality:", ui.margin, y, labelW, rowH);
    st.cbQuality = ui.combo(x, y, ui.S(150), 4, IDC_VX_QUALITY);
    for (auto* t : { L"Smaller file", L"Standard", L"High", L"Custom" })
        SendMessageW(st.cbQuality, CB_ADDSTRING, 0, (LPARAM)t);
    const int eh = ui.editH(), kx = x + ui.S(150) + ui.S(12);
    st.edKbps = ui.ctl(L"EDIT", std::to_wstring(o.videoKbps).c_str(), WS_TABSTOP | ES_NUMBER, kx,
                       y + (rowH - eh) / 2, ui.S(80), eh, IDC_VX_KBPS, WS_EX_CLIENTEDGE);
    ui.rowLabel(L"kbps", kx + ui.S(86), y, ui.S(60), rowH);
    // Which step the bit rate it came with is, if any.
    int q = 3;
    for (int i = 0; i < 3; ++i)
        if (vexport::suggestedKbps(o.width, o.height, o.fpsNum, o.fpsDen, i) == o.videoKbps) q = i;
    SendMessageW(st.cbQuality, CB_SETCURSEL, q, 0);
    y += step;
    ui.rowLabel(L"Sound:", ui.margin, y, labelW, rowH);
    st.chAudio = ui.ctl(L"BUTTON", L"Include sound", WS_TABSTOP | BS_AUTOCHECKBOX, x, y,
                        ui.checkW(L"Include sound"), rowH, IDC_VX_AUDIO);
    SendMessageW(st.chAudio, BM_SETCHECK, o.audio ? BST_CHECKED : BST_UNCHECKED, 0);
    st.cbAudio = ui.combo(x + ui.checkW(L"Include sound") + ui.S(12), y, ui.S(110), 4);
    int ai = 3;
    for (int i = 0; i < 4; ++i) {
        SendMessageW(st.cbAudio, CB_ADDSTRING, 0, (LPARAM)(std::to_wstring(kAudioKbps[i]) + L" kbps").c_str());
        if (kAudioKbps[i] == o.audioKbps) ai = i;
    }
    SendMessageW(st.cbAudio, CB_SETCURSEL, ai, 0);
    EnableWindow(st.cbAudio, o.audio);
    y += step + ui.S(8);
    const int right = ui.margin + contentW;
    ui.button(L"Export…", right - bw * 2 - ui.S(8), y, bw, bh, IDOK, true);
    ui.button(L"Cancel", right - bw, y, bw, bh, IDCANCEL);
    SetFocus(st.rows.cbSize);
    runModal(h, parent);
    return st.ok;
}

// ------------------------------------------------------------------ project format
enum { IDC_VF_SIZE = 2201, IDC_VF_W, IDC_VF_H };
struct VFState { SizeRows rows; VideoFormat* f = nullptr; bool ok = false; };

static LRESULT CALLBACK VFProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    auto* st = (VFState*)GetWindowLongPtrW(h, GWLP_USERDATA);
    switch (m) {
    case WM_COMMAND: {
        if (!st) break;
        const int id = LOWORD(w), code = HIWORD(w);
        if (id == IDC_VF_SIZE && code == CBN_SELCHANGE) { st->rows.fillFromList(); return 0; }
        if ((id == IDC_VF_W || id == IDC_VF_H) && code == EN_CHANGE) { st->rows.typed(); return 0; }
        if (id == IDCANCEL) { DestroyWindow(h); return 0; }
        if (id == IDOK) {
            VideoFormat f; std::wstring why;
            if (!st->rows.read(f.width, f.height, f.fpsNum, f.fpsDen, why)) {
                MessageBoxW(h, why.c_str(), L"Project picture", MB_ICONINFORMATION);
                return 0;
            }
            *st->f = f;
            st->ok = true;
            DestroyWindow(h);
            return 0;
        }
        break;
    }
    case WM_CLOSE: DestroyWindow(h); return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

bool videoFormat(HWND parent, VideoFormat& f, const std::wstring& note) {
    static bool reg = false;
    HINSTANCE hInst = GetModuleHandleW(nullptr);
    if (!reg) {
        WNDCLASSW wc{}; wc.lpfnWndProc = VFProc; wc.hInstance = hInst;
        wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
        wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
        wc.lpszClassName = L"VCE_VideoFormat"; RegisterClassW(&wc); reg = true;
    }
    VFState st; st.f = &f;
    DlgUI ui(parent);
    const VideoFormat in = f.set() ? f : VideoFormat{ 1920, 1080, 30, 1 };
    for (const SizeChoice& c : sizesLike(16, 9)) st.rows.sizes.push_back(c);
    for (const SizeChoice& c : sizesLike(9, 16)) st.rows.sizes.push_back(c);
    st.rows.sizes.push_back({ 1080, 1080, L"Square (1080 × 1080)" });
    st.rows.rates = standardRates();
    const int labelW = std::max(ui.textW(L"Size:"), ui.textW(L"Frame rate:")) + ui.S(4);
    const int contentW = std::max(ui.S(440), labelW + ui.gap + ui.comboW(L"1440p (2560 × 1440)") +
                                             ui.S(12) + ui.S(64) * 2 + ui.S(30));
    const int noteH = note.empty() ? 0 : (int)ui.measure(note.c_str(), contentW).cy;
    const int step = ui.rowH() + ui.rowGap, bw = ui.btnW(L"Cancel"), bh = ui.btnH();
    const int clientH = ui.margin + (noteH ? noteH + ui.S(12) : 0) + 2 * step + ui.S(8) + bh + ui.margin;
    HWND h = ui.create(L"VCE_VideoFormat", L"Project picture", parent, ui.margin * 2 + contentW, clientH);
    SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)&st);
    int y = ui.margin;
    if (noteH) { ui.label(note.c_str(), ui.margin, y, contentW, noteH, SS_NOPREFIX); y += noteH + ui.S(12); }
    st.rows.build(ui, y, labelW, contentW, in.width, in.height, in.fpsNum, in.fpsDen, IDC_VF_SIZE, IDC_VF_W, IDC_VF_H);
    y += ui.S(8);
    const int right = ui.margin + contentW;
    ui.button(L"OK", right - bw * 2 - ui.S(8), y, bw, bh, IDOK, true);
    ui.button(L"Cancel", right - bw, y, bw, bh, IDCANCEL);
    SetFocus(st.rows.cbSize);
    runModal(h, parent);
    return st.ok;
}

// ------------------------------------------------------------------ progress
namespace {
struct ProgressState {
    const std::function<double()>* fraction = nullptr;
    const std::function<bool()>* done = nullptr;
    const std::function<void()>* cancel = nullptr;
    HWND bar = nullptr, cancelBtn = nullptr, pct = nullptr;
    bool cancelling = false;
};
constexpr UINT_PTR kProgressTimer = 1;

void progressCancel(ProgressState* st) {
    if (st->cancelling) return;
    st->cancelling = true;
    (*st->cancel)();
    SetWindowTextW(st->cancelBtn, L"Cancelling…");
    EnableWindow(st->cancelBtn, FALSE);
}

LRESULT CALLBACK ProgressProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    auto* st = (ProgressState*)GetWindowLongPtrW(h, GWLP_USERDATA);
    switch (m) {
    case WM_TIMER:
        if (st && w == kProgressTimer) {
            if ((*st->done)()) { KillTimer(h, kProgressTimer); DestroyWindow(h); return 0; }
            const double f = std::max(0.0, std::min(1.0, (*st->fraction)()));
            SendMessageW(st->bar, PBM_SETPOS, (WPARAM)(f * 1000), 0);
            wchar_t b[16]; swprintf(b, 16, L"%d%%", (int)(f * 100));
            SetWindowTextW(st->pct, b);
        }
        return 0;
    case WM_COMMAND:
        if (st && LOWORD(w) == IDCANCEL) { progressCancel(st); return 0; }
        break;
    // Closing it is cancelling: the window stays until the job has actually stopped.
    case WM_CLOSE: if (st) progressCancel(st); return 0;
    }
    return DefWindowProcW(h, m, w, l);
}
} // namespace

void progress(HWND parent, const std::wstring& title, const std::wstring& text,
              const std::function<double()>& fraction, const std::function<bool()>& done,
              const std::function<void()>& cancel) {
    if (done()) return;
    static bool reg = false;
    HINSTANCE hInst = GetModuleHandleW(nullptr);
    if (!reg) {
        WNDCLASSW wc{}; wc.lpfnWndProc = ProgressProc; wc.hInstance = hInst;
        wc.hCursor = LoadCursor(nullptr, IDC_APPSTARTING);
        wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
        wc.lpszClassName = L"VCE_Progress"; RegisterClassW(&wc); reg = true;
    }
    ProgressState st; st.fraction = &fraction; st.done = &done; st.cancel = &cancel;
    DlgUI ui(parent);
    const int contentW = std::max(ui.S(420), std::min(ui.textW(text.c_str()), ui.S(560)));
    const int textH = (int)ui.measure(text.c_str(), contentW).cy;
    const int barH = ui.S(18), bw = ui.btnW(L"Cancelling…"), bh = ui.btnH();
    const int clientH = ui.margin + textH + ui.S(12) + barH + ui.S(16) + bh + ui.margin;
    HWND h = ui.create(L"VCE_Progress", title.c_str(), parent, ui.margin * 2 + contentW, clientH);
    SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)&st);
    int y = ui.margin;
    ui.label(text.c_str(), ui.margin, y, contentW, textH, SS_NOPREFIX | SS_EDITCONTROL);
    y += textH + ui.S(12);
    const int pctW = ui.textW(L"100%") + ui.S(8);
    st.bar = ui.ctl(PROGRESS_CLASSW, L"", 0, ui.margin, y, contentW - pctW, barH);
    SendMessageW(st.bar, PBM_SETRANGE32, 0, 1000);
    st.pct = ui.label(L"0%", ui.margin + contentW - pctW + ui.S(6), y + (barH - ui.lineH) / 2, pctW, ui.lineH);
    y += barH + ui.S(16);
    st.cancelBtn = ui.button(L"Cancel", ui.margin + contentW - bw, y, bw, bh, IDCANCEL);
    SetTimer(h, kProgressTimer, 100, nullptr);
    runModal(h, parent);
}

// ------------------------------------------------------------------ volume
struct VolumeState {
    VolumeContext* ctx = nullptr;
    std::wstring shown;         // the text the box opened with
    HWND edit = nullptr, reading = nullptr, how = nullptr, ok = nullptr;
    bool accepted = false;
};

static const wchar_t* kVolumeHow =
    L"Type a percentage (150%) or decibels (+3.5 dB, -6 dB). 100% plays it as "
    L"recorded, 0% is silent, and the most is 1600% (+24 dB).";

// What the box reads as, beside it, in both units since it may have been typed in
// either: "= 150%, +3.5 dB". Text it can't read leaves that blank and says why in
// place of the how-to line under the box, which is what that line is for.
static void volumeUpdate(VolumeState* st) {
    wchar_t buf[128]; GetWindowTextW(st->edit, buf, 128);
    const std::wstring text = buf;
    std::wstring reading, how = kVolumeHow;
    bool usable = true;
    if (text == st->shown) {
        reading = L"= " + vol::percent(st->ctx->gain) + L", " + vol::decibels(st->ctx->gain) + L" (as now)";
    } else {
        const vol::Parsed p = vol::parse(text);
        usable = p.ok;
        if (p.ok) reading = L"= " + vol::percent(p.gain) + L", " + vol::decibels(p.gain);
        else how = p.why;
    }
    SetWindowTextW(st->reading, reading.c_str());
    SetWindowTextW(st->how, how.c_str());
    EnableWindow(st->ok, usable);
}

static LRESULT CALLBACK VolumeProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    auto* st = (VolumeState*)GetWindowLongPtrW(h, GWLP_USERDATA);
    switch (m) {
    case WM_COMMAND:
        if (st && (HWND)l == st->edit && HIWORD(w) == EN_CHANGE) { volumeUpdate(st); return 0; }
        if (LOWORD(w) == IDOK && st) {
            wchar_t buf[128]; GetWindowTextW(st->edit, buf, 128);
            if (buf != st->shown) {
                const vol::Parsed p = vol::parse(buf);
                if (!p.ok) { MessageBeep(MB_ICONWARNING); return 0; }   // Enter while unreadable
                st->ctx->gain = p.gain;
            }
            st->accepted = true; DestroyWindow(h); return 0;
        }
        if (LOWORD(w) == IDCANCEL) { DestroyWindow(h); return 0; }
        break;
    case WM_CLOSE: DestroyWindow(h); return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

bool volume(HWND parent, VolumeContext& ctx) {
    static bool reg = false;
    HINSTANCE hInst = GetModuleHandleW(nullptr);
    if (!reg) {
        WNDCLASSW wc{}; wc.lpfnWndProc = VolumeProc; wc.hInstance = hInst;
        wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
        wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
        wc.lpszClassName = L"VCE_Volume"; RegisterClassW(&wc); reg = true;
    }
    static const wchar_t* kLabel = L"Volume:";
    VolumeState st; st.ctx = &ctx; st.shown = vol::percent(ctx.gain);
    DlgUI ui(parent);
    ScopeLine scope(ctx.scopeLabel);

    // The reading beside the box is sized for its longest form, so it never wraps
    // or clips as the text changes. The how-to line under it is given two lines at
    // least, which every refusal parse() can give fits in.
    const int labelW = ui.textW(kLabel) + ui.S(8);
    const int editW = ui.S(100);
    const int readW = ui.textW(L"= 1600%, +24.1 dB (as now)") + ui.S(8);
    int contentW = std::max(ui.S(380), labelW + editW + ui.S(10) + readW);
    scope.widen(ui, contentW);
    scope.measure(ui, contentW);
    const int howH = std::max((int)ui.measure(kVolumeHow, contentW).cy, ui.lineH * 2);
    const int noteH = ctx.note.empty() ? 0 : (int)ui.measure(ctx.note.c_str(), contentW).cy;
    const int bw = ui.btnW(L"Cancel"), bh = ui.btnH(), eh = ui.editH();
    const int clientH = ui.margin + scope.step(ui) + eh + ui.S(12) + howH +
                        (noteH ? ui.S(8) + noteH : 0) + ui.S(18) + bh + ui.margin;
    HWND h = ui.create(L"VCE_Volume", ctx.title.c_str(), parent, ui.margin * 2 + contentW, clientH);
    SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)&st);

    int y = ui.margin;
    scope.build(ui, y, contentW);
    ui.rowLabel(kLabel, ui.margin, y, labelW, eh);
    st.edit = ui.edit(st.shown.c_str(), ui.margin + labelW, y, editW);
    st.reading = ui.label(L"", ui.margin + labelW + editW + ui.S(10), y + (eh - ui.lineH) / 2,
                          contentW - labelW - editW - ui.S(10), ui.lineH, SS_NOPREFIX);
    y += eh + ui.S(12);
    st.how = ui.label(kVolumeHow, ui.margin, y, contentW, howH, SS_NOPREFIX);
    y += howH;
    // SS_NOPREFIX: the note may quote a clip's or track's name, and an & in it is a
    // character, not a mnemonic.
    if (noteH) { y += ui.S(8); ui.label(ctx.note.c_str(), ui.margin, y, contentW, noteH, SS_NOPREFIX); y += noteH; }
    y += ui.S(18);
    const int right = ui.margin + contentW;
    st.ok = ui.button(L"OK", right - bw * 2 - ui.S(8), y, bw, bh, IDOK, true);
    ui.button(L"Cancel", right - bw, y, bw, bh, IDCANCEL);
    volumeUpdate(&st);
    SendMessageW(st.edit, EM_SETSEL, 0, -1);
    SetFocus(st.edit);

    runModal(h, parent);
    return st.accepted;
}

// ------------------------------------------------------------------ history
// The list is owner-drawn for one reason: the difference between a step that is in
// effect and one that was undone has to be visible at a glance, and a plain listbox
// can only vary the text. So applied steps are drawn in the normal text colour and
// undone ones greyed, with a marker column carrying the same distinction for anyone
// who can't rely on the colour.
struct HistoryState {
    HistoryContext* ctx = nullptr;
    HWND list = nullptr;
};

static std::wstring histRowText(const HistoryItem& it) {
    // A step whose state wasn't stored gets its own marker rather than the
    // applied/undone pair: it is still a true statement about what was done -- which
    // is the question this window exists to answer -- but it is not somewhere you
    // can stand, and a tick or a rewind arrow would promise that it is.
    std::wstring s = !it.restorable ? L"\u00B7  "
                   : it.current ? L"\u25B6  " : it.applied ? L"\u2713  " : L"\u21BA  ";
    s += it.desc;
    if (it.current) s += L"      \u2190 you are here";
    if (it.saved)   s += it.current ? L", and this is what the saved file holds"
                                    : L"      (the saved file holds this)";
    if (!it.restorable) s += L"      (recorded, but this state wasn\u2019t stored)";
    if (it.branches > 1)
        s += L"      (+" + std::to_wstring(it.branches - 1) + L" other version" +
             (it.branches > 2 ? L"s" : L"") + L" \u2014 Redo asks which)";
    return s;
}

// Re-flag the rows after a jump. The chain itself doesn't change when you move
// along it -- only which point on it you're standing at -- so this is the whole
// update.
static void histSetCurrent(HistoryState* st, int cur) {
    for (int i = 0; i < (int)st->ctx->items.size(); ++i) {
        HistoryItem& it = st->ctx->items[(size_t)i];
        it.current = (i == cur);
        it.applied = (i <= cur);
    }
    SendMessageW(st->list, LB_SETCURSEL, cur, 0);
    InvalidateRect(st->list, nullptr, TRUE);
}

static void histJump(HistoryState* st) {
    const int sel = (int)SendMessageW(st->list, LB_GETCURSEL, 0, 0);
    if (sel < 0 || !st->ctx->jump) return;
    // Refusing in silence is what a broken button looks like. The row already says
    // why, so a beep is enough to connect the press to the reason.
    if (!st->ctx->items[(size_t)sel].restorable) { MessageBeep(MB_ICONWARNING); return; }
    histSetCurrent(st, st->ctx->jump(sel));
}

static LRESULT CALLBACK HistProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    auto* st = (HistoryState*)GetWindowLongPtrW(h, GWLP_USERDATA);
    switch (m) {
    case WM_DRAWITEM: {
        auto* di = (DRAWITEMSTRUCT*)l;
        if (!st || di->CtlType != ODT_LISTBOX || (int)di->itemID < 0 ||
            di->itemID >= st->ctx->items.size()) return TRUE;
        const HistoryItem& it = st->ctx->items[di->itemID];
        const bool sel = (di->itemState & ODS_SELECTED) != 0;
        FillRect(di->hDC, &di->rcItem, GetSysColorBrush(sel ? COLOR_HIGHLIGHT : COLOR_WINDOW));
        SetBkMode(di->hDC, TRANSPARENT);
        SetTextColor(di->hDC, sel ? GetSysColor(COLOR_HIGHLIGHTTEXT)
                                  : GetSysColor(it.applied && it.restorable
                                                ? COLOR_WINDOWTEXT : COLOR_GRAYTEXT));
        RECT tr = di->rcItem; tr.left += 6;
        const std::wstring row = histRowText(it);
        DrawTextW(di->hDC, row.c_str(), -1, &tr,
                  DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
        if (di->itemState & ODS_FOCUS) DrawFocusRect(di->hDC, &di->rcItem);
        return TRUE;
    }
    case WM_COMMAND:
        if (LOWORD(w) == IDOK) { histJump(st); return 0; }
        if (LOWORD(w) == IDCANCEL) { DestroyWindow(h); return 0; }
        if (HIWORD(w) == LBN_DBLCLK) { histJump(st); return 0; }
        break;
    case WM_CLOSE: DestroyWindow(h); return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

void history(HWND parent, HistoryContext& ctx) {
    static bool reg = false;
    HINSTANCE hInst = GetModuleHandleW(nullptr);
    if (!reg) {
        WNDCLASSW wc{}; wc.lpfnWndProc = HistProc; wc.hInstance = hInst;
        wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
        wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
        wc.lpszClassName = L"VCE_History"; RegisterClassW(&wc); reg = true;
    }
    HistoryState st; st.ctx = &ctx;
    DlgUI ui(parent);

    static const wchar_t* kIntro =
        L"Everything done to this project, oldest first. \u2713 steps are in effect now; "
        L"\u21BA steps were undone (Redo brings them back). Effects like timbre matching "
        L"and noise reduction change how clips sound without changing anything you can "
        L"see, so this is the place to check whether one is applied. Click a step to go "
        L"straight to it.";

    const int contentW = ui.S(600);
    const int introH = ui.measure(kIntro, contentW).cy;
    const int itemH = ui.lineH + ui.S(7);
    const int listH = itemH * 12 + ui.S(4);
    const int bw = ui.btnW(L"Go to this step"), bh = ui.btnH();
    const int clientH = ui.margin + introH + ui.S(12) + listH + ui.S(14) + bh + ui.margin;
    HWND h = ui.create(L"VCE_History", L"History", parent, ui.margin * 2 + contentW, clientH);
    SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)&st);

    int y = ui.margin;
    ui.label(kIntro, ui.margin, y, contentW, introH);
    y += introH + ui.S(12);
    st.list = ui.ctl(L"LISTBOX", L"", WS_TABSTOP | WS_VSCROLL | LBS_NOTIFY |
                     LBS_OWNERDRAWFIXED | LBS_HASSTRINGS,
                     ui.margin, y, contentW, listH, 0, WS_EX_CLIENTEDGE);
    SendMessageW(st.list, LB_SETITEMHEIGHT, 0, itemH);
    int cur = 0;
    for (int i = 0; i < (int)ctx.items.size(); ++i) {
        SendMessageW(st.list, LB_ADDSTRING, 0, (LPARAM)ctx.items[(size_t)i].desc.c_str());
        if (ctx.items[(size_t)i].current) cur = i;
    }
    SendMessageW(st.list, LB_SETCURSEL, cur, 0);
    // Show the current step with some history above it rather than pinned to the top.
    SendMessageW(st.list, LB_SETTOPINDEX, std::max(0, cur - 6), 0);
    y += listH + ui.S(14);

    const int right = ui.margin + contentW;
    ui.button(L"Go to this step", right - bw * 2 - ui.S(8), y, bw, bh, IDOK, true);
    ui.button(L"Close", right - bw, y, bw, bh, IDCANCEL);
    SetFocus(st.list);

    runModal(h, parent);
}

// ------------------------------------------------------------- waiting on a copy
namespace {
// Neither is IDOK, so Enter does neither; nor IDCANCEL, which Escape sends.
constexpr int kIdOpenHere = 100;   // the choice that can put a project in two windows
constexpr int kIdDontOpen = 101;
constexpr UINT_PTR kPollTimer = 1;

struct WaitState {
    const std::function<bool()>* done = nullptr;
    WaitChoice choice = WaitChoice::DontOpen;
};

LRESULT CALLBACK WaitProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    auto* st = (WaitState*)GetWindowLongPtrW(h, GWLP_USERDATA);
    switch (m) {
    case WM_TIMER:
        if (st && w == kPollTimer && (*st->done)()) { st->choice = WaitChoice::Done; DestroyWindow(h); }
        return 0;
    case WM_COMMAND:
        if (st && LOWORD(w) == kIdOpenHere) { st->choice = WaitChoice::OpenHere; DestroyWindow(h); return 0; }
        if (st && LOWORD(w) == kIdDontOpen) { st->choice = WaitChoice::DontOpen; DestroyWindow(h); return 0; }
        // Escape: like the close box.
        if (LOWORD(w) == IDCANCEL) { ShowWindow(h, SW_HIDE); return 0; }
        break;
    case WM_CLOSE:
        // Putting the box away isn't asking for the files not to open: keep waiting,
        // out of sight. Only "Don't open" drops them.
        ShowWindow(h, SW_HIDE);
        return 0;
    case WM_DESTROY:
        setWindowIcons(h, true);
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}
} // namespace

WaitChoice waitForOtherCopy(const std::wstring& message, const std::function<bool()>& done) {
    if (done()) return WaitChoice::Done;
    static bool reg = false;
    HINSTANCE hInst = GetModuleHandleW(nullptr);
    if (!reg) {
        WNDCLASSW wc{}; wc.lpfnWndProc = WaitProc; wc.hInstance = hInst;
        wc.hCursor = LoadCursor(nullptr, IDC_APPSTARTING);
        wc.hIcon = LoadIconW(hInst, MAKEINTRESOURCEW(IDI_APP));
        wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
        wc.lpszClassName = L"VCE_Wait";
        reg = RegisterClassW(&wc) != 0 || GetLastError() == ERROR_CLASS_ALREADY_EXISTS;
    }
    WaitState st; st.done = &done;
    DlgUI ui(nullptr);

    const wchar_t* openHere = L"Open in a new window";
    const wchar_t* dontOpen = L"Don\u2019t open";
    const int contentW = ui.S(400);
    const int textH = ui.measure(message.c_str(), contentW).cy;
    const int bw = ui.btnW(openHere), bwd = ui.btnW(dontOpen), bh = ui.btnH();
    const int clientH = ui.margin + textH + ui.S(18) + bh + ui.margin;
    HWND h = reg ? ui.create(L"VCE_Wait", L"Video Clip Editor", nullptr, ui.margin * 2 + contentW, clientH)
                 : nullptr;
    // Unable to ask, so not taken as "don't open": the caller opens the files itself.
    if (!h) return WaitChoice::OpenHere;
    SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)&st);
    // It has no owner, so it has a taskbar button of its own.
    setWindowIcons(h);
    // SS_NOPREFIX: a file name with an & in it is shown as it is, as it was measured.
    ui.label(message.c_str(), ui.margin, ui.margin, contentW, textH, SS_NOPREFIX);
    const int y = ui.margin + textH + ui.S(18), right = ui.margin + contentW;
    ui.button(openHere, right - bwd - ui.S(8) - bw, y, bw, bh, kIdOpenHere);
    ui.button(dontOpen, right - bwd, y, bwd, bh, kIdDontOpen);
    SetTimer(h, kPollTimer, 200, nullptr);
    runModal(h, nullptr);
    return st.choice;
}

// ------------------------------------------------------------------ project files
// The Vista file dialogs (IFileDialog), not GetOpenFileName: told a folder with
// SetFolder, they start there. GetOpenFileName can set aside the folder it is given
// for its own memory of the last one, and given none it starts in the process's
// current directory -- the exe's, when started from Explorer. These are also told
// (FOS_NOCHANGEDIR) to leave the current directory as it was, where GetOpenFileName
// moved it to the chosen folder.
static void startIn(IFileDialog* d, const std::wstring& dir) {
    if (dir.empty()) return;
    Microsoft::WRL::ComPtr<IShellItem> folder;
    if (SUCCEEDED(SHCreateItemFromParsingName(dir.c_str(), nullptr, IID_PPV_ARGS(&folder))))
        d->SetFolder(folder.Get());
}
static std::wstring chosenPath(IFileDialog* d) {
    Microsoft::WRL::ComPtr<IShellItem> item;
    std::wstring out;
    if (SUCCEEDED(d->GetResult(&item))) {
        PWSTR p = nullptr;
        if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &p))) { out = p; CoTaskMemFree(p); }
    }
    return out;
}

std::wstring openProject(HWND parent, const std::wstring& startDir) {
    Microsoft::WRL::ComPtr<IFileOpenDialog> d;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&d))))
        return L"";
    const COMDLG_FILTERSPEC types[] = {
        { L"Video Clip Editor project (*.vcep)", L"*.vcep" }, { L"All files", L"*.*" } };
    d->SetFileTypes(2, types);
    DWORD o = 0;
    d->GetOptions(&o);
    d->SetOptions(o | FOS_FILEMUSTEXIST | FOS_FORCEFILESYSTEM | FOS_NOCHANGEDIR);
    startIn(d.Get(), startDir);
    return SUCCEEDED(d->Show(parent)) ? chosenPath(d.Get()) : std::wstring();
}

std::wstring saveProject(HWND parent, const std::wstring& suggestedName, const std::wstring& startDir) {
    Microsoft::WRL::ComPtr<IFileSaveDialog> d;
    if (FAILED(CoCreateInstance(CLSID_FileSaveDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&d))))
        return L"";
    const COMDLG_FILTERSPEC types[] = { { L"Video Clip Editor project (*.vcep)", L"*.vcep" } };
    d->SetFileTypes(1, types);
    d->SetDefaultExtension(L"vcep");
    d->SetFileName((suggestedName + L".vcep").c_str());
    DWORD o = 0;
    d->GetOptions(&o);
    d->SetOptions(o | FOS_OVERWRITEPROMPT | FOS_PATHMUSTEXIST | FOS_FORCEFILESYSTEM | FOS_NOCHANGEDIR);
    startIn(d.Get(), startDir);
    return SUCCEEDED(d->Show(parent)) ? chosenPath(d.Get()) : std::wstring();
}

} // namespace dlg
