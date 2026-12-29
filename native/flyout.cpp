#include "flyout.h"
#include "i18n.h"
#include <d2d1.h>
#include <dwrite.h>
#include <dwmapi.h>
#include <windowsx.h>
#include <cmath>
#include <cstdio>
#include <algorithm>
#include <vector>

#pragma comment(lib, "d2d1.lib")
#pragma comment(lib, "dwrite.lib")
#pragma comment(lib, "dwmapi.lib")

#ifndef DWMWA_WINDOW_CORNER_PREFERENCE
#define DWMWA_WINDOW_CORNER_PREFERENCE 33
#endif
#ifndef DWMWA_CLOAKED
#define DWMWA_CLOAKED 14
#endif
#ifndef DWMWA_EXTENDED_FRAME_BOUNDS
#define DWMWA_EXTENDED_FRAME_BOUNDS 9
#endif

namespace {

constexpr float kFlyoutBaseHeightDip = 194.0f;
constexpr float kFlyoutHeaderDip     = 44.0f;
constexpr float kFlyoutRowHeightDip  = 144.0f;
constexpr float kFlyoutBottomPadDip  = 6.0f;
constexpr float kCardCornerRadiusDip = 8.5f;
constexpr float kPi = 3.14159265358979323846f;
constexpr const wchar_t* kFlyoutClassName = L"BatteryTrayDirect2DFlyoutWnd";
constexpr UINT_PTR TIMER_OCCLUSION = 101;

template <typename T>
void SafeRelease(T*& p) {
    if (p) {
        p->Release();
        p = nullptr;
    }
}

static std::vector<const BatteryDevice*> BuildVisibleDevices(
    const BatterySnapshot& snap,
    const std::map<std::wstring, bool>& hiddenDevices)
{
    std::vector<const BatteryDevice*> out;
    out.reserve(snap.devices.size());
    for (const auto& d : snap.devices) {
        auto it = hiddenDevices.find(d.id);
        if (it == hiddenDevices.end() || !it->second) {
            out.push_back(&d);
        }
    }
    return out;
}

static bool IsDesktopWindowForeground() {
    HWND fg = GetForegroundWindow();
    if (!fg) return false;
    wchar_t cls[64] = {};
    if (GetClassNameW(fg, cls, 64) == 0) return false;
    if (_wcsicmp(cls, L"Progman") == 0) return true;
    if (_wcsicmp(cls, L"WorkerW") == 0) {
        return FindWindowExW(fg, nullptr, L"SHELLDLL_DefView", nullptr) != nullptr;
    }
    return false;
}

static bool IsWindowCloaked(HWND hwnd) {
    DWORD cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked)))) {
        return cloaked != 0;
    }
    return false;
}

static RECT GetWindowVisibleBounds(HWND hwnd) {
    RECT rc = {};
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &rc, sizeof(rc)))) {
        return rc;
    }
    GetWindowRect(hwnd, &rc);
    return rc;
}

static bool IsOpaqueOccludingWindow(HWND w) {
    if (!IsWindowVisible(w) || IsIconic(w) || IsWindowCloaked(w)) return false;

    LONG_PTR exStyle = GetWindowLongPtrW(w, GWL_EXSTYLE);
    if (exStyle & WS_EX_LAYERED) {
        BYTE alpha = 255;
        DWORD flags = 0;
        if (GetLayeredWindowAttributes(w, nullptr, &alpha, &flags)) {
            if ((flags & LWA_ALPHA) && alpha < 250) return false;
            if (flags & LWA_COLORKEY) return false;
        } else {
            return false;
        }
    }

    wchar_t cls[64] = {};
    if (GetClassNameW(w, cls, 64) > 0) {
        if (_wcsicmp(cls, L"Progman") == 0 || _wcsicmp(cls, L"WorkerW") == 0 ||
            _wcsicmp(cls, L"Shell_TrayWnd") == 0 || _wcsicmp(cls, L"Shell_SecondaryTrayWnd") == 0) {
            return false;
        }
    }
    return true;
}

} // namespace

struct BatteryFlyout::D2DContext {
    ID2D1Factory* factory = nullptr;
    IDWriteFactory* dwrite = nullptr;
    ID2D1DCRenderTarget* dcRt = nullptr;
    ID2D1StrokeStyle* roundCapStroke = nullptr;

    HDC memDC = nullptr;
    HBITMAP dibBmp = nullptr;
    HGDIOBJ oldBmp = nullptr;
    void* dibBits = nullptr;
    int bmpW = 0;
    int bmpH = 0;

    IDWriteTextFormat* fmtHeader = nullptr;
    IDWriteTextFormat* fmtPct = nullptr;
    IDWriteTextFormat* fmtCharging = nullptr;
    IDWriteTextFormat* fmtSubLabel = nullptr;
    IDWriteTextFormat* fmtSubMicro = nullptr;
    IDWriteTextFormat* fmtEarLetter = nullptr;
};

BatteryFlyout::BatteryFlyout() {
    d2d_ = new D2DContext();
}

BatteryFlyout::~BatteryFlyout() {
    Shutdown();
    delete d2d_;
    d2d_ = nullptr;
}

bool BatteryFlyout::Initialize(HINSTANCE hInst, HWND ownerHwnd) {
    hinst_ = hInst;
    owner_hwnd_ = ownerHwnd;

    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = &BatteryFlyout::WndProc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = nullptr;
    wc.lpszClassName = kFlyoutClassName;
    RegisterClassExW(&wc);

    hwnd_ = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_TOPMOST,
        kFlyoutClassName,
        i18n::Tr(i18n::StrId::FlyoutTitle),
        WS_POPUP,
        0, 0, 392, 194,
        ownerHwnd,
        nullptr,
        hInst,
        this
    );
    if (hwnd_) {
        ApplyLayeredCornerAttributes();
    }
    return hwnd_ != nullptr;
}

void BatteryFlyout::Shutdown() {
    if (hwnd_) KillTimer(hwnd_, TIMER_OCCLUSION);
    DiscardD2DRenderTarget();
    if (d2d_) {
        SafeRelease(d2d_->fmtHeader);
        SafeRelease(d2d_->fmtPct);
        SafeRelease(d2d_->fmtCharging);
        SafeRelease(d2d_->fmtSubLabel);
        SafeRelease(d2d_->fmtSubMicro);
        SafeRelease(d2d_->fmtEarLetter);
        SafeRelease(d2d_->roundCapStroke);
        SafeRelease(d2d_->dwrite);
        SafeRelease(d2d_->factory);
    }
    if (hwnd_) {
        DestroyWindow(hwnd_);
        hwnd_ = nullptr;
    }
}

void BatteryFlyout::ApplyLayeredCornerAttributes() {
    if (!hwnd_) return;
    // Disable DWM outer rounding (DWMWCP_DONOTROUND = 1) so DWM never paints black corner triangles;
    // Direct2D renders smooth anti-aliased transparent rounded corners directly via UpdateLayeredWindow.
    DWORD cornerPref = 1; // DWMWCP_DONOTROUND
    DwmSetWindowAttribute(hwnd_, DWMWA_WINDOW_CORNER_PREFERENCE, &cornerPref, sizeof(cornerPref));
}

void BatteryFlyout::SetWidgetConfig(bool pinned, bool behindWindows, int savedX, int savedY) {
    bool layerChanged = (pinned_ != pinned) || (behind_windows_ != behindWindows);
    pinned_ = pinned;
    behind_windows_ = behindWindows;
    if (pinned_) preview_open_ = false;
    if (savedX != kWidgetPosUnset && savedY != kWidgetPosUnset) {
        saved_x_ = savedX;
        saved_y_ = savedY;
    }

    if (hwnd_ && IsVisible()) {
        if (layerChanged) {
            occluded_ = false;
            desktop_foreground_lift_ = false;
            ApplyWindowLayerAndStyles();
            if (pinned_ && behind_windows_) {
                SetTimer(hwnd_, TIMER_OCCLUSION, 900, nullptr);
            } else {
                KillTimer(hwnd_, TIMER_OCCLUSION);
            }
        }
        if (!occluded_) {
            RenderAndPresent();
        }
    }
}

void BatteryFlyout::SetOpacityPct(int opacityPct) {
    int clamped = std::max(kMinFlyoutOpacityPct, std::min(kMaxFlyoutOpacityPct, opacityPct));
    if (opacity_pct_ == clamped) return;
    opacity_pct_ = clamped;

    if (hwnd_ && IsVisible() && !occluded_) {
        RenderAndPresent();
    }
}

void BatteryFlyout::SetHiddenDevices(const std::map<std::wstring, bool>& hiddenDevices) {
    if (hidden_devices_ == hiddenDevices) {
        return;
    }
    hidden_devices_ = hiddenDevices;

    if (IsVisible()) {
        UpdateSnapshot(snap_);
    }
}

