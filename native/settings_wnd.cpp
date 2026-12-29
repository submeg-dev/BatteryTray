#include "settings_wnd.h"
#include "i18n.h"
#include <d2d1.h>
#include <dwrite.h>
#include <dwmapi.h>
#include <uxtheme.h>
#include <windowsx.h>
#include <algorithm>
#include <cmath>
#include <cstdio>

#pragma comment(lib, "d2d1.lib")
#pragma comment(lib, "dwrite.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "uxtheme.lib")

#ifndef DWMWA_WINDOW_CORNER_PREFERENCE
#define DWMWA_WINDOW_CORNER_PREFERENCE 33
#endif
#ifndef DWMWA_CAPTION_COLOR
#define DWMWA_CAPTION_COLOR 35
#endif

namespace {

constexpr float kSettingsWidthDip  = 464.0f;
constexpr float kCardLeftDip       = 22.0f;
constexpr float kCardRightDip      = 442.0f;
constexpr float kDevRowHeightDip   = 38.0f;
constexpr int   kMaxVisibleDevRows = 5;
constexpr const wchar_t* kSettingsWndClass = L"BatteryTrayNativeSettingsWnd";
constexpr const wchar_t* kRenameDlgClass   = L"BatteryTrayNativeRenameDlg";

constexpr float kSliderTrackLeft   = 68.0f;
constexpr float kSliderTrackRight  = 388.0f;
constexpr float kSliderCenterY     = 222.0f;

constexpr float kRenameBtnLeftDip  = 406.0f;
constexpr float kRenameBtnRightDip = 434.0f;
constexpr float kLangComboLeftDip  = 236.0f;
constexpr float kLangComboRightDip = 428.0f;

enum HitZone : int {
    ZONE_NONE         = -1,
    ZONE_MODE_SINGLE  = 0,
    ZONE_MODE_DUAL    = 1,
    ZONE_MODE_SNUM    = 2,
    ZONE_SLIDER       = 3,
    ZONE_DEVICE_ROW   = 4,
    ZONE_DEVICE_RENAME = 5,
    ZONE_ADV_TWS      = 6,
    ZONE_LANGUAGE     = 7,
    ZONE_STARTUP      = 8
};

template <typename T>
void SafeRelease(T*& p) {
    if (p) {
        p->Release();
        p = nullptr;
    }
}

static void AdjustRectForDpiSafe(RECT* rc, DWORD style, DWORD exStyle, UINT dpi) {
    using AdjustWindowRectExForDpiFn = BOOL(WINAPI*)(LPRECT, DWORD, BOOL, DWORD, UINT);
    static auto fn = reinterpret_cast<AdjustWindowRectExForDpiFn>(
        GetProcAddress(GetModuleHandleW(L"user32.dll"), "AdjustWindowRectExForDpi"));
    if (fn) {
        fn(rc, style, FALSE, exStyle, dpi);
    } else {
        AdjustWindowRectEx(rc, style, FALSE, exStyle);
    }
}

static D2D1_RECT_F GetModeCardRect(int cardIdx) {
    // 3 cards across [22..442] = 420 DIPs, gap 10 DIPs -> 133.3 DIPs each
    if (cardIdx == 0) return D2D1::RectF(22.0f,  86.0f, 155.0f, 162.0f);
    if (cardIdx == 1) return D2D1::RectF(165.0f, 86.0f, 299.0f, 162.0f);
    return                   D2D1::RectF(309.0f, 86.0f, 442.0f, 162.0f);
}

static std::wstring FormatDeviceRowTitle(const BatteryDevice& d) {
    std::wstring title = d.EffectiveName();
    if (d.isTwsChild) {
        if (d.twsRole == L'L')      title += i18n::Tr(i18n::StrId::SuffixLeft);
        else if (d.twsRole == L'R') title += i18n::Tr(i18n::StrId::SuffixRight);
        else if (d.twsRole == L'C') title += i18n::Tr(i18n::StrId::SuffixCase);
    }
    return title;
}

static std::wstring FormatDeviceRowStatus(const BatteryDevice& d, bool& outAccent) {
    outAccent = false;
    wchar_t buf[80] = {};
    if (d.category == DeviceCategory::ChargingCase && d.percent >= 0 && d.percent <= 100) {
        if (d.isCharging) {
            outAccent = true;
            swprintf_s(buf, L"%d%% · %ls", d.percent, i18n::Tr(i18n::StrId::StatusCharging));
        } else if (d.lidOpen) {
            outAccent = true;
            swprintf_s(buf, L"%d%% · %ls", d.percent, i18n::Tr(i18n::StrId::StatusOpen));
        } else {
            outAccent = false;
            swprintf_s(buf, L"%d%% · %ls", d.percent, i18n::Tr(i18n::StrId::StatusClosed));
        }
        return buf;
    }
    if (d.live && d.percent >= 0 && d.percent <= 100) {
        outAccent = true;
        if (d.isCharging) {
            swprintf_s(buf, L"%d%% · %ls", d.percent, i18n::Tr(i18n::StrId::StatusCharging));
        } else {
            swprintf_s(buf, L"%d%% · %ls", d.percent, i18n::Tr(i18n::StrId::StatusActive));
        }
        return buf;
    }
    if (d.isTwsChild && d.percent >= 0 && d.percent <= 100) {
        swprintf_s(buf, L"%d%% · %ls", d.percent, i18n::Tr(i18n::StrId::StatusInCase));
        return buf;
    }
    if (d.sleeping && d.percent >= 0 && d.percent <= 100) {
        swprintf_s(buf, L"%d%% · %ls", d.percent, i18n::Tr(i18n::StrId::StatusSleep));
        return buf;
    }
    if (d.percent >= 0 && d.percent <= 100) {
        swprintf_s(buf, L"%d%% · %ls", d.percent, i18n::Tr(i18n::StrId::StatusCached));
        return buf;
    }
    return d.connected ? i18n::Tr(i18n::StrId::StatusConnected) : i18n::Tr(i18n::StrId::StatusDisconnected);
}

// ============================================================================
// Modal Rename Dialog (dark/light themed native Win32 popup)
// ============================================================================
struct RenameDialogState {
    std::wstring originalName;
    std::wstring initialAlias;
    std::wstring resultAlias;
    bool accepted = false;
    bool done = false;
    bool lightTheme = false;
    bool editFocused = true;
    int cornerRadiusPx = 6;
    RECT editBoxRc = {};

    COLORREF colBg = RGB(28, 30, 36);
    COLORREF colEditBg = RGB(39, 42, 50);
    COLORREF colText = RGB(242, 245, 252);
    COLORREF colMuted = RGB(168, 177, 194);
    COLORREF colBorder = RGB(68, 74, 88);
    COLORREF colAccent = RGB(28, 135, 235);
    COLORREF colAccentPress = RGB(20, 114, 206);
    COLORREF colBtnBg = RGB(42, 46, 56);
    COLORREF colBtnPress = RGB(54, 60, 74);

    HWND hwnd = nullptr;
    HWND editHwnd = nullptr;
    HWND hintHwnd = nullptr;
    HFONT fontTitle = nullptr;
    HFONT fontBody = nullptr;
    HFONT fontSmall = nullptr;
    HBRUSH brBg = nullptr;
    HBRUSH brEditBg = nullptr;
};

constexpr int IDC_RENAME_EDIT    = 201;
constexpr int IDC_RENAME_SAVE    = 202;
constexpr int IDC_RENAME_RESET   = 203;
constexpr int IDC_RENAME_CANCEL  = 204;

static void DrawRenameOwnerButton(const RenameDialogState& st, const DRAWITEMSTRUCT* dis) {
    if (!dis || !dis->hDC) return;
    HDC hdc = dis->hDC;
    RECT rc = dis->rcItem;

    // Paint outer dialog background first so rounded corners never show white pixels
    FillRect(hdc, &rc, st.brBg);

    bool isSave = (dis->CtlID == IDC_RENAME_SAVE);
    bool isPressed = (dis->itemState & ODS_SELECTED) != 0;
    bool isFocused = (dis->itemState & ODS_FOCUS) != 0;

    COLORREF fillCol = isSave
        ? (isPressed ? st.colAccentPress : st.colAccent)
        : (isPressed ? st.colBtnPress : st.colBtnBg);
    COLORREF borderCol = isSave
        ? fillCol
        : (isFocused ? st.colAccent : st.colBorder);
    COLORREF textCol = isSave ? RGB(255, 255, 255) : st.colText;

    HBRUSH hFill = CreateSolidBrush(fillCol);
    HPEN hPen = CreatePen(PS_SOLID, 1, borderCol);
    HGDIOBJ oldBrush = SelectObject(hdc, hFill);
    HGDIOBJ oldPen = SelectObject(hdc, hPen);

    int r = st.cornerRadiusPx * 2;
    RoundRect(hdc, rc.left, rc.top, rc.right, rc.bottom, r, r);

    SelectObject(hdc, oldPen);
    SelectObject(hdc, oldBrush);
    DeleteObject(hPen);
    DeleteObject(hFill);

    wchar_t text[64] = {};
    GetWindowTextW(dis->hwndItem, text, 64);

    HFONT useFont = isSave ? st.fontTitle : st.fontBody;
    HGDIOBJ oldFont = useFont ? SelectObject(hdc, useFont) : nullptr;
    SetBkMode(hdc, TRANSPARENT);
    SetTextColor(hdc, textCol);
    DrawTextW(hdc, text, -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    if (oldFont) SelectObject(hdc, oldFont);
}

static LRESULT CALLBACK RenameDlgWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* st = reinterpret_cast<RenameDialogState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        st = static_cast<RenameDialogState*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));
        st->hwnd = hwnd;
        return TRUE;
    }
    if (!st) return DefWindowProcW(hwnd, msg, wParam, lParam);

    switch (msg) {
    case WM_ERASEBKGND: {
        HDC hdc = reinterpret_cast<HDC>(wParam);
        RECT rc = {};
        GetClientRect(hwnd, &rc);
        FillRect(hdc, &rc, st->brBg);
        return 1;
    }
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hwnd, &ps);
        FillRect(hdc, &ps.rcPaint, st->brBg);

        // Draw clean rounded input container behind the borderless EDIT control
        COLORREF borderCol = st->editFocused ? st->colAccent : st->colBorder;
        HPEN hPen = CreatePen(PS_SOLID, 1, borderCol);
        HGDIOBJ oldPen = SelectObject(hdc, hPen);
        HGDIOBJ oldBrush = SelectObject(hdc, st->brEditBg);
        int r = st->cornerRadiusPx * 2;
        RoundRect(hdc, st->editBoxRc.left, st->editBoxRc.top,
                  st->editBoxRc.right, st->editBoxRc.bottom, r, r);
        SelectObject(hdc, oldBrush);
        SelectObject(hdc, oldPen);
        DeleteObject(hPen);

        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLORDLG: {
        HDC hdc = reinterpret_cast<HDC>(wParam);
        HWND hCtrl = reinterpret_cast<HWND>(lParam);
        SetBkMode(hdc, OPAQUE);
        SetBkColor(hdc, st->colBg);
        SetTextColor(hdc, (hCtrl == st->hintHwnd) ? st->colMuted : st->colText);
        return reinterpret_cast<LRESULT>(st->brBg);
    }
    case WM_CTLCOLOREDIT: {
        HDC hdc = reinterpret_cast<HDC>(wParam);
        SetTextColor(hdc, st->colText);
        SetBkColor(hdc, st->colEditBg);
        return reinterpret_cast<LRESULT>(st->brEditBg);
    }
    case WM_DRAWITEM: {
        auto* dis = reinterpret_cast<const DRAWITEMSTRUCT*>(lParam);
        if (dis && dis->CtlType == ODT_BUTTON) {
            DrawRenameOwnerButton(*st, dis);
            return TRUE;
        }
        break;
    }
    case WM_COMMAND: {
        int id = LOWORD(wParam);
        int code = HIWORD(wParam);
        if (id == IDC_RENAME_EDIT && (code == EN_SETFOCUS || code == EN_KILLFOCUS)) {
            st->editFocused = (code == EN_SETFOCUS);
            InvalidateRect(hwnd, &st->editBoxRc, FALSE);
            return 0;
        }
        if (id == IDC_RENAME_SAVE || id == IDOK) {
            wchar_t buf[96] = {};
            GetWindowTextW(st->editHwnd, buf, 96);
            st->resultAlias = BtTrimW(buf);
            st->accepted = true;
            st->done = true;
            DestroyWindow(hwnd);
            return 0;
        }
        if (id == IDC_RENAME_RESET) {
            st->resultAlias.clear();
            st->accepted = true;
            st->done = true;
            DestroyWindow(hwnd);
            return 0;
        }
        if (id == IDC_RENAME_CANCEL || id == IDCANCEL) {
            st->accepted = false;
            st->done = true;
            DestroyWindow(hwnd);
            return 0;
        }
        break;
    }
    case WM_CLOSE:
        st->accepted = false;
        st->done = true;
        DestroyWindow(hwnd);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

