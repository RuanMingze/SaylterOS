/* ============================================================
 * samples/pe/window.c - PE 图形应用回归样本（user32 + GDI + 对话框）
 * ------------------------------------------------------------
 * 这是一个真 Windows 程序：注册窗口类、CreateWindowEx、
 * GetMessage/DispatchMessage、WM_PAINT + GDI 绘制、鼠标/键盘输入，
 * 以及三项常用能力：
 *
 *   1. 文件打开对话框（GetOpenFileNameA / comdlg32）
 *   2. 右键弹出菜单（CreatePopupMenu + TrackPopupMenu）
 *   3. 光标形状（SetCursor + IDC_HAND/IDC_IBEAM）
 *
 * 用 ucrt64 gcc 正常编译：
 *   gcc -O2 -o window.exe samples\pe\window.c -lgdi32 -luser32 -lcomdlg32
 *
 * 在 SaylterOS 里只能从图形会话运行（bootmode gui）：
 *   runexe C:\system\apps\window.exe
 * ============================================================ */

#include <windows.h>
#include <commdlg.h>
#include <stdio.h>
#include <string.h>

#define DEMO_W 640
#define DEMO_H 460

#define IDM_OPEN  1001
#define IDM_ABOUT 1002
#define IDM_EXIT  1003

static int  g_clicks;
static char g_typed[128];
static int  g_typed_len;
static int  g_last_vk;
static char g_status[160] = "ready";
static char g_path[260];
static int  g_hover_open;
static int  g_hover_menu;
static HCURSOR g_cur_hand;
static HCURSOR g_cur_arrow;

typedef struct {
    RECT open_btn;
    RECT menu_btn;
} Layout;

static void layout_buttons(HWND hwnd, Layout *lo) {
    RECT rc;
    GetClientRect(hwnd, &rc);
    lo->open_btn.left = 24;
    lo->open_btn.top = 316;
    lo->open_btn.right = 268;
    lo->open_btn.bottom = 358;
    lo->menu_btn.left = 292;
    lo->menu_btn.top = 316;
    lo->menu_btn.right = rc.right - 24;
    lo->menu_btn.bottom = 358;
}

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

static void draw_button(HDC hdc, const RECT *r, const char *label, int hover) {
    HBRUSH bg = CreateSolidBrush(hover ? RGB(64, 74, 86) : RGB(48, 54, 64));
    FillRect(hdc, r, bg);
    DeleteObject(bg);
    SetTextColor(hdc, hover ? RGB(255, 214, 128) : RGB(224, 160, 48));
    Rectangle(hdc, r->left, r->top, r->right, r->bottom);
    draw_text(hdc, r->left + 16, r->top + 3, label,
              hover ? RGB(255, 255, 255) : RGB(210, 220, 232));
}

static void paint(HWND hwnd) {
    PAINTSTRUCT ps;
    HDC hdc = BeginPaint(hwnd, &ps);

    RECT rc;
    GetClientRect(hwnd, &rc);

    HBRUSH bg = CreateSolidBrush(RGB(16, 20, 26));
    FillRect(hdc, &rc, bg);
    DeleteObject(bg);

    draw_text(hdc, 24, 18, "SaylterOS - Windows PE window", RGB(240, 176, 64));
    draw_text(hdc, 24, 58, "A real Win32 message loop, in ring3.",
              RGB(214, 222, 233));

    SetTextColor(hdc, RGB(96, 112, 136));
    Rectangle(hdc, 24, 96, rc.right - 24, 250);
    MoveToEx(hdc, 24, 173, NULL);
    LineTo(hdc, rc.right - 24, 173);

    char line[200];
    _snprintf(line, sizeof(line), "clicks = %d", g_clicks);
    draw_text(hdc, 40, 116, line, RGB(226, 232, 240));

    _snprintf(line, sizeof(line), "last virtual key = 0x%02X", g_last_vk & 0xFF);
    draw_text(hdc, 40, 196, line, RGB(150, 214, 178));

    draw_text(hdc, 24, 264, "Keyboard buffer:", RGB(240, 176, 64));
    draw_text(hdc, 24, 288, g_typed[0] ? g_typed : "(type something)",
              RGB(226, 232, 240));

    Layout lo;
    layout_buttons(hwnd, &lo);
    draw_button(hdc, &lo.open_btn, "Open file (O)", g_hover_open);
    draw_button(hdc, &lo.menu_btn, "Right click for menu", g_hover_menu);

    draw_text(hdc, 24, 372, g_status, RGB(120, 170, 240));
    if (g_path[0]) {
        draw_text(hdc, 24, 400, g_path, RGB(180, 200, 224));
    }
    draw_text(hdc, 24, 428, "Esc or X to quit.", RGB(128, 140, 158));

    EndPaint(hwnd, &ps);
}