bool BatteryFlyout::IsVisible() const {
    return hwnd_ && IsWindowVisible(hwnd_);
}

bool BatteryFlyout::WasJustDeactivatedWithinMs(DWORD ms) const {
    if (last_deactivate_tick_ == 0) return false;
    return (GetTickCount() - last_deactivate_tick_) <= ms;
}

void BatteryFlyout::ComputeDesiredSizeDip(float& outWidthDip, float& outHeightDip, int& outCols, int& outRows) const {
    auto visible = BuildVisibleDevices(snap_, hidden_devices_);
    int count = static_cast<int>(visible.size());
    if (count <= 0) {
        outCols = 1;
        outRows = 1;
        outWidthDip = 248.0f;
        outHeightDip = kFlyoutBaseHeightDip;
        return;
    }
    if (count == 1) {
        outCols = 1; outRows = 1;
        outWidthDip = 212.0f; outHeightDip = kFlyoutBaseHeightDip;
        return;
    }
    if (count == 2) {
        outCols = 2; outRows = 1;
        outWidthDip = 264.0f; outHeightDip = kFlyoutBaseHeightDip;
        return;
    }
    if (count == 3) {
        outCols = 3; outRows = 1;
        outWidthDip = 342.0f; outHeightDip = kFlyoutBaseHeightDip;
        return;
    }
    if (count == 4) {
        outCols = 4; outRows = 1;
        outWidthDip = 424.0f; outHeightDip = kFlyoutBaseHeightDip;
        return;
    }
    // 5+ devices: balanced grid (3 cols for 5-6 devices, 4 cols for 7+)
    outCols = (count <= 6) ? 3 : 4;
    outRows = (count + outCols - 1) / outCols;
    outWidthDip = (outCols == 3) ? 342.0f : 424.0f;
    outHeightDip = kFlyoutHeaderDip + outRows * kFlyoutRowHeightDip + kFlyoutBottomPadDip;
}

void BatteryFlyout::UpdateHitRects() {
    int w = (int)std::round(current_width_dip_);
    refresh_hit_dip_ = { w - 38, 8, w - 12, 34 };
    pin_hit_dip_     = { w - 68, 8, w - 42, 34 };
}

void BatteryFlyout::UpdateSnapshot(const BatterySnapshot& snapshot) {
    snap_ = snapshot;
    if (!IsVisible()) return;

    float desiredW = 0.0f, desiredH = 0.0f;
    int cols = 1, rows = 1;
    ComputeDesiredSizeDip(desiredW, desiredH, cols, rows);

    if (std::fabs(desiredW - current_width_dip_) > 1.0f ||
        std::fabs(desiredH - current_height_dip_) > 1.0f) {
        current_width_dip_ = desiredW;
        current_height_dip_ = desiredH;
        UpdateHitRects();

        UINT dpi = GetDpiForWindow(hwnd_);
        if (dpi == 0) dpi = 96;
        float scale = dpi / 96.0f;
        int newW = (int)std::round(current_width_dip_ * scale);
        int newH = (int)std::round(current_height_dip_ * scale);

        RECT rc = {};
        GetWindowRect(hwnd_, &rc);
        int newX = rc.left;
        int newY = rc.top;
        HMONITOR hMon = MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi = {};
        mi.cbSize = sizeof(mi);
        if (GetMonitorInfoW(hMon, &mi)) {
            int margin = (int)std::round(12.0f * scale);
            if (newX + newW > mi.rcWork.right - margin) {
                newX = mi.rcWork.right - margin - newW;
            }
            if (newX < mi.rcWork.left + margin) {
                newX = mi.rcWork.left + margin;
            }
            if (newY + newH > mi.rcWork.bottom - margin) {
                newY = mi.rcWork.bottom - margin - newH;
            }
            if (newY < mi.rcWork.top + margin) {
                newY = mi.rcWork.top + margin;
            }
        }
        SetWindowPos(hwnd_, nullptr, newX, newY, newW, newH,
            SWP_NOZORDER | SWP_NOACTIVATE);
    }

    if (!occluded_) {
        RenderAndPresent();
    }
}

void BatteryFlyout::RefreshAppearance() {
    if (!hwnd_) return;
    SetWindowTextW(hwnd_, i18n::Tr(i18n::StrId::FlyoutTitle));
    if (!IsVisible()) return;
    ApplyLayeredCornerAttributes();
    if (!occluded_) {
        RenderAndPresent();
    }
}

