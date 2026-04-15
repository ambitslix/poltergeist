#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#include <iostream>
#include <string>
#include <vector>
#include <atomic>
#include <thread>
#include <chrono>
#include <cstdlib>
#include <random>

// --------------------------------------------------------------------------
// Globals
// --------------------------------------------------------------------------
static std::atomic<long long> g_stamp{0};
static std::atomic<bool> g_stopped{true};
static bool g_quiet = true;
static HHOOK g_hook = nullptr;
static DWORD g_mainThreadId = 0;
static HWND g_trayHwnd = nullptr;
static HICON g_iconActive = nullptr;
static bool g_trayIconShown = false;
// -1 means "not set"; otherwise minutes-since-midnight (0..1439)
static int g_fromMinutes = -1;
static int g_untilMinutes = -1;

// Returns current local time as minutes since midnight.
static int currentMinutes()
{
    SYSTEMTIME st;
    GetLocalTime(&st);
    return st.wHour * 60 + st.wMinute;
}

// Returns true when the current time is inside the active [from, until) window.
// If neither limit is set the function always returns true.
static bool inActiveWindow()
{
    if (g_fromMinutes < 0 && g_untilMinutes < 0)
        return true;
    int now = currentMinutes();
    int from = (g_fromMinutes >= 0) ? g_fromMinutes : 0;
    int until = (g_untilMinutes >= 0) ? g_untilMinutes : 1440;
    if (from <= until)
        return now >= from && now < until;
    else // overnight span e.g. 22:00 - 06:00
        return now >= from || now < until;
}

// Parse "HH:MM" into minutes-since-midnight; returns -1 on failure.
static int parseHHMM(const char *s)
{
    int h = 0, m = 0;
    if (std::sscanf(s, "%d:%d", &h, &m) == 2 && h >= 0 && h < 24 && m >= 0 && m < 60)
        return h * 60 + m;
    return -1;
}

// --------------------------------------------------------------------------
// Helpers
// --------------------------------------------------------------------------
static long long secs()
{
    using namespace std::chrono;
    return duration_cast<seconds>(system_clock::now().time_since_epoch()).count();
}

// Prints "[nudge] HH:MM:SS <msg>" to stdout (always flushes).
static void logMsg(const std::string &msg)
{
    SYSTEMTIME st;
    GetLocalTime(&st);
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%02d:%02d:%02d", st.wHour, st.wMinute, st.wSecond);
    std::cout << "[nudge] " << buf << " " << msg << "\n"
              << std::flush;
}

