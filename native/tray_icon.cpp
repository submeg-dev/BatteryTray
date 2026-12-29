#include "tray_icon.h"
#include <d2d1.h>
#include <dwrite.h>
#include <wincodec.h>
#include <algorithm>
#include <cmath>
#include <cstdio>

#pragma comment(lib, "d2d1.lib")
#pragma comment(lib, "dwrite.lib")
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "ole32.lib")

namespace {

template <typename T>
void SafeRelease(T*& p) {
    if (p) {
        p->Release();
        p = nullptr;
    }
}

struct TrayD2DFactories {
    ID2D1Factory* d2d = nullptr;
    IDWriteFactory* dwrite = nullptr;
    IWICImagingFactory* wic = nullptr;

    bool Ensure() {
        if (!d2d) {
            D2D1_FACTORY_OPTIONS opts = {};
            if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory), &opts, (void**)&d2d)))
                return false;
        }
        if (!dwrite) {
            if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), (IUnknown**)&dwrite)))
                return false;
        }
        if (!wic) {
            if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                __uuidof(IWICImagingFactory), (void**)&wic))) {
                return false;
            }
        }
        return true;
    }

    void Shutdown() {
        SafeRelease(wic);
        SafeRelease(dwrite);
        SafeRelease(d2d);
    }

    ~TrayD2DFactories() {
        Shutdown();
    }
};

static TrayD2DFactories g_factories;

