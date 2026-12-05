/* ============================================================
 * main.cpp - Ruanftrix Remote Windows 客户端
 * ------------------------------------------------------------
 * 纯 Win32 + Direct2D + DirectWrite，自绘全部界面：
 *   - 无系统边框、无 MessageBox / 系统对话框；
 *   - 左侧连接面板（地址、配对密钥、连接按钮）；
 *   - 右侧 16:9 画面，鼠标键盘实时注入；
 *   - 底部状态栏显示延迟、帧率、流量。
 *
 * 网络与 TLS 跑在 RemoteSession 的后台线程，UI 线程只做渲染。
 * ============================================================ */

#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <windowsx.h>
#include <d2d1.h>
#include <dwrite.h>

#include <algorithm>
#include <string>
#include <vector>

#include "remote_proto.h"
#include "remote_session.h"

namespace {

constexpr int kWindowW = 1360;
constexpr int kWindowH = 820;
constexpr int kTitleH = 48;
constexpr int kStatusH = 30;
constexpr int kPanelW = 320;
constexpr UINT_PTR kTimerId = 1;

const D2D1_COLOR_F kBg = D2D1::ColorF(0x0B1016);
const D2D1_COLOR_F kPanel = D2D1::ColorF(0x131A24);
const D2D1_COLOR_F kPanelEdge = D2D1::ColorF(0x223044);
const D2D1_COLOR_F kText = D2D1::ColorF(0xE6EDF5);
const D2D1_COLOR_F kMuted = D2D1::ColorF(0x8B98A9);
const D2D1_COLOR_F kAccent = D2D1::ColorF(0x3B82F6);
const D2D1_COLOR_F kAccentHover = D2D1::ColorF(0x5596FF);
const D2D1_COLOR_F kDanger = D2D1::ColorF(0xEF4444);
const D2D1_COLOR_F kWarn = D2D1::ColorF(0xF59E0B);
const D2D1_COLOR_F kOk = D2D1::ColorF(0x22C55E);

struct RectF {
    float x = 0, y = 0, w = 0, h = 0;
    bool contains(float px, float py) const {
        return px >= x && px <= x + w && py >= y && py <= y + h;
    }
    D2D1_RECT_F d2d() const { return D2D1::RectF(x, y, x + w, y + h); }
};

struct AppState {
    HWND hwnd = nullptr;
    HWND editHost = nullptr;
    HWND editKey = nullptr;
    HFONT uiFont = nullptr;

    ID2D1Factory *d2dFactory = nullptr;
    ID2D1HwndRenderTarget *rt = nullptr;
    IDWriteFactory *dwrite = nullptr;
    IDWriteTextFormat *fmtTitle = nullptr;
    IDWriteTextFormat *fmtLabel = nullptr;
    IDWriteTextFormat *fmtBody = nullptr;
    IDWriteTextFormat *fmtSmall = nullptr;
    ID2D1SolidColorBrush *brush = nullptr;
    ID2D1Bitmap *bitmap = nullptr;

    RemoteSession session;
    std::vector<uint8_t> frame;
    std::vector<uint8_t> frameCopy;
    uint32_t shownFrame = 0xFFFFFFFFu;
    bool haveShownFrame = false;

    RectF connectBtn;
    RectF revealBtn;
    RectF closeBtn;
    RectF minBtn;
    RectF viewRect;
    RectF editHostRect;
    RectF editKeyRect;

    int pressed = 0;          /* 1 连接 / 2 显示密钥 / 3 关闭 / 4 最小化 */
    bool revealKey = false;
    bool viewFocus = false;
    bool trackingMouse = false;
    uint8_t mouseButtons = 0;
    std::wstring notice;
    DWORD noticeUntil = 0;
};

AppState g;

/* ============================================================
 * 工具
 * ============================================================ */

std::wstring toWide(const std::string &s) {
    if (s.empty()) return std::wstring();
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), w.data(), n);
    return w;
}

std::string toUtf8(const std::wstring &w) {
    if (w.empty()) return std::string();
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(),
                                nullptr, 0, nullptr, nullptr);
    std::string s((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(),
                        s.data(), n, nullptr, nullptr);
    return s;
}