void BatteryFlyout::ApplyWindowLayerAndStyles() {
    if (!hwnd_) return;

    LONG_PTR ex = GetWindowLongPtrW(hwnd_, GWL_EXSTYLE);
    ex |= (WS_EX_LAYERED | WS_EX_TOOLWINDOW);

    if (pinned_ && behind_windows_) {
        ex |= WS_EX_NOACTIVATE;
        ex &= ~WS_EX_TOPMOST;
        SetWindowLongPtrW(hwnd_, GWL_EXSTYLE, ex);
        SetWindowPos(hwnd_, HWND_NOTOPMOST, 0, 0, 0, 0,
            SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_FRAMECHANGED);
        SetWindowPos(hwnd_, HWND_BOTTOM, 0, 0, 0, 0,
            SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    } else {
        ex &= ~WS_EX_NOACTIVATE;
        ex |= WS_EX_TOPMOST;
        SetWindowLongPtrW(hwnd_, GWL_EXSTYLE, ex);
        SetWindowPos(hwnd_, HWND_TOPMOST, 0, 0, 0, 0,
            SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    }
}

void BatteryFlyout::Toggle(const RECT& anchorIconRect, const BatterySnapshot& snapshot) {
    if (IsVisible()) {
        Hide();
    } else {
        Show(anchorIconRect, snapshot);
    }
}

void BatteryFlyout::ShowPinnedAtSavedOrDefault(const BatterySnapshot& snapshot) {
    RECT emptyRc = {};
    Show(emptyRc, snapshot);
}

void BatteryFlyout::Show(const RECT& anchorIconRect, const BatterySnapshot& snapshot) {
    preview_open_ = false;
    ShowInternal(anchorIconRect, snapshot, true);
}

void BatteryFlyout::ShowPreviewNoActivate(const RECT& anchorIconRect, const BatterySnapshot& snapshot) {
    if (IsVisible()) {
        UpdateSnapshot(snapshot);
        return;
    }
    preview_open_ = !pinned_;
    ShowInternal(anchorIconRect, snapshot, false);
}

void BatteryFlyout::ShowInternal(const RECT& anchorIconRect, const BatterySnapshot& snapshot, bool activateIfUnpinned) {
    if (!hwnd_) return;
    snap_ = snapshot;
    occluded_ = false;
    desktop_foreground_lift_ = false;

    int cols = 1, rows = 1;
    ComputeDesiredSizeDip(current_width_dip_, current_height_dip_, cols, rows);
    UpdateHitRects();

    UINT dpi = GetDpiForWindow(hwnd_);
    if (dpi == 0) dpi = 96;
    float scale = dpi / 96.0f;

    int winW = (int)std::round(current_width_dip_ * scale);
    int winH = (int)std::round(current_height_dip_ * scale);
    int margin = (int)std::round(12.0f * scale);

    int x = 0, y = 0;
    bool useSaved = pinned_ && (saved_x_ != kWidgetPosUnset) && (saved_y_ != kWidgetPosUnset);

    if (useSaved) {
        POINT pt = { saved_x_ + winW / 2, saved_y_ + winH / 2 };
        HMONITOR hMon = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi = {};
        mi.cbSize = sizeof(mi);
        GetMonitorInfoW(hMon, &mi);

        x = std::max((int)mi.rcWork.left, std::min(saved_x_, (int)mi.rcWork.right - winW));
        y = std::max((int)mi.rcWork.top,  std::min(saved_y_, (int)mi.rcWork.bottom - winH));
    } else {
        POINT anchorPt = {
            (anchorIconRect.left + anchorIconRect.right) / 2,
            (anchorIconRect.top + anchorIconRect.bottom) / 2
        };
        if (anchorIconRect.left == 0 && anchorIconRect.right == 0) {
            HMONITOR hMon = MonitorFromPoint({ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
            MONITORINFO mi = {};
            mi.cbSize = sizeof(mi);
            GetMonitorInfoW(hMon, &mi);
            x = mi.rcWork.right - margin - winW;
            y = mi.rcWork.bottom - margin - winH;
        } else {
            HMONITOR hMon = MonitorFromPoint(anchorPt, MONITOR_DEFAULTTONEAREST);
            MONITORINFO mi = {};
            mi.cbSize = sizeof(mi);
            GetMonitorInfoW(hMon, &mi);

            x = anchorPt.x - (winW / 2);
            if (x + winW > mi.rcWork.right - margin) x = mi.rcWork.right - margin - winW;
            if (x < mi.rcWork.left + margin) x = mi.rcWork.left + margin;

            y = mi.rcWork.bottom - margin - winH;
            if (anchorPt.y < (mi.rcMonitor.top + mi.rcMonitor.bottom) / 2 && mi.rcWork.top > mi.rcMonitor.top) {
                y = mi.rcWork.top + margin;
            }
        }
    }

    ApplyLayeredCornerAttributes();
    ApplyWindowLayerAndStyles();

    // Position window first, populate layered 32-bit surface via UpdateLayeredWindow, then make visible cleanly
    SetWindowPos(hwnd_, nullptr, x, y, winW, winH, SWP_NOZORDER | SWP_NOACTIVATE);
    RenderAndPresent();

    if (pinned_ && behind_windows_) {
        SetWindowPos(hwnd_, HWND_BOTTOM, x, y, winW, winH, SWP_SHOWWINDOW | SWP_NOACTIVATE);
        SetTimer(hwnd_, TIMER_OCCLUSION, 900, nullptr);
    } else {
        KillTimer(hwnd_, TIMER_OCCLUSION);
        bool doActivate = (!pinned_ && activateIfUnpinned);
        SetWindowPos(hwnd_, HWND_TOPMOST, x, y, winW, winH,
            doActivate ? SWP_SHOWWINDOW : (SWP_SHOWWINDOW | SWP_NOACTIVATE));
        if (doActivate) {
            SetForegroundWindow(hwnd_);
            SetFocus(hwnd_);
        }
    }
}

void BatteryFlyout::Hide() {
    if (!hwnd_ || !IsWindowVisible(hwnd_)) return;
    KillTimer(hwnd_, TIMER_OCCLUSION);
    occluded_ = false;
    preview_open_ = false;
    desktop_foreground_lift_ = false;
    ShowWindow(hwnd_, SW_HIDE);

    DiscardD2DRenderTarget();
    SetProcessWorkingSetSize(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1);
}

void BatteryFlyout::DiscardDibSurface() {
    if (!d2d_) return;
    if (d2d_->memDC) {
        if (d2d_->oldBmp) {
            SelectObject(d2d_->memDC, d2d_->oldBmp);
            d2d_->oldBmp = nullptr;
        }
        DeleteDC(d2d_->memDC);
        d2d_->memDC = nullptr;
    }
    if (d2d_->dibBmp) {
        DeleteObject(d2d_->dibBmp);
        d2d_->dibBmp = nullptr;
    }
    d2d_->dibBits = nullptr;
    d2d_->bmpW = 0;
    d2d_->bmpH = 0;
}

void BatteryFlyout::DiscardD2DRenderTarget() {
    if (d2d_) {
        SafeRelease(d2d_->dcRt);
        DiscardDibSurface();
    }
}

bool BatteryFlyout::EnsureDibSurface(int widthPx, int heightPx) {
    if (!d2d_ || widthPx <= 0 || heightPx <= 0) return false;
    if (d2d_->memDC && d2d_->dibBmp && d2d_->bmpW == widthPx && d2d_->bmpH == heightPx) {
        return true;
    }

    DiscardDibSurface();

    BITMAPINFO bmi = {};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = widthPx;
    bmi.bmiHeader.biHeight = -heightPx; // Top-down 32-bpp PBGRA
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    HDC screenDC = GetDC(nullptr);
    HDC newMemDC = CreateCompatibleDC(screenDC);
    void* bits = nullptr;
    HBITMAP newBmp = newMemDC ? CreateDIBSection(screenDC, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0) : nullptr;
    ReleaseDC(nullptr, screenDC);

    if (!newMemDC || !newBmp || !bits) {
        if (newBmp) DeleteObject(newBmp);
        if (newMemDC) DeleteDC(newMemDC);
        return false;
    }

    d2d_->memDC = newMemDC;
    d2d_->dibBmp = newBmp;
    d2d_->oldBmp = SelectObject(newMemDC, newBmp);
    d2d_->dibBits = bits;
    d2d_->bmpW = widthPx;
    d2d_->bmpH = heightPx;
    return true;
}

bool BatteryFlyout::IsCompletelyOccluded() const {
    if (!hwnd_ || !IsWindowVisible(hwnd_) || IsIconic(hwnd_)) return true;

    RECT myRc = {};
    if (!GetWindowRect(hwnd_, &myRc)) return false;
    if (myRc.right <= myRc.left || myRc.bottom <= myRc.top) return true;

    HRGN remaining = CreateRectRgnIndirect(&myRc);
    if (!remaining) return false;

    bool fullyCovered = false;
    for (HWND w = GetWindow(hwnd_, GW_HWNDPREV); w != nullptr; w = GetWindow(w, GW_HWNDPREV)) {
        if (!IsOpaqueOccludingWindow(w)) continue;

        RECT wr = GetWindowVisibleBounds(w);
        RECT inter = {};
        if (!IntersectRect(&inter, &myRc, &wr)) continue;

        HRGN wRgn = CreateRectRgnIndirect(&inter);
        if (wRgn) {
            int rgnType = CombineRgn(remaining, remaining, wRgn, RGN_DIFF);
            DeleteObject(wRgn);
            if (rgnType == NULLREGION) {
                fullyCovered = true;
                break;
            }
        }
    }

    DeleteObject(remaining);
    return fullyCovered;
}

void BatteryFlyout::UpdateOcclusionAndDesktopVisibility() {
    if (!hwnd_ || !IsVisible() || !pinned_ || !behind_windows_) return;

    bool desktopFg = IsDesktopWindowForeground();
    if (desktopFg && !desktop_foreground_lift_) {
        desktop_foreground_lift_ = true;
        SetWindowPos(hwnd_, HWND_TOP, 0, 0, 0, 0,
            SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    } else if (!desktopFg && desktop_foreground_lift_) {
        desktop_foreground_lift_ = false;
        SetWindowPos(hwnd_, HWND_BOTTOM, 0, 0, 0, 0,
            SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }

    bool nowOccluded = desktopFg ? false : IsCompletelyOccluded();
    if (nowOccluded && !occluded_) {
        occluded_ = true;
        DiscardD2DRenderTarget();
        SetProcessWorkingSetSize(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1);
    } else if (!nowOccluded && occluded_) {
        occluded_ = false;
        RenderAndPresent();
    }
}

bool BatteryFlyout::EnsureD2DResources() {
    if (!d2d_) return false;

    if (!d2d_->factory) {
        D2D1_FACTORY_OPTIONS opts = {};
        if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory), &opts, (void**)&d2d_->factory)))
            return false;
    }

    if (!d2d_->roundCapStroke) {
        D2D1_STROKE_STYLE_PROPERTIES ssp = D2D1::StrokeStyleProperties(
            D2D1_CAP_STYLE_ROUND,
            D2D1_CAP_STYLE_ROUND,
            D2D1_CAP_STYLE_ROUND,
            D2D1_LINE_JOIN_ROUND
        );
        d2d_->factory->CreateStrokeStyle(ssp, nullptr, 0, &d2d_->roundCapStroke);
    }

    if (!d2d_->dwrite) {
        if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), (IUnknown**)&d2d_->dwrite)))
            return false;
    }

    const wchar_t* fontFamily = L"Segoe UI Variable Display";
    if (!d2d_->fmtHeader) {
        if (FAILED(d2d_->dwrite->CreateTextFormat(fontFamily, nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 13.5f, L"", &d2d_->fmtHeader))) {
            fontFamily = L"Segoe UI";
            d2d_->dwrite->CreateTextFormat(fontFamily, nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 13.5f, L"", &d2d_->fmtHeader);
        }
        if (d2d_->fmtHeader) {
            d2d_->fmtHeader->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            d2d_->fmtHeader->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        }
    }

    DWRITE_TRIMMING trimOpts = { DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0 };
    IDWriteInlineObject* ellipsis = nullptr;

    if (!d2d_->fmtPct) {
        d2d_->dwrite->CreateTextFormat(fontFamily, nullptr, DWRITE_FONT_WEIGHT_BOLD,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 15.0f, L"", &d2d_->fmtPct);
        if (d2d_->fmtPct) {
            d2d_->fmtPct->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            d2d_->fmtPct->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }
    }

    if (!d2d_->fmtCharging) {
        d2d_->dwrite->CreateTextFormat(fontFamily, nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 11.5f, L"", &d2d_->fmtCharging);
        if (d2d_->fmtCharging) {
            d2d_->fmtCharging->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            d2d_->fmtCharging->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            d2d_->fmtCharging->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            if (SUCCEEDED(d2d_->dwrite->CreateEllipsisTrimmingSign(d2d_->fmtCharging, &ellipsis))) {
                d2d_->fmtCharging->SetTrimming(&trimOpts, ellipsis);
                SafeRelease(ellipsis);
            }
        }
    }

    if (!d2d_->fmtSubLabel) {
        d2d_->dwrite->CreateTextFormat(fontFamily, nullptr, DWRITE_FONT_WEIGHT_MEDIUM,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 10.0f, L"", &d2d_->fmtSubLabel);
        if (d2d_->fmtSubLabel) {
            d2d_->fmtSubLabel->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            d2d_->fmtSubLabel->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            d2d_->fmtSubLabel->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            if (SUCCEEDED(d2d_->dwrite->CreateEllipsisTrimmingSign(d2d_->fmtSubLabel, &ellipsis))) {
                d2d_->fmtSubLabel->SetTrimming(&trimOpts, ellipsis);
                SafeRelease(ellipsis);
            }
        }
    }

    if (!d2d_->fmtSubMicro) {
        d2d_->dwrite->CreateTextFormat(fontFamily, nullptr, DWRITE_FONT_WEIGHT_NORMAL,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 9.0f, L"", &d2d_->fmtSubMicro);
        if (d2d_->fmtSubMicro) {
            d2d_->fmtSubMicro->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            d2d_->fmtSubMicro->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            d2d_->fmtSubMicro->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        }
    }

    if (!d2d_->fmtEarLetter) {
        d2d_->dwrite->CreateTextFormat(fontFamily, nullptr, DWRITE_FONT_WEIGHT_BOLD,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 10.0f, L"", &d2d_->fmtEarLetter);
        if (d2d_->fmtEarLetter) {
            d2d_->fmtEarLetter->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            d2d_->fmtEarLetter->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }
    }

    if (!d2d_->dcRt) {
        D2D1_RENDER_TARGET_PROPERTIES rtProps = D2D1::RenderTargetProperties(
            D2D1_RENDER_TARGET_TYPE_DEFAULT,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED)
        );
        if (FAILED(d2d_->factory->CreateDCRenderTarget(&rtProps, &d2d_->dcRt)))
            return false;

        d2d_->dcRt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        d2d_->dcRt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    }

    return true;
}

