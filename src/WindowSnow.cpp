#include "WindowSnow.h"

#include <climits>

namespace {

constexpr int kMaxClumpsPerFrame = 56;
constexpr float kCatchProbability = 0.45f;  // share of near flakes settling on a window top
constexpr float kCatchBoost = 1.55f;        // volume multiplier to keep accumulation pace natural

}  // namespace

WindowSnow::WindowSnow() = default;
WindowSnow::~WindowSnow() = default;

void WindowSnow::Configure(int screenWidth, int screenHeight, float dpiScale, float groundY) {
    const bool dpiChanged = dpiScale != dpiScale_;
    screenWidth_ = screenWidth;
    screenHeight_ = screenHeight;
    dpiScale_ = std::max(dpiScale, 0.25f);
    groundY_ = groundY;
    if (dpiChanged) {
        const DriftParams dp = DriftParamsNow();
        for (Entry& e : entries_) {
            e.drift.SetParams(dp);
            e.uploadAll = true;
        }
    }
}

DriftParams WindowSnow::DriftParamsNow() const {
    DriftParams dp;
    dp.maxHeight = Enabled() ? maxHeightDip_ * dpiScale_ : 0.0f;
    dp.dpiScale = dpiScale_;
    dp.screenScale = dpiScale_;
    dp.leftOpen = true;
    dp.rightOpen = true;
    dp.drawLip = drawLip_;
    return dp;
}

void WindowSnow::SetParams(WindowSnowMode mode, float maxHeightDip, int shakeSensitivity, bool drawLip) {
    const bool wasEnabled = Enabled();
    mode_ = mode;
    maxHeightDip_ = std::max(maxHeightDip, 0.0f);
    shakeSensitivity_ = Clamp(shakeSensitivity, 0, 100);
    drawLip_ = drawLip;

    const DriftParams dp = DriftParamsNow();
    for (Entry& e : entries_) {
        e.drift.SetParams(dp);
        if (wasEnabled && !Enabled() && !e.drift.Empty()) e.drift.MeltAway(1.8f);
    }
}

bool WindowSnow::InVisibleSpans(const std::vector<WindowSpan>& spans, float lx) {
    for (const WindowSpan& sp : spans)
        if (lx >= sp.x0 && lx <= sp.x1) return true;
    return false;
}

void WindowSnow::EmitClumps(const std::vector<DriftDrop>& drops, const std::vector<WindowSpan>& spans,
                            uint64_t windowId, float originLeft, float originTop, float baseVx, float baseVy,
                            float dirX, float upKick, std::vector<SnowClump>& clumps, int& budget) {
    if (spans.empty() || budget <= 0) return;
    const float s = dpiScale_;
    const float maxV = 640.0f * s;
    for (const DriftDrop& d : drops) {
        if (budget <= 0) break;
        if (!InVisibleSpans(spans, d.x)) continue;
        // Split larger chunks into 1..2 clumps so shedding looks organic without inflating mass.
        const int pieces = Clamp(static_cast<int>(std::ceil(d.volume / (24.0f * s * s))), 1, 2);
        const float pieceVol = d.volume / static_cast<float>(pieces);
        for (int k = 0; k < pieces && budget > 0; ++k) {
            SnowClump c;
            c.x = originLeft + d.x + rng_.Range(-4.0f, 4.0f) * s;
            c.y = originTop - std::max(d.h * rng_.Range(0.55f, 1.0f), 1.0f * s);
            const float inertial = dirX * rng_.Range(30.0f, 125.0f) * s;
            c.vx = Clamp(baseVx * rng_.Range(0.15f, 0.4f) + inertial + rng_.Range(-35.0f, 35.0f) * s, -maxV, maxV);
            // If the window dropped quickly downward, detached snow lingers briefly
            // in the air rather than snapping down with the titlebar.
            const float vyCarry = baseVy > 160.0f * s ? 0.05f : 0.18f;
            c.vy = Clamp(baseVy * vyCarry - upKick * rng_.Range(0.25f, 0.85f) + rng_.Range(-15.0f, 30.0f) * s,
                         -240.0f * s, 200.0f * s);
            c.d = Clamp(std::sqrt(pieceVol) * 0.52f, 1.6f * s, 3.8f * s);
            c.sourceWindowId = windowId;
            c.depositScale = 0.30f;
            clumps.push_back(c);
            --budget;
        }
    }
}