std::wstring getEditText(HWND edit) {
    int len = GetWindowTextLengthW(edit);
    if (len <= 0) return std::wstring();
    std::wstring s((size_t)len + 1, L'\0');
    GetWindowTextW(edit, s.data(), len + 1);
    s.resize((size_t)len);
    return s;
}

void setNotice(const std::wstring &text, DWORD ms = 4000) {
    g.notice = text;
    g.noticeUntil = GetTickCount() + ms;
}

bool isExtendedKey(UINT vk) {
    switch (vk) {
    case VK_RCONTROL:
    case VK_RMENU:
    case VK_INSERT:
    case VK_DELETE:
    case VK_HOME:
    case VK_END:
    case VK_PRIOR:
    case VK_NEXT:
    case VK_LEFT:
    case VK_RIGHT:
    case VK_UP:
    case VK_DOWN:
    case VK_NUMLOCK:
    case VK_DIVIDE:
    case VK_SNAPSHOT:
    case VK_APPS:
        return true;
    default:
        return false;
    }
}

void layout() {
    RECT rc;
    GetClientRect(g.hwnd, &rc);
    float w = (float)rc.right;
    float h = (float)rc.bottom;

    /* 标题栏按钮 */
    g.closeBtn = {w - 46.0f, 0.0f, 46.0f, (float)kTitleH};
    g.minBtn = {w - 92.0f, 0.0f, 46.0f, (float)kTitleH};

    /* 左侧面板 */
    float panelX = 24.0f;
    float panelY = (float)kTitleH + 24.0f;
    float panelH = h - panelY - (float)kStatusH - 24.0f;
    if (panelH < 300.0f) panelH = 300.0f;

    g.editHostRect = {panelX + 20.0f, panelY + 92.0f, (float)kPanelW - 40.0f, 36.0f};
    g.editKeyRect = {panelX + 20.0f, panelY + 176.0f, (float)kPanelW - 40.0f, 36.0f};
    g.revealBtn = {panelX + 20.0f, panelY + 220.0f, 96.0f, 24.0f};
    g.connectBtn = {panelX + 20.0f, panelY + 270.0f, (float)kPanelW - 40.0f, 42.0f};

    /* 画面区域 */
    float viewX = panelX + (float)kPanelW + 24.0f;
    float viewY = (float)kTitleH + 24.0f;
    float viewW = w - viewX - 24.0f;
    float viewH = h - viewY - (float)kStatusH - 24.0f;
    if (viewW < 100.0f) viewW = 100.0f;
    if (viewH < 100.0f) viewH = 100.0f;
    g.viewRect = {viewX, viewY, viewW, viewH};

    if (g.editHost) {
        MoveWindow(g.editHost, (int)g.editHostRect.x, (int)g.editHostRect.y,
                   (int)g.editHostRect.w, (int)g.editHostRect.h, TRUE);
    }
    if (g.editKey) {
        MoveWindow(g.editKey, (int)g.editKeyRect.x, (int)g.editKeyRect.y,
                   (int)g.editKeyRect.w, (int)g.editKeyRect.h, TRUE);
    }
}

/* ============================================================
 * Direct2D / DirectWrite
 * ============================================================ */