static int GetNativeTrayIconSize(UINT dpi) {
    if (dpi == 0) dpi = GetDpiForSystem();
    if (dpi == 0) dpi = 96;

    using GetSystemMetricsForDpiFn = int(WINAPI*)(int, UINT);
    static auto fn = reinterpret_cast<GetSystemMetricsForDpiFn>(
        GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetSystemMetricsForDpi"));

    int sz = fn ? fn(SM_CXSMICON, dpi) : GetSystemMetrics(SM_CXSMICON);
    if (sz < 16) sz = 16;
    if (sz > 64) sz = 64;
    return sz;
}

static HICON CreateIconFromWicBitmap(IWICBitmap* wicBmp, int size) {
    BITMAPV5HEADER bi = {};
    bi.bV5Size = sizeof(bi);
    bi.bV5Width = size;
    bi.bV5Height = -size; // top-down
    bi.bV5Planes = 1;
    bi.bV5BitCount = 32;
    bi.bV5Compression = BI_BITFIELDS;
    bi.bV5RedMask   = 0x00FF0000;
    bi.bV5GreenMask = 0x0000FF00;
    bi.bV5BlueMask  = 0x000000FF;
    bi.bV5AlphaMask = 0xFF000000;

    HDC hdc = GetDC(nullptr);
    void* bits = nullptr;
    HBITMAP hColor = CreateDIBSection(hdc, reinterpret_cast<BITMAPINFO*>(&bi), DIB_RGB_COLORS, &bits, nullptr, 0);
    ReleaseDC(nullptr, hdc);
    if (!hColor || !bits) {
        if (hColor) DeleteObject(hColor);
        return nullptr;
    }

    UINT stride = (UINT)(size * 4);
    UINT bufSize = stride * (UINT)size;
    HRESULT hr = wicBmp->CopyPixels(nullptr, stride, bufSize, static_cast<BYTE*>(bits));
    if (FAILED(hr)) {
        DeleteObject(hColor);
        return nullptr;
    }

    HBITMAP hMask = CreateBitmap(size, size, 1, 1, nullptr);
    ICONINFO ii = {};
    ii.fIcon = TRUE;
    ii.hbmMask = hMask;
    ii.hbmColor = hColor;
    HICON hIcon = CreateIconIndirect(&ii);

    DeleteObject(hColor);
    DeleteObject(hMask);
    return hIcon;
}

static void PickIconColors(int pct, ItemVisualState state, bool lightTaskbar,
                           D2D1_COLOR_F& outText, D2D1_COLOR_F& outBar, D2D1_COLOR_F& outTrack) {
    outTrack = lightTaskbar ? D2D1::ColorF(0.08f, 0.09f, 0.12f, 0.35f)
                            : D2D1::ColorF(1.00f, 1.00f, 1.00f, 0.35f);

    if (state == ItemVisualState::Unknown || state == ItemVisualState::Cached || pct < 1) {
        if (lightTaskbar) {
            outText = D2D1::ColorF(0.38f, 0.40f, 0.44f, 0.94f);
            outBar  = D2D1::ColorF(0.46f, 0.48f, 0.52f, 0.85f);
        } else {
            outText = D2D1::ColorF(0.66f, 0.68f, 0.73f, 0.94f);
            outBar  = D2D1::ColorF(0.56f, 0.59f, 0.65f, 0.85f);
        }
        return;
    }

    if (state == ItemVisualState::Charging) {
        if (lightTaskbar) {
            outText = D2D1::ColorF(0.07f, 0.60f, 0.24f, 1.0f);
            outBar  = D2D1::ColorF(0.09f, 0.66f, 0.28f, 1.0f);
        } else {
            outText = D2D1::ColorF(0.24f, 0.90f, 0.43f, 1.0f);
            outBar  = D2D1::ColorF(0.24f, 0.90f, 0.43f, 1.0f);
        }
        return;
    }

    if (pct < 15) {
        if (lightTaskbar) {
            outText = D2D1::ColorF(0.86f, 0.15f, 0.15f, 1.0f);
            outBar  = D2D1::ColorF(0.86f, 0.15f, 0.15f, 1.0f);
        } else {
            outText = D2D1::ColorF(1.00f, 0.29f, 0.25f, 1.0f);
            outBar  = D2D1::ColorF(1.00f, 0.29f, 0.25f, 1.0f);
        }
        return;
    }

    if (pct <= 30) {
        if (lightTaskbar) {
            outText = D2D1::ColorF(0.85f, 0.46f, 0.02f, 1.0f);
            outBar  = D2D1::ColorF(0.88f, 0.49f, 0.03f, 1.0f);
        } else {
            outText = D2D1::ColorF(1.00f, 0.65f, 0.06f, 1.0f);
            outBar  = D2D1::ColorF(1.00f, 0.65f, 0.06f, 1.0f);
        }
        return;
    }

    if (lightTaskbar) {
        outText = D2D1::ColorF(0.06f, 0.07f, 0.09f, 1.0f);
        outBar  = D2D1::ColorF(0.10f, 0.68f, 0.28f, 1.0f);
    } else {
        outText = D2D1::ColorF(1.00f, 1.00f, 1.00f, 1.0f);
        outBar  = D2D1::ColorF(0.22f, 0.88f, 0.41f, 1.0f);
    }
}

static IDWriteTextFormat* CreateTrayTextFormat(float fontSizePx, bool condensed) {
    if (!g_factories.dwrite) return nullptr;

    IDWriteTextFormat* fmt = nullptr;
    DWRITE_FONT_STRETCH stretch = condensed ? DWRITE_FONT_STRETCH_CONDENSED : DWRITE_FONT_STRETCH_NORMAL;

    static const wchar_t* kFamilies[] = {
        L"Segoe UI Variable Text",
        L"Segoe UI Variable Small",
        L"Segoe UI"
    };
    for (const wchar_t* fam : kFamilies) {
        if (SUCCEEDED(g_factories.dwrite->CreateTextFormat(
                fam, nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_FONT_STYLE_NORMAL,
                stretch, fontSizePx, L"es-ES", &fmt)) && fmt) {
            fmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            fmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
            fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            return fmt;
        }
    }
    return nullptr;
}

} // namespace

