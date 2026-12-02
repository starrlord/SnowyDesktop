// Snow accumulating on top edges of non-maximized desktop windows, with
// occlusion clipping and inertial shake-off physics when windows move or resize.
// Pure simulation plus Direct2D drawing (no Win32 window queries here;
// WindowTracker supplies the per-frame ledges from the renderer).
#pragma once

#include "Common.h"
#include "Drift.h"
#include "Scenery.h"
#include "Settings.h"

#include <d2d1_3.h>

// An uncovered horizontal segment along a window's top edge (window-local px).
struct WindowSpan {
    float x0 = 0.0f;
    float x1 = 0.0f;
    bool operator==(const WindowSpan&) const = default;
};

// Geometry of one qualifying non-maximized window on this monitor (scene-local px).
struct WindowLedge {
    uint64_t id = 0;                 // stable window identifier (HWND)
    float left = 0.0f;               // scene-local px
    float top = 0.0f;                // scene-local px (top edge where snow sits)
    float width = 0.0f;              // visible frame width (px)
    int zOrder = 0;                  // 0 = topmost, larger = deeper behind
    bool active = false;             // foreground window
    std::vector<WindowSpan> visible; // uncovered spans in [0, width], clipped to monitor
};

// Where a landed flake sits on a window's drift.
struct WindowPerch {
    uint64_t windowId = 0;  // 0 = none
    float lx = 0.0f;        // window-local x (px)
};

class WindowSnow {
public:
    WindowSnow();
    ~WindowSnow();
    WindowSnow(const WindowSnow&) = delete;
    WindowSnow& operator=(const WindowSnow&) = delete;

    void Configure(int screenWidth, int screenHeight, float dpiScale, float groundY);
    void SetParams(WindowSnowMode mode, float maxHeightDip, int shakeSensitivity, bool drawLip);

    bool Enabled() const { return mode_ != WindowSnowMode::Off && maxHeightDip_ > 0.0f; }
    bool Active() const { return !entries_.empty(); }

    // Synchronizes tracked windows with the latest snapshot, updating window
    // kinematics, handling resizes, shaking loose snow on rapid movement, and
    // shedding snow from windows that closed/minimized/maximized.
    void SyncLedges(const std::vector<WindowLedge>& ledges, float dt, std::vector<SnowClump>& clumps);

    // Advances each window drift's settling, avalanching, wind transport and melt.
    void Update(float dt, float windPx);

    // Falling flake collision against visible window ledges. Returns true if it
    // settled on a window drift (filling `perch`). Only a natural share of flakes
    // catch on each window so the desktop below never goes bare.
    bool CatchFlake(float x, float y0, float y1, float r, float diameter, float amount, uint32_t flakeId,
                    WindowPerch* perch);

    // Falling snow clump/particle collision against visible window ledges.
    // Ignores `ignoreWindowId` so a window never re-catches snow shaken off itself.
    bool CatchParticle(float x, float y0, float y1, float diameter, uint64_t ignoreWindowId, float depositScale);

    // Current screen-space position of a flake perched on a window drift.
    // Returns false if the window disappeared, is covered there, or shook hard.
    bool PerchPoint(const WindowPerch& perch, float& x, float& y) const;

    // Cursor plowing along visible window drifts. Returns removed area (px^2)
    // and sets `ledgeTopOut` to the plowed window's top y (px).
    float Plow(float x0, float x1, float cursorY, float& ledgeTopOut);

    // A random sparkling point on any visible window drift.
    bool RandomSurfacePoint(Rng& rng, uint64_t& windowId, float& lx, float& x, float& y) const;

    // Resolves a glint's current screen-space position on a window drift.
    bool SurfacePoint(uint64_t windowId, float lx, float& x, float& y) const;

    void Clear(bool animated);
    void Draw(ID2D1DeviceContext* dc);
    void ReleaseDeviceResources();

private:
    struct Entry {
        uint64_t id = 0;
        float left = 0.0f;
        float top = 0.0f;
        float width = 0.0f;
        int zOrder = 0;
        bool active = false;
        std::vector<WindowSpan> visible;
        Drift drift;
        ComPtr<ID2D1Bitmap1> bitmap;
        bool uploadAll = true;
        bool initialized = false;
        bool shaking = false;
        bool seen = false;
        float vx = 0.0f, vy = 0.0f;
        float ax = 0.0f, ay = 0.0f;
        float peakVx = 0.0f;
        float reversalCooldown = 0.0f;
        float shakeEnergy = 0.0f;
    };

    DriftParams DriftParamsNow() const;
    static bool InVisibleSpans(const std::vector<WindowSpan>& spans, float lx);
    void EmitClumps(const std::vector<DriftDrop>& drops, const std::vector<WindowSpan>& spans, uint64_t windowId,
                    float originLeft, float originTop, float baseVx, float baseVy, float dirX, float upKick,
                    std::vector<SnowClump>& clumps, int& budget);

    int screenWidth_ = 0;
    int screenHeight_ = 0;
    float dpiScale_ = 1.0f;
    float groundY_ = 0.0f;

    WindowSnowMode mode_ = WindowSnowMode::Off;
    float maxHeightDip_ = 0.0f;
    int shakeSensitivity_ = 55;
    bool drawLip_ = true;

    std::vector<Entry> entries_;
    std::vector<DriftDrop> dropsScratch_;
    Rng rng_{0x51A0E7u};
};
