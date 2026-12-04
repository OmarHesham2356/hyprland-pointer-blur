/*
 * pointer-blur - afterimage motion blur for the Hyprland cursor.
 *
 * A port of the Windows "Pointer Afterimage Motion Blur" mod by sidlikesgrapess
 * (https://github.com/sidlikesgrapess/CursorMotionBlur, Unlicense).
 *
 * Draws fading afterimages of the *real* cursor along its recent path, at
 * compositor level, so it behaves like camera motion blur rather than a trail.
 *
 * This is a proof of concept: settings come from environment variables, and it
 * forces software cursor rendering while loaded (needed to hide the real
 * cursor at speed and to get a frame for every pointer update).
 *
 * Env:
 *   HYPR_POINTER_BLUR_TRAIL_MS   trail window, default 32
 *   HYPR_POINTER_BLUR_OPACITY    peak opacity 0..1, default 0.55
 *   HYPR_POINTER_BLUR_HIDE_SPEED hide above this speed in logical px/s, default 2400 (0 = never hide)
 */

#include <hyprland/src/plugins/PluginAPI.hpp>
#include <hyprland/src/pointer/PointerManager.hpp>
#include <hyprland/src/render/Renderer.hpp>
#include <hyprland/src/render/pass/TexPassElement.hpp>
#include <hyprland/src/output/Monitor.hpp>
#include <hyprland/src/helpers/time/Time.hpp>
#include <hyprland/src/helpers/memory/Memory.hpp>
#include <hyprland/src/helpers/math/Math.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <deque>
#include <optional>
#include <vector>

static HANDLE PHANDLE = nullptr;

static CFunctionHook* g_pCursorHook = nullptr;
static bool           g_softwareLocked = false;

// ---- tunables ----
static double g_trailMs      = 32.0;
static double g_opacity      = 0.55;
static double g_hideSpeed    = 2400.0; // logical px/s
static bool   g_screencopyDraw = false; // debug: also draw into screencopies
static constexpr double SPEED_WINDOW_MS = 40.0;
static constexpr size_t MAX_COPIES      = 180;

// ---- state ----
struct SSample {
    Vector2D         pos;
    Time::steady_tp  t;
};

static std::deque<SSample> g_samples;
static bool                g_hiding     = false;
static Time::steady_tp     g_lastFast{};

static CBox                g_damageBox;
static bool                g_haveDamage = false;

static double msBetween(const Time::steady_tp& a, const Time::steady_tp& b) {
    return std::chrono::duration<double, std::milli>(b - a).count();
}

