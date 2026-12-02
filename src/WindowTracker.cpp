#include "WindowTracker.h"

#include <dwmapi.h>

namespace {

constexpr int kMaxTrackedWindows = 8;
constexpr int kMaxOccluders = 48;
constexpr double kFullScanPeriodSec = 0.15;
constexpr double kForcedScanMinGapSec = 0.035;

bool RectsEqual(const RECT& a, const RECT& b) {
    return a.left == b.left && a.top == b.top && a.right == b.right && a.bottom == b.bottom;
}

bool IntersectsHoriz(const RECT& a, const RECT& b) {
    return a.right > b.left && a.left < b.right;
}

bool IntersectsRect(const RECT& a, const RECT& b) {
    return a.right > b.left && a.left < b.right && a.bottom > b.top && a.top < b.bottom;
}

// Subtracts [cut0, cut1] from a sorted, non-overlapping span list.
void SubtractSpan(std::vector<WindowSpan>& spans, float cut0, float cut1, float minSpanPx) {
    if (cut1 <= cut0 || spans.empty()) return;
    std::vector<WindowSpan> next;
    next.reserve(spans.size() + 1);
    for (const WindowSpan& sp : spans) {
        if (cut1 <= sp.x0 || cut0 >= sp.x1) {
            next.push_back(sp);
            continue;
        }
        if (cut0 > sp.x0 && (cut0 - sp.x0) >= minSpanPx) {
            next.push_back({sp.x0, cut0});
        }
        if (cut1 < sp.x1 && (sp.x1 - cut1) >= minSpanPx) {
            next.push_back({cut1, sp.x1});
        }
    }
    spans.swap(next);
}

}  // namespace

void WindowTracker::Clear() {
    tracked_.clear();
    occluders_.clear();
    ledges_.clear();
    lastFullScan_ = -1.0;
    lastForeground_ = nullptr;
}

bool WindowTracker::GetVisibleFrame(HWND hwnd, RECT& out) {
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &out, sizeof(out)))) {
        if (out.right > out.left && out.bottom > out.top) return true;
    }
    return GetWindowRect(hwnd, &out) != FALSE && out.right > out.left && out.bottom > out.top;
}

// Horizontal inset (px) on each end of a window's top edge so snow rests on the
// flat top span and never floats in midair over Windows 11 rounded corners.
float WindowTracker::CornerInset(HWND hwnd, float dpiScale) {
    const float s = std::max(dpiScale, 0.25f);
    DWM_WINDOW_CORNER_PREFERENCE pref = DWMWCP_DEFAULT;
    if (FAILED(DwmGetWindowAttribute(hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &pref, sizeof(pref)))) {
        // Pre-Windows 11: square corners.
        return 0.0f;
    }
    switch (pref) {
    case DWMWCP_DONOTROUND: return 0.0f;
    case DWMWCP_ROUNDSMALL: return 4.0f * s;
    case DWMWCP_ROUND: return 8.0f * s;
    case DWMWCP_DEFAULT:
    default: {
        const LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
        if (style & (WS_CAPTION | WS_THICKFRAME | WS_DLGFRAME)) return 8.0f * s;
        if (style & WS_BORDER) return 4.0f * s;
        return 0.0f;
    }
    }
}

bool WindowTracker::IsCloaked(HWND hwnd) {
    DWORD cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked)))) {
        return cloaked != 0;
    }
    return false;
}

bool WindowTracker::IsOwnIgnoredWindow(HWND hwnd) {
    wchar_t cls[64];
    if (!GetClassNameW(hwnd, cls, 64)) return false;
    // Skip our overlay, hidden app window, and hanging-lights HUD.
    // Note: snowystarrSettings is intentionally allowed so users can preview
    // window snow and shake physics directly on the Settings window.
    return wcscmp(cls, L"snowystarrOverlay") == 0 || wcscmp(cls, L"snowystarrApp") == 0 ||
           wcscmp(cls, L"snowystarrLightsHud") == 0;
}

bool WindowTracker::IsSystemPopupClass(HWND hwnd) {
    wchar_t cls[80];
    if (!GetClassNameW(hwnd, cls, 80)) return false;
    return wcscmp(cls, L"Windows.UI.Core.CoreWindow") == 0 ||
           wcscmp(cls, L"ForegroundStaging") == 0 ||
           wcscmp(cls, L"Shell_InputSwitchTopLevelWindow") == 0 ||
           wcscmp(cls, L"Xaml_WindowedPopupClass") == 0 ||
           wcscmp(cls, L"NotifyIconOverflowWindow") == 0 ||
           wcscmp(cls, L"TopLevelWindowForOverflowXamlIsland") == 0 ||
           wcscmp(cls, L"TaskListThumbnailWnd") == 0 ||
           wcscmp(cls, L"MultitaskingViewFrame") == 0 ||
           wcscmp(cls, L"ApplicationManager_DesktopShellWindow") == 0 ||
           wcscmp(cls, L"Windows.UI.Input.InputSite.WindowClass") == 0 ||
           wcscmp(cls, L"#32768") == 0 ||
           wcscmp(cls, L"tooltips_class32") == 0;
}