static bool IsDeviceVisuallyActive(const BatteryDevice& dev) {
    if (dev.category == DeviceCategory::ChargingCase) {
        return dev.isCharging || (dev.lidOpen && dev.percent >= 0);
    }
    return dev.live && dev.percent >= 0;
}

static D2D1_COLOR_F PickDeviceRingColor(const BatteryDevice& dev, bool lightTheme) {
    if (!IsDeviceVisuallyActive(dev)) {
        return lightTheme ? D2D1::ColorF(0.40f, 0.42f, 0.46f, 0.72f)
                          : D2D1::ColorF(0.64f, 0.67f, 0.73f, 0.68f);
    }
    if (dev.isCharging) {
        return lightTheme ? D2D1::ColorF(0.12f, 0.74f, 0.30f, 1.0f)
                          : D2D1::ColorF(0.22f, 0.88f, 0.42f, 1.0f);
    }
    if (dev.category == DeviceCategory::ChargingCase) {
        if (dev.percent <= 15) {
            return lightTheme ? D2D1::ColorF(0.88f, 0.19f, 0.16f, 1.0f)
                              : D2D1::ColorF(1.00f, 0.27f, 0.23f, 1.0f);
        }
        if (dev.percent <= 25) {
            return lightTheme ? D2D1::ColorF(0.92f, 0.51f, 0.00f, 1.0f)
                              : D2D1::ColorF(1.00f, 0.62f, 0.04f, 1.0f);
        }
        return lightTheme ? D2D1::ColorF(0.14f, 0.72f, 0.27f, 1.0f)
                          : D2D1::ColorF(0.19f, 0.84f, 0.36f, 1.0f);
    }
    if (dev.percent < 15) {
        return lightTheme ? D2D1::ColorF(0.88f, 0.19f, 0.16f, 1.0f)
                          : D2D1::ColorF(1.00f, 0.27f, 0.23f, 1.0f);
    }
    if (dev.percent <= 30) {
        return lightTheme ? D2D1::ColorF(0.92f, 0.51f, 0.00f, 1.0f)
                          : D2D1::ColorF(1.00f, 0.62f, 0.04f, 1.0f);
    }
    return lightTheme ? D2D1::ColorF(0.14f, 0.72f, 0.27f, 1.0f)
                      : D2D1::ColorF(0.19f, 0.84f, 0.36f, 1.0f);
}

static void DrawProgressRing(
    ID2D1Factory* factory,
    ID2D1RenderTarget* rt,
    ID2D1StrokeStyle* roundCap,
    float cx, float cy, float radius, float strokeWidth,
    int pct,
    const D2D1_COLOR_F& trackColor,
    const D2D1_COLOR_F& arcColor)
{
    ID2D1SolidColorBrush* brush = nullptr;
    rt->CreateSolidColorBrush(trackColor, &brush);
    if (!brush) return;

    rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), radius, radius), brush, strokeWidth);

    if (pct >= 1) {
        brush->SetColor(arcColor);
        if (pct >= 100) {
            rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), radius, radius), brush, strokeWidth);
        } else {
            float sweepDeg = std::max(6.0f, std::min(359.2f, (pct / 100.0f) * 360.0f));
            float startRad = -kPi * 0.5f;
            float endRad   = startRad + (sweepDeg * kPi / 180.0f);

            D2D1_POINT_2F startPt = D2D1::Point2F(cx + radius * std::cos(startRad), cy + radius * std::sin(startRad));
            D2D1_POINT_2F endPt   = D2D1::Point2F(cx + radius * std::cos(endRad),   cy + radius * std::sin(endRad));

            ID2D1PathGeometry* path = nullptr;
            if (SUCCEEDED(factory->CreatePathGeometry(&path))) {
                ID2D1GeometrySink* sink = nullptr;
                if (SUCCEEDED(path->Open(&sink))) {
                    sink->BeginFigure(startPt, D2D1_FIGURE_BEGIN_HOLLOW);
                    sink->AddArc(D2D1::ArcSegment(
                        endPt,
                        D2D1::SizeF(radius, radius),
                        0.0f,
                        D2D1_SWEEP_DIRECTION_CLOCKWISE,
                        (sweepDeg > 180.0f) ? D2D1_ARC_SIZE_LARGE : D2D1_ARC_SIZE_SMALL
                    ));
                    sink->EndFigure(D2D1_FIGURE_END_OPEN);
                    sink->Close();
                    SafeRelease(sink);
                    rt->DrawGeometry(path, brush, strokeWidth, roundCap);
                }
                SafeRelease(path);
            }
        }
    }
    SafeRelease(brush);
}

static void DrawChargingBoltBadge(
    ID2D1Factory* factory,
    ID2D1RenderTarget* rt,
    float cx, float topY,
    bool lightTheme)
{
    ID2D1SolidColorBrush* bgBrush = nullptr;
    ID2D1SolidColorBrush* boltBrush = nullptr;
    D2D1_COLOR_F knockoutCol = lightTheme ? D2D1::ColorF(0.95f, 0.96f, 0.98f, 1.0f)
                                          : D2D1::ColorF(0.10f, 0.11f, 0.14f, 1.0f);
    D2D1_COLOR_F boltCol = lightTheme ? D2D1::ColorF(0.12f, 0.68f, 0.25f, 1.0f)
                                      : D2D1::ColorF(0.24f, 0.92f, 0.42f, 1.0f);

    rt->CreateSolidColorBrush(knockoutCol, &bgBrush);
    rt->CreateSolidColorBrush(boltCol, &boltBrush);

    if (bgBrush && boltBrush) {
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, topY), 7.2f, 7.2f), bgBrush);

        ID2D1PathGeometry* bolt = nullptr;
        if (SUCCEEDED(factory->CreatePathGeometry(&bolt))) {
            ID2D1GeometrySink* sink = nullptr;
            if (SUCCEEDED(bolt->Open(&sink))) {
                sink->BeginFigure(D2D1::Point2F(cx + 0.9f, topY - 5.0f), D2D1_FIGURE_BEGIN_FILLED);
                sink->AddLine(D2D1::Point2F(cx - 3.3f, topY + 0.6f));
                sink->AddLine(D2D1::Point2F(cx - 0.3f, topY + 0.6f));
                sink->AddLine(D2D1::Point2F(cx - 1.1f, topY + 5.0f));
                sink->AddLine(D2D1::Point2F(cx + 3.3f, topY - 0.6f));
                sink->AddLine(D2D1::Point2F(cx + 0.3f, topY - 0.6f));
                sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                sink->Close();
                SafeRelease(sink);
                rt->FillGeometry(bolt, boltBrush);
            }
            SafeRelease(bolt);
        }
    }
    SafeRelease(bgBrush);
    SafeRelease(boltBrush);
}

static void DrawMouseVectorIcon(ID2D1RenderTarget* rt, float cx, float cy, ID2D1Brush* brush) {
    D2D1_ROUNDED_RECT body = D2D1::RoundedRect(
        D2D1::RectF(cx - 7.0f, cy - 11.0f, cx + 7.0f, cy + 11.0f), 7.0f, 7.0f);
    rt->DrawRoundedRectangle(body, brush, 1.75f);

    D2D1_ROUNDED_RECT wheel = D2D1::RoundedRect(
        D2D1::RectF(cx - 1.2f, cy - 7.0f, cx + 1.2f, cy - 2.2f), 1.2f, 1.2f);
    rt->FillRoundedRectangle(wheel, brush);
}

