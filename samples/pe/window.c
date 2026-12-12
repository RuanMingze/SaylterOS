/* ============================================================
 * samples/pe/window.c - PE 图形应用回归样本（user32 子集）
 * ------------------------------------------------------------
 * 这是一个真 Windows 程序：注册窗口类、CreateWindowEx、
 * GetMessage/DispatchMessage、WM_PAINT + GDI 绘制、鼠标点击与
 * 键盘输入。用 ucrt64 gcc 正常编译：
 *
 *   gcc -O2 -o window.exe samples\pe\window.c
 *
 * 在 SaylterOS 里只能从图形会话运行（bootmode gui）：
 *
 *   runexe C:\system\apps\window.exe
 *
 * shell 检测到 USER32.dll 导入后把进程交给桌面托管，窗口由内核
 * 窗口系统承载；控制台程序仍然走原来的同步路径。
 * ============================================================ */

#include <windows.h>
#include <stdio.h>
#include <string.h>

#define DEMO_W 620
#define DEMO_H 440

static int  g_clicks;
static char g_typed[128];
static int  g_typed_len;
static int  g_last_vk;
static char g_status[160] = "ready";

static void typed_append(char c) {
    if (g_typed_len < (int)sizeof(g_typed) - 1) {
        g_typed[g_typed_len++] = c;
        g_typed[g_typed_len] = '\0';
    }
}

static void typed_backspace(void) {
    if (g_typed_len > 0) {
        g_typed_len--;
        g_typed[g_typed_len] = '\0';
    }
}

static void draw_text(HDC hdc, int x, int y, const char *s, COLORREF color) {
    SetTextColor(hdc, color);
    TextOutA(hdc, x, y, s, (int)strlen(s));
}

static void paint(HWND hwnd) {
    PAINTSTRUCT ps;
    HDC hdc = BeginPaint(hwnd, &ps);

    RECT rc;
    GetClientRect(hwnd, &rc);

    /* 背景：整块内容区都必须重画。内核每条 GDI 指令即时上屏，
     * 没有后备缓冲，所以这里不做"只刷局部"的优化。 */
    HBRUSH bg = CreateSolidBrush(RGB(16, 20, 26));
    FillRect(hdc, &rc, bg);
    DeleteObject(bg);

    draw_text(hdc, 24, 18, "SaylterOS - Windows PE window", RGB(240, 176, 64));
    draw_text(hdc, 24, 58,
              "A real Win32 message loop, in ring3.",
              RGB(214, 222, 233));

    /* 分隔线与卡片边框，用来确认 GDI 的矩形/直线走的是内核裁剪 */
    SetTextColor(hdc, RGB(96, 112, 136));
    Rectangle(hdc, 24, 96, rc.right - 24, 250);
    MoveToEx(hdc, 24, 173, NULL);
    LineTo(hdc, rc.right - 24, 173);

    char line[160];

    _snprintf(line, sizeof(line), "clicks = %d", g_clicks);
    draw_text(hdc, 40, 116, line, RGB(226, 232, 240));

    _snprintf(line, sizeof(line), "last virtual key = 0x%02X", g_last_vk & 0xFF);
    draw_text(hdc, 40, 196, line, RGB(150, 214, 178));

    draw_text(hdc, 24, 268, "Keyboard buffer:", RGB(240, 176, 64));
    draw_text(hdc, 24, 300, g_typed[0] ? g_typed : "(type something)", 
              RGB(226, 232, 240));

    draw_text(hdc, 24, 352, g_status, RGB(120, 170, 240));
    draw_text(hdc, 24, 392, "Click / type / Esc or X to quit.",
              RGB(128, 140, 158));

    EndPaint(hwnd, &ps);
}

static LRESULT CALLBACK DemoWndProc(HWND hwnd, UINT msg,
                                    WPARAM wparam, LPARAM lparam) {
    switch (msg) {
    case WM_PAINT:
        paint(hwnd);
        return 0;

    case WM_LBUTTONDOWN: {
        int x = (int)(short)LOWORD(lparam);
        int y = (int)(short)HIWORD(lparam);
        g_clicks++;
        _snprintf(g_status, sizeof(g_status), "click (%d,%d), total %d",
                  x, y, g_clicks);
        InvalidateRect(hwnd, NULL, TRUE);
        return 0;
    }

    case WM_KEYDOWN:
        g_last_vk = (int)wparam;
        if (wparam == VK_BACK) {
            typed_backspace();
            InvalidateRect(hwnd, NULL, TRUE);
        } else if (wparam == VK_ESCAPE) {
            /* Esc 与标题栏关闭按钮走同一条路径：DestroyWindow →
             * WM_DESTROY → PostQuitMessage → 消息循环结束。 */
            DestroyWindow(hwnd);
        }
        return 0;

    case WM_CHAR:
        if (wparam >= 0x20 && wparam < 0x7F) {
            typed_append((char)wparam);
        }
        _snprintf(g_status, sizeof(g_status), "WM_CHAR 0x%02X",
                  (unsigned)wparam & 0xFF);
        InvalidateRect(hwnd, NULL, TRUE);
        return 0;

    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;

    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;

    default:
        break;
    }
    return DefWindowProcA(hwnd, msg, wparam, lparam);
}

int main(void) {
    WNDCLASSEXA wc;
    memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = DemoWndProc;
    wc.hInstance = GetModuleHandleA(NULL);
    wc.hCursor = LoadCursorA(NULL, (const char *)IDC_ARROW);
    wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    wc.lpszClassName = "SaylterPeDemo";

    if (!RegisterClassExA(&wc)) {
        return 1;
    }

    HWND hwnd = CreateWindowExA(0, wc.lpszClassName,
                                "SaylterOS PE window demo",
                                WS_OVERLAPPEDWINDOW,
                                120, 80, DEMO_W, DEMO_H,
                                NULL, NULL, wc.hInstance, NULL);
    if (!hwnd) {
        return 2;
    }

    ShowWindow(hwnd, SW_SHOW);
    UpdateWindow(hwnd);

    MSG msg;
    while (GetMessageA(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }
    return 0;
}