static void open_file_dialog(HWND hwnd) {
    OPENFILENAMEA ofn;
    char file[260];
    file[0] = '\0';

    memset(&ofn, 0, sizeof(ofn));
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = hwnd;
    ofn.lpstrFilter = "All files\0*.*\0";
    ofn.lpstrFile = file;
    ofn.nMaxFile = sizeof(file);
    ofn.lpstrTitle = "Open a file";
    ofn.Flags = OFN_FILEMUSTEXIST;

    if (GetOpenFileNameA(&ofn)) {
        _snprintf(g_path, sizeof(g_path), "picked: %s", file);
        _snprintf(g_status, sizeof(g_status), "dialog returned 1");
    } else {
        g_path[0] = '\0';
        _snprintf(g_status, sizeof(g_status), "dialog cancelled");
    }
    InvalidateRect(hwnd, NULL, TRUE);
}

static void show_popup_menu(HWND hwnd, int x, int y) {
    HMENU menu = CreatePopupMenu();
    if (!menu) return;

    AppendMenuA(menu, MF_STRING, IDM_OPEN, "Open file...");
    AppendMenuA(menu, MF_STRING, IDM_ABOUT, "About this window");
    AppendMenuA(menu, MF_SEPARATOR, 0, NULL);
    AppendMenuA(menu, MF_STRING, IDM_EXIT, "Exit");

    int cmd = TrackPopupMenu(menu, TPM_RETURNCMD, x, y, 0, hwnd, NULL);
    DestroyMenu(menu);

    if (cmd == IDM_OPEN) {
        open_file_dialog(hwnd);
        return;
    }
    if (cmd == IDM_ABOUT) {
        int r = MessageBoxA(hwnd, "PE window + GDI + dialogs.",
                            "About", MB_OKCANCEL);
        _snprintf(g_status, sizeof(g_status), "MessageBox returned %d", r);
        InvalidateRect(hwnd, NULL, TRUE);
        return;
    }
    if (cmd == IDM_EXIT) {
        DestroyWindow(hwnd);
        return;
    }
    _snprintf(g_status, sizeof(g_status), "menu returned %d", cmd);
    InvalidateRect(hwnd, NULL, TRUE);
}

static void update_cursor(HWND hwnd, int x, int y) {
    Layout lo;
    layout_buttons(hwnd, &lo);
    POINT pt;
    pt.x = x;
    pt.y = y;

    int over_open = PtInRect(&lo.open_btn, pt) ? 1 : 0;
    int over_menu = PtInRect(&lo.menu_btn, pt) ? 1 : 0;

    if (over_open != g_hover_open || over_menu != g_hover_menu) {
        g_hover_open = over_open;
        g_hover_menu = over_menu;
        InvalidateRect(hwnd, NULL, TRUE);
    }
    SetCursor((over_open || over_menu) ? g_cur_hand : g_cur_arrow);
}

static LRESULT CALLBACK DemoWndProc(HWND hwnd, UINT msg,
                                    WPARAM wparam, LPARAM lparam) {
    switch (msg) {
    case WM_PAINT:
        paint(hwnd);
        return 0;

    case WM_MOUSEMOVE:
        update_cursor(hwnd, (int)(short)LOWORD(lparam), (int)(short)HIWORD(lparam));
        return 0;

    case WM_MOUSELEAVE:
        g_hover_open = 0;
        g_hover_menu = 0;
        SetCursor(g_cur_arrow);
        InvalidateRect(hwnd, NULL, TRUE);
        return 0;

    case WM_LBUTTONDOWN: {
        int x = (int)(short)LOWORD(lparam);
        int y = (int)(short)HIWORD(lparam);
        g_clicks++;

        Layout lo;
        layout_buttons(hwnd, &lo);
        POINT pt;
        pt.x = x;
        pt.y = y;
        if (PtInRect(&lo.open_btn, pt)) {
            _snprintf(g_status, sizeof(g_status), "click (%d,%d), total %d",
                      x, y, g_clicks);
            open_file_dialog(hwnd);
            return 0;
        }
        _snprintf(g_status, sizeof(g_status), "click (%d,%d), total %d",
                  x, y, g_clicks);
        InvalidateRect(hwnd, NULL, TRUE);
        return 0;
    }

    case WM_RBUTTONDOWN:
        show_popup_menu(hwnd, (int)(short)LOWORD(lparam),
                        (int)(short)HIWORD(lparam));
        return 0;

    case WM_KEYDOWN:
        g_last_vk = (int)wparam;
        if (wparam == VK_BACK) {
            typed_backspace();
            InvalidateRect(hwnd, NULL, TRUE);
        } else if (wparam == 'O') {
            open_file_dialog(hwnd);
        } else if (wparam == VK_ESCAPE) {
            DestroyWindow(hwnd);
        }
        return 0;

    case WM_CHAR:
        if (wparam >= 0x20 && wparam < 0x7F) {
            typed_append((char)wparam);
        }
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
    g_cur_arrow = LoadCursorA(NULL, (const char *)IDC_ARROW);
    g_cur_hand = LoadCursorA(NULL, (const char *)IDC_HAND);

    WNDCLASSEXA wc;
    memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = DemoWndProc;
    wc.hInstance = GetModuleHandleA(NULL);
    wc.hCursor = g_cur_arrow;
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