HICON RenderNumericTrayIcon(TrayDeviceKind kind, int percentage, ItemVisualState state, bool lightTaskbar, UINT dpi) {
    (void)kind;
    if (!g_factories.Ensure()) return nullptr;

    int size = GetNativeTrayIconSize(dpi);
    float s = (float)size;

    IWICBitmap* wicBmp = nullptr;
    if (FAILED(g_factories.wic->CreateBitmap((UINT)size, (UINT)size, GUID_WICPixelFormat32bppPBGRA,
        WICBitmapCacheOnDemand, &wicBmp))) {
        return nullptr;
    }

    D2D1_RENDER_TARGET_PROPERTIES rtProps = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_SOFTWARE,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        96.0f, 96.0f);

    ID2D1RenderTarget* rt = nullptr;
    if (FAILED(g_factories.d2d->CreateWicBitmapRenderTarget(wicBmp, rtProps, &rt))) {
        SafeRelease(wicBmp);
        return nullptr;
    }

    rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);

    D2D1_COLOR_F colText, colBar, colTrack;
    PickIconColors(percentage, state, lightTaskbar, colText, colBar, colTrack);

    ID2D1SolidColorBrush* brText = nullptr;
    ID2D1SolidColorBrush* brBar = nullptr;
    ID2D1SolidColorBrush* brTrack = nullptr;
    rt->CreateSolidColorBrush(colText, &brText);
    rt->CreateSolidColorBrush(colBar, &brBar);
    rt->CreateSolidColorBrush(colTrack, &brTrack);

    wchar_t textBuf[8] = L"--";
    bool isThreeDigits = false;
    if (percentage >= 100 && state != ItemVisualState::Unknown) {
        wcscpy_s(textBuf, L"100");
        isThreeDigits = true;
    } else if (percentage >= 1 && state != ItemVisualState::Unknown) {
        swprintf_s(textBuf, L"%d", percentage);
    }

    // Sweet-spot SemiBold sizing: 0.88f * s for 1-2 digits, 0.68f * s condensed for "100"
    float fontSize = isThreeDigits ? (s * 0.68f) : (s * 0.88f);
    UINT32 textLen = (UINT32)wcslen(textBuf);
    float boxW = s * 3.0f;
    float boxH = s * 3.0f;
    bool useGdiHinting = (size <= 20);

    IDWriteTextFormat* fmt = CreateTrayTextFormat(fontSize, isThreeDigits);
    IDWriteTextLayout* layout = nullptr;
    if (fmt) {
        if (useGdiHinting) {
            g_factories.dwrite->CreateGdiCompatibleTextLayout(
                textBuf, textLen, fmt, boxW, boxH, 1.0f, nullptr, FALSE, &layout);
        } else {
            g_factories.dwrite->CreateTextLayout(textBuf, textLen, fmt, boxW, boxH, &layout);
        }
    }

    // Clean 2px bottom bar pinned to the bottom edge with 1-2px breathing room below digits
    float barH      = (size >= 30) ? 3.0f : 2.0f;
    float barBottom = s;
    float barTop    = barBottom - barH;
    float gapY      = (size <= 20) ? 1.5f : 2.0f;

    float inkCx = boxW * 0.5f;
    float inkCy = fontSize * 0.70f;
    float inkW  = s * 0.85f;
    float inkH  = fontSize * 0.70f;

    DWRITE_OVERHANG_METRICS oh = {};
    if (layout && SUCCEEDED(layout->GetOverhangMetrics(&oh))) {
        float inkLeft   = -oh.left;
        float inkRight  = boxW + oh.right;
        float inkTop    = -oh.top;
        float inkBottom = boxH + oh.bottom;
        inkW  = std::max(1.0f, inkRight - inkLeft);
        inkH  = std::max(1.0f, inkBottom - inkTop);
        inkCx = (inkLeft + inkRight) * 0.5f;
        inkCy = (inkTop + inkBottom) * 0.5f;
    }

    float availW = s - 0.2f;
    float availH = std::max(6.0f, barTop - gapY);
    float scaleX = (inkW > availW) ? (availW / inkW) : 1.0f;
    float scaleY = (inkH > availH) ? (availH / inkH) : 1.0f;
    if (scaleX < scaleY * 0.80f) {
        scaleY = scaleX / 0.80f;
    }

    float effInkH  = inkH * scaleY;
    float targetCy = std::max(effInkH * 0.5f, (barTop - gapY) * 0.5f);

    rt->BeginDraw();
    rt->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

    if (layout && brText) {
        if (useGdiHinting && std::fabs(scaleX - 1.0f) < 0.005f && std::fabs(scaleY - 1.0f) < 0.005f) {
            // Exact integer origin preserves GDI_CLASSIC pixel-grid hinting at 16x16 / 20x20
            float drawX = std::round(s * 0.5f - inkCx);
            float drawY = std::round(targetCy - inkCy);
            rt->DrawTextLayout(D2D1::Point2F(drawX, drawY), layout, brText);
        } else {
            D2D1_MATRIX_3X2_F tf =
                D2D1::Matrix3x2F::Translation(-inkCx, -inkCy) *
                D2D1::Matrix3x2F::Scale(scaleX, scaleY) *
                D2D1::Matrix3x2F::Translation(s * 0.5f, targetCy);
            rt->SetTransform(tf);
            rt->DrawTextLayout(D2D1::Point2F(0.0f, 0.0f), layout, brText);
            rt->SetTransform(D2D1::Matrix3x2F::Identity());
        }
    }

    if (brBar && brTrack) {
        float barRadius = barH * 0.5f;
        float barStartX = 0.5f;
        float barEndX   = s - 0.5f;
        float barTotalW = std::max(4.0f, barEndX - barStartX);

        D2D1_ROUNDED_RECT trackRect = D2D1::RoundedRect(
            D2D1::RectF(barStartX, barTop, barStartX + barTotalW, barBottom),
            barRadius, barRadius);
        rt->FillRoundedRectangle(trackRect, brTrack);

        if (percentage >= 1 && state != ItemVisualState::Unknown) {
            float frac  = std::max(0.10f, std::min(1.0f, percentage / 100.0f));
            float fillW = std::max(barH, std::round(barTotalW * frac));
            D2D1_ROUNDED_RECT fillRect = D2D1::RoundedRect(
                D2D1::RectF(barStartX, barTop, std::min(barEndX, barStartX + fillW), barBottom),
                barRadius, barRadius);
            rt->FillRoundedRectangle(fillRect, brBar);
        }
    }

    rt->EndDraw();

    SafeRelease(layout);
    SafeRelease(fmt);
    SafeRelease(brText);
    SafeRelease(brBar);
    SafeRelease(brTrack);
    SafeRelease(rt);

    HICON hIcon = CreateIconFromWicBitmap(wicBmp, size);
    SafeRelease(wicBmp);
    return hIcon;
}

