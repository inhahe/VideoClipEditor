#include "app.h"
#include "dialogs.h"
#include <shellapi.h>
#include <string>
#include <vector>
#include <cwchar>
#include <cstdlib>

int runSelfTest();  // selftest.cpp

// Dialog-layout harness (--dialogtest N): shows one modal dialog over a dummy parent
// so its layout can be eyeballed / screenshotted at any DPI without loading a project
// and navigating to it. These dialogs are built in code, so their layout is only as
// good as the measurements in DlgUI -- being able to bring one up in isolation is how
// that gets checked. 1 is the video export dialog ("sel": a selection's long scope
// line and a portrait project), 2 the project picture, 3 the sound export, 4 the
// progress window, 7 the box a volume is typed into.
static int runDialogTest(HINSTANCE hInst, int which, bool withSelection) {
    WNDCLASSW wc{}; wc.lpfnWndProc = DefWindowProcW; wc.hInstance = hInst;
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1); wc.lpszClassName = L"VCE_DlgTestParent";
    RegisterClassW(&wc);
    HWND p = CreateWindowExW(0, L"VCE_DlgTestParent", L"dialog test", WS_OVERLAPPEDWINDOW,
                             80, 80, 1400, 900, nullptr, nullptr, hInst, nullptr);
    ShowWindow(p, SW_SHOW);

    if (which == 1) {
        dlg::VideoExportContext ctx;
        ctx.title = withSelection ? L"Export selection" : L"Export video";
        ctx.scopeLabel = withSelection
            ? L"the selection in 'beach walk, the long take with the dog' (0:12.30 – 0:18.00, 5.70 s)"
            : L"the timeline (2:41.07)";
        ctx.suggestedName = L"Holiday";
        ctx.project = withSelection ? VideoFormat{ 1080, 1920, 30000, 1001 } : VideoFormat{ 1920, 1080, 30, 1 };
        ctx.opts.width = ctx.project.width; ctx.opts.height = ctx.project.height;
        ctx.opts.fpsNum = ctx.project.fpsNum; ctx.opts.fpsDen = ctx.project.fpsDen;
        ctx.opts.videoKbps = vexport::suggestedKbps(ctx.opts.width, ctx.opts.height, ctx.opts.fpsNum, ctx.opts.fpsDen, 1);
        dlg::videoExport(p, ctx);
    } else if (which == 2) {
        VideoFormat f{ 1920, 1080, 30, 1 };
        dlg::videoFormat(p, f, L"The timeline is shown and exported at this size and frame rate. A clip of "
                               L"another shape is fitted inside it, with black around it.");
    } else if (which == 3) {
        mfio::ExportOptions o; std::wstring path;
        dlg::exportOptions(p, o, path, L"clip");
    } else if (which == 4) {
        const DWORD start = GetTickCount();
        bool cancelled = false;
        dlg::progress(p, L"Export video", L"Writing Holiday.mp4…",
                      [&] { return (GetTickCount() - start) / 8000.0; },
                      [&] { return cancelled || GetTickCount() - start > 8000; },
                      [&] { cancelled = true; });
    } else if (which == 7) {
        dlg::VolumeContext ctx;
        if (withSelection) {
            ctx.title = L"Mix volume";
            ctx.scopeLabel = L"the whole mix — Play All, and Export";
            ctx.note = L"On top of every track's and every clip's own volume. A clip played on its "
                       L"card, or exported on its own, isn't affected.";
            ctx.gain = 1.2345f;
        } else {
            ctx.title = L"Clip volume";
            ctx.scopeLabel = L"'beach walk', on its card and in all 3 places it is on the timeline";
            ctx.note = L"In the mix, the track's volume and the mix volume apply on top of this one.";
            ctx.gain = 1.5f;
        }
        dlg::volume(p, ctx);
    } else {
        std::wstring t = L"beach walk";
        dlg::promptText(p, L"Rename clip", L"Clip name:", t);
    }
    return 0;
}

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, PWSTR, int nCmdShow) {
    // Split properly (quotes and all), so a file whose path merely contains
    // "--selftest" is a file to open, not a switch.
    std::vector<std::wstring> args;
    int argc = 0;
    if (LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc)) {
        for (int i = 1; i < argc; ++i) args.push_back(argv[i]);
        LocalFree(argv);
    }
    if (!args.empty() && args[0] == L"--selftest")
        return runSelfTest();
    // "--dialogtest1sel", "--dialogtest 1sel" and "--dialogtest 1 sel" all name
    // dialog 1 with the long selection label.
    if (!args.empty() && args[0].rfind(L"--dialogtest", 0) == 0) {
        std::wstring which = args[0].substr(12);
        for (size_t i = 1; i < args.size(); ++i) which += L" " + args[i];
        return runDialogTest(hInst, _wtoi(which.c_str()), which.find(L"sel") != std::wstring::npos);
    }
    return runApp(hInst, nCmdShow, args);
}