// --------------------------------------------------------------------------
// Tray icon helpers
// --------------------------------------------------------------------------
// Renders a Unicode emoji with a fully transparent background using the
// two-pass (white/black) technique to recover per-pixel alpha from GDI output.
static HICON createEmojiIcon(const wchar_t *emoji)
{
    const int sz = GetSystemMetrics(SM_CXSMICON); // 16 or 20 depending on DPI

    BITMAPINFOHEADER bih = {};
    bih.biSize = sizeof(bih);
    bih.biWidth = sz;
    bih.biHeight = -sz; // top-down
    bih.biPlanes = 1;
    bih.biBitCount = 32;
    bih.biCompression = BI_RGB;
    BITMAPINFO bmi = {};
    bmi.bmiHeader = bih;

    // Render the emoji onto a solid-colour DIB; return raw pixel DWORDs.
    // DIB DWORD layout: (A<<24)|(R<<16)|(G<<8)|B  (A always 0 from GDI)
    auto renderOn = [&](COLORREF bg) -> std::vector<DWORD>
    {
        void *bits = nullptr;
        HDC screen = GetDC(nullptr);
        HBITMAP hbm = CreateDIBSection(screen, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
        HDC dc = CreateCompatibleDC(screen);
        ReleaseDC(nullptr, screen);
        HGDIOBJ oldBmp = SelectObject(dc, hbm);

        RECT rc = {0, 0, sz, sz};
        HBRUSH br = CreateSolidBrush(bg);
        FillRect(dc, &rc, br);
        DeleteObject(br);

        int fh = sz * 3 / 4;
        HFONT font = CreateFontW(fh, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                 DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                 DEFAULT_QUALITY, DEFAULT_PITCH | FF_DONTCARE,
                                 L"Segoe UI Emoji");
        HGDIOBJ oldFont = SelectObject(dc, font);
        SetBkMode(dc, TRANSPARENT);
        DrawTextW(dc, emoji, -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        SelectObject(dc, oldFont);
        DeleteObject(font);
        GdiFlush();

        std::vector<DWORD> px(sz * sz);
        memcpy(px.data(), bits, sz * sz * sizeof(DWORD));
        SelectObject(dc, oldBmp);
        DeleteDC(dc);
        DeleteObject(hbm);
        return px;
    };

    auto onWhite = renderOn(RGB(255, 255, 255));
    auto onBlack = renderOn(RGB(0, 0, 0));

    // Reconstruct premultiplied ARGB.
    // For each channel c: alpha_c = 255 - (c_white - c_black)
    // True alpha = max(alpha_r, alpha_g, alpha_b)  — best for colourful emoji.
    // Premultiplied colour comes directly from the black-bg render.
    std::vector<DWORD> argb(sz * sz);
    for (int i = 0; i < sz * sz; ++i)
    {
        int rw = (onWhite[i] >> 16) & 0xFF, rb = (onBlack[i] >> 16) & 0xFF;
        int gw = (onWhite[i] >> 8) & 0xFF, gb = (onBlack[i] >> 8) & 0xFF;
        int bw = onWhite[i] & 0xFF, bb = onBlack[i] & 0xFF;
        int ar = 255 - (rw - rb);
        int ag = 255 - (gw - gb);
        int ab = 255 - (bw - bb);
        int a = ar > ag ? (ar > ab ? ar : ab) : (ag > ab ? ag : ab); // max
        if (a < 0)
            a = 0;
        else if (a > 255)
            a = 255;
        argb[i] = (DWORD(a) << 24) | (DWORD(rb) << 16) | (DWORD(gb) << 8) | DWORD(bb);
    }

    // Build the final 32-bit DIB with alpha.
    void *finalBits = nullptr;
    HDC screen = GetDC(nullptr);
    HBITMAP hbmFinal = CreateDIBSection(screen, &bmi, DIB_RGB_COLORS, &finalBits, nullptr, 0);
    ReleaseDC(nullptr, screen);
    memcpy(finalBits, argb.data(), sz * sz * sizeof(DWORD));

    // All-zeros mask tells Windows to use the alpha channel.
    RECT rc = {0, 0, sz, sz};
    HBITMAP hbmMask = CreateBitmap(sz, sz, 1, 1, nullptr);
    HDC maskDC = CreateCompatibleDC(nullptr);
    HGDIOBJ oldMsk = SelectObject(maskDC, hbmMask);
    FillRect(maskDC, &rc, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
    SelectObject(maskDC, oldMsk);
    DeleteDC(maskDC);

    ICONINFO ii = {};
    ii.fIcon = TRUE;
    ii.hbmColor = hbmFinal;
    ii.hbmMask = hbmMask;
    HICON icon = CreateIconIndirect(&ii);
    DeleteObject(hbmFinal);
    DeleteObject(hbmMask);
    return icon;
}

static void updateTrayIcon()
{
    if (!g_trayHwnd)
        return;
    NOTIFYICONDATA nid = {};
    nid.cbSize = sizeof(nid);
    nid.hWnd = g_trayHwnd;
    nid.uID = 1;
    bool stopped = g_stopped.load();
    if (stopped && g_trayIconShown)
    {
        Shell_NotifyIconA(NIM_DELETE, &nid);
        g_trayIconShown = false;
    }
    else if (!stopped && !g_trayIconShown)
    {
        nid.uFlags = NIF_ICON | NIF_TIP;
        nid.hIcon = g_iconActive;
        lstrcpyA(nid.szTip, "nudge - active");
        Shell_NotifyIconA(NIM_ADD, &nid);
        g_trayIconShown = true;
    }
}

// --------------------------------------------------------------------------
// Keyboard hook – mirrors on_press / on_release in the Python script
// --------------------------------------------------------------------------
static LRESULT CALLBACK KeyboardProc(int nCode, WPARAM wParam, LPARAM lParam)
{
    if (nCode >= 0)
    {
        bool isDown = (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN);
        bool isUp = (wParam == WM_KEYUP || wParam == WM_SYSKEYUP);

        if (isDown || isUp)
        {
            auto *kb = reinterpret_cast<KBDLLHOOKSTRUCT *>(lParam);

            if (!g_quiet)
                logMsg(std::string("key ") + std::to_string(kb->vkCode) + (isDown ? " down" : " up"));

            g_stamp.store(secs());

            // --- LCtrl+LShift+RShift simultaneous toggle ---
            // All three keys must be held at the same time.
            // Fires once per chord; must release at least one key before it can fire again.
            // WH_KEYBOARD_LL provides distinct VK codes for left/right modifier keys.
            {
                static bool lctrlHeld = false;
                static bool lshiftHeld = false;
                static bool rshiftHeld = false;
                static bool comboFired = false;

                if (kb->vkCode == VK_LCONTROL)
                    lctrlHeld = isDown;
                if (kb->vkCode == VK_LSHIFT)
                    lshiftHeld = isDown;
                if (kb->vkCode == VK_RSHIFT)
                    rshiftHeld = isDown;

                if (lctrlHeld && lshiftHeld && rshiftHeld && !comboFired)
                {
                    comboFired = true;
                    bool nowStopped = !g_stopped.load();
                    g_stopped.store(nowStopped);
                    updateTrayIcon();
                    if (!g_quiet)
                        logMsg(std::string(nowStopped ? "stopped" : "resumed") + " - combo LCtrl+LShift+RShift");
                }
                else if (!lctrlHeld || !lshiftHeld || !rshiftHeld)
                {
                    comboFired = false; // reset so the chord can fire again
                }
            }
        }
    }
    return CallNextHookEx(g_hook, nCode, wParam, lParam);
}

// --------------------------------------------------------------------------
// sendKey – press and release a single virtual key
// --------------------------------------------------------------------------
static void sendKey(WORD vk)
{
    INPUT inputs[2] = {};
    inputs[0].type = INPUT_KEYBOARD;
    inputs[0].ki.wVk = vk;
    inputs[1].type = INPUT_KEYBOARD;
    inputs[1].ki.wVk = vk;
    inputs[1].ki.dwFlags = KEYEVENTF_KEYUP;
    SendInput(2, inputs, sizeof(INPUT));
}

// --------------------------------------------------------------------------
// Nudge – press F14, then send a short random sequence of arrow/page keys
//         with random 1-3 s delays between each key
// --------------------------------------------------------------------------
static void nudge()
{
    static std::mt19937 rng{std::random_device{}()};
    // Arrow/page keys appear 5x; F14, HOME, END appear 1x each.
    // Pool: 4 arrow/page keys * 5 = 20 entries  +  3 others * 1 = 3  => 23 total
    static const WORD candidates[] = {
        VK_UP, VK_UP, VK_UP, VK_UP, VK_UP,
        VK_DOWN, VK_DOWN, VK_DOWN, VK_DOWN, VK_DOWN,
        VK_LEFT, VK_LEFT, VK_LEFT, VK_LEFT, VK_LEFT,
        VK_RIGHT, VK_RIGHT, VK_RIGHT, VK_RIGHT, VK_RIGHT,
        VK_PRIOR, VK_NEXT, VK_F14, VK_HOME, VK_END};
    static const char *names[] = {
        "UP", "UP", "UP", "UP", "UP",
        "DOWN", "DOWN", "DOWN", "DOWN", "DOWN",
        "LEFT", "LEFT", "LEFT", "LEFT", "LEFT",
        "RIGHT", "RIGHT", "RIGHT", "RIGHT", "RIGHT",
        "PGUP", "PGDN", "F14", "HOME", "END"};
    static std::uniform_int_distribution<int> keyDist(0, 24);
    static std::uniform_int_distribution<int> countDist(2, 5);
    static std::uniform_int_distribution<int> delayDist(1, 3);

    int count = countDist(rng);
    for (int i = 0; i < count; ++i)
    {
        if (i > 0)
            std::this_thread::sleep_for(std::chrono::seconds(delayDist(rng)));

        int idx = keyDist(rng);
        if (!g_quiet)
            logMsg("sending " + std::string(names[idx]));
        sendKey(candidates[idx]);
        if (!g_quiet)
            logMsg("sent    " + std::string(names[idx]));
    }
}

// --------------------------------------------------------------------------
// Console Ctrl+C handler – posts WM_QUIT to unblock the message loop
// --------------------------------------------------------------------------
static BOOL WINAPI ConsoleHandler(DWORD signal)
{
    if (signal == CTRL_C_EVENT || signal == CTRL_BREAK_EVENT)
    {
        if (!g_quiet)
            logMsg("shutdown - Ctrl+C");
        PostThreadMessage(g_mainThreadId, WM_QUIT, 0, 0);
        return TRUE;
    }
    return FALSE;
}

// --------------------------------------------------------------------------
// main
// --------------------------------------------------------------------------
int main(int argc, char *argv[])
{
    g_mainThreadId = GetCurrentThreadId();

    int timeout = 60 * 3;
    std::string mode = "quiet";

    // Argument parsing (mirrors argparse -t / --timeout and -m / --mode)
    for (int i = 1; i < argc; ++i)
    {
        std::string arg = argv[i];
        if ((arg == "-t" || arg == "--timeout") && i + 1 < argc)
            timeout = std::atoi(argv[++i]);
        else if ((arg == "-m" || arg == "--mode") && i + 1 < argc)
            mode = argv[++i];
        else if ((arg == "-from" || arg == "--from") && i + 1 < argc)
            g_fromMinutes = parseHHMM(argv[++i]);
        else if ((arg == "-until" || arg == "--until") && i + 1 < argc)
            g_untilMinutes = parseHHMM(argv[++i]);
    }

    g_quiet = (mode == "quiet");
    g_stamp.store(secs());

    std::cout << "Timeout: " << timeout << "s, mode: " << mode;
    if (g_fromMinutes >= 0)
        std::cout << ", from: " << g_fromMinutes / 60 << ":" << (g_fromMinutes % 60 < 10 ? "0" : "") << g_fromMinutes % 60;
    if (g_untilMinutes >= 0)
        std::cout << ", until: " << g_untilMinutes / 60 << ":" << (g_untilMinutes % 60 < 10 ? "0" : "") << g_untilMinutes % 60;
    std::cout << "\n"
              << std::flush;
    if (!g_quiet)
    {
        logMsg("started - stopped, manual combo required to activate");
        if (g_fromMinutes >= 0 || g_untilMinutes >= 0)
            logMsg(std::string("time window currently ") + (inActiveWindow() ? "active" : "inactive"));
    }

    // Register Ctrl+C handler
    SetConsoleCtrlHandler(ConsoleHandler, TRUE);

    // Install low-level keyboard hook
    g_hook = SetWindowsHookEx(WH_KEYBOARD_LL, KeyboardProc, nullptr, 0);
    if (!g_hook)
    {
        std::cerr << "Failed to install keyboard hook (error "
                  << GetLastError() << ")\n";
        return 1;
    }

    // Tray icon: create a message-only window, two icons, and add the icon
    {
        WNDCLASSEXA wc = {};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = DefWindowProcA;
        wc.hInstance = GetModuleHandleA(nullptr);
        wc.lpszClassName = "NudgeTray";
        RegisterClassExA(&wc);
        g_trayHwnd = CreateWindowExA(0, "NudgeTray", nullptr, 0,
                                     0, 0, 0, 0, HWND_MESSAGE, nullptr,
                                     GetModuleHandleA(nullptr), nullptr);
    }
    // 👻 U+1F47B - surrogate pair in UTF-16: \xD83D\xDC7B
    // Start stopped: icon is only shown once the user activates via the combo.
    g_iconActive = createEmojiIcon(L"\xD83D\xDC7B");
    // g_trayIconShown stays false; icon will appear on first manual activation.

    // Worker thread: mirrors the Python `while True` loop
    std::thread worker([&timeout]()
                       {
        std::mt19937 rng{std::random_device{}()};
        // Pick the first threshold immediately
        auto nextThreshold = [&]() -> long long {
            std::uniform_int_distribution<long long> d(timeout / 2, timeout * 3 / 2);
            return d(rng);
        };
        long long threshold = nextThreshold();
        if (!g_quiet)
            logMsg("next nudge in " + std::to_string(threshold) + "s");
        bool wasInWindow = true; // track to detect transitions
        while (true)
        {
            std::this_thread::sleep_for(std::chrono::seconds(1));
            bool inWindow = inActiveWindow();
            // Time-window transitions:
            //   window ends   → force stop (overrides manual on)
            //   window starts → do nothing (manual combo required to activate)
            if (inWindow != wasInWindow)
            {
                wasInWindow = inWindow;
                if (!inWindow && !g_stopped.load())
                {
                    g_stopped.store(true);
                    if (g_trayIconShown)
                    {
                        NOTIFYICONDATA nid = {};
                        nid.cbSize = sizeof(nid);
                        nid.hWnd   = g_trayHwnd;
                        nid.uID    = 1;
                        Shell_NotifyIconA(NIM_DELETE, &nid);
                        g_trayIconShown = false;
                    }
                    if (!g_quiet)
                        logMsg("stopped - left active time window");
                }
                else if (inWindow && !g_quiet)
                {
                    logMsg("time window entered - manual activation required");
                }
            }
            long long elapsed = secs() - g_stamp.load();
            if (!g_quiet)
                logMsg("idle " + std::to_string(elapsed) + "s / threshold " + std::to_string(threshold) + "s");
            if (elapsed > threshold && !g_stopped.load())
            {
                if (!g_quiet)
                    logMsg("triggering nudge");
                nudge();
                threshold = nextThreshold();
                if (!g_quiet)
                    logMsg("next nudge in " + std::to_string(threshold) + "s");
            }
        } });
    worker.detach();

    // Message loop – required to receive hook callbacks on this thread
    MSG msg;
    while (GetMessage(&msg, nullptr, 0, 0) > 0)
    {
        TranslateMessage(&msg);
        DispatchMessage(&msg);
    }

    UnhookWindowsHookEx(g_hook);

    // Remove tray icon and free resources
    if (g_trayIconShown)
    {
        NOTIFYICONDATA nid = {};
        nid.cbSize = sizeof(nid);
        nid.hWnd = g_trayHwnd;
        nid.uID = 1;
        Shell_NotifyIconA(NIM_DELETE, &nid);
    }
    DestroyIcon(g_iconActive);
    return 0;
}