bool initGraphics() {
    if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED,
                                 &g.d2dFactory))) {
        return false;
    }
    if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED,
                                   __uuidof(IDWriteFactory),
                                   reinterpret_cast<IUnknown **>(&g.dwrite)))) {
        return false;
    }

    g.dwrite->CreateTextFormat(L"Microsoft YaHei UI", nullptr,
                               DWRITE_FONT_WEIGHT_SEMI_BOLD,
                               DWRITE_FONT_STYLE_NORMAL,
                               DWRITE_FONT_STRETCH_NORMAL,
                               17.0f, L"zh-CN", &g.fmtTitle);
    g.dwrite->CreateTextFormat(L"Microsoft YaHei UI", nullptr,
                               DWRITE_FONT_WEIGHT_NORMAL,
                               DWRITE_FONT_STYLE_NORMAL,
                               DWRITE_FONT_STRETCH_NORMAL,
                               13.0f, L"zh-CN", &g.fmtLabel);
    g.dwrite->CreateTextFormat(L"Microsoft YaHei UI", nullptr,
                               DWRITE_FONT_WEIGHT_NORMAL,
                               DWRITE_FONT_STYLE_NORMAL,
                               DWRITE_FONT_STRETCH_NORMAL,
                               14.0f, L"zh-CN", &g.fmtBody);
    g.dwrite->CreateTextFormat(L"Microsoft YaHei UI", nullptr,
                               DWRITE_FONT_WEIGHT_NORMAL,
                               DWRITE_FONT_STYLE_NORMAL,
                               DWRITE_FONT_STRETCH_NORMAL,
                               12.0f, L"zh-CN", &g.fmtSmall);

    if (!g.fmtTitle || !g.fmtLabel || !g.fmtBody || !g.fmtSmall) return false;

    g.fmtTitle->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    g.fmtLabel->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    g.fmtBody->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    g.fmtSmall->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

    RECT rc;
    GetClientRect(g.hwnd, &rc);
    D2D1_SIZE_U size = D2D1::SizeU((UINT32)(rc.right - rc.left),
                                   (UINT32)(rc.bottom - rc.top));
    if (FAILED(g.d2dFactory->CreateHwndRenderTarget(
            D2D1::RenderTargetProperties(),
            D2D1::HwndRenderTargetProperties(g.hwnd, size), &g.rt))) {
        return false;
    }
    g.rt->CreateSolidColorBrush(kText, &g.brush);

    D2D1_BITMAP_PROPERTIES props{};
    props.pixelFormat = D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM,
                                          D2D1_ALPHA_MODE_IGNORE);
    props.dpiX = 96.0f;
    props.dpiY = 96.0f;
    g.rt->CreateBitmap(D2D1::SizeU(RRP_FRAME_WIDTH, RRP_FRAME_HEIGHT),
                       nullptr, 0, &props, &g.bitmap);
    return g.rt && g.brush && g.bitmap;
}

void ensureTarget() {
    if (!g.rt) return;
    RECT rc;
    GetClientRect(g.hwnd, &rc);
    D2D1_SIZE_U size = D2D1::SizeU((UINT32)(rc.right - rc.left),
                                   (UINT32)(rc.bottom - rc.top));
    g.rt->Resize(size);
}

void fillRect(const D2D1_RECT_F &r, const D2D1_COLOR_F &c) {
    g.brush->SetColor(c);
    g.rt->FillRectangle(r, g.brush);
}

void fillRound(const RectF &r, float radius, const D2D1_COLOR_F &c) {
    g.brush->SetColor(c);
    g.rt->FillRoundedRectangle(D2D1::RoundedRect(r.d2d(), radius, radius), g.brush);
}

void strokeRound(const RectF &r, float radius, const D2D1_COLOR_F &c, float width) {
    g.brush->SetColor(c);
    g.rt->DrawRoundedRectangle(D2D1::RoundedRect(r.d2d(), radius, radius),
                               g.brush, width);
}