static void DrawGenericHeadphonesIcon(ID2D1Factory* factory, ID2D1RenderTarget* rt, ID2D1StrokeStyle* roundCap,
                                      float cx, float cy, ID2D1Brush* brush) {
    ID2D1PathGeometry* arc = nullptr;
    if (SUCCEEDED(factory->CreatePathGeometry(&arc))) {
        ID2D1GeometrySink* sink = nullptr;
        if (SUCCEEDED(arc->Open(&sink))) {
            float r = 9.0f;
            sink->BeginFigure(D2D1::Point2F(cx - r, cy + 1.0f), D2D1_FIGURE_BEGIN_HOLLOW);
            sink->AddArc(D2D1::ArcSegment(
                D2D1::Point2F(cx + r, cy + 1.0f),
                D2D1::SizeF(r, r), 0.0f,
                D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
            sink->EndFigure(D2D1_FIGURE_END_OPEN);
            sink->Close();
            SafeRelease(sink);
            rt->DrawGeometry(arc, brush, 1.8f, roundCap);
        }
        SafeRelease(arc);
    }
    D2D1_ROUNDED_RECT leftCup  = D2D1::RoundedRect(D2D1::RectF(cx - 11.2f, cy + 0.5f, cx - 6.6f, cy + 8.5f), 2.2f, 2.2f);
    D2D1_ROUNDED_RECT rightCup = D2D1::RoundedRect(D2D1::RectF(cx + 6.6f,  cy + 0.5f, cx + 11.2f, cy + 8.5f), 2.2f, 2.2f);
    rt->FillRoundedRectangle(leftCup, brush);
    rt->FillRoundedRectangle(rightCup, brush);
}

static void DrawEarbudVectorIcon(
    ID2D1RenderTarget* rt,
    IDWriteTextFormat* fmtLetter,
    float cx, float cy,
    bool isLeft,
    ID2D1Brush* iconBrush,
    ID2D1Brush* badgeBgBrush,
    ID2D1Brush* badgeTextBrush)
{
    float dir = isLeft ? 1.0f : -1.0f;
    float budX = cx - dir * 5.0f;
    float budY = cy - 4.5f;

    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(budX, budY), 5.2f, 4.2f), iconBrush);
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(budX + dir * 4.8f, budY - 0.5f), 2.3f, 2.7f), iconBrush);
    D2D1_ROUNDED_RECT stem = D2D1::RoundedRect(
        D2D1::RectF(budX - 2.6f - dir * 0.8f, budY + 1.5f, budX + 0.4f - dir * 0.8f, cy + 10.5f),
        1.5f, 1.5f);
    rt->FillRoundedRectangle(stem, iconBrush);

    float pillX = cx + dir * 6.5f;
    float pillY = cy + 4.5f;
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(pillX, pillY), 6.5f, 6.5f), badgeBgBrush);

    const wchar_t* letter = isLeft ? L"L" : L"R";
    D2D1_RECT_F rcText = D2D1::RectF(pillX - 7.0f, pillY - 7.0f, pillX + 7.0f, pillY + 7.0f);
    rt->DrawText(letter, 1, fmtLetter, rcText, badgeTextBrush);
}

static void DrawCaseVectorIcon(ID2D1RenderTarget* rt, float cx, float cy, ID2D1Brush* brush) {
    D2D1_ROUNDED_RECT box = D2D1::RoundedRect(
        D2D1::RectF(cx - 11.5f, cy - 8.5f, cx + 11.5f, cy + 8.5f), 6.5f, 6.5f);
    rt->DrawRoundedRectangle(box, brush, 1.75f);
    rt->DrawLine(D2D1::Point2F(cx - 11.0f, cy - 2.2f), D2D1::Point2F(cx + 11.0f, cy - 2.2f), brush, 1.35f);
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy + 2.8f), 1.45f, 1.45f), brush);
}

static void DrawPairEarbudsVectorIcon(ID2D1RenderTarget* rt, float cx, float cy, ID2D1Brush* brush) {
    // Left bud
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx - 5.2f, cy - 3.6f), 3.6f, 3.2f), brush);
    rt->FillRoundedRectangle(D2D1::RoundedRect(
        D2D1::RectF(cx - 7.0f, cy - 1.5f, cx - 4.4f, cy + 8.8f), 1.3f, 1.3f), brush);
    // Right bud
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx + 5.2f, cy - 3.6f), 3.6f, 3.2f), brush);
    rt->FillRoundedRectangle(D2D1::RoundedRect(
        D2D1::RectF(cx + 4.4f, cy - 1.5f, cx + 7.0f, cy + 8.8f), 1.3f, 1.3f), brush);
}

static void DrawKeyboardVectorIcon(ID2D1RenderTarget* rt, float cx, float cy, ID2D1Brush* brush) {
    D2D1_ROUNDED_RECT body = D2D1::RoundedRect(
        D2D1::RectF(cx - 12.5f, cy - 7.5f, cx + 12.5f, cy + 7.5f), 3.0f, 3.0f);
    rt->DrawRoundedRectangle(body, brush, 1.65f);

    // Top row keys (4 small squares)
    for (int i = 0; i < 4; ++i) {
        float kx = cx - 8.5f + i * 5.0f;
        rt->FillRoundedRectangle(D2D1::RoundedRect(
            D2D1::RectF(kx, cy - 4.0f, kx + 2.8f, cy - 1.5f), 0.7f, 0.7f), brush);
    }
    // Spacebar row
    rt->FillRoundedRectangle(D2D1::RoundedRect(
        D2D1::RectF(cx - 6.8f, cy + 1.4f, cx + 6.8f, cy + 3.8f), 1.0f, 1.0f), brush);
}

static void DrawGamepadVectorIcon(ID2D1RenderTarget* rt, ID2D1StrokeStyle* roundCap,
                                  float cx, float cy, ID2D1Brush* brush) {
    D2D1_ROUNDED_RECT body = D2D1::RoundedRect(
        D2D1::RectF(cx - 12.0f, cy - 7.2f, cx + 12.0f, cy + 7.2f), 6.2f, 6.2f);
    rt->DrawRoundedRectangle(body, brush, 1.7f);

    // D-pad (left)
    rt->DrawLine(D2D1::Point2F(cx - 7.5f, cy - 2.6f), D2D1::Point2F(cx - 7.5f, cy + 2.6f), brush, 1.6f, roundCap);
    rt->DrawLine(D2D1::Point2F(cx - 10.1f, cy), D2D1::Point2F(cx - 4.9f, cy), brush, 1.6f, roundCap);

    // Action buttons (right)
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx + 5.2f, cy + 1.5f), 1.5f, 1.5f), brush);
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx + 8.4f, cy - 1.5f), 1.5f, 1.5f), brush);
}

static void DrawLaptopVectorIcon(ID2D1RenderTarget* rt, ID2D1StrokeStyle* roundCap,
                                 float cx, float cy, ID2D1Brush* brush) {
    D2D1_ROUNDED_RECT screen = D2D1::RoundedRect(
        D2D1::RectF(cx - 9.5f, cy - 8.2f, cx + 9.5f, cy + 4.4f), 2.0f, 2.0f);
    rt->DrawRoundedRectangle(screen, brush, 1.65f);
    // Base deck line
    rt->DrawLine(D2D1::Point2F(cx - 12.8f, cy + 7.6f), D2D1::Point2F(cx + 12.8f, cy + 7.6f), brush, 2.0f, roundCap);
}

static void DrawGenericBatteryVectorIcon(ID2D1RenderTarget* rt, float cx, float cy, ID2D1Brush* brush) {
    D2D1_ROUNDED_RECT body = D2D1::RoundedRect(
        D2D1::RectF(cx - 11.2f, cy - 6.6f, cx + 8.6f, cy + 6.6f), 2.8f, 2.8f);
    rt->DrawRoundedRectangle(body, brush, 1.7f);
    D2D1_ROUNDED_RECT nub = D2D1::RoundedRect(
        D2D1::RectF(cx + 8.6f, cy - 2.8f, cx + 11.4f, cy + 2.8f), 1.1f, 1.1f);
    rt->FillRoundedRectangle(nub, brush);
    D2D1_ROUNDED_RECT bar = D2D1::RoundedRect(
        D2D1::RectF(cx - 8.0f, cy - 3.4f, cx + 2.2f, cy + 3.4f), 1.1f, 1.1f);
    rt->FillRoundedRectangle(bar, brush);
}

