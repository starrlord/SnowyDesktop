// Tracks qualifying non-maximized desktop windows on one monitor and computes
// their uncovered (Z-order clipped) top-edge ledges for WindowSnow.
#pragma once

#include "Common.h"
#include "Settings.h"
#include "WindowSnow.h"

#include <vector>

class WindowTracker {
public:
    // Updates the list of qualifying window ledges for `monitorRect` (virtual-screen px).
    // Full EnumWindows Z-order scan runs when `forceRefresh` is true (rate-limited),
    // when the foreground window or mode changes, or periodically; in between, tracked
    // windows and higher occluders are re-queried directly via DwmGetWindowAttribute
    // every frame for smooth drag tracking and accurate shake-off kinematics.
    void Update(double now, const RECT& monitorRect, int groundY, float dpiScale, WindowSnowMode mode,
                float maxSnowH, bool forceRefresh);

    const std::vector<WindowLedge>& Ledges() const { return ledges_; }
    void Clear();

private:
    struct TrackedWin {
        HWND hwnd = nullptr;
        RECT rect{};
        int zOrder = 0;
        bool active = false;
        float cornerInset = 0.0f;  // px inset per side for Windows 11 rounded corners
    };
    struct Occluder {
        HWND hwnd = nullptr;
        RECT rect{};
        int zOrder = 0;  // Z-order index in full EnumWindows order (smaller = higher)
    };

    void FullScan(const RECT& monitorRect, int groundY, float dpiScale, WindowSnowMode mode);
    void FastUpdate(const RECT& monitorRect, int groundY, float dpiScale);
    void BuildLedges(const RECT& monitorRect, float dpiScale, float maxSnowH);

    static bool GetVisibleFrame(HWND hwnd, RECT& out);
    static float CornerInset(HWND hwnd, float dpiScale);
    static bool IsCloaked(HWND hwnd);
    static bool IsOwnIgnoredWindow(HWND hwnd);
    static bool IsSystemPopupClass(HWND hwnd);
    static bool QualifiesAsOccluder(HWND hwnd);
    static bool QualifiesForSnow(HWND hwnd, const RECT& r, const RECT& monitorRect, int groundY, float dpiScale);
    static bool InSnowBounds(const RECT& r, const RECT& monitorRect, int groundY, float dpiScale);

    std::vector<TrackedWin> tracked_;
    std::vector<Occluder> occluders_;
    std::vector<WindowLedge> ledges_;
    double lastFullScan_ = -1.0;
    WindowSnowMode lastMode_ = WindowSnowMode::Off;
    HWND lastForeground_ = nullptr;
    RECT lastMonitorRect_{};
};