void textAt(const std::wstring &text, const RectF &r,
            IDWriteTextFormat *fmt, const D2D1_COLOR_F &c,
            DWRITE_TEXT_ALIGNMENT align = DWRITE_TEXT_ALIGNMENT_LEADING) {
    if (!fmt || text.empty()) return;
    fmt->SetTextAlignment(align);
    g.brush->SetColor(c);
    g.rt->DrawTextW(text.c_str(), (UINT32)text.size(), fmt, r.d2d(), g.brush,
                    D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

/* ============================================================
 * 绘制
 * ============================================================ */

void drawFrame() {
    if (!g.rt) return;

    RECT rc;
    GetClientRect(g.hwnd, &rc);
    float w = (float)rc.right;
    float h = (float)rc.bottom;

    g.rt->BeginDraw();
    fillRect(D2D1::RectF(0, 0, w, h), kBg);

    /* 标题栏 */
    fillRect(D2D1::RectF(0, 0, w, (float)kTitleH), D2D1::ColorF(0x0E1520));
    g.brush->SetColor(D2D1::ColorF(0x1B2738));
    g.rt->DrawLine(D2D1::Point2F(0, (float)kTitleH - 0.5f),
                   D2D1::Point2F(w, (float)kTitleH - 0.5f), g.brush, 1.0f);

    textAt(L"Ruanftrix Remote", {20, 0, 300, (float)kTitleH},
           g.fmtTitle, kText);

    /* 标题栏按钮 */
    const wchar_t *closeGlyph = L"\u2715";
    const wchar_t *minGlyph = L"\u2014";
    textAt(closeGlyph, g.closeBtn, g.fmtBody, kMuted,
           DWRITE_TEXT_ALIGNMENT_CENTER);
    textAt(minGlyph, g.minBtn, g.fmtBody, kMuted,
           DWRITE_TEXT_ALIGNMENT_CENTER);

    /* 左侧面板 */
    float panelY = (float)kTitleH + 24.0f;
    float panelH = h - panelY - (float)kStatusH - 24.0f;
    RectF panel{24.0f, panelY, (float)kPanelW, panelH};
    fillRound(panel, 14.0f, kPanel);
    strokeRound(panel, 14.0f, kPanelEdge, 1.0f);

    textAt(L"连接设置", {panel.x + 20, panel.y + 18, 200, 26},
           g.fmtTitle, kText);

    textAt(L"被控端地址", {panel.x + 20, panel.y + 62, 240, 22},
           g.fmtLabel, kMuted);
    textAt(L"配对密钥（64 位十六进制）", {panel.x + 20, panel.y + 146, 280, 22},
           g.fmtLabel, kMuted);

    /* 编辑框背景由 EDIT 自己绘制；这里画卡片边框 */
    strokeRound(RectF{panel.x + 18, panel.y + 90, (float)kPanelW - 36, 40},
                8.0f, kPanelEdge, 1.0f);
    strokeRound(RectF{panel.x + 18, panel.y + 174, (float)kPanelW - 36, 40},
                8.0f, kPanelEdge, 1.0f);

    /* 显示/隐藏密钥 */
    fillRound(g.revealBtn, 6.0f,
              g.pressed == 2 ? D2D1::ColorF(0x22344C) : D2D1::ColorF(0x1A2432));
    textAt(g.revealKey ? L"隐藏密钥" : L"显示密钥", g.revealBtn,
           g.fmtSmall, kMuted, DWRITE_TEXT_ALIGNMENT_CENTER);

    /* 连接按钮 */
    bool connected = g.session.state() == SessionState::Connected;
    bool connecting = g.session.state() == SessionState::Connecting;
    D2D1_COLOR_F btnColor = connected ? D2D1::ColorF(0xB91C1C)
                                      : (connecting ? D2D1::ColorF(0x475569)
                                                    : kAccent);
    if (g.pressed == 1) btnColor = connected ? D2D1::ColorF(0x991B1B)
                                             : kAccentHover;
    fillRound(g.connectBtn, 8.0f, btnColor);
    textAt(connected ? L"断开连接" : (connecting ? L"正在连接…" : L"连接"),
           g.connectBtn, g.fmtBody, D2D1::ColorF(0xFFFFFF),
           DWRITE_TEXT_ALIGNMENT_CENTER);

    /* 状态卡片 */
    float sy = panel.y + 334.0f;
    RemoteStats st = g.session.stats();
    SessionState state = g.session.state();

    D2D1_COLOR_F dot = kMuted;
    std::wstring stateText = L"未连接";
    if (state == SessionState::Connecting) {
        dot = kWarn;
        stateText = L"正在建立 TLS 1.3 会话…";
    } else if (state == SessionState::Connected) {
        dot = kOk;
        stateText = L"已连接";
    } else if (state == SessionState::Error) {
        dot = kDanger;
        stateText = L"连接失败";
    }
    g.brush->SetColor(dot);
    g.rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(panel.x + 30, sy + 10),
                                    6.0f, 6.0f), g.brush);
    textAt(stateText, {panel.x + 46, sy - 2, 240, 24}, g.fmtBody, kText);

    std::wstring line1;
    if (st.screenW && st.screenH) {
        line1 = L"远端屏幕 " + std::to_wstring(st.screenW) + L" × " +
                std::to_wstring(st.screenH);
    } else {
        line1 = L"远端屏幕 —";
    }
    textAt(line1, {panel.x + 20, sy + 34, 280, 22}, g.fmtSmall, kMuted);
    textAt(L"延迟 " + std::to_wstring(st.rttMs) + L" ms",
           {panel.x + 20, sy + 58, 280, 22}, g.fmtSmall, kMuted);
    textAt(L"帧率 " + std::to_wstring((int)(st.fps + 0.5)) + L" fps",
           {panel.x + 20, sy + 82, 280, 22}, g.fmtSmall, kMuted);

    /* 错误/提示 */
    std::string err = g.session.statusText();
    if (state == SessionState::Error && !err.empty()) {
        textAt(toWide(err), {panel.x + 20, sy + 116, 280, 66},
               g.fmtSmall, kDanger);
    } else if (!g.notice.empty() && GetTickCount() < g.noticeUntil) {
        textAt(g.notice, {panel.x + 20, sy + 116, 280, 66},
               g.fmtSmall, kWarn);
    }

    /* 画面 */
    fillRound(g.viewRect, 12.0f, D2D1::ColorF(0x06090D));
    strokeRound(g.viewRect, 12.0f, kPanelEdge, 1.0f);

    if (g.bitmap && g.haveShownFrame) {
        float availW = g.viewRect.w - 24.0f;
        float availH = g.viewRect.h - 24.0f;
        float scale = std::min(availW / (float)RRP_FRAME_WIDTH,
                               availH / (float)RRP_FRAME_HEIGHT);
        float dw = (float)RRP_FRAME_WIDTH * scale;
        float dh = (float)RRP_FRAME_HEIGHT * scale;
        D2D1_RECT_F dst = D2D1::RectF(
            g.viewRect.x + (g.viewRect.w - dw) * 0.5f,
            g.viewRect.y + (g.viewRect.h - dh) * 0.5f,
            g.viewRect.x + (g.viewRect.w + dw) * 0.5f,
            g.viewRect.y + (g.viewRect.h + dh) * 0.5f);
        g.rt->DrawBitmap(g.bitmap, dst, 1.0f,
                         D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
    } else {
        std::wstring hint = (state == SessionState::Connected)
                                ? L"等待首帧…"
                                : L"连接后在此显示被控端画面";
        textAt(hint, g.viewRect, g.fmtBody, kMuted,
               DWRITE_TEXT_ALIGNMENT_CENTER);
    }

    /* 底部状态栏 */
    float statusY = h - (float)kStatusH;
    fillRect(D2D1::RectF(0, statusY, w, h), D2D1::ColorF(0x0E1520));
    std::wstring left = L"TLS 1.3 PSK  ·  AES-128-GCM  ·  " +
                        std::to_wstring((int)(st.kbps + 0.5)) + L" kbps";
    textAt(left, {16, statusY, w * 0.6f, (float)kStatusH}, g.fmtSmall, kMuted);
    std::wstring right = L"单会话串行 · 默认关闭";
    textAt(right, {w * 0.4f, statusY, w * 0.6f - 16, (float)kStatusH},
           g.fmtSmall, D2D1::ColorF(0x5B6675), DWRITE_TEXT_ALIGNMENT_TRAILING);

    g.rt->EndDraw();
}

/* ============================================================
 * 会话控制
 * ============================================================ */

void startConnect() {
    std::wstring addr = getEditText(g.editHost);
    std::wstring key = getEditText(g.editKey);

    std::string addrU = toUtf8(addr);
    if (addrU.empty()) addrU = "127.0.0.1:8443";

    std::string host = addrU;
    uint16_t port = (uint16_t)RRP_DEFAULT_PORT;
    size_t colon = addrU.rfind(':');
    if (colon != std::string::npos) {
        host = addrU.substr(0, colon);
        std::string portText = addrU.substr(colon + 1);
        int v = 0;
        bool ok = !portText.empty();
        for (char c : portText) {
            if (c < '0' || c > '9') { ok = false; break; }
            v = v * 10 + (c - '0');
            if (v > 65535) { ok = false; break; }
        }
        if (ok && v >= RRP_MIN_PORT) port = (uint16_t)v;
    }
    if (host.empty()) host = "127.0.0.1";

    std::string keyU = toUtf8(key);
    std::string filtered;
    for (char c : keyU) {
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
        filtered.push_back(c);
    }

    std::string err;
    if (!g.session.begin(host, port, filtered, err)) {
        setNotice(toWide(err), 5000);
        return;
    }
    setNotice(L"正在连接 " + addr, 8000);
}

void stopConnect() {
    g.session.stop();
    setNotice(L"连接已断开", 3000);
}

/* ============================================================
 * 输入
 * ============================================================ */

bool viewToRemote(int mx, int my, int &rx, int &ry) {
    RemoteStats st = g.session.stats();
    if (st.screenW == 0 || st.screenH == 0) return false;

    float availW = g.viewRect.w - 24.0f;
    float availH = g.viewRect.h - 24.0f;
    float scale = std::min(availW / (float)RRP_FRAME_WIDTH,
                           availH / (float)RRP_FRAME_HEIGHT);
    float dw = (float)RRP_FRAME_WIDTH * scale;
    float dh = (float)RRP_FRAME_HEIGHT * scale;
    float left = g.viewRect.x + (g.viewRect.w - dw) * 0.5f;
    float top = g.viewRect.y + (g.viewRect.h - dh) * 0.5f;

    if (mx < left || mx > left + dw || my < top || my > top + dh) return false;
    float u = (mx - left) / dw;
    float v = (my - top) / dh;
    rx = (int)(u * (float)st.screenW);
    ry = (int)(v * (float)st.screenH);
    if (rx >= (int)st.screenW) rx = (int)st.screenW - 1;
    if (ry >= (int)st.screenH) ry = (int)st.screenH - 1;
    return true;
}

void sendMouseAt(int mx, int my) {
    int rx = 0, ry = 0;
    if (!viewToRemote(mx, my, rx, ry)) return;
    g.session.postMouse(rx, ry, g.mouseButtons, 0);
}

/* ============================================================
 * 窗口过程
 * ============================================================ */

LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CREATE: {
        g.hwnd = hwnd;
        g.uiFont = CreateFontW(-16, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                               DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                               CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                               DEFAULT_PITCH | FF_DONTCARE,
                               L"Microsoft YaHei UI");
        HBRUSH bg = CreateSolidBrush(RGB(0x1A, 0x23, 0x30));

        g.editHost = CreateWindowExW(
            0, L"EDIT", L"127.0.0.1:8443",
            WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL | ES_LEFT,
            0, 0, 100, 32, hwnd, (HMENU)1001, GetModuleHandleW(nullptr), nullptr);
        g.editKey = CreateWindowExW(
            0, L"EDIT", L"",
            WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL | ES_LEFT | ES_PASSWORD,
            0, 0, 100, 32, hwnd, (HMENU)1002, GetModuleHandleW(nullptr), nullptr);

        for (HWND e : {g.editHost, g.editKey}) {
            SendMessageW(e, WM_SETFONT, (WPARAM)g.uiFont, TRUE);
            SendMessageW(e, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN,
                         MAKELPARAM(10, 10));
            SendMessageW(e, EM_SETLIMITTEXT, 128, 0);
            SetWindowLongPtrW(e, GWLP_USERDATA, (LONG_PTR)bg);
        }

        if (!initGraphics()) {
            setNotice(L"Direct2D 初始化失败", 60000);
        }
        layout();
        SetTimer(hwnd, kTimerId, 30, nullptr);
        return 0;
    }

    case WM_SIZE:
        ensureTarget();
        layout();
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;

    case WM_ERASEBKGND:
        return 1;

    case WM_PAINT: {
        PAINTSTRUCT ps;
        BeginPaint(hwnd, &ps);
        drawFrame();
        EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_TIMER: {
        if (wp != kTimerId) break;
        uint32_t seq = 0;
        if (g.session.snapshot(g.frame, seq)) {
            if (!g.haveShownFrame || seq != g.shownFrame) {
                g.shownFrame = seq;
                g.haveShownFrame = true;
                if (g.bitmap && !g.frame.empty()) {
                    g.bitmap->CopyFromMemory(nullptr, g.frame.data(),
                                             RRP_FRAME_WIDTH * 4u);
                }
            }
        }
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }

    case WM_CTLCOLOREDIT: {
        HDC dc = (HDC)wp;
        HBRUSH brush = (HBRUSH)GetWindowLongPtrW((HWND)lp, GWLP_USERDATA);
        SetTextColor(dc, RGB(0xE6, 0xED, 0xF5));
        SetBkColor(dc, RGB(0x1A, 0x23, 0x30));
        return (LRESULT)brush;
    }

    case WM_NCHITTEST: {
        POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
        RECT wr;
        GetWindowRect(hwnd, &wr);
        float x = (float)(pt.x - wr.left);
        float y = (float)(pt.y - wr.top);
        if (g.closeBtn.contains(x, y) || g.minBtn.contains(x, y)) {
            return HTCLIENT;
        }
        if (y < (float)kTitleH) return HTCAPTION;
        return HTCLIENT;
    }

    case WM_LBUTTONDOWN: {
        int x = GET_X_LPARAM(lp);
        int y = GET_Y_LPARAM(lp);
        SetFocus(hwnd);

        if (g.closeBtn.contains((float)x, (float)y)) { g.pressed = 3; return 0; }
        if (g.minBtn.contains((float)x, (float)y)) { g.pressed = 4; return 0; }

        g.viewFocus = false;
        g.pressed = 0;

        if (g.connectBtn.contains((float)x, (float)y)) { g.pressed = 1; return 0; }
        if (g.revealBtn.contains((float)x, (float)y)) { g.pressed = 2; return 0; }

        if (g.viewRect.contains((float)x, (float)y)) {
            g.viewFocus = true;
            SetCapture(hwnd);
            g.trackingMouse = true;
            g.mouseButtons |= 1;
            sendMouseAt(x, y);
        }
        return 0;
    }

    case WM_LBUTTONUP: {
        int x = GET_X_LPARAM(lp);
        int y = GET_Y_LPARAM(lp);
        int pressed = g.pressed;
        g.pressed = 0;
        if (pressed == 3) { PostMessageW(hwnd, WM_CLOSE, 0, 0); return 0; }
        if (pressed == 4) { ShowWindow(hwnd, SW_MINIMIZE); return 0; }
        if (pressed == 1) {
            if (g.session.state() == SessionState::Connected ||
                g.session.state() == SessionState::Connecting) {
                stopConnect();
            } else {
                startConnect();
            }
            return 0;
        }
        if (pressed == 2) {
            g.revealKey = !g.revealKey;
            LONG style = GetWindowLongW(g.editKey, GWL_STYLE);
            if (g.revealKey) style &= ~ES_PASSWORD;
            else style |= ES_PASSWORD;
            SetWindowLongW(g.editKey, GWL_STYLE, style);
            InvalidateRect(g.editKey, nullptr, TRUE);
            return 0;
        }

        g.mouseButtons &= (uint8_t)~1u;
        if (g.trackingMouse) {
            sendMouseAt(x, y);
            ReleaseCapture();
            g.trackingMouse = false;
        }
        return 0;
    }

    case WM_RBUTTONDOWN:
    case WM_RBUTTONUP: {
        int x = GET_X_LPARAM(lp);
        int y = GET_Y_LPARAM(lp);
        if (!g.viewRect.contains((float)x, (float)y)) return 0;
        if (msg == WM_RBUTTONDOWN) g.mouseButtons |= 2;
        else g.mouseButtons &= (uint8_t)~2u;
        sendMouseAt(x, y);
        return 0;
    }

    case WM_MBUTTONDOWN:
    case WM_MBUTTONUP: {
        int x = GET_X_LPARAM(lp);
        int y = GET_Y_LPARAM(lp);
        if (!g.viewRect.contains((float)x, (float)y)) return 0;
        if (msg == WM_MBUTTONDOWN) g.mouseButtons |= 4;
        else g.mouseButtons &= (uint8_t)~4u;
        sendMouseAt(x, y);
        return 0;
    }

    case WM_MOUSEMOVE: {
        int x = GET_X_LPARAM(lp);
        int y = GET_Y_LPARAM(lp);
        if (g.viewRect.contains((float)x, (float)y) || g.trackingMouse) {
            int rx = 0, ry = 0;
            if (viewToRemote(x, y, rx, ry)) {
                g.session.postMouse(rx, ry, g.mouseButtons, 0);
            } else if (g.trackingMouse) {
                /* 拖动到画面外时夹到边缘，保持拖拽连续。 */
                RemoteStats st = g.session.stats();
                int cx = std::clamp(x, (int)g.viewRect.x,
                                    (int)(g.viewRect.x + g.viewRect.w));
                int cy = std::clamp(y, (int)g.viewRect.y,
                                    (int)(g.viewRect.y + g.viewRect.h));
                if (viewToRemote(cx, cy, rx, ry)) {
                    (void)st;
                    g.session.postMouse(rx, ry, g.mouseButtons, 0);
                }
            }
        }
        return 0;
    }

    case WM_MOUSEWHEEL: {
        POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
        ScreenToClient(hwnd, &pt);
        if (!g.viewRect.contains((float)pt.x, (float)pt.y)) return 0;
        int delta = GET_WHEEL_DELTA_WPARAM(wp);
        int notches = delta / WHEEL_DELTA;
        if (notches == 0) notches = delta > 0 ? 1 : -1;
        int rx = 0, ry = 0;
        if (viewToRemote(pt.x, pt.y, rx, ry)) {
            g.session.postMouse(rx, ry, g.mouseButtons, notches);
        }
        return 0;
    }

    case WM_KEYDOWN:
    case WM_SYSKEYDOWN:
    case WM_KEYUP:
    case WM_SYSKEYUP: {
        if (!g.viewFocus) break;
        UINT vk = (UINT)wp;
        if (vk == VK_PROCESSKEY) return 0;
        UINT sc = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
        if (!sc) return 0;
        bool down = (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN);
        g.session.postKey((uint8_t)(sc & 0xFF), down, isExtendedKey(vk));
        return 0;
    }

    case WM_CHAR:
    case WM_SYSCHAR:
        if (g.viewFocus) return 0;
        break;

    case WM_SETFOCUS:
        if (g.viewFocus) InvalidateRect(hwnd, nullptr, FALSE);
        return 0;

    case WM_KILLFOCUS:
        g.viewFocus = false;
        return 0;

    case WM_CLOSE:
        KillTimer(hwnd, kTimerId);
        g.session.stop();
        DestroyWindow(hwnd);
        return 0;

    case WM_DESTROY:
        if (g.bitmap) { g.bitmap->Release(); g.bitmap = nullptr; }
        if (g.brush) { g.brush->Release(); g.brush = nullptr; }
        if (g.rt) { g.rt->Release(); g.rt = nullptr; }
        if (g.fmtTitle) { g.fmtTitle->Release(); g.fmtTitle = nullptr; }
        if (g.fmtLabel) { g.fmtLabel->Release(); g.fmtLabel = nullptr; }
        if (g.fmtBody) { g.fmtBody->Release(); g.fmtBody = nullptr; }
        if (g.fmtSmall) { g.fmtSmall->Release(); g.fmtSmall = nullptr; }
        if (g.dwrite) { g.dwrite->Release(); g.dwrite = nullptr; }
        if (g.d2dFactory) { g.d2dFactory->Release(); g.d2dFactory = nullptr; }
        if (g.uiFont) { DeleteObject(g.uiFont); g.uiFont = nullptr; }
        PostQuitMessage(0);
        return 0;

    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace

int WINAPI WinMain(HINSTANCE inst, HINSTANCE, LPSTR, int show) {
    SetProcessDPIAware();

    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        return 1;
    }

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = wndProc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = nullptr;
    wc.lpszClassName = L"RuanftrixRemoteWindow";
    if (!RegisterClassExW(&wc)) {
        WSACleanup();
        return 1;
    }

    int screenW = GetSystemMetrics(SM_CXSCREEN);
    int screenH = GetSystemMetrics(SM_CYSCREEN);
    int winW = std::min(kWindowW, screenW - 40);
    int winH = std::min(kWindowH, screenH - 40);
    int x = (screenW - winW) / 2;
    int y = (screenH - winH) / 2;

    HWND hwnd = CreateWindowExW(
        WS_EX_APPWINDOW, L"RuanftrixRemoteWindow", L"Ruanftrix Remote",
        WS_POPUP | WS_MINIMIZEBOX | WS_CLIPCHILDREN,
        x, y, winW, winH, nullptr, nullptr, inst, nullptr);
    if (!hwnd) {
        WSACleanup();
        return 1;
    }

    ShowWindow(hwnd, show);
    UpdateWindow(hwnd);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    g.session.stop();
    WSACleanup();
    return (int)msg.wParam;
}