static void DrawPinIcon(ID2D1RenderTarget* rt, ID2D1StrokeStyle* roundCap, float cx, float cy, bool pinned, ID2D1Brush* brush) {
    D2D1_MATRIX_3X2_F oldTf;
    rt->GetTransform(&oldTf);
    if (!pinned) {
        rt->SetTransform(D2D1::Matrix3x2F::Rotation(38.0f, D2D1::Point2F(cx, cy)) * oldTf);
    }

    rt->DrawLine(D2D1::Point2F(cx - 3.2f, cy - 5.0f), D2D1::Point2F(cx + 3.2f, cy - 5.0f), brush, 1.55f, roundCap);
    D2D1_ROUNDED_RECT body = D2D1::RoundedRect(D2D1::RectF(cx - 2.3f, cy - 4.8f, cx + 2.3f, cy + 0.4f), 0.9f, 0.9f);
    if (pinned) {
        rt->FillRoundedRectangle(body, brush);
    } else {
        rt->DrawRoundedRectangle(body, brush, 1.35f);
    }
    rt->DrawLine(D2D1::Point2F(cx - 4.2f, cy + 0.8f), D2D1::Point2F(cx + 4.2f, cy + 0.8f), brush, 1.55f, roundCap);
    rt->DrawLine(D2D1::Point2F(cx, cy + 1.2f), D2D1::Point2F(cx, cy + 5.8f), brush, 1.5f, roundCap);

    rt->SetTransform(oldTf);
}

