#include "core/Log.h"
#include "io/TrackSelfTest.h"
#include "ui/MainWindow.h"
#include "ui/SetupWizard.h"
#include "ui/U1Library.h"

#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>
#include <shellapi.h>

// Opt in to the version 6 common controls so the tree view and status bar use
// the current visual style instead of the Windows 95 look.
#pragma comment(linker,                                                     \
    "/manifestdependency:\"type='win32' "                                   \
    "name='Microsoft.Windows.Common-Controls' version='6.0.0.0' "           \
    "processorArchitecture='*' publicKeyToken='6595b64144ccf1df' "          \
    "language='*'\"")

namespace {

double SecondsNow() {
    static LARGE_INTEGER frequency = [] {
        LARGE_INTEGER value;
        ::QueryPerformanceFrequency(&value);
        return value;
    }();

    LARGE_INTEGER counter;
    ::QueryPerformanceCounter(&counter);
    return (double)counter.QuadPart / (double)frequency.QuadPart;
}

} // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, LPWSTR, int showCommand) {
    ::SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    // Started by the setup again, as administrator, only to copy the plugins.
    int installResult = 0;
    if (RunInstallCommand(installResult)) {
        ::CoUninitialize();
        return installResult;
    }

    // A check of Need for Speed Underground's models, with no window.
    {
        int count = 0;
        LPWSTR* args = ::CommandLineToArgvW(::GetCommandLineW(), &count);
        const bool selfTest = args && count >= 3 && ::lstrcmpiW(args[1], L"--u1-selftest") == 0;
        const std::wstring folder = selfTest ? args[2] : L"";
        // The import of Assetto Corsa tracks (io/TrackSelfTest.h), likewise.
        const bool trackTest = args && count >= 5 && ::lstrcmpiW(args[1], L"--track-selftest") == 0;
        std::vector<std::wstring> rest;
        for (int k = 2; trackTest && k < count; ++k) rest.push_back(args[k]);
        if (args) ::LocalFree(args);
        if (trackTest) {
            if (!::GetStdHandle(STD_OUTPUT_HANDLE) && ::AttachConsole(ATTACH_PARENT_PROCESS)) (void)std::freopen("CONOUT$", "w", stdout);
            const int result = RunTrackSelfTest(rest[0], rest[1], { rest.begin() + 2, rest.end() });
            std::fflush(stdout);
            ::CoUninitialize();
            return result;
        }
        if (selfTest) {
            const int result = RunU1SelfTest(folder);
            ::CoUninitialize();
            return result;
        }
    }

    MainWindow window;
    if (!window.Create(instance, showCommand)) {
        ::CoUninitialize();
        return 1;
    }

    // The viewport is animated, so the loop renders whenever there is nothing
    // else to do rather than waiting on messages. WaitMessage is used while the
    // window is hidden so a minimised editor does not spin the GPU.
    double previous = SecondsNow();
    MSG message{};

    while (true) {
        if (::PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            if (message.message == WM_QUIT) break;


            HWND browser = window.TextureDialog();
            if (browser && ::IsDialogMessageW(browser, &message)) continue;

            // A text field keeps its own keys: Del, Ctrl+C and Ctrl+V there edit
            // the text, not the scene.
            wchar_t focusClass[16] = {};
            ::GetClassNameW(::GetFocus(), focusClass, 16);
            const bool typing = ::lstrcmpiW(focusClass, L"Edit") == 0 || window.WantsTextInput();

            if (!typing && window.HandleToolShortcut(message)) continue;
            if (typing || !::TranslateAcceleratorW(window.Handle(), window.Accelerators(), &message)) {
                ::TranslateMessage(&message);
                ::DispatchMessageW(&message);
            }
            continue;
        }

        if (::IsIconic(window.Handle())) {
            ::WaitMessage();
            previous = SecondsNow();
            continue;
        }

        const double now = SecondsNow();
        // Clamp the step so a stall (a long parse, a dragged window) does not
        // teleport the camera on the next frame.
        const float delta = (float)std::min(now - previous, 0.1);
        previous = now;

        window.Tick(delta);
    }

    window.Destroy();
    ::CoUninitialize();
    return (int)message.wParam;
}