void WindowSnow::SyncLedges(const std::vector<WindowLedge>& ledges, float dt, std::vector<SnowClump>& clumps) {
    dt = Clamp(dt, 1e-4f, 0.1f);
    const float s = dpiScale_;
    int clumpBudget = kMaxClumpsPerFrame;

    for (Entry& e : entries_) e.seen = false;

    if (Enabled()) {
        const float tSens = static_cast<float>(shakeSensitivity_) / 100.0f;
        const float sens = shakeSensitivity_ <= 0 ? 0.0f : (0.30f + 1.45f * std::pow(tSens, 1.15f));
        const DriftParams dp = DriftParamsNow();

        for (const WindowLedge& l : ledges) {
            const int targetW = std::max(static_cast<int>(std::lround(l.width)), 0);
            if (targetW < 16) continue;

            Entry* found = nullptr;
            for (Entry& e : entries_) {
                if (e.id == l.id) {
                    found = &e;
                    break;
                }
            }
            if (!found) {
                Entry& e = entries_.emplace_back();
                e.id = l.id;
                e.left = l.left;
                e.top = l.top;
                e.width = l.width;
                e.zOrder = l.zOrder;
                e.active = l.active;
                e.visible = l.visible;
                e.drift.Configure(targetW, dp);
                e.initialized = true;
                e.seen = true;
                continue;
            }

            Entry& e = *found;
            e.seen = true;
            e.zOrder = l.zOrder;
            e.active = l.active;
            e.shaking = false;
            if (e.reversalCooldown > 0.0f) e.reversalCooldown = std::max(0.0f, e.reversalCooldown - dt);

            const float oldLeft = e.left;
            const float oldTop = e.top;
            const float oldWidth = e.width;
            const int oldW = e.drift.Width();

            // 1. Handle resize without squishing existing snow.
            if (targetW != oldW) {
                const float oldRight = oldLeft + oldWidth;
                const float newRight = l.left + l.width;
                int oldLeftOffset = 0;
                if (std::fabs(oldRight - newRight) <= 3.0f * s && std::fabs(oldLeft - l.left) > 1.0f)
                    oldLeftOffset = static_cast<int>(std::lround(oldLeft - l.left));
                dropsScratch_.clear();
                e.drift.ResizeKeep(targetW, oldLeftOffset, &dropsScratch_);
                if (!dropsScratch_.empty()) {
                    const float dir = oldLeftOffset < 0 ? -0.6f : 0.6f;
                    EmitClumps(dropsScratch_, e.visible, e.id, oldLeft, oldTop, 0.0f, 0.0f, dir, 25.0f * s, clumps,
                               clumpBudget);
                }
                e.bitmap.Reset();
                e.uploadAll = true;
            }

            // 2. Kinematics and shake-off physics when moving.
            const float dx = l.left - oldLeft;
            const float dy = l.top - oldTop;
            const float dist = std::sqrt(dx * dx + dy * dy);
            const bool pureResize = (targetW != oldW) && (std::fabs(dx) <= 2.0f * s || std::fabs(dy) <= 2.0f * s) &&
                                    dist < 80.0f * s;

            if (sens > 0.0f && !pureResize && !e.drift.Empty()) {
                if (dist > 160.0f * s) {
                    // Instant jump (e.g. Win+Arrow snap): shed a burst at the old position.
                    const float invD = 1.0f / std::max(dist, 1.0f);
                    const float dirX = Clamp(-dx * invD, -1.0f, 1.0f);
                    dropsScratch_.clear();
                    e.drift.Shake(1.9f * sens, dirX, 0.14f, dropsScratch_);
                    EmitClumps(dropsScratch_, e.visible, e.id, oldLeft, oldTop,
                               Clamp(dx * 2.0f, -380.0f * s, 380.0f * s), Clamp(dy * 1.2f, -160.0f * s, 160.0f * s),
                               dirX, 55.0f * s, clumps, clumpBudget);
                    e.vx = e.vy = e.ax = e.ay = e.peakVx = 0.0f;
                    e.shakeEnergy = 0.0f;
                    e.shaking = true;
                } else {
                    // Smooth velocity and acceleration over ~65 ms so 1-2 px DWM integer steps
                    // during gentle dragging never produce phantom acceleration spikes.
                    const float rvx = dx / dt;
                    const float rvy = dy / dt;
                    const float kv = ApproachFactor(dt, 0.065f);
                    const float prevVx = e.vx;
                    const float prevVy = e.vy;
                    e.vx += (rvx - e.vx) * kv;
                    e.vy += (rvy - e.vy) * kv;

                    const float rawAx = (e.vx - prevVx) / dt;
                    const float rawAy = (e.vy - prevVy) / dt;
                    const float ka = ApproachFactor(dt, 0.065f);
                    e.ax += (rawAx - e.ax) * ka;
                    e.ay += (rawAy - e.ay) * ka;

                    const float vxD = e.vx / s;
                    const float vyD = e.vy / s;
                    const float axD = e.ax / s;
                    const float ayD = e.ay / s;

                    // Track peak velocity in the current horizontal direction for Aero Shake detection.
                    if (std::fabs(vxD) < 55.0f) {
                        e.peakVx *= std::exp(-dt / 0.14f);
                    } else if (e.peakVx * vxD >= 0.0f) {
                        if (std::fabs(vxD) > std::fabs(e.peakVx)) e.peakVx = vxD;
                    } else {
                        // True direction reversal: both sides must exceed a deliberate shake speed.
                        const float revThr = 210.0f / sens;
                        if (e.reversalCooldown <= 0.0f && std::fabs(e.peakVx) > revThr &&
                            std::fabs(vxD) > revThr * 0.85f) {
                            e.shakeEnergy = std::min(e.shakeEnergy + 0.75f * sens, 3.6f);
                            e.reversalCooldown = 0.12f;
                        }
                        e.peakVx = vxD;
                    }

                    // Sharp horizontal jolt (real sudden jerk, not calm moving).
                    const float accelThr = 2800.0f / sens;
                    const float accelX = std::max(0.0f, std::fabs(axD) - accelThr) / 2400.0f * sens;

                    // Brisk sustained horizontal drag (calm dragging < 460 DIP/s stays intact).
                    const float speedThr = 460.0f / sens;
                    const float speedX = std::max(0.0f, std::fabs(vxD) - speedThr) / 520.0f * sens;

                    // Pulling window briskly downward out from under the snow.
                    const float dropThr = 260.0f / sens;
                    const float dropY = std::max(0.0f, vyD - dropThr) / 280.0f * sens;

                    // Fast upward flick tossing loose snow.
                    const float liftThr = 440.0f / sens;
                    const float liftY = std::max(0.0f, -vyD - liftThr) / 480.0f * sens +
                                        std::max(0.0f, -ayD - 3000.0f / sens) / 2800.0f * sens;

                    const float rawImpulse = accelX + speedX + dropY + liftY;
                    const float tau = rawImpulse > e.shakeEnergy ? 0.045f : 0.14f;
                    e.shakeEnergy += (rawImpulse - e.shakeEnergy) * ApproachFactor(dt, tau);
                    e.shakeEnergy = Clamp(e.shakeEnergy, 0.0f, 4.0f);

                    if (e.shakeEnergy > 0.14f) {
                        const float dirX = Clamp(-axD / 4200.0f - vxD / 1100.0f, -1.0f, 1.0f);
                        dropsScratch_.clear();
                        const float removed = e.drift.Shake(e.shakeEnergy * 1.35f, dirX, dt, dropsScratch_);
                        if (removed > 0.0f) {
                            const float upKick = (18.0f + 28.0f * std::min(e.shakeEnergy, 1.8f) + 45.0f * liftY) * s;
                            EmitClumps(dropsScratch_, l.visible.empty() ? e.visible : l.visible, e.id, l.left, l.top,
                                       e.vx, e.vy, dirX, upKick, clumps, clumpBudget);
                        }
                        if (e.shakeEnergy > 0.45f) e.shaking = true;
                    }
                }
            } else {
                const float damp = std::exp(-dt / 0.06f);
                e.vx *= damp;
                e.vy *= damp;
                e.ax *= damp;
                e.ay *= damp;
                e.peakVx *= damp;
                e.shakeEnergy *= std::exp(-dt / 0.12f);
            }

            e.left = l.left;
            e.top = l.top;
            e.width = l.width;
            e.visible = l.visible;
        }
    }

    // Remove windows that vanished (closed, minimized, maximized, or switched off).
    for (auto it = entries_.begin(); it != entries_.end();) {
        if (it->seen) {
            ++it;
            continue;
        }
        if (!Enabled()) {
            // Mode was turned off: melt remaining window drifts gently until gone.
            if (it->drift.Empty()) {
                it = entries_.erase(it);
                continue;
            }
            ++it;
            continue;
        }
        // Window disappeared while enabled: drop its visible snow as falling clumps!
        if (!it->drift.Empty() && !it->visible.empty()) {
            dropsScratch_.clear();
            it->drift.ReleaseAll(dropsScratch_);
            EmitClumps(dropsScratch_, it->visible, it->id, it->left, it->top, it->vx * 0.35f, 0.0f, 0.0f, 16.0f * s,
                       clumps, clumpBudget);
        }
        it = entries_.erase(it);
    }
}