bool WindowTracker::QualifiesAsOccluder(HWND hwnd) {
    if (!IsWindowVisible(hwnd) || IsIconic(hwnd)) return false;
    if (IsShellWindow(hwnd) || IsOwnIgnoredWindow(hwnd)) return false;
    if (IsCloaked(hwnd)) return false;

    const LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if (ex & WS_EX_TRANSPARENT) return false;
    if (ex & WS_EX_LAYERED) {
        BYTE alpha = 255;
        DWORD flags = 0;
        if (GetLayeredWindowAttributes(hwnd, nullptr, &alpha, &flags) && (flags & LWA_ALPHA) && alpha < 200) {
            return false;
        }
    }
    return true;
}

bool WindowTracker::InSnowBounds(const RECT& r, const RECT& monitorRect, int groundY, float dpiScale) {
    const float s = std::max(dpiScale, 0.25f);
    const float w = static_cast<float>(r.right - r.left);
    const float h = static_cast<float>(r.bottom - r.top);
    if (w < 100.0f * s || h < 60.0f * s) return false;

    // Need vertical room above the top edge on this monitor (excludes maximized,
    // borderless fullscreen, and windows whose titlebar sits above the top edge).
    const int minTop = monitorRect.top + static_cast<int>(std::lround(4.0f * s));
    const int maxTop = monitorRect.top + groundY - static_cast<int>(std::lround(12.0f * s));
    if (r.top < minTop || r.top >= maxTop) return false;

    // Must have meaningful horizontal width visible on this monitor.
    const int visL = std::max(r.left, monitorRect.left);
    const int visR = std::min(r.right, monitorRect.right);
    if (static_cast<float>(visR - visL) < 40.0f * s) return false;

    return true;
}

bool WindowTracker::QualifiesForSnow(HWND hwnd, const RECT& r, const RECT& monitorRect, int groundY, float dpiScale) {
    if (IsZoomed(hwnd)) return false;

    const LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if (ex & (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT)) return false;
    if (IsSystemPopupClass(hwnd)) return false;

    return InSnowBounds(r, monitorRect, groundY, dpiScale);
}

void WindowTracker::FullScan(const RECT& monitorRect, int groundY, float dpiScale, WindowSnowMode mode) {
    tracked_.clear();
    occluders_.clear();

    const HWND fg = GetForegroundWindow();
    lastForeground_ = fg;

    struct ScanCtx {
        const RECT& monitorRect;
        int groundY;
        float dpiScale;
        WindowSnowMode mode;
        HWND fg;
        int enumIndex = 0;
        std::vector<TrackedWin>& tracked;
        std::vector<Occluder>& occluders;
    };

    ScanCtx ctx{monitorRect, groundY, dpiScale, mode, fg, 0, tracked_, occluders_};

    EnumWindows(
        [](HWND hwnd, LPARAM lp) -> BOOL {
            auto& c = *reinterpret_cast<ScanCtx*>(lp);
            const int z = c.enumIndex++;

            if (!QualifiesAsOccluder(hwnd)) return TRUE;

            RECT r{};
            if (!GetVisibleFrame(hwnd, r)) return TRUE;
            if (!IntersectsRect(r, c.monitorRect)) return TRUE;

            const float s = std::max(c.dpiScale, 0.25f);
            const float w = static_cast<float>(r.right - r.left);
            const float h = static_cast<float>(r.bottom - r.top);
            if (w < 20.0f * s || h < 20.0f * s) return TRUE;

            if (c.mode == WindowSnowMode::Active) {
                if (hwnd == c.fg) {
                    if (QualifiesForSnow(hwnd, r, c.monitorRect, c.groundY, c.dpiScale)) {
                        c.tracked.push_back({hwnd, r, z, true, CornerInset(hwnd, c.dpiScale)});
                    }
                    // We have every higher occluder above the active window; stop scanning.
                    return FALSE;
                }
                if (static_cast<int>(c.occluders.size()) < kMaxOccluders) {
                    c.occluders.push_back({hwnd, r, z});
                }
                return TRUE;
            }

            // WindowSnowMode::All
            if (static_cast<int>(c.tracked.size()) < kMaxTrackedWindows &&
                QualifiesForSnow(hwnd, r, c.monitorRect, c.groundY, c.dpiScale)) {
                c.tracked.push_back({hwnd, r, z, hwnd == c.fg, CornerInset(hwnd, c.dpiScale)});
            }

            if (static_cast<int>(c.occluders.size()) < kMaxOccluders) {
                c.occluders.push_back({hwnd, r, z});
            }

            // Once we collected the cap of tracked windows, no deeper window can be added.
            if (static_cast<int>(c.tracked.size()) >= kMaxTrackedWindows) return FALSE;
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&ctx));
}