void BatteryFlyout::RenderAndPresent() {
    if (occluded_ || !hwnd_) return;
    if (!EnsureD2DResources() || !d2d_->dcRt) return;

    RECT winRc = {};
    if (!GetWindowRect(hwnd_, &winRc)) return;
    int wPx = std::max(1, (int)(winRc.right - winRc.left));
    int hPx = std::max(1, (int)(winRc.bottom - winRc.top));
    if (!EnsureDibSurface(wPx, hPx)) return;

    UINT dpi = GetDpiForWindow(hwnd_);
    if (dpi == 0) dpi = 96;
    d2d_->dcRt->SetDpi((float)dpi, (float)dpi);

    RECT bindRc = { 0, 0, wPx, hPx };
    if (FAILED(d2d_->dcRt->BindDC(d2d_->memDC, &bindRc))) return;

    ID2D1RenderTarget* rt = d2d_->dcRt;
    bool light = IsSystemLightTheme(false);
    float w = (float)wPx * 96.0f / (float)dpi;
    float h = (float)hPx * 96.0f / (float)dpi;

    // Linear opacity from 0% -> 0.02f (pure clear glass, hit-testable for clicks/drag) to 100% -> 1.00f (solid wall)
    float t = std::max(0.0f, std::min(1.0f, (float)opacity_pct_ / 100.0f));
    float cardAlpha = 0.02f + t * 0.98f;

    rt->BeginDraw();

    // Outside of rounded card corners is 100% transparent (0,0,0,0)
    rt->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

    D2D1_COLOR_F colCardBg    = light ? D2D1::ColorF(0.953f, 0.959f, 0.976f, cardAlpha)
                                      : D2D1::ColorF(0.098f, 0.106f, 0.132f, cardAlpha);
    D2D1_COLOR_F colPrimary   = light ? D2D1::ColorF(0.06f, 0.07f, 0.10f, 1.00f) : D2D1::ColorF(0.98f, 0.99f, 1.00f, 1.00f);
    D2D1_COLOR_F colSecondary = light ? D2D1::ColorF(0.24f, 0.26f, 0.32f, 1.00f) : D2D1::ColorF(0.78f, 0.82f, 0.88f, 1.00f);
    D2D1_COLOR_F colMuted     = light ? D2D1::ColorF(0.38f, 0.40f, 0.45f, 0.92f) : D2D1::ColorF(0.64f, 0.68f, 0.74f, 0.92f);
    D2D1_COLOR_F colTrack     = light ? D2D1::ColorF(0.00f, 0.00f, 0.00f, 0.16f) : D2D1::ColorF(1.00f, 1.00f, 1.00f, 0.20f);
    D2D1_COLOR_F colBadgeBg   = light ? D2D1::ColorF(0.08f, 0.09f, 0.12f, 0.14f) : D2D1::ColorF(1.00f, 1.00f, 1.00f, 0.18f);
    D2D1_COLOR_F colSep       = light ? D2D1::ColorF(0.00f, 0.00f, 0.00f, 0.12f) : D2D1::ColorF(1.00f, 1.00f, 1.00f, 0.14f);
    D2D1_COLOR_F colGlassEdge = light ? D2D1::ColorF(0.08f, 0.10f, 0.15f, 0.22f) : D2D1::ColorF(1.00f, 1.00f, 1.00f, 0.22f);
    D2D1_COLOR_F colGlassTop  = light ? D2D1::ColorF(1.00f, 1.00f, 1.00f, 0.65f) : D2D1::ColorF(1.00f, 1.00f, 1.00f, 0.34f);
    D2D1_COLOR_F colPinAccent = light ? D2D1::ColorF(0.00f, 0.46f, 0.88f, 1.00f) : D2D1::ColorF(0.38f, 0.78f, 1.00f, 1.00f);

    ID2D1SolidColorBrush* brCardBg = nullptr;
    ID2D1SolidColorBrush* brPrimary = nullptr;
    ID2D1SolidColorBrush* brSecondary = nullptr;
    ID2D1SolidColorBrush* brMuted = nullptr;
    ID2D1SolidColorBrush* brBadgeBg = nullptr;
    ID2D1SolidColorBrush* brSep = nullptr;
    ID2D1SolidColorBrush* brGlassEdge = nullptr;
    ID2D1SolidColorBrush* brGlassTop = nullptr;
    ID2D1SolidColorBrush* brPinAccent = nullptr;

    rt->CreateSolidColorBrush(colCardBg, &brCardBg);
    rt->CreateSolidColorBrush(colPrimary, &brPrimary);
    rt->CreateSolidColorBrush(colSecondary, &brSecondary);
    rt->CreateSolidColorBrush(colMuted, &brMuted);
    rt->CreateSolidColorBrush(colBadgeBg, &brBadgeBg);
    rt->CreateSolidColorBrush(colSep, &brSep);
    rt->CreateSolidColorBrush(colGlassEdge, &brGlassEdge);
    rt->CreateSolidColorBrush(colGlassTop, &brGlassTop);
    rt->CreateSolidColorBrush(colPinAccent, &brPinAccent);

    if (brCardBg && brPrimary && brSecondary && brMuted && brBadgeBg && brSep && brGlassEdge && brGlassTop && brPinAccent) {
        D2D1_ROUNDED_RECT cardRect = D2D1::RoundedRect(
            D2D1::RectF(0.5f, 0.5f, w - 0.5f, h - 0.5f),
            kCardCornerRadiusDip, kCardCornerRadiusDip);

        // Rounded card background with exact linear slider alpha (0.02f .. 1.00f)
        rt->FillRoundedRectangle(cardRect, brCardBg);

        // Translucent 1px glass border + subtle specular top rim so even at 0% it reads as a floating glass panel
        rt->DrawRoundedRectangle(cardRect, brGlassEdge, 1.0f);
        rt->DrawLine(D2D1::Point2F(11.0f, 0.75f), D2D1::Point2F(w - 11.0f, 0.75f), brGlassTop, 1.0f);

        D2D1_RECT_F rcTitle = D2D1::RectF(16.0f, 9.0f, (float)pin_hit_dip_.left - 6.0f, 33.0f);
        const wchar_t* titleStr = i18n::Tr(i18n::StrId::FlyoutTitle);
        rt->DrawText(titleStr, (UINT32)wcslen(titleStr), d2d_->fmtHeader, rcTitle, brPrimary);

        auto visibleDevices = BuildVisibleDevices(snap_, hidden_devices_);

        float pinCx = (pin_hit_dip_.left + pin_hit_dip_.right) * 0.5f;
        float pinCy = (pin_hit_dip_.top + pin_hit_dip_.bottom) * 0.5f;
        if (hover_pin_ || pinned_) {
            D2D1_COLOR_F pillCol = pinned_
                ? (light ? D2D1::ColorF(0.00f, 0.46f, 0.88f, 0.18f) : D2D1::ColorF(0.38f, 0.78f, 1.00f, 0.22f))
                : colBadgeBg;
            ID2D1SolidColorBrush* brPill = nullptr;
            if (SUCCEEDED(rt->CreateSolidColorBrush(pillCol, &brPill))) {
                rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(pinCx, pinCy), 11.5f, 11.5f), brPill);
                SafeRelease(brPill);
            }
        }
        ID2D1Brush* pinBr = pinned_ ? (ID2D1Brush*)brPinAccent : (hover_pin_ ? (ID2D1Brush*)brPrimary : (ID2D1Brush*)brSecondary);
        DrawPinIcon(rt, d2d_->roundCapStroke, pinCx, pinCy, pinned_, pinBr);

        float refCx = (refresh_hit_dip_.left + refresh_hit_dip_.right) * 0.5f;
        float refCy = (refresh_hit_dip_.top + refresh_hit_dip_.bottom) * 0.5f;
        if (hover_refresh_) {
            rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(refCx, refCy), 11.5f, 11.5f), brBadgeBg);
        }
        ID2D1Brush* refBr = hover_refresh_ ? brPrimary : brSecondary;
        ID2D1PathGeometry* refArc = nullptr;
        if (SUCCEEDED(d2d_->factory->CreatePathGeometry(&refArc))) {
            ID2D1GeometrySink* sink = nullptr;
            if (SUCCEEDED(refArc->Open(&sink))) {
                float r = 5.4f;
                float a0 = -0.8f;
                float a1 = 4.5f;
                D2D1_POINT_2F p0 = D2D1::Point2F(refCx + r * std::cos(a0), refCy + r * std::sin(a0));
                D2D1_POINT_2F p1 = D2D1::Point2F(refCx + r * std::cos(a1), refCy + r * std::sin(a1));
                sink->BeginFigure(p0, D2D1_FIGURE_BEGIN_HOLLOW);
                sink->AddArc(D2D1::ArcSegment(p1, D2D1::SizeF(r, r), 0.0f, D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_LARGE));
                sink->EndFigure(D2D1_FIGURE_END_OPEN);

                sink->BeginFigure(D2D1::Point2F(p1.x - 2.5f, p1.y + 1.8f), D2D1_FIGURE_BEGIN_HOLLOW);
                sink->AddLine(p1);
                sink->AddLine(D2D1::Point2F(p1.x + 2.3f, p1.y + 2.0f));
                sink->EndFigure(D2D1_FIGURE_END_OPEN);
                sink->Close();
                SafeRelease(sink);
                rt->DrawGeometry(refArc, refBr, 1.5f, d2d_->roundCapStroke);
            }
            SafeRelease(refArc);
        }

        rt->DrawLine(D2D1::Point2F(16.0f, 38.0f), D2D1::Point2F(w - 16.0f, 38.0f), brSep, 1.0f);

        if (visibleDevices.empty()) {
            const wchar_t* emptyMsg = !snap_.devices.empty()
                ? i18n::Tr(i18n::StrId::EmptyHidden)
                : i18n::Tr(i18n::StrId::EmptyNoDevices);
            D2D1_RECT_F rcEmpty = D2D1::RectF(16.0f, 52.0f, w - 16.0f, h - 22.0f);
            rt->DrawText(emptyMsg, (UINT32)wcslen(emptyMsg), d2d_->fmtSubLabel, rcEmpty, brSecondary);
        } else {
            float dummyW = 0.0f, dummyH = 0.0f;
            int cols = 1, rows = 1;
            ComputeDesiredSizeDip(dummyW, dummyH, cols, rows);

            const float ringRadius = 29.0f;
            const float ringStroke = 5.4f;
            const float marginX    = 14.0f;
            const int total        = static_cast<int>(visibleDevices.size());

            for (int idx = 0; idx < total; ++idx) {
                const BatteryDevice& d = *visibleDevices[static_cast<size_t>(idx)];
                int rowIdx = idx / cols;
                int colIdx = idx % cols;
                int itemsInThisRow = std::min(cols, total - rowIdx * cols);
                float colW = (w - 2.0f * marginX) / (float)itemsInThisRow;
                float cx = marginX + colW * ((float)colIdx + 0.5f);

                float rowTop = kFlyoutHeaderDip + rowIdx * kFlyoutRowHeightDip;
                float ringCy = rowTop + 40.0f; // 84.0f for row 0

                bool activeVisual = IsDeviceVisuallyActive(d);
                bool caseChargingBlind = (d.category == DeviceCategory::ChargingCase && d.isCharging && !d.live);
                int ringPct = caseChargingBlind ? 100 : d.percent;
                D2D1_COLOR_F arcCol = PickDeviceRingColor(d, light);
                DrawProgressRing(d2d_->factory, rt, d2d_->roundCapStroke, cx, ringCy, ringRadius, ringStroke, ringPct, colTrack, arcCol);

                ID2D1Brush* iconBrush = activeVisual ? brPrimary : brMuted;
                switch (d.category) {
                case DeviceCategory::Mouse:
                    DrawMouseVectorIcon(rt, cx, ringCy, iconBrush);
                    break;
                case DeviceCategory::Keyboard:
                    DrawKeyboardVectorIcon(rt, cx, ringCy, iconBrush);
                    break;
                case DeviceCategory::Headphones:
                    DrawGenericHeadphonesIcon(d2d_->factory, rt, d2d_->roundCapStroke, cx, ringCy, iconBrush);
                    break;
                case DeviceCategory::Earbuds:
                    if (d.isTwsChild && (d.twsRole == L'L' || d.twsRole == L'R')) {
                        DrawEarbudVectorIcon(rt, d2d_->fmtEarLetter, cx, ringCy, d.twsRole == L'L', iconBrush, brBadgeBg, iconBrush);
                    } else {
                        DrawPairEarbudsVectorIcon(rt, cx, ringCy, iconBrush);
                    }
                    break;
                case DeviceCategory::ChargingCase:
                    DrawCaseVectorIcon(rt, cx, ringCy, iconBrush);
                    break;
                case DeviceCategory::Gamepad:
                    DrawGamepadVectorIcon(rt, d2d_->roundCapStroke, cx, ringCy, iconBrush);
                    break;
                case DeviceCategory::Laptop:
                    DrawLaptopVectorIcon(rt, d2d_->roundCapStroke, cx, ringCy, iconBrush);
                    break;
                default:
                    DrawGenericBatteryVectorIcon(rt, cx, ringCy, iconBrush);
                    break;
                }

                if (activeVisual && d.isCharging) {
                    DrawChargingBoltBadge(d2d_->factory, rt, cx, ringCy - ringRadius, light);
                }

                D2D1_RECT_F rcPct = D2D1::RectF(cx - colW * 0.5f + 2.0f, rowTop + 77.0f, cx + colW * 0.5f - 2.0f, rowTop + 100.0f);
                if (caseChargingBlind) {
                    const wchar_t* chgStr = i18n::Tr(i18n::StrId::StatusCharging);
                    IDWriteTextFormat* chgFmt = d2d_->fmtCharging ? d2d_->fmtCharging : d2d_->fmtSubLabel;
                    rt->DrawText(chgStr, (UINT32)wcslen(chgStr), chgFmt, rcPct, brPrimary);
                } else {
                    wchar_t pctBuf[16] = L"--";
                    if (d.percent >= 0 && d.percent <= 100) {
                        swprintf_s(pctBuf, L"%d%%", d.percent);
                    }
                    rt->DrawText(pctBuf, (UINT32)wcslen(pctBuf), d2d_->fmtPct, rcPct, activeVisual ? brPrimary : brMuted);
                }

                std::wstring labelStr;
                bool hasCustomAlias = (!d.displayName.empty() && d.displayName != d.name);
                if (d.isTwsChild && !hasCustomAlias) {
                    if (d.twsRole == L'L')      labelStr = i18n::Tr(i18n::StrId::TwsLeft);
                    else if (d.twsRole == L'R') labelStr = i18n::Tr(i18n::StrId::TwsRight);
                    else if (d.twsRole == L'C') labelStr = i18n::Tr(i18n::StrId::TwsCase);
                    else                        labelStr = d.EffectiveName();
                } else {
                    labelStr = d.EffectiveName();
                }
                if (labelStr.empty()) labelStr = i18n::Tr(i18n::StrId::GenericDevice);

                wchar_t microBuf[64] = {};
                if (d.voltageMv > 0) {
                    if (!d.live && d.sleeping) {
                        swprintf_s(microBuf, L"%.2fV · %ls", d.voltageMv / 1000.0, i18n::Tr(i18n::StrId::StatusSleep));
                    } else {
                        swprintf_s(microBuf, L"%.2fV", d.voltageMv / 1000.0);
                    }
                } else if (d.category == DeviceCategory::ChargingCase) {
                    if (!activeVisual) {
                        wcsncpy_s(microBuf, i18n::Tr(i18n::StrId::StatusClosed), _TRUNCATE);
                    }
                } else if (d.isTwsChild && !d.live && d.percent >= 0) {
                    wcsncpy_s(microBuf, i18n::Tr(i18n::StrId::StatusInCase), _TRUNCATE);
                } else if (d.sleeping) {
                    wcsncpy_s(microBuf, i18n::Tr(i18n::StrId::StatusSleep), _TRUNCATE);
                } else if (d.wired) {
                    wcsncpy_s(microBuf, i18n::Tr(i18n::StrId::StatusUsb), _TRUNCATE);
                } else if (!d.connected) {
                    wcsncpy_s(microBuf, i18n::Tr(i18n::StrId::StatusDisconnected), _TRUNCATE);
                }

                D2D1_RECT_F rcLabel = D2D1::RectF(cx - colW * 0.5f + 3.0f, rowTop + 100.0f, cx + colW * 0.5f - 3.0f, rowTop + 118.0f);
                rt->DrawText(labelStr.c_str(), (UINT32)labelStr.size(), d2d_->fmtSubLabel, rcLabel, activeVisual ? brSecondary : brMuted);

                if (microBuf[0] != L'\0') {
                    D2D1_RECT_F rcMicro = D2D1::RectF(cx - colW * 0.5f + 3.0f, rowTop + 117.0f, cx + colW * 0.5f - 3.0f, rowTop + 134.0f);
                    rt->DrawText(microBuf, (UINT32)wcslen(microBuf), d2d_->fmtSubMicro, rcMicro, brMuted);
                }
            }
        }
    }

    SafeRelease(brCardBg);
    SafeRelease(brPrimary);
    SafeRelease(brSecondary);
    SafeRelease(brMuted);
    SafeRelease(brBadgeBg);
    SafeRelease(brSep);
    SafeRelease(brGlassEdge);
    SafeRelease(brGlassTop);
    SafeRelease(brPinAccent);

    HRESULT hr = rt->EndDraw();
    if (SUCCEEDED(hr)) {
        POINT ptDst = { winRc.left, winRc.top };
        SIZE  szWnd = { wPx, hPx };
        POINT ptSrc = { 0, 0 };
        BLENDFUNCTION bf = {};
        bf.BlendOp = AC_SRC_OVER;
        bf.BlendFlags = 0;
        bf.SourceConstantAlpha = 255;
        bf.AlphaFormat = AC_SRC_ALPHA;

        HDC screenDC = GetDC(nullptr);
        UpdateLayeredWindow(hwnd_, screenDC, &ptDst, &szWnd, d2d_->memDC, &ptSrc, 0, &bf, ULW_ALPHA);
        ReleaseDC(nullptr, screenDC);
    } else if (hr == D2DERR_RECREATE_TARGET) {
        DiscardD2DRenderTarget();
    }
}