void WindowSnow::Update(float dt, float windPx) {
    for (Entry& e : entries_) {
        e.drift.Update(dt, windPx);
    }
    if (!Enabled()) {
        entries_.erase(std::remove_if(entries_.begin(), entries_.end(), [](const Entry& e) { return e.drift.Empty(); }),
                       entries_.end());
    }
}

bool WindowSnow::CatchFlake(float x, float y0, float y1, float r, float diameter, float amount, uint32_t flakeId,
                            WindowPerch* perch) {
    if (!Enabled() || entries_.empty()) return false;
    const float s = dpiScale_;
    // Entries are kept in Z-order from WindowTracker; check topmost windows first.
    Entry* best = nullptr;
    int bestZ = INT_MAX;
    float bestLx = 0.0f;
    for (Entry& e : entries_) {
        if (e.visible.empty() || !e.drift.Enabled()) continue;
        if (x < e.left - r || x > e.left + e.width + r) continue;
        const float lx = Clamp(x - e.left, 0.0f, std::max(e.width - 1.0f, 0.0f));
        if (!InVisibleSpans(e.visible, lx)) continue;
        const float surface = e.top - e.drift.HeightAt(lx);
        // Must cross the snow surface from above within this frame.
        if (y1 + r * 0.5f < surface || y0 - r > e.top + 4.0f * s) continue;
        if (e.zOrder < bestZ) {
            bestZ = e.zOrder;
            best = &e;
            bestLx = lx;
        }
    }
    if (!best) return false;
    // Deterministic per-(flake, window) coin flip so ~45% settle and the rest
    // fall naturally past the window instead of leaving a bare shadow below.
    const uint32_t h = Hash32(flakeId ^ static_cast<uint32_t>(best->id * 0x9E3779B1u));
    if (HashFloat(h) > kCatchProbability) return false;

    best->drift.Deposit(bestLx, diameter, amount * kCatchBoost);
    if (perch) {
        perch->windowId = best->id;
        perch->lx = bestLx;
    }
    return true;
}