static bool ShowRenameModalDialog(HINSTANCE hInst, HWND parentHwnd,
                                  const std::wstring& originalName,
                                  const std::wstring& currentDisplayName,
                                  std::wstring& outNewAlias) {
    static bool dlgClassReg = false;
    if (!dlgClassReg) {
        WNDCLASSEXW wc = {};
        wc.cbSize = sizeof(wc);
        wc.style = CS_HREDRAW | CS_VREDRAW;
        wc.lpfnWndProc = &RenameDlgWndProc;
        wc.hInstance = hInst;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = nullptr;
        wc.lpszClassName = kRenameDlgClass;
        RegisterClassExW(&wc);
        dlgClassReg = true;
    }

    RenameDialogState st;
    st.originalName = originalName;
    st.initialAlias = currentDisplayName;
    st.lightTheme = IsSystemLightTheme(false);
    if (st.lightTheme) {
        st.colBg          = RGB(243, 244, 248);
        st.colEditBg      = RGB(255, 255, 255);
        st.colText        = RGB(20, 24, 32);
        st.colMuted       = RGB(92, 98, 111);
        st.colBorder      = RGB(204, 210, 220);
        st.colAccent      = RGB(0, 112, 209);
        st.colAccentPress = RGB(0, 92, 176);
        st.colBtnBg       = RGB(255, 255, 255);
        st.colBtnPress    = RGB(234, 238, 246);
    } else {
        st.colBg          = RGB(28, 30, 36);
        st.colEditBg      = RGB(39, 42, 50);
        st.colText        = RGB(242, 245, 252);
        st.colMuted       = RGB(168, 177, 194);
        st.colBorder      = RGB(68, 74, 88);
        st.colAccent      = RGB(28, 135, 235);
        st.colAccentPress = RGB(20, 114, 206);
        st.colBtnBg       = RGB(42, 46, 56);
        st.colBtnPress    = RGB(54, 60, 74);
    }
    st.brBg     = CreateSolidBrush(st.colBg);
    st.brEditBg = CreateSolidBrush(st.colEditBg);

    UINT dpi = GetDpiForWindow(parentHwnd);
    if (dpi == 0) dpi = 96;
    float sc = dpi / 96.0f;
    auto S = [sc](int v) -> int { return (int)std::round(v * sc); };
    st.cornerRadiusPx = std::max(4, S(5));
    st.editBoxRc = { S(16), S(40), S(344), S(70) };

    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU;
    DWORD exStyle = WS_EX_DLGMODALFRAME;
    RECT rc = { 0, 0, S(360), S(156) };
    AdjustRectForDpiSafe(&rc, style, exStyle, dpi);

    int dlgW = rc.right - rc.left;
    int dlgH = rc.bottom - rc.top;
    RECT parentRc = {};
    GetWindowRect(parentHwnd, &parentRc);
    int posX = parentRc.left + ((parentRc.right - parentRc.left) - dlgW) / 2;
    int posY = parentRc.top  + ((parentRc.bottom - parentRc.top) - dlgH) / 2;

    HWND hDlg = CreateWindowExW(
        exStyle, kRenameDlgClass, i18n::Tr(i18n::StrId::RenameDlgTitle), style,
        posX, posY, dlgW, dlgH, parentHwnd, nullptr, hInst, &st);
    if (!hDlg) {
        DeleteObject(st.brBg);
        DeleteObject(st.brEditBg);
        return false;
    }

    ApplyDarkThemeToWindow(hDlg, false);
    DWORD cornerPref = 2;
    DwmSetWindowAttribute(hDlg, DWMWA_WINDOW_CORNER_PREFERENCE, &cornerPref, sizeof(cornerPref));
    COLORREF capCol = st.colBg;
    DwmSetWindowAttribute(hDlg, DWMWA_CAPTION_COLOR, &capCol, sizeof(capCol));

    st.fontTitle = CreateFontW(-S(13), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
    st.fontBody = CreateFontW(-S(13), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
    st.fontSmall = CreateFontW(-S(11), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");

    const wchar_t* ctrlTheme = st.lightTheme ? L"Explorer" : L"DarkMode_Explorer";

    wchar_t promptBuf[160] = {};
    swprintf_s(promptBuf, i18n::Tr(i18n::StrId::RenamePromptFmt), originalName.c_str());
    HWND hLbl = CreateWindowExW(0, L"STATIC", promptBuf,
        WS_CHILD | WS_VISIBLE | SS_ENDELLIPSIS,
        S(16), S(14), S(328), S(20), hDlg, nullptr, hInst, nullptr);
    SendMessageW(hLbl, WM_SETFONT, (WPARAM)st.fontTitle, TRUE);

    // Borderless EDIT nested inside our painted rounded editBoxRc (eliminates white 3D CLIENTEDGE)
    st.editHwnd = CreateWindowExW(0, L"EDIT", currentDisplayName.c_str(),
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
        S(24), S(46), S(312), S(19), hDlg, (HMENU)(INT_PTR)IDC_RENAME_EDIT, hInst, nullptr);
    SendMessageW(st.editHwnd, WM_SETFONT, (WPARAM)st.fontBody, TRUE);
    SendMessageW(st.editHwnd, EM_SETLIMITTEXT, 60, 0);
    SetWindowTheme(st.editHwnd, ctrlTheme, nullptr);

    st.hintHwnd = CreateWindowExW(0, L"STATIC", i18n::Tr(i18n::StrId::RenameHint),
        WS_CHILD | WS_VISIBLE,
        S(16), S(76), S(328), S(18), hDlg, nullptr, hInst, nullptr);
    SendMessageW(st.hintHwnd, WM_SETFONT, (WPARAM)st.fontSmall, TRUE);

    HWND hBtnReset = CreateWindowExW(0, L"BUTTON", i18n::Tr(i18n::StrId::BtnReset),
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
        S(16), S(108), S(88), S(30), hDlg, (HMENU)(INT_PTR)IDC_RENAME_RESET, hInst, nullptr);
    HWND hBtnCancel = CreateWindowExW(0, L"BUTTON", i18n::Tr(i18n::StrId::BtnCancel),
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
        S(164), S(108), S(84), S(30), hDlg, (HMENU)(INT_PTR)IDC_RENAME_CANCEL, hInst, nullptr);
    HWND hBtnSave = CreateWindowExW(0, L"BUTTON", i18n::Tr(i18n::StrId::BtnSave),
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
        S(256), S(108), S(88), S(30), hDlg, (HMENU)(INT_PTR)IDC_RENAME_SAVE, hInst, nullptr);

    SetWindowTheme(hBtnReset,  ctrlTheme, nullptr);
    SetWindowTheme(hBtnCancel, ctrlTheme, nullptr);
    SetWindowTheme(hBtnSave,   ctrlTheme, nullptr);

    SendMessageW(hBtnReset,  WM_SETFONT, (WPARAM)st.fontBody, TRUE);
    SendMessageW(hBtnCancel, WM_SETFONT, (WPARAM)st.fontBody, TRUE);
    SendMessageW(hBtnSave,   WM_SETFONT, (WPARAM)st.fontTitle, TRUE);

    EnableWindow(parentHwnd, FALSE);
    ShowWindow(hDlg, SW_SHOW);
    SetFocus(st.editHwnd);
    SendMessageW(st.editHwnd, EM_SETSEL, 0, -1);

    MSG msg;
    while (!st.done && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (msg.message == WM_KEYDOWN && msg.wParam == VK_RETURN) {
            SendMessageW(hDlg, WM_COMMAND, IDC_RENAME_SAVE, 0);
            continue;
        }
        if (msg.message == WM_KEYDOWN && msg.wParam == VK_ESCAPE) {
            SendMessageW(hDlg, WM_COMMAND, IDC_RENAME_CANCEL, 0);
            continue;
        }
        if (!IsDialogMessageW(hDlg, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }

    EnableWindow(parentHwnd, TRUE);
    SetForegroundWindow(parentHwnd);

    if (st.fontTitle) DeleteObject(st.fontTitle);
    if (st.fontBody)  DeleteObject(st.fontBody);
    if (st.fontSmall) DeleteObject(st.fontSmall);
    if (st.brBg)      DeleteObject(st.brBg);
    if (st.brEditBg)  DeleteObject(st.brEditBg);

    if (st.accepted) {
        outNewAlias = st.resultAlias;
        return true;
    }
    return false;
}

} // namespace

struct SettingsWindow::D2DResources {
    ID2D1Factory* factory = nullptr;
    IDWriteFactory* dwrite = nullptr;
    ID2D1HwndRenderTarget* rt = nullptr;
    ID2D1StrokeStyle* roundStroke = nullptr;

    IDWriteTextFormat* fmtTitle = nullptr;
    IDWriteTextFormat* fmtCaption = nullptr;
    IDWriteTextFormat* fmtMicroHelp = nullptr;
    IDWriteTextFormat* fmtSection = nullptr;
    IDWriteTextFormat* fmtCardTitle = nullptr;
    IDWriteTextFormat* fmtCardSub = nullptr;
    IDWriteTextFormat* fmtBodySemi = nullptr;
    IDWriteTextFormat* fmtBodyMed = nullptr;
    IDWriteTextFormat* fmtRightStatus = nullptr;
    IDWriteTextFormat* fmtValueAccent = nullptr;
    IDWriteTextFormat* fmtMiniNum = nullptr;
    IDWriteTextFormat* fmtScaleMicro = nullptr;
};

SettingsWindow::SettingsWindow() {
    d2d_ = new D2DResources();
}

SettingsWindow::~SettingsWindow() {
    Close();
    delete d2d_;
    d2d_ = nullptr;
}

bool SettingsWindow::IsOpen() const {
    return hwnd_ && IsWindow(hwnd_);
}

SettingsWindow::LayoutMetrics SettingsWindow::ComputeLayout() const {
    LayoutMetrics lm;
    int devCount = static_cast<int>(snap_.devices.size());
    lm.visibleRows = std::max(1, std::min(kMaxVisibleDevRows, devCount));
    lm.maxScroll = std::max(0, devCount - lm.visibleRows);
    lm.devCardTop = 278.0f;
    lm.devCardBottom = lm.devCardTop + lm.visibleRows * kDevRowHeightDip;
    lm.twsCardTop = lm.devCardBottom + 12.0f;
    lm.twsCardBottom = lm.twsCardTop + 56.0f;
    lm.langCardTop = lm.twsCardBottom + 10.0f;
    lm.langCardBottom = lm.langCardTop + 48.0f;
    lm.startCardTop = lm.langCardBottom + 10.0f;
    lm.startCardBottom = lm.startCardTop + 48.0f;
    lm.totalHeight = lm.startCardBottom + 16.0f;
    return lm;
}

void SettingsWindow::ResizeWindowToFitLayout(bool recenter) {
    if (!hwnd_) return;
    LayoutMetrics lm = ComputeLayout();
    if (device_scroll_ > lm.maxScroll) device_scroll_ = lm.maxScroll;
    if (device_scroll_ < 0) device_scroll_ = 0;

    if (!recenter && std::fabs(lm.totalHeight - last_layout_height_dip_) < 0.5f) {
        return;
    }
    last_layout_height_dip_ = lm.totalHeight;

    UINT dpi = GetDpiForWindow(hwnd_);
    if (dpi == 0) dpi = 96;
    float scale = dpi / 96.0f;

    DWORD style = static_cast<DWORD>(GetWindowLongPtrW(hwnd_, GWL_STYLE));
    DWORD exStyle = static_cast<DWORD>(GetWindowLongPtrW(hwnd_, GWL_EXSTYLE));

    RECT winRc = {
        0, 0,
        (LONG)std::round(kSettingsWidthDip * scale),
        (LONG)std::round(lm.totalHeight * scale)
    };
    AdjustRectForDpiSafe(&winRc, style, exStyle, dpi);

    int outerW = winRc.right - winRc.left;
    int outerH = winRc.bottom - winRc.top;

    HMONITOR hMon = MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi = {};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(hMon, &mi);

    int maxH = (mi.rcWork.bottom - mi.rcWork.top) - 24;
    if (outerH > maxH && maxH > 320) outerH = maxH;

    if (recenter) {
        int posX = mi.rcWork.left + ((mi.rcWork.right - mi.rcWork.left) - outerW) / 2;
        int posY = mi.rcWork.top  + ((mi.rcWork.bottom - mi.rcWork.top) - outerH) / 2;
        SetWindowPos(hwnd_, nullptr, posX, posY, outerW, outerH, SWP_NOZORDER | SWP_NOACTIVATE);
    } else {
        RECT cur = {};
        GetWindowRect(hwnd_, &cur);
        int posX = cur.left;
        int posY = cur.top;
        if (posY + outerH > mi.rcWork.bottom) {
            posY = std::max((int)mi.rcWork.top, (int)mi.rcWork.bottom - outerH);
        }
        SetWindowPos(hwnd_, nullptr, posX, posY, outerW, outerH, SWP_NOZORDER | SWP_NOACTIVATE);
    }
}

void SettingsWindow::Open(HINSTANCE hInst, HWND ownerHwnd, const PersistedConfig& cfg,
                          const BatterySnapshot& snap, bool startupEnabled, const SettingsCallbacks& cb,
                          bool activate, int initialX, int initialY) {
    hinst_ = hInst;
    owner_hwnd_ = ownerHwnd;
    cfg_ = cfg;
    snap_ = snap;
    startup_enabled_ = startupEnabled;
    cb_ = cb;

    bool hasCustomPos = (initialX != kWidgetPosUnset && initialY != kWidgetPosUnset);

    if (IsOpen()) {
        if (activate && IsIconic(hwnd_)) ShowWindow(hwnd_, SW_RESTORE);
        ResizeWindowToFitLayout(false);
        if (hasCustomPos) {
            SetWindowPos(hwnd_, nullptr, initialX, initialY, 0, 0, SWP_NOZORDER | SWP_NOSIZE | SWP_NOACTIVATE);
        }
        if (activate) SetForegroundWindow(hwnd_);
        InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }

    static bool classRegistered = false;
    if (!classRegistered) {
        WNDCLASSEXW wc = {};
        wc.cbSize = sizeof(wc);
        wc.style = CS_HREDRAW | CS_VREDRAW;
        wc.lpfnWndProc = &SettingsWindow::WndProc;
        wc.hInstance = hInst;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = kSettingsWndClass;
        RegisterClassExW(&wc);
        classRegistered = true;
    }

    POINT cursorPt = {};
    if (hasCustomPos) {
        cursorPt = { initialX, initialY };
    } else {
        GetCursorPos(&cursorPt);
    }
    HMONITOR hMon = MonitorFromPoint(cursorPt, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi = {};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(hMon, &mi);

    UINT dpi = GetDpiForSystem();
    using GetDpiForMonitorFn = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
    HMODULE hShcore = GetModuleHandleW(L"shcore.dll");
    if (!hShcore) hShcore = LoadLibraryExW(L"shcore.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (hShcore) {
        auto fnDpi = reinterpret_cast<GetDpiForMonitorFn>(GetProcAddress(hShcore, "GetDpiForMonitor"));
        UINT dx = 0, dy = 0;
        if (fnDpi && SUCCEEDED(fnDpi(hMon, 0, &dx, &dy)) && dx > 0) {
            dpi = dx;
        }
    }
    if (dpi == 0) dpi = 96;
    float scale = dpi / 96.0f;

    LayoutMetrics lm = ComputeLayout();
    last_layout_height_dip_ = lm.totalHeight;
    device_scroll_ = 0;

    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    DWORD exStyle = activate ? WS_EX_APPWINDOW : WS_EX_NOACTIVATE;

    RECT winRc = {
        0, 0,
        (LONG)std::round(kSettingsWidthDip * scale),
        (LONG)std::round(lm.totalHeight * scale)
    };
    AdjustRectForDpiSafe(&winRc, style, exStyle, dpi);

    int outerW = winRc.right - winRc.left;
    int outerH = winRc.bottom - winRc.top;
    int posX = hasCustomPos ? initialX : (mi.rcWork.left + ((mi.rcWork.right - mi.rcWork.left) - outerW) / 2);
    int posY = hasCustomPos ? initialY : (mi.rcWork.top  + ((mi.rcWork.bottom - mi.rcWork.top) - outerH) / 2);
    if (hasCustomPos) {
        if (posX + outerW > mi.rcWork.right)  posX = std::max((int)mi.rcWork.left, (int)mi.rcWork.right - outerW);
        if (posY + outerH > mi.rcWork.bottom) posY = std::max((int)mi.rcWork.top,  (int)mi.rcWork.bottom - outerH);
        if (posX < mi.rcWork.left) posX = mi.rcWork.left;
        if (posY < mi.rcWork.top)  posY = mi.rcWork.top;
    }

    hover_zone_ = ZONE_NONE;
    hover_dev_idx_ = -1;
    hover_rename_btn_ = false;
    dragging_slider_ = false;

    hwnd_ = CreateWindowExW(
        exStyle,
        kSettingsWndClass,
        i18n::Tr(i18n::StrId::SettingsWndTitle),
        style,
        posX, posY, outerW, outerH,
        nullptr,
        nullptr,
        hInst,
        this
    );
    if (!hwnd_) return;

    ApplyWindowChrome();
    UpdateWindowIcons();
    ShowWindow(hwnd_, activate ? SW_SHOW : SW_SHOWNOACTIVATE);
    UpdateWindow(hwnd_);
    if (activate) {
        SetForegroundWindow(hwnd_);
    }
}

void SettingsWindow::Close() {
    if (dragging_slider_) {
        ReleaseCapture();
        dragging_slider_ = false;
    }
    if (hwnd_) {
        HWND toDestroy = hwnd_;
        hwnd_ = nullptr;
        DestroyWindow(toDestroy);
    }
    ReleaseAllD2DResources();
    DestroyWindowIcons();
    SetProcessWorkingSetSize(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1);
}

void SettingsWindow::UpdateState(const PersistedConfig& cfg, const BatterySnapshot& snap, bool startupEnabled) {
    if (!dragging_slider_) {
        cfg_ = cfg;
    } else {
        int liveOpacity = cfg_.flyout_opacity_pct;
        cfg_ = cfg;
        cfg_.flyout_opacity_pct = liveOpacity;
    }
    snap_ = snap;
    startup_enabled_ = startupEnabled;
    if (IsOpen()) {
        SetWindowTextW(hwnd_, i18n::Tr(i18n::StrId::SettingsWndTitle));
        ResizeWindowToFitLayout(false);
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void SettingsWindow::RefreshTheme() {
    if (!IsOpen()) return;
    ApplyWindowChrome();
    UpdateWindowIcons();
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void SettingsWindow::ApplyWindowChrome() {
    if (!hwnd_) return;
    ApplyDarkThemeToWindow(hwnd_, false);

    DWORD cornerPref = 2; // DWMWCP_ROUND
    DwmSetWindowAttribute(hwnd_, DWMWA_WINDOW_CORNER_PREFERENCE, &cornerPref, sizeof(cornerPref));

    bool light = IsSystemLightTheme(false);
    COLORREF captionCol = light ? RGB(243, 244, 248) : RGB(28, 30, 36);
    DwmSetWindowAttribute(hwnd_, DWMWA_CAPTION_COLOR, &captionCol, sizeof(captionCol));
}

void SettingsWindow::UpdateWindowIcons() {
    if (!hwnd_ || !hinst_) return;
    DestroyWindowIcons();

    UINT dpi = GetDpiForWindow(hwnd_);
    if (dpi == 0) dpi = 96;

    using GetSystemMetricsForDpiFn = int(WINAPI*)(int, UINT);
    static auto fnMetrics = reinterpret_cast<GetSystemMetricsForDpiFn>(
        GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetSystemMetricsForDpi"));

    int cxSmall = fnMetrics ? fnMetrics(SM_CXSMICON, dpi) : GetSystemMetrics(SM_CXSMICON);
    int cySmall = fnMetrics ? fnMetrics(SM_CYSMICON, dpi) : GetSystemMetrics(SM_CYSMICON);
    int cxBig   = fnMetrics ? fnMetrics(SM_CXICON, dpi)   : GetSystemMetrics(SM_CXICON);
    int cyBig   = fnMetrics ? fnMetrics(SM_CYICON, dpi)   : GetSystemMetrics(SM_CYICON);

    icon_small_ = static_cast<HICON>(LoadImageW(
        hinst_, MAKEINTRESOURCEW(101), IMAGE_ICON, cxSmall, cySmall, LR_DEFAULTCOLOR));
    icon_big_ = static_cast<HICON>(LoadImageW(
        hinst_, MAKEINTRESOURCEW(101), IMAGE_ICON, cxBig, cyBig, LR_DEFAULTCOLOR));

    if (icon_small_) SendMessageW(hwnd_, WM_SETICON, ICON_SMALL, (LPARAM)icon_small_);
    if (icon_big_)   SendMessageW(hwnd_, WM_SETICON, ICON_BIG, (LPARAM)icon_big_);
}

void SettingsWindow::DestroyWindowIcons() {
    if (icon_small_) { DestroyIcon(icon_small_); icon_small_ = nullptr; }
    if (icon_big_)   { DestroyIcon(icon_big_);   icon_big_ = nullptr; }
}

void SettingsWindow::ReleaseAllD2DResources() {
    if (!d2d_) return;
    SafeRelease(d2d_->rt);
    SafeRelease(d2d_->fmtTitle);
    SafeRelease(d2d_->fmtCaption);
    SafeRelease(d2d_->fmtMicroHelp);
    SafeRelease(d2d_->fmtSection);
    SafeRelease(d2d_->fmtCardTitle);
    SafeRelease(d2d_->fmtCardSub);
    SafeRelease(d2d_->fmtBodySemi);
    SafeRelease(d2d_->fmtBodyMed);
    SafeRelease(d2d_->fmtRightStatus);
    SafeRelease(d2d_->fmtValueAccent);
    SafeRelease(d2d_->fmtMiniNum);
    SafeRelease(d2d_->fmtScaleMicro);
    SafeRelease(d2d_->roundStroke);
    SafeRelease(d2d_->dwrite);
    SafeRelease(d2d_->factory);
}

bool SettingsWindow::EnsureD2DResources() {
    if (!d2d_ || !hwnd_) return false;

    if (!d2d_->factory) {
        D2D1_FACTORY_OPTIONS opts = {};
        if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory), &opts, (void**)&d2d_->factory)))
            return false;
    }
    if (!d2d_->roundStroke) {
        D2D1_STROKE_STYLE_PROPERTIES ssp = D2D1::StrokeStyleProperties(
            D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND);
        d2d_->factory->CreateStrokeStyle(ssp, nullptr, 0, &d2d_->roundStroke);
    }
    if (!d2d_->dwrite) {
        if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), (IUnknown**)&d2d_->dwrite)))
            return false;
    }

    const wchar_t* fam = L"Segoe UI Variable Text";
    auto makeFmt = [&](IDWriteTextFormat*& out, float size, DWRITE_FONT_WEIGHT weight,
                       DWRITE_TEXT_ALIGNMENT align = DWRITE_TEXT_ALIGNMENT_LEADING,
                       bool ellipsisTrim = false) {
        if (out) return;
        if (FAILED(d2d_->dwrite->CreateTextFormat(fam, nullptr, weight, DWRITE_FONT_STYLE_NORMAL,
                DWRITE_FONT_STRETCH_NORMAL, size, L"", &out))) {
            fam = L"Segoe UI";
            d2d_->dwrite->CreateTextFormat(fam, nullptr, weight, DWRITE_FONT_STYLE_NORMAL,
                DWRITE_FONT_STRETCH_NORMAL, size, L"", &out);
        }
        if (out) {
            out->SetTextAlignment(align);
            out->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            out->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            if (ellipsisTrim) {
                DWRITE_TRIMMING trim = { DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0 };
                IDWriteInlineObject* sign = nullptr;
                if (SUCCEEDED(d2d_->dwrite->CreateEllipsisTrimmingSign(out, &sign))) {
                    out->SetTrimming(&trim, sign);
                    SafeRelease(sign);
                }
            }
        }
    };

    makeFmt(d2d_->fmtTitle,       16.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    makeFmt(d2d_->fmtCaption,     10.6f, DWRITE_FONT_WEIGHT_NORMAL,    DWRITE_TEXT_ALIGNMENT_LEADING, true);
    makeFmt(d2d_->fmtMicroHelp,    9.8f, DWRITE_FONT_WEIGHT_NORMAL,    DWRITE_TEXT_ALIGNMENT_LEADING, true);
    makeFmt(d2d_->fmtSection,     12.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    makeFmt(d2d_->fmtCardTitle,   11.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER);
    makeFmt(d2d_->fmtCardSub,      9.6f, DWRITE_FONT_WEIGHT_NORMAL,    DWRITE_TEXT_ALIGNMENT_CENTER);
    makeFmt(d2d_->fmtBodySemi,    11.8f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, true);
    makeFmt(d2d_->fmtBodyMed,     11.4f, DWRITE_FONT_WEIGHT_MEDIUM,    DWRITE_TEXT_ALIGNMENT_LEADING, true);
    makeFmt(d2d_->fmtRightStatus, 10.0f, DWRITE_FONT_WEIGHT_NORMAL,    DWRITE_TEXT_ALIGNMENT_TRAILING, true);
    makeFmt(d2d_->fmtValueAccent, 12.5f, DWRITE_FONT_WEIGHT_BOLD,      DWRITE_TEXT_ALIGNMENT_TRAILING);
    makeFmt(d2d_->fmtMiniNum,     11.0f, DWRITE_FONT_WEIGHT_BOLD,      DWRITE_TEXT_ALIGNMENT_CENTER);
    makeFmt(d2d_->fmtScaleMicro,   9.5f, DWRITE_FONT_WEIGHT_NORMAL,    DWRITE_TEXT_ALIGNMENT_CENTER);

    if (!d2d_->rt) {
        RECT rc = {};
        GetClientRect(hwnd_, &rc);
        D2D1_SIZE_U sz = D2D1::SizeU(
            std::max<UINT32>(1, (UINT32)(rc.right - rc.left)),
            std::max<UINT32>(1, (UINT32)(rc.bottom - rc.top)));
        D2D1_RENDER_TARGET_PROPERTIES rtProps = D2D1::RenderTargetProperties();
        D2D1_HWND_RENDER_TARGET_PROPERTIES hwndProps = D2D1::HwndRenderTargetProperties(hwnd_, sz);
        if (FAILED(d2d_->factory->CreateHwndRenderTarget(rtProps, hwndProps, &d2d_->rt)))
            return false;

        UINT dpi = GetDpiForWindow(hwnd_);
        if (dpi == 0) dpi = 96;
        d2d_->rt->SetDpi((float)dpi, (float)dpi);
        d2d_->rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        d2d_->rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE);
    }
    return true;
}

int SettingsWindow::HitTestZone(float dipX, float dipY, int& outDeviceIdx, bool& outIsRenameBtn) const {
    outDeviceIdx = -1;
    outIsRenameBtn = false;

    for (int i = 0; i < 3; ++i) {
        D2D1_RECT_F r = GetModeCardRect(i);
        if (dipX >= r.left && dipX <= r.right && dipY >= r.top && dipY <= r.bottom) {
            return ZONE_MODE_SINGLE + i;
        }
    }
    if (dipX >= (kSliderTrackLeft - 12.0f) && dipX <= (kSliderTrackRight + 12.0f) &&
        dipY >= 205.0f && dipY <= 238.0f) {
        return ZONE_SLIDER;
    }

    LayoutMetrics lm = ComputeLayout();

    if (dipX >= kCardLeftDip && dipX <= kCardRightDip) {
        if (!snap_.devices.empty() && dipY >= lm.devCardTop && dipY < lm.devCardBottom) {
            int row = static_cast<int>((dipY - lm.devCardTop) / kDevRowHeightDip);
            int idx = device_scroll_ + row;
            if (idx >= 0 && idx < static_cast<int>(snap_.devices.size())) {
                outDeviceIdx = idx;
                if (dipX >= kRenameBtnLeftDip && dipX <= kRenameBtnRightDip) {
                    outIsRenameBtn = true;
                    return ZONE_DEVICE_RENAME;
                }
                return ZONE_DEVICE_ROW;
            }
        }
        if (dipY >= lm.twsCardTop && dipY <= lm.twsCardBottom) {
            return ZONE_ADV_TWS;
        }
        if (dipY >= lm.langCardTop && dipY <= lm.langCardBottom) {
            return ZONE_LANGUAGE;
        }
        if (dipY >= lm.startCardTop && dipY <= lm.startCardBottom) {
            return ZONE_STARTUP;
        }
    }
    return ZONE_NONE;
}

int SettingsWindow::OpacityFromDipX(float dipX) const {
    float frac = (dipX - kSliderTrackLeft) / (kSliderTrackRight - kSliderTrackLeft);
    frac = std::max(0.0f, std::min(1.0f, frac));
    int val = (int)std::round(kMinFlyoutOpacityPct + frac * (kMaxFlyoutOpacityPct - kMinFlyoutOpacityPct));
    return std::max(kMinFlyoutOpacityPct, std::min(kMaxFlyoutOpacityPct, val));
}

void SettingsWindow::OpenRenameDialogForDevice(int deviceIdx) {
    if (deviceIdx < 0 || deviceIdx >= static_cast<int>(snap_.devices.size())) return;
    const BatteryDevice dev = snap_.devices[static_cast<size_t>(deviceIdx)];

    std::wstring newAlias;
    if (ShowRenameModalDialog(hinst_, hwnd_, dev.name, dev.EffectiveName(), newAlias)) {
        if (cb_.onDeviceAliasChanged) {
            cb_.onDeviceAliasChanged(cb_.ctx, dev.id, newAlias);
        }
    }
}

void SettingsWindow::OpenLanguageDropdownMenu() {
    if (!hwnd_) return;
    SyncNativeMenuTheme(false);

    HMENU hMenu = CreatePopupMenu();
    if (!hMenu) return;

    constexpr UINT kIdLangAuto = 300;
    constexpr UINT kIdLangBase = 301;

    bool isAuto = (cfg_.language[0] == L'\0' || _wcsicmp(cfg_.language, L"auto") == 0);
    AppendMenuW(hMenu, MF_STRING | (isAuto ? MF_CHECKED : MF_UNCHECKED),
        kIdLangAuto, i18n::Tr(i18n::StrId::LangAuto));
    AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);

    constexpr size_t langCount = static_cast<size_t>(i18n::LangId::Count);
    for (size_t i = 0; i < langCount; ++i) {
        const auto& m = i18n::kLanguages[i];
        bool checked = (!isAuto && _wcsicmp(cfg_.language, m.code) == 0);
        AppendMenuW(hMenu, MF_STRING | (checked ? MF_CHECKED : MF_UNCHECKED),
            kIdLangBase + static_cast<UINT>(i), m.nativeName);
    }

    LayoutMetrics lm = ComputeLayout();
    UINT dpi = GetDpiForWindow(hwnd_);
    if (dpi == 0) dpi = 96;
    float scale = dpi / 96.0f;

    POINT anchor = {
        static_cast<LONG>(std::round(kLangComboLeftDip * scale)),
        static_cast<LONG>(std::round((lm.langCardBottom - 6.0f) * scale))
    };
    ClientToScreen(hwnd_, &anchor);

    UINT cmd = TrackPopupMenuEx(hMenu, TPM_LEFTALIGN | TPM_TOPALIGN | TPM_RETURNCMD | TPM_NONOTIFY,
        anchor.x, anchor.y, hwnd_, nullptr);
    DestroyMenu(hMenu);

    const wchar_t* chosenCode = nullptr;
    if (cmd == kIdLangAuto) {
        chosenCode = L"auto";
    } else if (cmd >= kIdLangBase && cmd < kIdLangBase + static_cast<UINT>(langCount)) {
        chosenCode = i18n::kLanguages[cmd - kIdLangBase].code;
    }

    if (chosenCode && _wcsicmp(cfg_.language, chosenCode) != 0) {
        wcsncpy_s(cfg_.language, chosenCode, _TRUNCATE);
        i18n::SetLanguageCode(cfg_.language);
        SetWindowTextW(hwnd_, i18n::Tr(i18n::StrId::SettingsWndTitle));
        if (cb_.onConfigChanged) {
            cb_.onConfigChanged(cb_.ctx, cfg_, true, false);
        }
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

static void DrawFluentCheckbox(ID2D1RenderTarget* rt, ID2D1StrokeStyle* roundStroke,
                               float cx, float cy, bool checked, bool hovered,
                               ID2D1Brush* brAccentFill, ID2D1Brush* brCheckMark,
                               ID2D1Brush* brBorder, ID2D1Brush* brHoverBg) {
    D2D1_ROUNDED_RECT box = D2D1::RoundedRect(
        D2D1::RectF(cx - 9.0f, cy - 9.0f, cx + 9.0f, cy + 9.0f), 4.5f, 4.5f);
    if (checked) {
        rt->FillRoundedRectangle(box, brAccentFill);
        rt->DrawLine(D2D1::Point2F(cx - 4.2f, cy + 0.3f), D2D1::Point2F(cx - 1.2f, cy + 3.4f), brCheckMark, 1.9f, roundStroke);
        rt->DrawLine(D2D1::Point2F(cx - 1.2f, cy + 3.4f), D2D1::Point2F(cx + 4.5f, cy - 3.2f), brCheckMark, 1.9f, roundStroke);
    } else {
        if (hovered) rt->FillRoundedRectangle(box, brHoverBg);
        rt->DrawRoundedRectangle(box, brBorder, 1.35f);
    }
}

static void DrawPencilIcon(ID2D1Factory* factory, ID2D1RenderTarget* rt, ID2D1StrokeStyle* roundStroke,
                           float cx, float cy, ID2D1Brush* brush) {
    if (!factory || !rt || !brush) return;

    D2D1_MATRIX_3X2_F oldTf;
    rt->GetTransform(&oldTf);
    // Tilt upright pencil +45 deg clockwise: eraser top-right, triangular tip bottom-left
    rt->SetTransform(D2D1::Matrix3x2F::Rotation(45.0f, D2D1::Point2F(cx, cy)) * oldTf);

    ID2D1PathGeometry* bodyPath = nullptr;
    if (SUCCEEDED(factory->CreatePathGeometry(&bodyPath))) {
        ID2D1GeometrySink* sink = nullptr;
        if (SUCCEEDED(bodyPath->Open(&sink))) {
            sink->BeginFigure(D2D1::Point2F(cx - 2.0f, cy - 5.6f), D2D1_FIGURE_BEGIN_HOLLOW);
            sink->AddLine(D2D1::Point2F(cx + 2.0f, cy - 5.6f));
            sink->AddLine(D2D1::Point2F(cx + 2.0f, cy + 2.6f));
            sink->AddLine(D2D1::Point2F(cx,        cy + 6.2f));
            sink->AddLine(D2D1::Point2F(cx - 2.0f, cy + 2.6f));
            sink->EndFigure(D2D1_FIGURE_END_CLOSED);
            sink->Close();
            SafeRelease(sink);
            rt->DrawGeometry(bodyPath, brush, 1.3f, roundStroke);
        }
        SafeRelease(bodyPath);
    }

    // Eraser divider line near the top + collar line above the triangular tip
    rt->DrawLine(D2D1::Point2F(cx - 1.9f, cy - 3.3f), D2D1::Point2F(cx + 1.9f, cy - 3.3f), brush, 1.15f, roundStroke);
    rt->DrawLine(D2D1::Point2F(cx - 1.8f, cy + 2.6f), D2D1::Point2F(cx + 1.8f, cy + 2.6f), brush, 1.0f, roundStroke);

    rt->SetTransform(oldTf);
}

void SettingsWindow::Render() {
    if (!EnsureD2DResources() || !d2d_->rt) return;
    ID2D1HwndRenderTarget* rt = d2d_->rt;
    bool light = IsSystemLightTheme(false);
    LayoutMetrics lm = ComputeLayout();

    D2D1_COLOR_F colBg         = light ? D2D1::ColorF(0.953f, 0.957f, 0.973f, 1.0f) : D2D1::ColorF(0.110f, 0.118f, 0.141f, 1.0f);
    D2D1_COLOR_F colCard       = light ? D2D1::ColorF(1.000f, 1.000f, 1.000f, 1.0f) : D2D1::ColorF(0.153f, 0.165f, 0.198f, 1.0f);
    D2D1_COLOR_F colCardHover  = light ? D2D1::ColorF(0.968f, 0.974f, 0.990f, 1.0f) : D2D1::ColorF(0.184f, 0.198f, 0.238f, 1.0f);
    D2D1_COLOR_F colBtnHover   = light ? D2D1::ColorF(0.900f, 0.922f, 0.965f, 1.0f) : D2D1::ColorF(0.245f, 0.265f, 0.320f, 1.0f);
    D2D1_COLOR_F colCardSel    = light ? D2D1::ColorF(0.918f, 0.957f, 1.000f, 1.0f) : D2D1::ColorF(0.145f, 0.212f, 0.294f, 1.0f);
    D2D1_COLOR_F colBorder     = light ? D2D1::ColorF(0.000f, 0.000f, 0.000f, 0.08f) : D2D1::ColorF(1.000f, 1.000f, 1.000f, 0.08f);
    D2D1_COLOR_F colCtrlBorder = light ? D2D1::ColorF(0.320f, 0.350f, 0.400f, 0.62f) : D2D1::ColorF(0.720f, 0.750f, 0.820f, 0.55f);
    D2D1_COLOR_F colText       = light ? D2D1::ColorF(0.070f, 0.080f, 0.110f, 0.96f) : D2D1::ColorF(0.970f, 0.980f, 1.000f, 0.96f);
    D2D1_COLOR_F colMuted      = light ? D2D1::ColorF(0.360f, 0.385f, 0.435f, 0.90f) : D2D1::ColorF(0.660f, 0.695f, 0.760f, 0.88f);
    D2D1_COLOR_F colAccentText = light ? D2D1::ColorF(0.000f, 0.404f, 0.753f, 1.0f) : D2D1::ColorF(0.350f, 0.770f, 1.000f, 1.0f);
    D2D1_COLOR_F colAccentFill = light ? D2D1::ColorF(0.000f, 0.440f, 0.820f, 1.0f) : D2D1::ColorF(0.110f, 0.530f, 0.920f, 1.0f);
    D2D1_COLOR_F colGreen      = light ? D2D1::ColorF(0.090f, 0.680f, 0.280f, 1.0f) : D2D1::ColorF(0.200f, 0.870f, 0.400f, 1.0f);
    D2D1_COLOR_F colTrack      = light ? D2D1::ColorF(0.000f, 0.000f, 0.000f, 0.14f) : D2D1::ColorF(1.000f, 1.000f, 1.000f, 0.18f);

    rt->BeginDraw();
    rt->Clear(colBg);

    ID2D1SolidColorBrush* brCard = nullptr;
    ID2D1SolidColorBrush* brCardHover = nullptr;
    ID2D1SolidColorBrush* brBtnHover = nullptr;
    ID2D1SolidColorBrush* brCardSel = nullptr;
    ID2D1SolidColorBrush* brBorder = nullptr;
    ID2D1SolidColorBrush* brCtrlBorder = nullptr;
    ID2D1SolidColorBrush* brText = nullptr;
    ID2D1SolidColorBrush* brMuted = nullptr;
    ID2D1SolidColorBrush* brAccentText = nullptr;
    ID2D1SolidColorBrush* brAccentFill = nullptr;
    ID2D1SolidColorBrush* brWhite = nullptr;
    ID2D1SolidColorBrush* brGreen = nullptr;
    ID2D1SolidColorBrush* brTrack = nullptr;

    rt->CreateSolidColorBrush(colCard, &brCard);
    rt->CreateSolidColorBrush(colCardHover, &brCardHover);
    rt->CreateSolidColorBrush(colBtnHover, &brBtnHover);
    rt->CreateSolidColorBrush(colCardSel, &brCardSel);
    rt->CreateSolidColorBrush(colBorder, &brBorder);
    rt->CreateSolidColorBrush(colCtrlBorder, &brCtrlBorder);
    rt->CreateSolidColorBrush(colText, &brText);
    rt->CreateSolidColorBrush(colMuted, &brMuted);
    rt->CreateSolidColorBrush(colAccentText, &brAccentText);
    rt->CreateSolidColorBrush(colAccentFill, &brAccentFill);
    rt->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f), &brWhite);
    rt->CreateSolidColorBrush(colGreen, &brGreen);
    rt->CreateSolidColorBrush(colTrack, &brTrack);

    if (brCard && brCardHover && brBtnHover && brCardSel && brBorder && brCtrlBorder && brText &&
        brMuted && brAccentText && brAccentFill && brWhite && brGreen && brTrack) {

        // 1. Header
        const wchar_t* hdrTitle = i18n::Tr(i18n::StrId::SettingsHeaderTitle);
        const wchar_t* hdrSub   = i18n::Tr(i18n::StrId::SettingsHeaderSub);
        rt->DrawText(hdrTitle, (UINT32)wcslen(hdrTitle), d2d_->fmtTitle,
            D2D1::RectF(kCardLeftDip, 13.0f, kCardRightDip, 37.0f), brText);
        rt->DrawText(hdrSub, (UINT32)wcslen(hdrSub), d2d_->fmtCaption,
            D2D1::RectF(kCardLeftDip, 36.0f, kCardRightDip, 52.0f), brMuted);

        // 2. Section 1: Tray Icon Style (3 Visual Cards)
        const wchar_t* secTray = i18n::Tr(i18n::StrId::SecTrayIconStyle);
        rt->DrawText(secTray, (UINT32)wcslen(secTray), d2d_->fmtSection,
            D2D1::RectF(kCardLeftDip, 61.0f, kCardRightDip, 80.0f), brText);

        const IconMode cardModes[3] = { IconMode::SingleMinimal, IconMode::DualNumeric, IconMode::SingleNumeric };
        const wchar_t* cardTitles[3] = {
            i18n::Tr(i18n::StrId::ModeSingleTitle),
            i18n::Tr(i18n::StrId::ModeDualTitle),
            i18n::Tr(i18n::StrId::ModeSNumTitle)
        };
        const wchar_t* cardSubs[3] = {
            i18n::Tr(i18n::StrId::ModeSingleSub),
            i18n::Tr(i18n::StrId::ModeDualSub),
            i18n::Tr(i18n::StrId::ModeSNumSub)
        };

        for (int i = 0; i < 3; ++i) {
            D2D1_RECT_F rc = GetModeCardRect(i);
            bool selected = (cfg_.icon_mode == cardModes[i]);
            bool hovered  = (hover_zone_ == (ZONE_MODE_SINGLE + i));

            D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(rc, 8.0f, 8.0f);
            rt->FillRoundedRectangle(rr, selected ? brCardSel : (hovered ? brCardHover : brCard));
            rt->DrawRoundedRectangle(rr, selected ? brAccentText : brBorder, selected ? 1.75f : 1.0f);

            float cx = (rc.left + rc.right) * 0.5f;
            float previewCy = 109.0f;

            if (i == 0) {
                D2D1_ROUNDED_RECT batBody = D2D1::RoundedRect(
                    D2D1::RectF(cx - 13.0f, previewCy - 7.5f, cx + 10.0f, previewCy + 7.5f), 3.2f, 3.2f);
                rt->DrawRoundedRectangle(batBody, brText, 1.6f);
                D2D1_ROUNDED_RECT batNub = D2D1::RoundedRect(
                    D2D1::RectF(cx + 10.0f, previewCy - 3.2f, cx + 13.0f, previewCy + 3.2f), 1.2f, 1.2f);
                rt->FillRoundedRectangle(batNub, brText);
                D2D1_ROUNDED_RECT batFill = D2D1::RoundedRect(
                    D2D1::RectF(cx - 10.2f, previewCy - 4.7f, cx + 5.0f, previewCy + 4.7f), 1.2f, 1.2f);
                rt->FillRoundedRectangle(batFill, brGreen);
            } else if (i == 1) {
                float c1 = cx - 14.5f;
                float c2 = cx + 14.5f;
                rt->DrawText(L"86", 2, d2d_->fmtMiniNum, D2D1::RectF(c1 - 12.0f, previewCy - 10.0f, c1 + 12.0f, previewCy + 4.0f), brText);
                rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(c1 - 9.0f, previewCy + 5.5f, c1 + 9.0f, previewCy + 8.0f), 1.2f, 1.2f), brGreen);

                rt->DrawText(L"92", 2, d2d_->fmtMiniNum, D2D1::RectF(c2 - 12.0f, previewCy - 10.0f, c2 + 12.0f, previewCy + 4.0f), brText);
                rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(c2 - 9.0f, previewCy + 5.5f, c2 + 9.0f, previewCy + 8.0f), 1.2f, 1.2f), brGreen);
            } else {
                rt->DrawText(L"86", 2, d2d_->fmtMiniNum, D2D1::RectF(cx - 14.0f, previewCy - 10.0f, cx + 14.0f, previewCy + 4.0f), brText);
                rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - 10.0f, previewCy + 5.5f, cx + 10.0f, previewCy + 8.0f), 1.2f, 1.2f), brGreen);
            }

            rt->DrawText(cardTitles[i], (UINT32)wcslen(cardTitles[i]), d2d_->fmtCardTitle,
                D2D1::RectF(rc.left + 4.0f, 129.0f, rc.right - 4.0f, 146.0f), brText);
            rt->DrawText(cardSubs[i], (UINT32)wcslen(cardSubs[i]), d2d_->fmtCardSub,
                D2D1::RectF(rc.left + 4.0f, 145.0f, rc.right - 4.0f, 159.0f), selected ? brAccentText : brMuted);
        }

        // 3. Section 2: Continuous Flyout Opacity Slider (0% .. 100%)
        D2D1_ROUNDED_RECT opCard = D2D1::RoundedRect(D2D1::RectF(kCardLeftDip, 174.0f, kCardRightDip, 242.0f), 8.0f, 8.0f);
        rt->FillRoundedRectangle(opCard, brCard);
        rt->DrawRoundedRectangle(opCard, brBorder, 1.0f);

        const wchar_t* secOp = i18n::Tr(i18n::StrId::SecFlyoutOpacity);
        rt->DrawText(secOp, (UINT32)wcslen(secOp), d2d_->fmtBodySemi,
            D2D1::RectF(36.0f, 182.0f, 335.0f, 204.0f), brText);

        wchar_t opValBuf[16];
        swprintf_s(opValBuf, L"%d%%", cfg_.flyout_opacity_pct);
        rt->DrawText(opValBuf, (UINT32)wcslen(opValBuf), d2d_->fmtValueAccent,
            D2D1::RectF(340.0f, 182.0f, 428.0f, 204.0f), brAccentText);

        rt->DrawText(L"0%", 2, d2d_->fmtScaleMicro, D2D1::RectF(32.0f, 213.0f, 62.0f, 231.0f), brMuted);
        rt->DrawText(L"100%", 4, d2d_->fmtScaleMicro, D2D1::RectF(394.0f, 213.0f, 432.0f, 231.0f), brMuted);

        float sliderFrac = (float)(cfg_.flyout_opacity_pct - kMinFlyoutOpacityPct) /
                           (float)(kMaxFlyoutOpacityPct - kMinFlyoutOpacityPct);
        sliderFrac = std::max(0.0f, std::min(1.0f, sliderFrac));
        float thumbX = kSliderTrackLeft + sliderFrac * (kSliderTrackRight - kSliderTrackLeft);

        D2D1_ROUNDED_RECT fullTrack = D2D1::RoundedRect(
            D2D1::RectF(kSliderTrackLeft, kSliderCenterY - 2.0f, kSliderTrackRight, kSliderCenterY + 2.0f), 2.0f, 2.0f);
        rt->FillRoundedRectangle(fullTrack, brTrack);

        D2D1_ROUNDED_RECT activeTrack = D2D1::RoundedRect(
            D2D1::RectF(kSliderTrackLeft, kSliderCenterY - 2.0f, std::max(kSliderTrackLeft + 4.0f, thumbX), kSliderCenterY + 2.0f), 2.0f, 2.0f);
        rt->FillRoundedRectangle(activeTrack, brAccentFill);

        bool sliderActive = dragging_slider_ || (hover_zone_ == ZONE_SLIDER);
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(thumbX, kSliderCenterY), 9.0f, 9.0f), light ? brWhite : brCardHover);
        rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(thumbX, kSliderCenterY), 9.0f, 9.0f), brCtrlBorder, 1.0f);
        float innerThumbR = sliderActive ? 5.6f : 4.5f;
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(thumbX, kSliderCenterY), innerThumbR, innerThumbR), brAccentFill);

        // 4. Section 3: Dynamic Visible Devices (Widget & Tray)
        const wchar_t* secDev = i18n::Tr(i18n::StrId::SecVisibleDevices);
        rt->DrawText(secDev, (UINT32)wcslen(secDev), d2d_->fmtSection,
            D2D1::RectF(kCardLeftDip, 253.0f, kCardRightDip, 272.0f), brText);

        D2D1_ROUNDED_RECT devCard = D2D1::RoundedRect(
            D2D1::RectF(kCardLeftDip, lm.devCardTop, kCardRightDip, lm.devCardBottom), 8.0f, 8.0f);
        rt->FillRoundedRectangle(devCard, brCard);
        rt->DrawRoundedRectangle(devCard, brBorder, 1.0f);

        if (snap_.devices.empty()) {
            const wchar_t* emptyMsg = i18n::Tr(i18n::StrId::SettingsNoDevices);
            rt->DrawText(emptyMsg, (UINT32)wcslen(emptyMsg), d2d_->fmtCaption,
                D2D1::RectF(36.0f, lm.devCardTop, kCardRightDip - 14.0f, lm.devCardBottom), brMuted);
        } else {
            int totalDevs = static_cast<int>(snap_.devices.size());
            int startIdx = std::max(0, std::min(device_scroll_, lm.maxScroll));
            int endIdx = std::min(totalDevs, startIdx + lm.visibleRows);

            for (int i = startIdx; i < endIdx; ++i) {
                int row = i - startIdx;
                float topY = lm.devCardTop + row * kDevRowHeightDip;
                float botY = topY + kDevRowHeightDip;
                float midY = (topY + botY) * 0.5f;

                if (row > 0) {
                    rt->DrawLine(D2D1::Point2F(36.0f, topY), D2D1::Point2F(kCardRightDip - 14.0f, topY), brBorder, 1.0f);
                }

                bool rowHovered = (hover_dev_idx_ == i) && (hover_zone_ == ZONE_DEVICE_ROW || hover_zone_ == ZONE_DEVICE_RENAME);
                bool renameHovered = (hover_dev_idx_ == i) && (hover_zone_ == ZONE_DEVICE_RENAME);

                if (rowHovered) {
                    D2D1_ROUNDED_RECT hr = D2D1::RoundedRect(
                        D2D1::RectF(kCardLeftDip + 2.0f, topY + 1.0f, kCardRightDip - 2.0f, botY - 1.0f), 6.0f, 6.0f);
                    rt->FillRoundedRectangle(hr, brCardHover);
                }

                const BatteryDevice& d = snap_.devices[static_cast<size_t>(i)];
                bool visible = cfg_.IsDeviceVisible(d.id);

                DrawFluentCheckbox(rt, d2d_->roundStroke, 45.0f, midY, visible,
                    rowHovered && !renameHovered, brAccentFill, brWhite, brCtrlBorder, brCardHover);

                std::wstring title = FormatDeviceRowTitle(d);
                bool statusAccent = false;
                std::wstring status = FormatDeviceRowStatus(d, statusAccent);

                rt->DrawText(title.c_str(), (UINT32)title.size(), d2d_->fmtBodyMed,
                    D2D1::RectF(66.0f, topY, 296.0f, botY), visible ? brText : brMuted);

                rt->DrawText(status.c_str(), (UINT32)status.size(), d2d_->fmtRightStatus,
                    D2D1::RectF(298.0f, topY, kRenameBtnLeftDip - 6.0f, botY),
                    (visible && statusAccent) ? brAccentText : brMuted);

                // Discrete rename pencil button
                float btnCx = (kRenameBtnLeftDip + kRenameBtnRightDip) * 0.5f;
                if (renameHovered) {
                    D2D1_ROUNDED_RECT btnRc = D2D1::RoundedRect(
                        D2D1::RectF(kRenameBtnLeftDip + 1.0f, midY - 12.0f, kRenameBtnRightDip - 1.0f, midY + 12.0f), 5.0f, 5.0f);
                    rt->FillRoundedRectangle(btnRc, brBtnHover);
                }
                DrawPencilIcon(d2d_->factory, rt, d2d_->roundStroke, btnCx, midY, renameHovered ? brAccentText : brMuted);
            }

            // Subtle scroll indicator when > kMaxVisibleDevRows
            if (lm.maxScroll > 0) {
                float trackTop = lm.devCardTop + 6.0f;
                float trackBot = lm.devCardBottom - 6.0f;
                float trackH = trackBot - trackTop;
                float thumbH = std::max(18.0f, trackH * ((float)lm.visibleRows / (float)totalDevs));
                float frac = (float)startIdx / (float)lm.maxScroll;
                float thumbTop = trackTop + frac * (trackH - thumbH);
                D2D1_ROUNDED_RECT sb = D2D1::RoundedRect(
                    D2D1::RectF(kCardRightDip - 4.5f, thumbTop, kCardRightDip - 1.5f, thumbTop + thumbH), 1.5f, 1.5f);
                rt->FillRoundedRectangle(sb, brCtrlBorder);
            }
        }

        // 5. Section 4: Advanced TWS BLE Scanner Card
        D2D1_ROUNDED_RECT twsCard = D2D1::RoundedRect(
            D2D1::RectF(kCardLeftDip, lm.twsCardTop, kCardRightDip, lm.twsCardBottom), 8.0f, 8.0f);
        rt->FillRoundedRectangle(twsCard, (hover_zone_ == ZONE_ADV_TWS) ? brCardHover : brCard);
        rt->DrawRoundedRectangle(twsCard, brBorder, 1.0f);

        float twsMidY = (lm.twsCardTop + lm.twsCardBottom) * 0.5f;
        DrawFluentCheckbox(rt, d2d_->roundStroke, 45.0f, twsMidY, cfg_.advanced_tws_ble,
            hover_zone_ == ZONE_ADV_TWS, brAccentFill, brWhite, brCtrlBorder, brCardHover);

        const wchar_t* twsTitle = i18n::Tr(i18n::StrId::TwsCardTitle);
        const wchar_t* twsHelp  = i18n::Tr(i18n::StrId::TwsCardSub);
        rt->DrawText(twsTitle, (UINT32)wcslen(twsTitle), d2d_->fmtBodyMed,
            D2D1::RectF(66.0f, lm.twsCardTop + 7.0f, kCardRightDip - 12.0f, lm.twsCardTop + 28.0f), brText);
        rt->DrawText(twsHelp, (UINT32)wcslen(twsHelp), d2d_->fmtMicroHelp,
            D2D1::RectF(66.0f, lm.twsCardTop + 28.0f, kCardRightDip - 12.0f, lm.twsCardBottom - 7.0f), brMuted);

        // 6. Section 5: Language Selector Card
        bool langHover = (hover_zone_ == ZONE_LANGUAGE);
        D2D1_ROUNDED_RECT langCard = D2D1::RoundedRect(
            D2D1::RectF(kCardLeftDip, lm.langCardTop, kCardRightDip, lm.langCardBottom), 8.0f, 8.0f);
        rt->FillRoundedRectangle(langCard, langHover ? brCardHover : brCard);
        rt->DrawRoundedRectangle(langCard, brBorder, 1.0f);

        const wchar_t* langTitle = i18n::Tr(i18n::StrId::LangCardTitle);
        const wchar_t* langSub   = i18n::Tr(i18n::StrId::LangCardSub);
        rt->DrawText(langTitle, (UINT32)wcslen(langTitle), d2d_->fmtBodySemi,
            D2D1::RectF(36.0f, lm.langCardTop + 5.0f, kLangComboLeftDip - 8.0f, lm.langCardTop + 25.0f), brText);
        rt->DrawText(langSub, (UINT32)wcslen(langSub), d2d_->fmtCaption,
            D2D1::RectF(36.0f, lm.langCardTop + 24.0f, kLangComboLeftDip - 8.0f, lm.langCardBottom - 4.0f), brMuted);

        float langMidY = (lm.langCardTop + lm.langCardBottom) * 0.5f;
        D2D1_ROUNDED_RECT comboRect = D2D1::RoundedRect(
            D2D1::RectF(kLangComboLeftDip, langMidY - 15.0f, kLangComboRightDip, langMidY + 15.0f), 6.0f, 6.0f);
        rt->FillRoundedRectangle(comboRect, langHover ? brBtnHover : (light ? brCardHover : brCard));
        rt->DrawRoundedRectangle(comboRect, langHover ? brAccentText : brCtrlBorder, langHover ? 1.25f : 1.0f);

        const wchar_t* langVal = i18n::GetLanguageDisplayLabel(cfg_.language);
        rt->DrawText(langVal, (UINT32)wcslen(langVal), d2d_->fmtBodyMed,
            D2D1::RectF(kLangComboLeftDip + 10.0f, langMidY - 14.0f, kLangComboRightDip - 24.0f, langMidY + 14.0f), brText);

        // Crisp downward chevron inside dropdown pill
        float chevCx = kLangComboRightDip - 14.0f;
        float chevCy = langMidY + 0.5f;
        ID2D1Brush* chevBrush = langHover ? brAccentText : brMuted;
        rt->DrawLine(D2D1::Point2F(chevCx - 4.0f, chevCy - 2.0f), D2D1::Point2F(chevCx, chevCy + 2.2f), chevBrush, 1.5f, d2d_->roundStroke);
        rt->DrawLine(D2D1::Point2F(chevCx, chevCy + 2.2f), D2D1::Point2F(chevCx + 4.0f, chevCy - 2.0f), chevBrush, 1.5f, d2d_->roundStroke);

        // 7. Section 6: Start with Windows Toggle Card
        D2D1_ROUNDED_RECT startCard = D2D1::RoundedRect(
            D2D1::RectF(kCardLeftDip, lm.startCardTop, kCardRightDip, lm.startCardBottom), 8.0f, 8.0f);
        rt->FillRoundedRectangle(startCard, (hover_zone_ == ZONE_STARTUP) ? brCardHover : brCard);
        rt->DrawRoundedRectangle(startCard, brBorder, 1.0f);

        const wchar_t* startTitle = i18n::Tr(i18n::StrId::StartupTitle);
        const wchar_t* startSub   = i18n::Tr(i18n::StrId::StartupSub);
        rt->DrawText(startTitle, (UINT32)wcslen(startTitle), d2d_->fmtBodySemi,
            D2D1::RectF(36.0f, lm.startCardTop + 5.0f, 360.0f, lm.startCardTop + 25.0f), brText);
        rt->DrawText(startSub, (UINT32)wcslen(startSub), d2d_->fmtCaption,
            D2D1::RectF(36.0f, lm.startCardTop + 24.0f, 372.0f, lm.startCardBottom - 4.0f), brMuted);

        float pillCy = (lm.startCardTop + lm.startCardBottom) * 0.5f;
        D2D1_ROUNDED_RECT pill = D2D1::RoundedRect(
            D2D1::RectF(386.0f, pillCy - 10.0f, 426.0f, pillCy + 10.0f), 10.0f, 10.0f);
        if (startup_enabled_) {
            rt->FillRoundedRectangle(pill, brAccentFill);
            rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(416.0f, pillCy), 6.5f, 6.5f), brWhite);
        } else {
            rt->DrawRoundedRectangle(pill, brCtrlBorder, 1.4f);
            rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(396.0f, pillCy), 5.8f, 5.8f), brMuted);
        }
    }

    SafeRelease(brCard);
    SafeRelease(brCardHover);
    SafeRelease(brBtnHover);
    SafeRelease(brCardSel);
    SafeRelease(brBorder);
    SafeRelease(brCtrlBorder);
    SafeRelease(brText);
    SafeRelease(brMuted);
    SafeRelease(brAccentText);
    SafeRelease(brAccentFill);
    SafeRelease(brWhite);
    SafeRelease(brGreen);
    SafeRelease(brTrack);

    HRESULT hr = rt->EndDraw();
    if (hr == D2DERR_RECREATE_TARGET) {
        SafeRelease(d2d_->rt);
    }
}