LRESULT CALLBACK BatteryFlyout::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    BatteryFlyout* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<BatteryFlyout*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        self->hwnd_ = hwnd;
    } else {
        self = reinterpret_cast<BatteryFlyout*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }

    if (self) return self->HandleMessage(msg, wParam, lParam);
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT BatteryFlyout::HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_PAINT:
        ValidateRect(hwnd_, nullptr);
        return 0;

    case WM_ERASEBKGND:
        return 1;

    case WM_SIZE:
        if (IsVisible() && !occluded_) {
            RenderAndPresent();
        }
        return 0;

    case WM_DPICHANGED: {
        auto* suggested = reinterpret_cast<RECT*>(lParam);
        SetWindowPos(hwnd_, nullptr, suggested->left, suggested->top,
            suggested->right - suggested->left, suggested->bottom - suggested->top,
            SWP_NOZORDER | SWP_NOACTIVATE);
        if (IsVisible() && !occluded_) {
            RenderAndPresent();
        }
        return 0;
    }

    case WM_MOUSEACTIVATE:
        if (pinned_ && behind_windows_) {
            return MA_NOACTIVATE;
        }
        break;

    case WM_WINDOWPOSCHANGING:
        if (pinned_ && behind_windows_ && !desktop_foreground_lift_) {
            auto* wp = reinterpret_cast<WINDOWPOS*>(lParam);
            if (!(wp->flags & SWP_NOZORDER)) {
                wp->hwndInsertAfter = HWND_BOTTOM;
            }
            wp->flags |= SWP_NOACTIVATE;
        }
        return 0;

    case WM_ACTIVATE:
        if (LOWORD(wParam) == WA_INACTIVE && !pinned_) {
            HWND hNew = reinterpret_cast<HWND>(lParam);
            DWORD newPid = 0;
            if (hNew) GetWindowThreadProcessId(hNew, &newPid);
            bool goingToOwnApp = (hNew != nullptr && preview_open_ && newPid == GetCurrentProcessId());
            if (!goingToOwnApp) {
                last_deactivate_tick_ = GetTickCount();
                Hide();
            }
        }
        return 0;

    case WM_KEYDOWN:
        if (wParam == VK_ESCAPE && !pinned_) {
            Hide();
            return 0;
        }
        break;

    case WM_TIMER:
        if (wParam == TIMER_OCCLUSION) {
            UpdateOcclusionAndDesktopVisibility();
            return 0;
        }
        break;

    case WM_MOUSEMOVE: {
        UINT dpi = GetDpiForWindow(hwnd_);
        if (dpi == 0) dpi = 96;
        float scale = dpi / 96.0f;
        float dipX = GET_X_LPARAM(lParam) / scale;
        float dipY = GET_Y_LPARAM(lParam) / scale;

        bool inRef = (dipX >= refresh_hit_dip_.left && dipX <= refresh_hit_dip_.right &&
                      dipY >= refresh_hit_dip_.top  && dipY <= refresh_hit_dip_.bottom);
        bool inPin = (dipX >= pin_hit_dip_.left && dipX <= pin_hit_dip_.right &&
                      dipY >= pin_hit_dip_.top  && dipY <= pin_hit_dip_.bottom);

        if (inRef != hover_refresh_ || inPin != hover_pin_) {
            hover_refresh_ = inRef;
            hover_pin_ = inPin;
            TRACKMOUSEEVENT tme = { sizeof(tme), TME_LEAVE, hwnd_, 0 };
            TrackMouseEvent(&tme);
            if (!occluded_) RenderAndPresent();
        }
        return 0;
    }

    case WM_MOUSELEAVE:
        if (hover_refresh_ || hover_pin_) {
            hover_refresh_ = false;
            hover_pin_ = false;
            if (!occluded_) RenderAndPresent();
        }
        return 0;

    case WM_LBUTTONDOWN: {
        UINT dpi = GetDpiForWindow(hwnd_);
        if (dpi == 0) dpi = 96;
        float scale = dpi / 96.0f;
        float dipX = GET_X_LPARAM(lParam) / scale;
        float dipY = GET_Y_LPARAM(lParam) / scale;

        bool inRef = (dipX >= refresh_hit_dip_.left && dipX <= refresh_hit_dip_.right &&
                      dipY >= refresh_hit_dip_.top  && dipY <= refresh_hit_dip_.bottom);
        bool inPin = (dipX >= pin_hit_dip_.left && dipX <= pin_hit_dip_.right &&
                      dipY >= pin_hit_dip_.top  && dipY <= pin_hit_dip_.bottom);

        if (pinned_ && !inRef && !inPin) {
            ReleaseCapture();
            SendMessageW(hwnd_, WM_NCLBUTTONDOWN, HTCAPTION, 0);
            return 0;
        }
        return 0;
    }

    case WM_EXITSIZEMOVE:
        if (pinned_) {
            RECT rc = {};
            if (GetWindowRect(hwnd_, &rc)) {
                saved_x_ = rc.left;
                saved_y_ = rc.top;
                if (owner_hwnd_) {
                    PostMessageW(owner_hwnd_, WM_APP_WIDGET_MOVED, (WPARAM)rc.left, (LPARAM)rc.top);
                }
            }
            if (behind_windows_ && !desktop_foreground_lift_) {
                SetWindowPos(hwnd_, HWND_BOTTOM, 0, 0, 0, 0,
                    SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            }
        }
        return 0;

    case WM_LBUTTONUP: {
        UINT dpi = GetDpiForWindow(hwnd_);
        if (dpi == 0) dpi = 96;
        float scale = dpi / 96.0f;
        float dipX = GET_X_LPARAM(lParam) / scale;
        float dipY = GET_Y_LPARAM(lParam) / scale;

        if (dipX >= refresh_hit_dip_.left && dipX <= refresh_hit_dip_.right &&
            dipY >= refresh_hit_dip_.top  && dipY <= refresh_hit_dip_.bottom) {
            if (owner_hwnd_) PostMessageW(owner_hwnd_, WM_APP_REQUEST_REFRESH, 0, 0);
            return 0;
        }
        if (dipX >= pin_hit_dip_.left && dipX <= pin_hit_dip_.right &&
            dipY >= pin_hit_dip_.top  && dipY <= pin_hit_dip_.bottom) {
            if (owner_hwnd_) PostMessageW(owner_hwnd_, WM_APP_TOGGLE_PIN, 0, 0);
            return 0;
        }
        return 0;
    }

    case WM_RBUTTONUP: {
        POINT pt = {};
        GetCursorPos(&pt);
        if (owner_hwnd_) {
            PostMessageW(owner_hwnd_, WM_APP_SHOW_CONTEXT_MENU, (WPARAM)pt.x, (LPARAM)pt.y);
        }
        return 0;
    }
    }
    return DefWindowProcW(hwnd_, msg, wParam, lParam);
}