bool WindowSnow::CatchParticle(float x, float y0, float y1, float diameter, uint64_t ignoreWindowId,
                               float depositScale) {
    if (!Enabled() || entries_.empty()) return false;
    const float s = dpiScale_;
    for (Entry& e : entries_) {
        if (e.id == ignoreWindowId || e.shaking) continue;
        if (e.visible.empty() || !e.drift.Enabled()) continue;
        if (x < e.left || x >= e.left + e.width) continue;
        const float lx = x - e.left;
        if (!InVisibleSpans(e.visible, lx)) continue;
        const float surface = e.top - e.drift.HeightAt(lx);
        if (y1 >= surface && y0 <= e.top + 6.0f * s) {
            e.drift.Deposit(lx, diameter, depositScale);
            return true;
        }
    }
    return false;
}

bool WindowSnow::PerchPoint(const WindowPerch& perch, float& x, float& y) const {
    if (perch.windowId == 0) return false;
    for (const Entry& e : entries_) {
        if (e.id != perch.windowId) continue;
        if (e.shaking || e.visible.empty() || !InVisibleSpans(e.visible, perch.lx)) return false;
        const float h = e.drift.HeightAt(perch.lx);
        if (h <= 0.05f) return false;
        x = e.left + perch.lx;
        y = e.top - h;
        return true;
    }
    return false;
}

float WindowSnow::Plow(float x0, float x1, float cursorY, float& ledgeTopOut) {
    if (!Enabled() || entries_.empty()) return 0.0f;
    const float s = dpiScale_;
    const float midX = 0.5f * (x0 + x1);
    float totalRemoved = 0.0f;
    for (Entry& e : entries_) {
        if (e.visible.empty() || e.drift.Empty()) continue;
        if (midX < e.left || midX >= e.left + e.width) continue;
        const float lx = midX - e.left;
        if (!InVisibleSpans(e.visible, lx)) continue;
        // Only plow snow sitting ABOVE the window's top edge (never interfere with titlebar drags).
        const float ceiling = e.top - cursorY;
        const float h = e.drift.HeightAt(lx);
        if (ceiling >= 0.0f && ceiling < h && ceiling <= maxHeightDip_ * s + 4.0f * s) {
            const float removed = e.drift.Plow(x0 - e.left, x1 - e.left, ceiling);
            if (removed > 0.0f) {
                totalRemoved += removed;
                ledgeTopOut = e.top;
            }
        }
    }
    return totalRemoved;
}