static double clampd(double v, double lo, double hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

static void readEnv() {
    if (const char* e = std::getenv("HYPR_POINTER_BLUR_TRAIL_MS"))
        g_trailMs = clampd(std::atof(e), 5.0, 200.0);
    if (const char* e = std::getenv("HYPR_POINTER_BLUR_OPACITY"))
        g_opacity = clampd(std::atof(e), 0.02, 1.0);
    if (const char* e = std::getenv("HYPR_POINTER_BLUR_HIDE_SPEED"))
        g_hideSpeed = clampd(std::atof(e), 0.0, 100000.0);
    g_screencopyDraw = std::getenv("HYPR_POINTER_BLUR_SCREENCOPY") != nullptr;
}

// Speed of the pointer over the last few milliseconds, from our own samples.
static double currentSpeed(const Time::steady_tp& now) {
    double path = 0.0, dt = 0.0;
    for (size_t i = g_samples.size(); i-- > 1;) {
        const auto& b = g_samples[i];
        const auto& a = g_samples[i - 1];
        if (msBetween(b.t, now) > SPEED_WINDOW_MS)
            break;
        path += a.pos.distance(b.pos);
        dt = msBetween(a.t, now);
        if (dt > SPEED_WINDOW_MS)
            break;
    }
    return dt > 1.0 ? path * 1000.0 / dt : 0.0;
}

static void sample(const Vector2D& pos, const Time::steady_tp& now) {
    // Don't keep refreshing the timestamp while stationary, otherwise the
    // trail would never age out and fade.
    if (!g_samples.empty() && g_samples.back().pos.distance(pos) < 0.01 && msBetween(g_samples.back().t, now) < 4.0)
        return;

    g_samples.push_back({pos, now});

    // keep a little more than the trail window so the fade can finish
    while (!g_samples.empty() && msBetween(g_samples.front().t, now) > std::max(200.0, g_trailMs * 3.0))
        g_samples.pop_front();
    if (g_samples.size() > 2048)
        g_samples.pop_front();
}

static void addToUnion(CBox& out, bool& any, const CBox& box) {
    if (!any) {
        out = box;
        any = true;
        return;
    }
    const double x1 = std::min(out.x, box.x);
    const double y1 = std::min(out.y, box.y);
    const double x2 = std::max(out.x + out.w, box.x + box.w);
    const double y2 = std::max(out.y + out.h, box.y + box.h);
    out = CBox{x1, y1, x2 - x1, y2 - y1};
}

static void damageCursor(const Vector2D& pos, const Vector2D& size, const Vector2D& hotspot) {
    g_pHyprRenderer->damageBox(CBox{pos - hotspot, size});
}

// Adds one TexPassElement per afterimage. Returns true if anything was drawn.
static bool drawTrail(Render::CRenderContext& ctx, PHLMONITOR pMonitor, const Time::steady_tp& now, CBox& unionBox) {
    auto tex = Pointer::mgr()->getCurrentCursorTexture();
    if (!tex)
        return false;

    const Vector2D size    = Pointer::mgr()->cursorSizeLogical();
    const Vector2D hotspot = Pointer::mgr()->hotspot();
    if (size.x < 1.0 || size.y < 1.0 || size.x > 512.0 || size.y > 512.0)
        return false;

    // Total path length inside the trail window. Samples are contiguous, so a
    // simple forward pass is enough.
    double total = 0.0;
    for (size_t i = 1; i < g_samples.size(); i++) {
        if (msBetween(g_samples[i].t, now) >= g_trailMs)
            continue;
        total += g_samples[i - 1].pos.distance(g_samples[i].pos);
    }
    if (total < 0.5)
        return false;

    // Dense, faint copies read as a smooth blur. Overlapping copies are
    // premultiplied by 1-(1-target)^(1/overlap) so they stack up to `target`
    // instead of going solid (same idea as the Windows mod).
    const double step  = std::max(1.0, total / (double)MAX_COPIES);
    const double cover = 10.0 * size.x / 32.0;
    const double overlap = std::max(1.0, cover / step);

    const CBox monitorPhysical = CBox{{0, 0}, pMonitor->m_transformedSize};
    bool       any = false;

    for (size_t i = 1; i < g_samples.size(); i++) {
        const auto& a = g_samples[i - 1];
        const auto& b = g_samples[i];

        const double segLen = a.pos.distance(b.pos);
        if (segLen < 0.5)
            continue;

        const int k = std::max(1, (int)std::ceil(segLen / step));
        for (int c = 0; c < k; c++) {
            const double t   = (double)c / (double)k;
            const auto   ts  = a.t + std::chrono::duration_cast<Time::steady_dur>((b.t - a.t) * t);
            const double age = msBetween(ts, now) / g_trailMs;
            if (age >= 1.0 || age < 0.0)
                continue;

            const double life   = 1.0 - age * age;
            const double target = g_opacity * life;
            const double alpha  = overlap > 1.0 ? 1.0 - std::pow(1.0 - target, 1.0 / overlap) : target;
            if (alpha * 255.0 < 0.5)
                continue;

            const Vector2D point = a.pos + (b.pos - a.pos) * t;
            const CBox     globalBox{point - hotspot, size};

            CBox box{point - hotspot - pMonitor->m_position, size};
            box.scale(pMonitor->m_scale);
            box.round();
            if (!box.overlaps(monitorPhysical))
                continue;

            CTexPassElement::SRenderData data;
            data.tex = tex;
            data.box = box;
            data.a   = (float)clampd(alpha, 0.0, 1.0);
            g_pHyprRenderer->addPassElement(ctx, Hyprutils::Memory::makeUnique<CTexPassElement>(std::move(data)));

            addToUnion(unionBox, any, globalBox);
        }
    }

    return any;
}

// Called instead of CPointerManager::renderSoftwareCursorsFor.
static void hkRenderSoftwareCursorsFor(void* self, Render::CRenderContext& ctx, PHLMONITOR pMonitor, const Time::steady_tp& now, CRegion& damage,
                                       std::optional<Vector2D> overridePos, bool screencopy, bool forceRender) {
    using OriginalFn = void (*)(void*, Render::CRenderContext&, PHLMONITOR, const Time::steady_tp&, CRegion&, std::optional<Vector2D>, bool, bool);
    auto original = (OriginalFn)g_pCursorHook->m_original;

    // Screencopies should not get the effect, and should always show the cursor.
    // (Opt-in via env for taking a screenshot of the effect.)
    if (screencopy) {
        if (g_screencopyDraw) {
            CBox ignored;
            drawTrail(ctx, pMonitor, now, ignored);
        }
        original(self, ctx, pMonitor, now, damage, overridePos, screencopy, forceRender);
        return;
    }

    auto& mgr = Pointer::mgr();
    if (!mgr) {
        original(self, ctx, pMonitor, now, damage, overridePos, screencopy, forceRender);
        return;
    }

    const Vector2D pos = mgr->position();

    // Clear the trail left by the previous frame. This also keeps frames coming
    // while the trail fades after the pointer stops.
    if (g_haveDamage) {
        g_pHyprRenderer->damageBox(g_damageBox);
        g_haveDamage = false;
    }

    // This hook runs once per monitor. Only the monitor the pointer is on owns
    // the trail and the hide state; other monitors just draw their normal
    // (empty) cursor pass.
    const CBox monitorLogical{pMonitor->m_position, pMonitor->m_size};
    if (!monitorLogical.containsPoint(pos)) {
        original(self, ctx, pMonitor, now, damage, overridePos, screencopy, forceRender);
        return;
    }

    sample(pos, now);

    const double speed     = currentSpeed(now);
    const bool   wasHiding = g_hiding;

    if (g_hideSpeed > 0.0) {
        if (speed > g_hideSpeed) {
            g_hiding  = true;
            g_lastFast = now;
        } else if (g_hiding && speed < g_hideSpeed * 0.5 && msBetween(g_lastFast, now) > 12.0) {
            g_hiding = false;
        }
    } else {
        g_hiding = false;
    }

    CBox unionBox;
    const bool drew = drawTrail(ctx, pMonitor, now, unionBox);

    if (drew) {
        g_damageBox  = unionBox;
        g_haveDamage = true;
    } else if (g_hiding) {
        // Never hide the cursor without a blur to replace it.
        g_hiding = false;
    }

    if (g_hiding != wasHiding) {
        // Repaint the real cursor area on the hide/show edge.
        damageCursor(pos, mgr->cursorSizeLogical(), mgr->hotspot());
    }

    if (!g_hiding)
        original(self, ctx, pMonitor, now, damage, overridePos, screencopy, forceRender);

}

APICALL EXPORT std::string PLUGIN_API_VERSION() {
    return HYPRLAND_API_VERSION;
}

APICALL EXPORT PLUGIN_DESCRIPTION_INFO PLUGIN_INIT(HANDLE handle) {
    PHANDLE = handle;

    readEnv();

    if (!Pointer::mgr()) {
        HyprlandAPI::addNotification(PHANDLE, "[pointer-blur] no pointer manager", CHyprColor{1.0, 0.3, 0.3, 1.0}, 5000);
        return {"pointer-blur", "unavailable", "OmarHesham2356", "0.1.0"};
    }

    // Software cursors let us draw the trail inside the compositor's frame and
    // (optionally) suppress the real cursor at speed. Hardware cursors can't be
    // suppressed and may not generate frames while moving.
    Pointer::mgr()->lockSoftwareAll();
    g_softwareLocked = true;

    g_pCursorHook = HyprlandAPI::createFunctionHook(PHANDLE, (void*)&Pointer::CPointerManager::renderSoftwareCursorsFor, (void*)&hkRenderSoftwareCursorsFor);
    if (!g_pCursorHook || !g_pCursorHook->hook()) {
        Pointer::mgr()->unlockSoftwareAll();
        g_softwareLocked = false;
        HyprlandAPI::addNotification(PHANDLE, "[pointer-blur] hook failed", CHyprColor{1.0, 0.3, 0.3, 1.0}, 5000);
        return {"pointer-blur", "hook failed", "OmarHesham2356", "0.1.0"};
    }

    HyprlandAPI::addNotification(PHANDLE, "[pointer-blur] loaded", CHyprColor{0.3, 0.9, 0.4, 1.0}, 3000);
    return {"pointer-blur", "Afterimage motion blur for the Hyprland cursor", "OmarHesham2356", "0.1.0"};
}

APICALL EXPORT void PLUGIN_EXIT() {
    if (g_pCursorHook) {
        HyprlandAPI::removeFunctionHook(PHANDLE, g_pCursorHook);
        g_pCursorHook = nullptr;
    }
    if (g_softwareLocked && Pointer::mgr()) {
        Pointer::mgr()->unlockSoftwareAll();
        g_softwareLocked = false;
    }
    g_samples.clear();

    if (g_haveDamage) {
        g_pHyprRenderer->damageBox(g_damageBox);
        g_haveDamage = false;
    }
}