LRESULT CALLBACK SettingsWindow::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    SettingsWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<SettingsWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        self->hwnd_ = hwnd;
    } else {
        self = reinterpret_cast<SettingsWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (self) return self->HandleMessage(msg, wParam, lParam);
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT SettingsWindow::HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_PAINT: {
        PAINTSTRUCT ps;
        BeginPaint(hwnd_, &ps);
        Render();
        EndPaint(hwnd_, &ps);
        return 0;
    }
    case WM_ERASEBKGND:
        return 1;

    case WM_SIZE:
        if (d2d_ && d2d_->rt) {
            d2d_->rt->Resize(D2D1::SizeU(
                std::max<UINT32>(1, LOWORD(lParam)),
                std::max<UINT32>(1, HIWORD(lParam))));
        }
        return 0;

    case WM_DPICHANGED: {
        UINT newDpi = HIWORD(wParam);
        if (d2d_ && d2d_->rt) {
            d2d_->rt->SetDpi((float)newDpi, (float)newDpi);
        }
        auto* suggested = reinterpret_cast<RECT*>(lParam);
        SetWindowPos(hwnd_, nullptr, suggested->left, suggested->top,
            suggested->right - suggested->left, suggested->bottom - suggested->top,
            SWP_NOZORDER | SWP_NOACTIVATE);
        UpdateWindowIcons();
        InvalidateRect(hwnd_, nullptr, FALSE);
        return 0;
    }

    case WM_SETCURSOR:
        if (LOWORD(lParam) == HTCLIENT && (hover_zone_ != ZONE_NONE || dragging_slider_)) {
            SetCursor(LoadCursorW(nullptr, IDC_HAND));
            return TRUE;
        }
        break;

    case WM_MOUSEMOVE: {
        UINT dpi = GetDpiForWindow(hwnd_);
        if (dpi == 0) dpi = 96;
        float scale = dpi / 96.0f;
        float dipX = GET_X_LPARAM(lParam) / scale;
        float dipY = GET_Y_LPARAM(lParam) / scale;

        if (dragging_slider_) {
            int newOp = OpacityFromDipX(dipX);
            if (newOp != cfg_.flyout_opacity_pct) {
                cfg_.flyout_opacity_pct = newOp;
                if (cb_.onConfigChanged) {
                    cb_.onConfigChanged(cb_.ctx, cfg_, false, true);
                }
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return 0;
        }

        int devIdx = -1;
        bool isRename = false;
        int zone = HitTestZone(dipX, dipY, devIdx, isRename);
        if (zone != hover_zone_ || devIdx != hover_dev_idx_ || isRename != hover_rename_btn_) {
            hover_zone_ = zone;
            hover_dev_idx_ = devIdx;
            hover_rename_btn_ = isRename;
            TRACKMOUSEEVENT tme = { sizeof(tme), TME_LEAVE, hwnd_, 0 };
            TrackMouseEvent(&tme);
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
        return 0;
    }

    case WM_MOUSELEAVE:
        if (!dragging_slider_ && (hover_zone_ != ZONE_NONE || hover_dev_idx_ != -1)) {
            hover_zone_ = ZONE_NONE;
            hover_dev_idx_ = -1;
            hover_rename_btn_ = false;
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
        return 0;

    case WM_LBUTTONDOWN: {
        UINT dpi = GetDpiForWindow(hwnd_);
        if (dpi == 0) dpi = 96;
        float scale = dpi / 96.0f;
        float dipX = GET_X_LPARAM(lParam) / scale;
        float dipY = GET_Y_LPARAM(lParam) / scale;

        int devIdx = -1;
        bool isRename = false;
        int zone = HitTestZone(dipX, dipY, devIdx, isRename);

        if (zone == ZONE_SLIDER) {
            dragging_slider_ = true;
            SetCapture(hwnd_);
            int newOp = OpacityFromDipX(dipX);
            cfg_.flyout_opacity_pct = newOp;
            if (cb_.onConfigChanged) {
                cb_.onConfigChanged(cb_.ctx, cfg_, false, true);
            }
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        }

        if (zone == ZONE_MODE_SINGLE || zone == ZONE_MODE_DUAL || zone == ZONE_MODE_SNUM) {
            IconMode targetMode = (zone == ZONE_MODE_SINGLE) ? IconMode::SingleMinimal :
                                  (zone == ZONE_MODE_DUAL)   ? IconMode::DualNumeric :
                                                               IconMode::SingleNumeric;
            if (cfg_.icon_mode != targetMode) {
                cfg_.icon_mode = targetMode;
                if (cb_.onConfigChanged) cb_.onConfigChanged(cb_.ctx, cfg_, true, false);
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
        } else if (zone == ZONE_DEVICE_RENAME && devIdx >= 0) {
            OpenRenameDialogForDevice(devIdx);
        } else if (zone == ZONE_DEVICE_ROW && devIdx >= 0 && devIdx < static_cast<int>(snap_.devices.size())) {
            const std::wstring& devId = snap_.devices[static_cast<size_t>(devIdx)].id;
            bool newVisible = !cfg_.IsDeviceVisible(devId);
            if (newVisible) {
                cfg_.hidden_devices.erase(devId);
            } else {
                cfg_.hidden_devices[devId] = true;
            }
            if (cb_.onDeviceVisibilityToggled) {
                cb_.onDeviceVisibilityToggled(cb_.ctx, devId, newVisible);
            }
            InvalidateRect(hwnd_, nullptr, FALSE);
        } else if (zone == ZONE_ADV_TWS) {
            cfg_.advanced_tws_ble = !cfg_.advanced_tws_ble;
            if (cb_.onConfigChanged) cb_.onConfigChanged(cb_.ctx, cfg_, true, false);
            InvalidateRect(hwnd_, nullptr, FALSE);
        } else if (zone == ZONE_LANGUAGE) {
            OpenLanguageDropdownMenu();
        } else if (zone == ZONE_STARTUP) {
            bool target = !startup_enabled_;
            if (cb_.onStartupToggled) cb_.onStartupToggled(cb_.ctx, target);
            startup_enabled_ = IsStartupEnabled();
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
        return 0;
    }

    case WM_LBUTTONUP:
        if (dragging_slider_) {
            dragging_slider_ = false;
            ReleaseCapture();
            if (cb_.onConfigChanged) {
                cb_.onConfigChanged(cb_.ctx, cfg_, true, true);
            }
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
        return 0;

    case WM_CAPTURECHANGED:
        if (dragging_slider_) {
            dragging_slider_ = false;
            if (cb_.onConfigChanged) {
                cb_.onConfigChanged(cb_.ctx, cfg_, true, false);
            }
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
        return 0;

    case WM_MOUSEWHEEL: {
        int delta = GET_WHEEL_DELTA_WPARAM(wParam);
        if (delta != 0) {
            LayoutMetrics lm = ComputeLayout();
            POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
            ScreenToClient(hwnd_, &pt);
            UINT dpi = GetDpiForWindow(hwnd_);
            if (dpi == 0) dpi = 96;
            float dipY = pt.y / (dpi / 96.0f);

            if (lm.maxScroll > 0 && dipY >= lm.devCardTop && dipY <= lm.devCardBottom) {
                int step = (delta > 0) ? -1 : 1;
                int nextScroll = std::max(0, std::min(lm.maxScroll, device_scroll_ + step));
                if (nextScroll != device_scroll_) {
                    device_scroll_ = nextScroll;
                    InvalidateRect(hwnd_, nullptr, FALSE);
                }
            } else if (dipY >= 174.0f && dipY <= 242.0f) {
                int step = (delta > 0) ? 2 : -2;
                int newOp = std::max(kMinFlyoutOpacityPct, std::min(kMaxFlyoutOpacityPct, cfg_.flyout_opacity_pct + step));
                if (newOp != cfg_.flyout_opacity_pct) {
                    cfg_.flyout_opacity_pct = newOp;
                    if (cb_.onConfigChanged) cb_.onConfigChanged(cb_.ctx, cfg_, true, true);
                    InvalidateRect(hwnd_, nullptr, FALSE);
                }
            }
        }
        return 0;
    }

    case WM_KEYDOWN:
        if (wParam == VK_ESCAPE) {
            PostMessageW(hwnd_, WM_CLOSE, 0, 0);
            return 0;
        }
        if (wParam == VK_LEFT || wParam == VK_RIGHT) {
            int step = (wParam == VK_RIGHT) ? 1 : -1;
            int newOp = std::max(kMinFlyoutOpacityPct, std::min(kMaxFlyoutOpacityPct, cfg_.flyout_opacity_pct + step));
            if (newOp != cfg_.flyout_opacity_pct) {
                cfg_.flyout_opacity_pct = newOp;
                if (cb_.onConfigChanged) cb_.onConfigChanged(cb_.ctx, cfg_, true, true);
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return 0;
        }
        break;

    case WM_APP_SET_LANG_IDX: {
        constexpr size_t langCount = static_cast<size_t>(i18n::LangId::Count);
        const wchar_t* chosenCode = nullptr;
        if (wParam == 0) {
            chosenCode = L"auto";
        } else if (wParam >= 1 && static_cast<size_t>(wParam) <= langCount) {
            chosenCode = i18n::kLanguages[static_cast<size_t>(wParam) - 1].code;
        }
        if (chosenCode && _wcsicmp(cfg_.language, chosenCode) != 0) {
            wcsncpy_s(cfg_.language, chosenCode, _TRUNCATE);
            i18n::SetLanguageCode(cfg_.language);
            SetWindowTextW(hwnd_, i18n::Tr(i18n::StrId::SettingsWndTitle));
            if (cb_.onConfigChanged) {
                cb_.onConfigChanged(cb_.ctx, cfg_, true, false);
            }
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
        return 0;
    }

    case WM_APP_TOGGLE_ADV_TWS:
        cfg_.advanced_tws_ble = !cfg_.advanced_tws_ble;
        if (cb_.onConfigChanged) {
            cb_.onConfigChanged(cb_.ctx, cfg_, true, false);
        }
        InvalidateRect(hwnd_, nullptr, FALSE);
        return 0;

    case WM_ACTIVATE:
        if (LOWORD(wParam) == WA_INACTIVE) {
            if (cb_.onDeactivated) {
                cb_.onDeactivated(cb_.ctx, reinterpret_cast<HWND>(lParam));
            }
        }
        return 0;

    case WM_CLOSE: {
        auto closedFn = cb_.onClosed;
        void* closedCtx = cb_.ctx;
        Close();
        if (closedFn) closedFn(closedCtx);
        return 0;
    }
    }
    return DefWindowProcW(hwnd_, msg, wParam, lParam);
}