void WindowTracker::FastUpdate(const RECT& monitorRect, int groundY, float dpiScale) {
    // Refresh occluder rectangles directly via DWM for lag-free occlusion updates.
    for (auto it = occluders_.begin(); it != occluders_.end();) {
        if (!IsWindow(it->hwnd) || !IsWindowVisible(it->hwnd) || IsIconic(it->hwnd) || IsCloaked(it->hwnd)) {
            it = occluders_.erase(it);
            continue;
        }
        RECT r{};
        if (!GetVisibleFrame(it->hwnd, r)) {
            it = occluders_.erase(it);
            continue;
        }
        it->rect = r;
        ++it;
    }

    const HWND fg = GetForegroundWindow();
    for (auto it = tracked_.begin(); it != tracked_.end();) {
        if (!IsWindow(it->hwnd) || !IsWindowVisible(it->hwnd) || IsIconic(it->hwnd) || IsZoomed(it->hwnd) ||
            IsCloaked(it->hwnd)) {
            it = tracked_.erase(it);
            continue;
        }
        RECT r{};
        if (!GetVisibleFrame(it->hwnd, r) || !InSnowBounds(r, monitorRect, groundY, dpiScale)) {
            it = tracked_.erase(it);
            continue;
        }
        it->rect = r;
        it->active = (it->hwnd == fg);
        ++it;
    }
}

void WindowTracker::BuildLedges(const RECT& monitorRect, float dpiScale, float maxSnowH) {
    ledges_.clear();
    if (tracked_.empty()) return;

    const float s = std::max(dpiScale, 0.25f);
    const float bandAbove = std::max(4.0f * s, maxSnowH * 0.45f);
    const float bandBelow = 2.0f * s;
    const float minSpanPx = 6.0f * s;

    ledges_.reserve(tracked_.size());
    for (const TrackedWin& tw : tracked_) {
        const float rawWidth = static_cast<float>(tw.rect.right - tw.rect.left);
        const float inset = std::min(tw.cornerInset, rawWidth * 0.25f);
        const float ledgeLeftScreen = static_cast<float>(tw.rect.left) + inset;
        const float width = rawWidth - 2.0f * inset;
        if (width < 16.0f) continue;

        WindowLedge l;
        l.id = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(tw.hwnd));
        l.left = ledgeLeftScreen - static_cast<float>(monitorRect.left);
        l.top = static_cast<float>(tw.rect.top - monitorRect.top);
        l.width = width;
        l.zOrder = tw.zOrder;
        l.active = tw.active;

        // Initial span clipped horizontally to this monitor.
        const float monX0 = std::max(0.0f, static_cast<float>(monitorRect.left) - ledgeLeftScreen);
        const float monX1 = std::min(width, static_cast<float>(monitorRect.right) - ledgeLeftScreen);
        if (monX1 - monX0 >= minSpanPx) {
            l.visible.push_back({monX0, monX1});

            const float topF = static_cast<float>(tw.rect.top);
            for (const Occluder& occ : occluders_) {
                if (occ.zOrder >= tw.zOrder) break;
                if (occ.hwnd == tw.hwnd) continue;
                if (!IntersectsHoriz(occ.rect, tw.rect)) continue;
                if (static_cast<float>(occ.rect.top) < topF + bandBelow &&
                    static_cast<float>(occ.rect.bottom) > topF - bandAbove) {
                    const float cut0 = static_cast<float>(occ.rect.left) - ledgeLeftScreen;
                    const float cut1 = static_cast<float>(occ.rect.right) - ledgeLeftScreen;
                    SubtractSpan(l.visible, cut0, cut1, minSpanPx);
                    if (l.visible.empty()) break;
                }
            }
        }

        // Keep alive-but-occluded windows in the ledge list with empty `visible`
        // so WindowSnow does not mistakenly treat them as vanished and drop snow.
        ledges_.push_back(std::move(l));
    }
}

void WindowTracker::Update(double now, const RECT& monitorRect, int groundY, float dpiScale, WindowSnowMode mode,
                           float maxSnowH, bool forceRefresh) {
    if (mode == WindowSnowMode::Off) {
        if (!tracked_.empty() || !ledges_.empty()) Clear();
        lastMode_ = mode;
        return;
    }

    const HWND fg = GetForegroundWindow();
    const bool modeChanged = mode != lastMode_;
    const bool monChanged = !RectsEqual(monitorRect, lastMonitorRect_);
    const bool fgChanged = fg != lastForeground_;
    const double sinceScan = lastFullScan_ < 0.0 ? 1e9 : (now - lastFullScan_);

    const bool doFull = modeChanged || monChanged || fgChanged || sinceScan >= kFullScanPeriodSec ||
                        (forceRefresh && sinceScan >= kForcedScanMinGapSec);

    if (doFull) {
        FullScan(monitorRect, groundY, dpiScale, mode);
        lastFullScan_ = now;
        lastMode_ = mode;
        lastMonitorRect_ = monitorRect;
    } else {
        FastUpdate(monitorRect, groundY, dpiScale);
    }

    BuildLedges(monitorRect, dpiScale, maxSnowH);
}