HICON RenderMinimalistTrayIcon(int worstActivePct, bool anyActive, bool anyCharging, bool lightTaskbar, UINT dpi) {
    if (!g_factories.Ensure()) return nullptr;

    int size = GetNativeTrayIconSize(dpi);
    float s = (float)size;

    IWICBitmap* wicBmp = nullptr;
    if (FAILED(g_factories.wic->CreateBitmap((UINT)size, (UINT)size, GUID_WICPixelFormat32bppPBGRA,
        WICBitmapCacheOnDemand, &wicBmp))) {
        return nullptr;
    }

    D2D1_RENDER_TARGET_PROPERTIES rtProps = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_SOFTWARE,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        96.0f, 96.0f);

    ID2D1RenderTarget* rt = nullptr;
    if (FAILED(g_factories.d2d->CreateWicBitmapRenderTarget(wicBmp, rtProps, &rt))) {
        SafeRelease(wicBmp);
        return nullptr;
    }

    rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

    // Pure white (#FFFFFF) outline on dark taskbar, crisp dark on light taskbar
    D2D1_COLOR_F borderCol = lightTaskbar ? D2D1::ColorF(0.06f, 0.07f, 0.09f, 1.0f)
                                          : D2D1::ColorF(1.00f, 1.00f, 1.00f, 1.0f);
    if (!anyActive) {
        borderCol = lightTaskbar ? D2D1::ColorF(0.42f, 0.44f, 0.48f, 0.90f)
                                 : D2D1::ColorF(0.66f, 0.69f, 0.74f, 0.92f);
    }

    D2D1_COLOR_F fillCol;
    if (!anyActive || worstActivePct < 1) {
        fillCol = lightTaskbar ? D2D1::ColorF(0.46f, 0.48f, 0.53f, 0.78f)
                               : D2D1::ColorF(0.62f, 0.65f, 0.71f, 0.78f);
    } else if (anyCharging || worstActivePct > 30) {
        fillCol = lightTaskbar ? D2D1::ColorF(0.08f, 0.68f, 0.28f, 1.0f)
                               : D2D1::ColorF(0.22f, 0.90f, 0.44f, 1.0f);
    } else if (worstActivePct >= 15) {
        fillCol = lightTaskbar ? D2D1::ColorF(0.88f, 0.49f, 0.03f, 1.0f)
                               : D2D1::ColorF(1.00f, 0.65f, 0.06f, 1.0f);
    } else {
        fillCol = lightTaskbar ? D2D1::ColorF(0.86f, 0.15f, 0.15f, 1.0f)
                               : D2D1::ColorF(1.00f, 0.28f, 0.24f, 1.0f);
    }

    ID2D1SolidColorBrush* brBorder = nullptr;
    ID2D1SolidColorBrush* brFill = nullptr;
    rt->CreateSolidColorBrush(borderCol, &brBorder);
    rt->CreateSolidColorBrush(fillCol, &brFill);

    rt->BeginDraw();
    rt->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

    if (brBorder && brFill) {
        // 1. Crisp integer stroke width
        float stroke = (size <= 20) ? 1.0f : ((size <= 36) ? 2.0f : 3.0f);
        float half   = stroke * 0.5f;

        // 2. Balanced horizontal proportion (14x10 body + 2x4 rounded terminal in 16x16)
        float nubW  = std::max(2.0f, std::round(s * 0.125f));
        float left  = 0.0f;
        float right = s - nubW;

        int bodyHInt = (int)std::round(s * 0.625f);
        if (((size - bodyHInt) & 1) != 0) {
            bodyHInt += (bodyHInt < (int)(s * 0.625f + 0.5f)) ? 1 : -1;
            if (((size - bodyHInt) & 1) != 0) bodyHInt += 1;
        }
        bodyHInt = std::max(6, std::min(size - 2, bodyHInt));
        float bodyH  = (float)bodyHInt;
        float top    = (s - bodyH) * 0.5f;
        float bottom = top + bodyH;

        // 3. Pure white rounded outer frame with exact pixel-snapped straight edges
        float radius = std::max(2.0f, s * 0.125f);
        D2D1_ROUNDED_RECT body = D2D1::RoundedRect(
            D2D1::RectF(left + half, top + half, right - half, bottom - half),
            radius, radius);
        rt->DrawRoundedRectangle(body, brBorder, stroke);

        // 4. Rounded right positive terminal cap centered with exact vertical parity
        int nubHInt = std::max(2, (int)std::round(bodyH * 0.40f));
        if (((size - nubHInt) & 1) != 0) {
            nubHInt += (nubHInt <= (int)(bodyH * 0.40f)) ? 1 : -1;
            if (((size - nubHInt) & 1) != 0) nubHInt += 1;
        }
        nubHInt = std::max(2, std::min(bodyHInt - 2, nubHInt));
        float nubH   = (float)nubHInt;
        float nubTop = (s - nubH) * 0.5f;
        float nubR   = nubW * 0.45f;
        D2D1_ROUNDED_RECT nubRect = D2D1::RoundedRect(
            D2D1::RectF(right - 0.5f, nubTop, s, nubTop + nubH),
            nubR, nubR);
        rt->FillRoundedRectangle(nubRect, brBorder);

        // 5. Vibrant, generous inner charge block (10x6px usable in 16x16)
        float gap    = std::max(1.0f, std::round(s / 16.0f));
        float inL    = left + stroke + gap;
        float inR    = right - stroke - gap;
        float inT    = top + stroke + gap;
        float inB    = bottom - stroke - gap;
        float innerW = std::max(2.0f, inR - inL);
        float innerH = std::max(2.0f, inB - inT);

        int pct     = (worstActivePct >= 1 && worstActivePct <= 100) ? worstActivePct : 45;
        float minW  = std::max(2.0f, std::round(s * 0.125f));
        float fillW = (pct >= 100)
            ? innerW
            : std::max(minW, std::min(innerW, std::round(innerW * ((float)pct / 100.0f))));

        float fillR = std::min(0.75f * (s / 16.0f), std::min(fillW * 0.45f, innerH * 0.45f));
        D2D1_ROUNDED_RECT fillRect = D2D1::RoundedRect(
            D2D1::RectF(inL, inT, inL + fillW, inB),
            fillR, fillR);
        rt->FillRoundedRectangle(fillRect, brFill);
    }

    rt->EndDraw();

    SafeRelease(brBorder);
    SafeRelease(brFill);
    SafeRelease(rt);

    HICON hIcon = CreateIconFromWicBitmap(wicBmp, size);
    SafeRelease(wicBmp);
    return hIcon;
}

void ShutdownTrayIconResources() {
    g_factories.Shutdown();
}