bool WindowSnow::RandomSurfacePoint(Rng& rng, uint64_t& windowId, float& lx, float& x, float& y) const {
    if (entries_.empty()) return false;
    const float minH = 1.5f * dpiScale_;
    for (int tries = 0; tries < 8; ++tries) {
        const Entry& e = entries_[static_cast<size_t>(rng.Int(0, static_cast<int>(entries_.size()) - 1))];
        if (e.visible.empty() || e.drift.Empty()) continue;
        float px = 0.0f, ph = 0.0f;
        if (e.drift.RandomSurfacePoint(rng, px, ph) && ph > minH && InVisibleSpans(e.visible, px)) {
            windowId = e.id;
            lx = px;
            x = e.left + px;
            y = e.top - ph;
            return true;
        }
    }
    return false;
}

bool WindowSnow::SurfacePoint(uint64_t windowId, float lx, float& x, float& y) const {
    for (const Entry& e : entries_) {
        if (e.id != windowId) continue;
        if (e.visible.empty() || !InVisibleSpans(e.visible, lx)) return false;
        const float h = e.drift.HeightAt(lx);
        if (h < 0.5f * dpiScale_) return false;
        x = e.left + lx;
        y = e.top - h;
        return true;
    }
    return false;
}

void WindowSnow::Clear(bool animated) {
    for (Entry& e : entries_) {
        if (animated) e.drift.MeltAway(2.0f);
        else e.drift.Clear();
    }
}

void WindowSnow::ReleaseDeviceResources() {
    for (Entry& e : entries_) {
        e.bitmap.Reset();
        e.uploadAll = true;
    }
}

void WindowSnow::Draw(ID2D1DeviceContext* dc) {
    if (!dc || entries_.empty()) return;

    // Draw back-to-front (largest zOrder first, topmost window last).
    std::vector<Entry*> order;
    order.reserve(entries_.size());
    for (Entry& e : entries_) {
        if (!e.visible.empty() && !e.drift.Empty()) order.push_back(&e);
    }
    if (order.empty()) return;
    std::sort(order.begin(), order.end(), [](const Entry* a, const Entry* b) { return a->zOrder > b->zOrder; });

    dc->PushAxisAlignedClip(D2D1::RectF(0.0f, 0.0f, static_cast<float>(screenWidth_), groundY_),
                            D2D1_ANTIALIAS_MODE_ALIASED);

    for (Entry* ep : order) {
        Entry& e = *ep;
        const int w = e.drift.TexWidth();
        const int h = e.drift.TexHeight();
        if (w <= 0 || h <= 0) continue;

        constexpr int kMaxSpans = 8;
        int x0[kMaxSpans], x1[kMaxSpans];
        int spans = e.drift.Shade(x0, x1, kMaxSpans);

        if (e.bitmap) {
            const D2D1_SIZE_U size = e.bitmap->GetPixelSize();
            if (size.width != static_cast<UINT32>(w) || size.height != static_cast<UINT32>(h)) e.bitmap.Reset();
        }
        if (!e.bitmap) {
            D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
                D2D1_BITMAP_OPTIONS_NONE,
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
            if (FAILED(dc->CreateBitmap(D2D1::SizeU(static_cast<UINT32>(w), static_cast<UINT32>(h)), nullptr, 0, props,
                                        &e.bitmap)))
                continue;
            e.uploadAll = true;
        }
        if (e.uploadAll) {
            x0[0] = 0;
            x1[0] = w;
            spans = 1;
            e.uploadAll = false;
        }
        for (int i = 0; i < spans; ++i) {
            if (x1[i] <= x0[i]) continue;
            D2D1_RECT_U r = {static_cast<UINT32>(x0[i]), 0, static_cast<UINT32>(x1[i]), static_cast<UINT32>(h)};
            e.bitmap->CopyFromMemory(&r, e.drift.Pixels() + x0[i], static_cast<UINT32>(w) * 4u);
        }

        const float top = e.top - static_cast<float>(e.drift.GroundRow());
        const float fw = static_cast<float>(w);
        const float fh = static_cast<float>(h);
        for (const WindowSpan& sp : e.visible) {
            const float sx0 = Clamp(std::floor(sp.x0), 0.0f, fw);
            const float sx1 = Clamp(std::ceil(sp.x1), 0.0f, fw);
            if (sx1 <= sx0) continue;
            const D2D1_RECT_F src = {sx0, 0.0f, sx1, fh};
            const D2D1_RECT_F dst = {e.left + sx0, top, e.left + sx1, top + fh};
            dc->DrawBitmap(e.bitmap.Get(), dst, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR, &src);
        }
    }

    dc->PopAxisAlignedClip();
}
