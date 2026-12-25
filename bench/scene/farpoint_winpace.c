// farpoint-winpace: a Windows stand-in for a game running below the refresh rate, for the Windows host
// (which streams a frame only when the desktop changes). A window repainted at exactly --fps frames per
// second (high-resolution waitable timer): a bar moving --speed px per frame and the frame index as binary
// cells, so a dropped or repeated frame shows as a jump or a stall. Runs --duration seconds.
//
//   farpoint-winpace [FPS [SECONDS [WxH]]]      defaults: 40 30 1280x720
//
// Build (MinGW-w64): gcc -O2 -o farpoint-winpace.exe farpoint_winpace.c -lgdi32 -mwindows
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

static long g_frame;
static int g_w = 1280, g_h = 720, g_speed = 12;

static LRESULT CALLBACK wndproc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_PAINT) {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        RECT r;
        GetClientRect(h, &r);
        HBRUSH bg = CreateSolidBrush(RGB(16, 16, 24)), bar = CreateSolidBrush(RGB(240, 240, 240)),
               on = CreateSolidBrush(RGB(60, 220, 90)), off = CreateSolidBrush(RGB(50, 50, 60));
        FillRect(dc, &r, bg);
        int x = (int)((g_frame * g_speed) % (r.right > 40 ? r.right - 40 : 1));
        RECT b = {x, 80, x + 40, r.bottom - 20};
        FillRect(dc, &b, bar);
        for (int i = 0; i < 24; ++i) {
            RECT c = {10 + i * 30, 10, 10 + i * 30 + 24, 60};
            FillRect(dc, &c, (g_frame >> (23 - i)) & 1 ? on : off);
        }
        DeleteObject(bg); DeleteObject(bar); DeleteObject(on); DeleteObject(off);
        EndPaint(h, &ps);
        return 0;
    }
    if (m == WM_KEYDOWN && w == VK_ESCAPE) { PostQuitMessage(0); return 0; }
    if (m == WM_DESTROY) { PostQuitMessage(0); return 0; }
    return DefWindowProcW(h, m, w, l);
}

int WINAPI WinMain(HINSTANCE inst, HINSTANCE prev, LPSTR cmd, int show) {
    (void)prev; (void)show;
    double fps = 40, seconds = 30;
    sscanf(cmd, "%lf %lf %dx%d", &fps, &seconds, &g_w, &g_h);
    if (fps <= 0) fps = 40;
    timeBeginPeriod(1);
    WNDCLASSW wc = {0};
    wc.lpfnWndProc = wndproc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.lpszClassName = L"FarpointWinpace";
    RegisterClassW(&wc);
    wchar_t title[64];
    swprintf(title, 64, L"farpoint-winpace %.0f fps", fps);
    HWND h = CreateWindowExW(0, wc.lpszClassName, title, WS_OVERLAPPEDWINDOW | WS_VISIBLE, 100, 100, g_w, g_h, NULL, NULL, inst, NULL);
    SetForegroundWindow(h);
    HANDLE t = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!t) t = CreateWaitableTimerW(NULL, FALSE, NULL);
    LARGE_INTEGER f, start, now;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&start);
    long frames = (long)(fps * seconds);
    for (g_frame = 0; g_frame < frames; ++g_frame) {
        // frame g_frame starts on its own slot (start + g_frame / fps)
        long long slot = start.QuadPart + (long long)((double)g_frame * (double)f.QuadPart / fps);
        QueryPerformanceCounter(&now);
        if (slot > now.QuadPart) {
            LARGE_INTEGER due;
            due.QuadPart = -(long long)((double)(slot - now.QuadPart) * 1e7 / (double)f.QuadPart);   // relative, 100 ns
            SetWaitableTimer(t, &due, 0, NULL, NULL, FALSE);
            while (MsgWaitForMultipleObjects(1, &t, FALSE, INFINITE, QS_ALLINPUT) == WAIT_OBJECT_0 + 1) {
                MSG msg;
                while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
                    if (msg.message == WM_QUIT) goto done;
                    TranslateMessage(&msg);
                    DispatchMessageW(&msg);
                }
            }
        }
        InvalidateRect(h, NULL, FALSE);
        UpdateWindow(h);
        MSG msg;
        while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) goto done;
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
done:
    timeEndPeriod(1);
    return 0;
}
