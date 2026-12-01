#include "app/touch_pad.h"

#include <algorithm>
#include <cmath>
#include <map>

#include "imgui.h"

namespace knid::touch_pad {
namespace {

enum : std::uint16_t {
    kA = 1 << 0, kB = 1 << 1, kSelect = 1 << 2, kStart = 1 << 3, kRight = 1 << 4,
    kLeft = 1 << 5, kUp = 1 << 6, kDown = 1 << 7, kR = 1 << 8, kL = 1 << 9,
};

struct Finger {
    float x = 0, y = 0;  // 0..1 of the window
    bool menu = false;   // went down on the Menu button (does not press anything else)
};

struct Circle {
    float x, y, r;
};
struct Box {
    float x, y, w, h;
    bool contains(float px, float py, float pad) const {
        return px >= x - pad && px <= x + w + pad && py >= y - pad && py <= y + h + pad;
    }
};

// Layout in window pixels, from the short side so it keeps its size on any aspect ratio.
struct Layout {
    Circle dpad, a, b;
    Box l, r, select, start, menu;
};

Layout layout(float w, float h) {
    const float u = std::min(w, h);
    Layout L;
    L.dpad = {0.27f * u, h - 0.33f * u, 0.19f * u};
    L.a = {w - 0.15f * u, h - 0.40f * u, 0.095f * u};
    L.b = {w - 0.37f * u, h - 0.24f * u, 0.095f * u};
    const float sw = 0.30f * u, sh = 0.11f * u;
    L.l = {0.03f * u, 0.04f * u, sw, sh};
    L.r = {w - 0.03f * u - sw, 0.04f * u, sw, sh};
    const float pw = 0.17f * u, ph = 0.075f * u;
    L.select = {w * 0.5f - 0.03f * u - pw, h - 0.03f * u - ph, pw, ph};
    L.start = {w * 0.5f + 0.03f * u, h - 0.03f * u - ph, pw, ph};
    L.menu = {w * 0.5f - pw * 0.5f, 0.03f * u, pw, ph};
    return L;
}

std::map<SDL_FingerID, Finger> g_fingers;
std::uint16_t g_keys = 0;
bool g_menu = false;
bool g_visible = true;
bool g_decided = false;  // visibility set from the controllers present at start
float g_w = 1, g_h = 1;  // window size in pixels, for hit tests

std::uint16_t hit(const Layout& L, float x, float y) {
    std::uint16_t k = 0;
    // D-pad: 8 directions, with a small dead center and a generous outer edge.
    const float dx = x - L.dpad.x, dy = y - L.dpad.y, d = std::hypot(dx, dy);
    if (d <= L.dpad.r * 1.45f && d >= L.dpad.r * 0.18f) {
        const float a = std::atan2(-dy, dx);  // up is positive
        const float sector = 3.14159265f / 8;
        if (std::fabs(a) < 3 * sector) k |= kRight;
        if (std::fabs(a) > 5 * sector) k |= kLeft;
        if (a > sector && a < 7 * sector) k |= kUp;
        if (a < -sector && a > -7 * sector) k |= kDown;
        return k;
    }
    auto in = [&](const Circle& c, float scale) { return std::hypot(x - c.x, y - c.y) <= c.r * scale; };
    // A and B: each is generous; a finger between the two presses both (as on a real GBA).
    const bool a = in(L.a, 1.45f), b = in(L.b, 1.45f);
    if (a) k |= kA;
    if (b) k |= kB;
    if (a || b) return k;
    const float pad = std::min(g_w, g_h) * 0.03f;
    if (L.l.contains(x, y, pad)) k |= kL;
    if (L.r.contains(x, y, pad)) k |= kR;
    if (L.select.contains(x, y, pad)) k |= kSelect;
    if (L.start.contains(x, y, pad)) k |= kStart;
    return k;
}

void recompute() {
    const Layout L = layout(g_w, g_h);
    g_keys = 0;
    for (const auto& [id, f] : g_fingers)
        if (!f.menu) g_keys |= hit(L, f.x * g_w, f.y * g_h);
}

void decide_initial_visibility() {
    if (g_decided) return;
    g_decided = true;
    g_visible = !SDL_HasGamepad();
}

}  // namespace

bool handle_event(const SDL_Event& e) {
    if (!kEnabled) return false;
    decide_initial_visibility();
    switch (e.type) {
        case SDL_EVENT_FINGER_DOWN:
        case SDL_EVENT_FINGER_MOTION:
        case SDL_EVENT_FINGER_UP:
        case SDL_EVENT_FINGER_CANCELED: {
            if (SDL_Window* w = SDL_GetWindowFromID(e.tfinger.windowID)) {
                int pw = 0, ph = 0;
                SDL_GetWindowSizeInPixels(w, &pw, &ph);
                if (pw > 0 && ph > 0) { g_w = float(pw); g_h = float(ph); }
            }
            if (e.type == SDL_EVENT_FINGER_UP || e.type == SDL_EVENT_FINGER_CANCELED) {
                g_fingers.erase(e.tfinger.fingerID);
            } else {
                Finger& f = g_fingers[e.tfinger.fingerID];
                f.x = e.tfinger.x;
                f.y = e.tfinger.y;
                if (e.type == SDL_EVENT_FINGER_DOWN) {
                    if (!g_visible) {  // first touch only brings the controls back
                        g_visible = true;
                        f.menu = true;
                    } else {
                        f.menu = layout(g_w, g_h).menu.contains(f.x * g_w, f.y * g_h, std::min(g_w, g_h) * 0.02f);
                        if (f.menu) g_menu = true;
                    }
                }
            }
            recompute();
            return true;
        }
        case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
        case SDL_EVENT_KEY_DOWN:
            if (e.type == SDL_EVENT_KEY_DOWN && e.key.key == SDLK_AC_BACK) return false;
            if (g_fingers.empty()) g_visible = false;
            return false;
        default:
            return false;
    }
}

void reset() {
    g_fingers.clear();
    g_keys = 0;
    g_menu = false;
}

std::uint16_t keys() { return kEnabled ? g_keys : 0; }

bool take_menu_press() {
    const bool m = g_menu;
    g_menu = false;
    return m;
}

bool visible() {
    if (!kEnabled) return false;
    decide_initial_visibility();
    return g_visible;
}

void draw(ImDrawList* dl, float width, float height) {
    if (!visible() || width <= 0 || height <= 0) return;
    // Hit tests use window pixels; drawing uses ImGui's display units. Same layout, scaled.
    const ImVec2 fb = ImGui::GetIO().DisplayFramebufferScale;
    if (fb.x > 0 && fb.y > 0) { g_w = width * fb.x; g_h = height * fb.y; }
    const float s = width / g_w;
    const Layout L = layout(g_w, g_h);
    const ImU32 fill = IM_COL32(255, 255, 255, 46), fill_on = IM_COL32(255, 255, 255, 120);
    const ImU32 line = IM_COL32(255, 255, 255, 110), text = IM_COL32(255, 255, 255, 190);
    ImFont* font = ImGui::GetFont();
    auto label = [&](ImVec2 c, const char* t, float px) {
        ImVec2 sz = font->CalcTextSizeA(px, FLT_MAX, 0, t);
        dl->AddText(font, px, ImVec2(c.x - sz.x * 0.5f, c.y - sz.y * 0.5f), text, t);
    };
    auto circle = [&](const Circle& c, const char* t, bool on) {
        ImVec2 p(c.x * s, c.y * s);
        dl->AddCircleFilled(p, c.r * s, on ? fill_on : fill, 40);
        dl->AddCircle(p, c.r * s, line, 40, 2.0f);
        label(p, t, c.r * s * 0.9f);
    };
    auto box = [&](const Box& b, const char* t, bool on) {
        ImVec2 p0(b.x * s, b.y * s), p1((b.x + b.w) * s, (b.y + b.h) * s);
        const float round = b.h * s * 0.5f;
        dl->AddRectFilled(p0, p1, on ? fill_on : fill, round);
        dl->AddRect(p0, p1, line, round, 0, 2.0f);
        label(ImVec2((p0.x + p1.x) * 0.5f, (p0.y + p1.y) * 0.5f), t, b.h * s * 0.45f);
    };
    // D-pad: a plus shape, each arm lit while held.
    {
        const float cx = L.dpad.x * s, cy = L.dpad.y * s, r = L.dpad.r * s, t = r * 0.36f;
        dl->AddCircleFilled(ImVec2(cx, cy), r * 1.08f, IM_COL32(255, 255, 255, 18), 48);
        auto arm = [&](float x0, float y0, float x1, float y1, bool on) {
            dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x1, y1), on ? fill_on : fill, t * 0.25f);
        };
        arm(cx - t, cy - r, cx + t, cy - t, g_keys & kUp);
        arm(cx - t, cy + t, cx + t, cy + r, g_keys & kDown);
        arm(cx - r, cy - t, cx - t, cy + t, g_keys & kLeft);
        arm(cx + t, cy - t, cx + r, cy + t, g_keys & kRight);
        dl->AddRectFilled(ImVec2(cx - t, cy - t), ImVec2(cx + t, cy + t), fill, 0);
    }
    circle(L.a, "A", g_keys & kA);
    circle(L.b, "B", g_keys & kB);
    box(L.l, "L", g_keys & kL);
    box(L.r, "R", g_keys & kR);
    box(L.select, "SELECT", g_keys & kSelect);
    box(L.start, "START", g_keys & kStart);
    box(L.menu, "MENU", false);
}

}  // namespace knid::touch_pad
