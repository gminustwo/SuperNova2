// The interface's toolkit: see ui.h.
#include "ui.h"

#include <SDL3/SDL.h>
#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include <map>

#include "imgui_impl_vulkan.h"
#include "imgui_internal.h"
extern "C" {
#include "../paths.h"
#include "../input_bind.h"
#include "../rt.h"
#include "../vk/signs.h"
bool vk_imgui_init(void);
uint64_t vk_imgui_texture(const void *rgba, int w, int h);
void vk_imgui_texture_part(uint64_t id, const void *rgba, int x, int y, int w, int h);
}

namespace ui {
ImDrawList *dl;
float S = 1, W = 1920, H = 1080;
double now;
static float dt;
static ImFont *fonts[3];

// ================================================================== input
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static std::vector<Key> queue, frame_keys;
struct Mouse { float x, y, wheel; bool moved, clicked, down; double at; };
static Mouse mouse = {}, in_mouse = {};
static Key held = NONE;  // a direction held: again and again after a moment
static double held_since, held_last;
static int stick_x, stick_y;

void press(Key k) {
    pthread_mutex_lock(&lock);
    queue.push_back(k);
    pthread_mutex_unlock(&lock);
}
static double clock_s(void) { return (double)SDL_GetTicksNS() / 1e9; }
static void hold(Key k, bool down) {
    pthread_mutex_lock(&lock);
    if (down) queue.push_back(k), held = k, held_since = held_last = clock_s();
    else if (held == k) held = NONE;
    pthread_mutex_unlock(&lock);
}
static void stick(int &was, float v, Key neg, Key pos) {
    int is = v < (was < 0 ? -0.4f : -0.6f) ? -1 : v > (was > 0 ? 0.4f : 0.6f) ? 1 : 0;
    if (is == was) return;
    if (was) hold(was < 0 ? neg : pos, false);
    if (is) hold(is < 0 ? neg : pos, true);
    was = is;
}
static std::string *typed;  // (type_into)
static size_t typed_max;
void type_into(std::string *text, int max_len) {
    pthread_mutex_lock(&lock);
    typed = text, typed_max = (size_t)max_len;
    pthread_mutex_unlock(&lock);
}
bool typing(const std::string *text) { return typed && (!text || typed == text); }
bool event(const SDL_Event *e) {
    if (typed) {  // (the keyboard is typing: its keys are the text's)
        pthread_mutex_lock(&lock);
        bool used = false;
        if (typed && e->type == SDL_EVENT_TEXT_INPUT) {
            for (const char *c = e->text.text; *c && typed->size() < typed_max; c++) *typed += *c;
            used = true;
        } else if (typed && e->type == SDL_EVENT_KEY_DOWN) {
            if (e->key.scancode == SDL_SCANCODE_BACKSPACE) {
                while (!typed->empty() && ((unsigned char)typed->back() & 0xC0) == 0x80) typed->pop_back();  // (a whole character)
                if (!typed->empty()) typed->pop_back();
            } else if (e->key.scancode == SDL_SCANCODE_RETURN || e->key.scancode == SDL_SCANCODE_KP_ENTER || e->key.scancode == SDL_SCANCODE_ESCAPE || e->key.scancode == SDL_SCANCODE_TAB)
                typed = nullptr;
            used = true;
        } else if (e->type == SDL_EVENT_KEY_UP)
            used = true;
        pthread_mutex_unlock(&lock);
        if (used) return true;
    }
    switch (e->type) {
    case SDL_EVENT_KEY_DOWN: case SDL_EVENT_KEY_UP: {
        const bool down = e->type == SDL_EVENT_KEY_DOWN;
        Key k = NONE;
        switch (e->key.scancode) {
        case SDL_SCANCODE_UP: case SDL_SCANCODE_W: k = UP; break;
        case SDL_SCANCODE_DOWN: case SDL_SCANCODE_S: k = DOWN; break;
        case SDL_SCANCODE_LEFT: case SDL_SCANCODE_A: k = LEFT; break;
        case SDL_SCANCODE_RIGHT: case SDL_SCANCODE_D: k = RIGHT; break;
        case SDL_SCANCODE_RETURN: case SDL_SCANCODE_KP_ENTER: case SDL_SCANCODE_SPACE: k = OK; break;
        case SDL_SCANCODE_ESCAPE: case SDL_SCANCODE_BACKSPACE: k = BACK; break;
        case SDL_SCANCODE_Q: case SDL_SCANCODE_PAGEUP: k = TAB_LEFT; break;
        case SDL_SCANCODE_E: case SDL_SCANCODE_PAGEDOWN: case SDL_SCANCODE_TAB: k = TAB_RIGHT; break;
        default: return false;
        }
        if (e->key.repeat) return true;
        if (k >= UP && k <= RIGHT) hold(k, down);
        else if (down) press(k);
        return true;
    }
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN: case SDL_EVENT_GAMEPAD_BUTTON_UP: {
        const bool down = e->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN;
        Key k = NONE;
        switch (e->gbutton.button) {
        case SDL_GAMEPAD_BUTTON_DPAD_UP: k = UP; break;
        case SDL_GAMEPAD_BUTTON_DPAD_DOWN: k = DOWN; break;
        case SDL_GAMEPAD_BUTTON_DPAD_LEFT: k = LEFT; break;
        case SDL_GAMEPAD_BUTTON_DPAD_RIGHT: k = RIGHT; break;
        case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER: k = TAB_LEFT; break;
        case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER: k = TAB_RIGHT; break;
        case SDL_GAMEPAD_BUTTON_SOUTH: case SDL_GAMEPAD_BUTTON_EAST: {  // by its label: A or Cross accepts, B or Circle goes back
            SDL_Gamepad *g = SDL_GetGamepadFromID(e->gbutton.which);
            SDL_GamepadButtonLabel l = g ? SDL_GetGamepadButtonLabel(g, (SDL_GamepadButton)e->gbutton.button) : SDL_GAMEPAD_BUTTON_LABEL_UNKNOWN;
            if (l == SDL_GAMEPAD_BUTTON_LABEL_A || l == SDL_GAMEPAD_BUTTON_LABEL_CROSS) k = OK;
            else if (l == SDL_GAMEPAD_BUTTON_LABEL_B || l == SDL_GAMEPAD_BUTTON_LABEL_CIRCLE) k = BACK;
            else k = e->gbutton.button == SDL_GAMEPAD_BUTTON_SOUTH ? OK : BACK;
            break;
        }
        default: return false;
        }
        if (k >= UP && k <= RIGHT) hold(k, down);
        else if (down) press(k);
        return true;
    }
    case SDL_EVENT_GAMEPAD_AXIS_MOTION:
        if (e->gaxis.axis == SDL_GAMEPAD_AXIS_LEFTX) stick(stick_x, (float)e->gaxis.value / 32767, LEFT, RIGHT);
        else if (e->gaxis.axis == SDL_GAMEPAD_AXIS_LEFTY) stick(stick_y, (float)e->gaxis.value / 32767, UP, DOWN);
        else return false;
        return true;
    case SDL_EVENT_MOUSE_MOTION: case SDL_EVENT_MOUSE_BUTTON_DOWN: case SDL_EVENT_MOUSE_BUTTON_UP: case SDL_EVENT_MOUSE_WHEEL: {
        SDL_Window *win = SDL_GetWindowFromID(e->motion.windowID);
        float d = win ? SDL_GetWindowPixelDensity(win) : 1;
        pthread_mutex_lock(&lock);
        if (e->type == SDL_EVENT_MOUSE_MOTION) in_mouse.x = e->motion.x * d, in_mouse.y = e->motion.y * d, in_mouse.moved = true, in_mouse.at = clock_s();
        else if (e->type == SDL_EVENT_MOUSE_WHEEL) in_mouse.wheel += e->wheel.y;
        else if (e->button.button == SDL_BUTTON_LEFT) {
            in_mouse.x = e->button.x * d, in_mouse.y = e->button.y * d, in_mouse.at = clock_s();
            in_mouse.down = e->type == SDL_EVENT_MOUSE_BUTTON_DOWN;
            if (in_mouse.down) in_mouse.clicked = in_mouse.moved = true;
        } else if (e->button.button == SDL_BUTTON_RIGHT && e->type == SDL_EVENT_MOUSE_BUTTON_DOWN) queue.push_back(BACK);
        pthread_mutex_unlock(&lock);
        return true;
    }
    default: return false;
    }
}
bool pressed(Key k) {
    for (size_t i = 0; i < frame_keys.size(); i++)
        if (frame_keys[i] == k) { frame_keys.erase(frame_keys.begin() + (long)i); return true; }
    return false;
}
bool mouse_shown(void) { return in_mouse.at > 0 && clock_s() - in_mouse.at < 10; }

// ================================================================== items
struct Known { std::string id; Box b; };
static std::vector<Known> known;  // this frame's, in order
static std::string at;            // the one pointed at
static std::map<std::string, float> glows;
static bool was_there;
void focus(const std::string &id) { at = id, was_there = true; }
bool focused(const std::string &id) { return at == id; }
static bool inside(const Box &b) { return mouse.x >= b.x * S && mouse.x < (b.x + b.w) * S && mouse.y >= b.y * S && mouse.y < (b.y + b.h) * S; }
static bool input_held;  // (hold_input)
void hold_input(bool on) { input_held = on; }
Item item(const std::string &id, Box b, bool sides) {
    known.push_back({id, b});
    if (!input_held && mouse.moved && inside(b)) at = id;
    Item it = {at == id, false, 0, 0};
    if (it.lit) was_there = true;
    if (it.lit && !input_held) {
        if (pressed(OK)) it.chosen = true;
        if (mouse.clicked && inside(b)) it.chosen = true, mouse.clicked = false;
        if (sides) {
            if (pressed(LEFT)) it.step = -1;
            if (pressed(RIGHT)) it.step = 1;
        }
    }
    float &g = glows[id];
    g += ((it.lit ? 1.f : 0.f) - g) * (1 - expf(-dt * 18));
    it.glow = g;
    return it;
}
static void move(Key k) {  // to the nearest one that way
    const Known *from = NULL, *best = NULL;
    for (auto &i : known) if (i.id == at) from = &i;
    if (!from) { if (!known.empty()) at = known[0].id; return; }
    float fx = from->b.x + from->b.w / 2, fy = from->b.y + from->b.h / 2, least = 1e30f;
    const bool across = k == LEFT || k == RIGHT;
    for (auto &i : known) {
        if (&i == from) continue;
        float x = i.b.x + i.b.w / 2 - fx, y = i.b.y + i.b.h / 2 - fy;
        float along = k == LEFT ? -x : k == RIGHT ? x : k == UP ? -y : y;
        if (along < 4) continue;
        // (how far aside: nothing where they overlap)
        float aside = across ? fmaxf(0, fabsf(y) - (i.b.h + from->b.h) / 2) : fmaxf(0, fabsf(x) - (i.b.w + from->b.w) / 2);
        float far = along + aside * 3 + (aside > 0 ? 3000 : 0) + fabsf(across ? y : x) * 0.1f;  // (what's in line comes first)
        if (far < least) least = far, best = &i;
    }
    if (best) at = best->id;
}

// ================================================================== frames
bool begin(float w, float h) {
    if (!ImGui::GetCurrentContext()) {
        IMGUI_CHECKVERSION();
        ImGui::CreateContext();
        ImGuiIO &io = ImGui::GetIO();
        io.IniFilename = NULL;
        char p[1200];
        static const ImWchar ranges[] = {0x20, 0x17F, 0x2010, 0x2026, 0x2122, 0x2122, 0};
        static const float sizes[] = {34, 52, 104};
        if (rt_resource("Baloo2-SemiBold.ttf", "third_party/fonts/Baloo2/Baloo2-SemiBold.ttf", p, sizeof p))
            for (int i = 0; i < 3; i++) fonts[i] = io.Fonts->AddFontFromFileTTF(p, sizes[i] * 1.6f, NULL, ranges);
        if (!fonts[0]) LOG("[ui] no font of our own: ImGui's\n"), fonts[0] = fonts[1] = fonts[2] = io.Fonts->AddFontDefault();
    }
    if (!vk_imgui_init()) return false;
    S = fminf(h / 1080, w / 1440);
    W = w / S, H = h / S;
    double t = clock_s();
    dt = now > 0 ? (float)fmin(t - now, 0.1) : 0.016f;
    now = t;
    pthread_mutex_lock(&lock);
    if (held != NONE && t - held_since > 0.38 && t - held_last > 0.07) queue.push_back(held), held_last = t;
    frame_keys.swap(queue);
    queue.clear();
    mouse = in_mouse;
    in_mouse.moved = in_mouse.clicked = false, in_mouse.wheel = 0;
    pthread_mutex_unlock(&lock);
    ImGuiIO &io = ImGui::GetIO();
    io.DisplaySize = ImVec2(w, h);
    io.DeltaTime = dt > 0 ? dt : 0.001f;
    ImGui_ImplVulkan_NewFrame();
    ImGui::NewFrame();
    dl = ImGui::GetBackgroundDrawList();
    known.clear();
    was_there = false;
    return true;
}
void end(void *cmd) {
    for (Key k : {UP, DOWN, LEFT, RIGHT}) while (pressed(k)) move(k);
    if (!was_there && !known.empty()) at = known[0].id;  // (it's gone: the first)
    ImGui::Render();
    ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(), (VkCommandBuffer)cmd);
}

// ================================================================== text
float text_width(Font f, float size, const std::string &t) { return fonts[f]->CalcTextSizeA(size * 1.6f, 1e9f, 0, t.c_str()).x; }
void text(Font f, float size, float x, float y, ImU32 color, const std::string &t, float align, bool shadow) {
    float px = size * 1.6f * S, w = fonts[f]->CalcTextSizeA(px, 1e9f, 0, t.c_str()).x;  // (Baloo's letters are small in their line)
    ImVec2 p(x * S - w * align, y * S - px * 0.5f);
    if (shadow) dl->AddText(fonts[f], px, ImVec2(p.x + 2.5f * S, p.y + 3 * S), IM_COL32(0, 10, 40, (color >> 24) * 150 / 255), t.c_str());
    dl->AddText(fonts[f], px, p, color, t.c_str());
}
float text_wrapped(Font f, float size, float x, float y, float width, ImU32 color, const std::string &t) {
    float px = size * 1.6f * S, line = size * 1.22f * S, at_y = y * S - (px - line) / 2;
    const char *s = t.c_str(), *e = s + t.size();
    while (s < e) {
        const char *nl = strchr(s, '\n'), *stop = nl ? nl : e;
        const char *brk = fonts[f]->CalcWordWrapPositionA(px / fonts[f]->FontSize, s, stop, width * S);
        if (brk == s && s < stop) brk = s + 1;
        dl->AddText(fonts[f], px, ImVec2(x * S, at_y), color, s, brk);
        at_y += line;
        s = brk;
        if (nl && s >= nl) s = nl + 1;
        else while (s < e && *s == ' ') s++;
    }
    return (at_y + (px - line) / 2) / S - y;
}

// ================================================================== shapes
static ImU32 fade(ImU32 c, float a) { return (c & 0xFFFFFF) | (ImU32)((float)(c >> 24) * a) << 24; }
static ImU32 blend(ImU32 a, ImU32 b, float t) {
    ImVec4 x = ImGui::ColorConvertU32ToFloat4(a), y = ImGui::ColorConvertU32ToFloat4(b);
    return ImGui::ColorConvertFloat4ToU32(ImVec4(x.x + (y.x - x.x) * t, x.y + (y.y - x.y) * t, x.z + (y.z - x.z) * t, x.w + (y.w - x.w) * t));
}
static void gradient(ImVec2 a, ImVec2 b, float round, ImU32 top, ImU32 bottom) {
    int v0 = dl->VtxBuffer.Size;
    dl->AddRectFilled(a, b, WHITE, round);
    for (int i = v0; i < dl->VtxBuffer.Size; i++) {
        ImDrawVert &v = dl->VtxBuffer[i];
        float t = (v.pos.y - a.y) / (b.y - a.y);
        ImU32 c = blend(top, bottom, t < 0 ? 0 : t > 1 ? 1 : t);
        v.col = (c & 0xFFFFFF) | ((c >> 24) * (v.col >> 24) / 255) << 24;  // (its soft edge kept)
    }
}
void pill(Box b, float glow, bool on) {
    float grow = glow * 5;
    ImVec2 a = P(b.x - grow, b.y - grow * 0.6f), z = P(b.x + b.w + grow, b.y + b.h + grow * 0.6f);
    float r = (z.y - a.y) / 2;
    dl->AddRectFilled(ImVec2(a.x, a.y + 5 * S), ImVec2(z.x, z.y + 7 * S), IM_COL32(0, 20, 60, 90), r);
    for (int i = 3; i > 0 && glow > 0.02f; i--) {
        float o = (float)i * 5 * S;
        dl->AddRectFilled(ImVec2(a.x - o, a.y - o), ImVec2(z.x + o, z.y + o), IM_COL32(60, 225, 255, (int)(34 * glow)), r + o);
    }
    dl->AddRectFilled(a, z, on ? blend(IM_COL32(0, 196, 226, 255), IM_COL32(40, 236, 255, 255), glow) : IM_COL32(120, 140, 150, 255), r);
    float e = 5 * S;
    gradient(ImVec2(a.x + e, a.y + e), ImVec2(z.x - e, z.y - e), r - e,
             !on ? IM_COL32(176, 186, 194, 255) : blend(IM_COL32(255, 255, 255, 255), IM_COL32(176, 220, 255, 255), glow),
             !on ? IM_COL32(150, 160, 170, 255) : blend(IM_COL32(214, 228, 238, 255), IM_COL32(98, 168, 246, 255), glow));
}
bool button(const std::string &id, Box b, const std::string &label, float size, bool on) {
    Item it = item(id, b);
    pill(b, it.glow, on);
    text(NORMAL, size, b.x + b.w / 2, b.y + b.h / 2, on ? INK : IM_COL32(90, 100, 112, 255), label, 0.5f);
    return it.chosen && on;
}
void panel(Box b, const std::string &title) {
    ImVec2 a = P(b.x, b.y), z = P(b.x + b.w, b.y + b.h);
    float r = 34 * S;
    dl->AddRectFilled(ImVec2(a.x, a.y + 8 * S), ImVec2(z.x, z.y + 10 * S), IM_COL32(0, 10, 40, 110), r);
    gradient(a, z, r, IM_COL32(0, 150, 164, 238), IM_COL32(0, 92, 126, 242));
    dl->AddRect(a, z, IM_COL32(150, 244, 250, 120), r, 0, 2.5f * S);
    if (!title.empty()) text(LARGE, 46, b.x + 44, b.y + 52, WHITE, title, 0, true);
}
void star(float x, float y, float r, ImU32 fill, ImU32 edge, float turn) {
    // five fat points with round tips: a star's outline, its corners cut to curves
    ImVec2 c = P(x, y), p[10];
    for (int i = 0; i < 10; i++) {
        float a = -1.5707963f + turn + (float)i * 0.62831853f, q = (i & 1 ? 0.56f : 1.f) * r * S;
        p[i] = ImVec2(c.x + cosf(a) * q, c.y + sinf(a) * q);
    }
    for (int pass = 0; pass < 2; pass++) {
        if (!pass && !(edge >> 24)) continue;
        float k = pass ? 1 : 1.34f;
        ImVec2 o[60];
        int n = 0;
        for (int i = 0; i < 10; i++) {
            ImVec2 u = p[(i + 9) % 10], v = p[i], w = p[(i + 1) % 10];
            float cut = i & 1 ? 0.18f : 0.42f;
            ImVec2 s(v.x + (u.x - v.x) * cut, v.y + (u.y - v.y) * cut), e(v.x + (w.x - v.x) * cut, v.y + (w.y - v.y) * cut);
            for (int j = 0; j <= 4; j++) {
                float t = (float)j / 4, m = 1 - t;
                ImVec2 q(m * m * s.x + 2 * m * t * v.x + t * t * e.x, m * m * s.y + 2 * m * t * v.y + t * t * e.y);
                o[n++] = ImVec2(c.x + (q.x - c.x) * k, c.y + (q.y - c.y) * k);
            }
        }
        dl->AddConcavePolyFilled(o, n, pass ? fill : edge);
    }
}
uint64_t picture(const void *rgba, int w, int h) { return vk_imgui_texture(rgba, w, h); }
void image(uint64_t tex, Box b, float alpha) {
    if (tex) dl->AddImage((ImTextureID)tex, P(b.x, b.y), P(b.x + b.w, b.y + b.h), ImVec2(0, 0), ImVec2(1, 1), IM_COL32(255, 255, 255, (int)(255 * alpha)));
}

// ================================================================== button signs
// One picture with a place for each, drawn as they're asked for, and again once the device or the bindings have changed
float sign(int what, float x, float y, float size) {
    enum { SHEET = 1024, ZW = 100, ZH = 102, ACROSS = SHEET / ZW };  // (1.2 times the games' own size: enough for 4K)
    static uint64_t sheet;
    static SignsState was;
    static bool made[SIGN_COUNT];
    static std::map<int, int> places;  // (in the order they were first asked for)
    static double looked = -1;
    if (looked != now) {  // (once a frame)
        SignsState is;
        signs_state(&is);
        if (memcmp(&is, &was, sizeof is)) was = is, memset(made, 0, sizeof made);
        looked = now;
    }
    if (!sheet) sheet = picture(std::vector<uint8_t>(SHEET * SHEET * 4).data(), SHEET, SHEET);
    const float w = size * SIGN_W / SIGN_H;
    if (what < 0 || what >= SIGN_COUNT || !sheet) return w;
    auto p = places.find(what);
    if (p == places.end()) {
        if (places.size() >= ACROSS * (SHEET / ZH)) return w;
        p = places.insert({what, (int)places.size()}).first;
    }
    const int px = p->second % ACROSS * ZW, py = p->second / ACROSS * ZH;
    if (!made[what]) {
        std::vector<uint8_t> rgba(ZW * ZH * 4);
        const Canvas c = {rgba.data(), ZW, ZH, 1.2f, 0, 0, false};
        sign_draw(&c, &was, what, NULL, NULL);
        vk_imgui_texture_part(sheet, rgba.data(), px, py, ZW, ZH);
        made[what] = true;
    }
    dl->AddImage((ImTextureID)sheet, P(x, y - size / 2), P(x + w, y + size / 2), ImVec2((float)px / SHEET, (float)py / SHEET),
                 ImVec2(((float)px + SIGN_W * 1.2f) / SHEET, ((float)py + SIGN_H * 1.2f) / SHEET));
    return w;
}
void hints(float x, float y, const std::vector<Hint> &list, float align, float size, ImU32 color) {
    const float high = size * 1.62f, wide = high * SIGN_W / SIGN_H, gap = size * 1.5f, near = size * 0.3f;
    float w = -gap;
    for (auto &h : list) w += gap + (float)h.signs.size() * (wide + 2) + near + text_width(SMALL, size, h.text);
    x -= w * align;
    for (auto &h : list) {
        for (int s : h.signs) x += sign(s, x, y, high) + 2;
        x += near;
        text(SMALL, size, x, y, color, h.text, 0, true);
        x += text_width(SMALL, size, h.text) + gap;
    }
}

// ================================================================== the sky
static float noise(uint32_t n) {
    n = (n ^ 61) ^ (n >> 16), n *= 9, n ^= n >> 4, n *= 0x27d4eb2d, n ^= n >> 15;
    return (float)(n & 0xFFFFFF) / 16777215.f;
}
void sky(float dim) {
    static uint64_t soft;
    if (!soft) {  // a soft round glow
        std::vector<uint32_t> px(128 * 128);
        for (int y = 0; y < 128; y++)
            for (int x = 0; x < 128; x++) {
                float dx = ((float)x - 63.5f) / 63.5f, dy = ((float)y - 63.5f) / 63.5f, d = sqrtf(dx * dx + dy * dy), a = d < 1 ? (1 - d) * (1 - d) * (1 + 2 * d) : 0;
                px[(size_t)(y * 128 + x)] = 0xFFFFFF | (uint32_t)(a * 255) << 24;
            }
        soft = picture(px.data(), 128, 128);
    }
    ImVec2 z(W * S, H * S);
    dl->AddRectFilledMultiColor(ImVec2(0, 0), z, IM_COL32(6, 10, 44, 255), IM_COL32(10, 14, 58, 255), IM_COL32(28, 52, 128, 255), IM_COL32(18, 34, 100, 255));
    float t = (float)fmod(now, 100000);
    // nebulas, drifting
    static const struct { float x, y, r, dx; ImU32 c; } neb[] = {
        {0.20f, 0.30f, 900, 0.011f, IM_COL32(30, 120, 220, 70)}, {0.62f, 0.12f, 760, 0.017f, IM_COL32(150, 60, 210, 58)},
        {0.85f, 0.62f, 980, 0.013f, IM_COL32(20, 150, 210, 64)}, {0.45f, 0.85f, 820, 0.019f, IM_COL32(90, 70, 220, 54)},
        {0.58f, 0.42f, 520, 0.023f, IM_COL32(240, 140, 220, 34)}};
    for (int i = 0; i < 5; i++) {
        float x = (neb[i].x + sinf(t * neb[i].dx + (float)i) * 0.05f) * W, y = (neb[i].y + cosf(t * neb[i].dx * 1.3f + (float)i * 2) * 0.05f) * H, r = neb[i].r;
        dl->AddImage((ImTextureID)soft, P(x - r, y - r * 0.72f), P(x + r, y + r * 0.72f), ImVec2(0, 0), ImVec2(1, 1), neb[i].c);
    }
    // stars in three depths, twinkling
    for (uint32_t i = 0; i < 420; i++) {
        int d = (int)(i % 3);
        float x = fmodf(noise(i * 3 + 1) * (W + 40) + t * (2.f + (float)d * 3.5f), W + 40) - 20, y = noise(i * 3 + 2) * H;
        float tw = 0.55f + 0.45f * sinf(t * (0.8f + noise(i * 7) * 2) + (float)i), r = (0.9f + (float)d * 0.55f + noise(i * 5) * 0.8f);
        ImU32 c = i % 11 == 0 ? IM_COL32(255, 226, 150, 255) : i % 7 == 0 ? IM_COL32(150, 220, 255, 255) : WHITE;
        dl->AddCircleFilled(P(x, y), r * S, fade(c, tw * (0.5f + 0.25f * (float)d)), 8);
        if (i % 37 == 0) {  // a bright one, with rays
            float l = (9 + 7 * tw) * S;
            ImVec2 p = P(x, y);
            dl->AddLine(ImVec2(p.x - l, p.y), ImVec2(p.x + l, p.y), fade(c, 0.35f * tw), 1.4f * S);
            dl->AddLine(ImVec2(p.x, p.y - l), ImVec2(p.x, p.y + l), fade(c, 0.35f * tw), 1.4f * S);
        }
    }
    // Star Bits falling now and then
    static const ImU32 bits[] = {IM_COL32(255, 214, 60, 255), IM_COL32(190, 90, 240, 255), IM_COL32(80, 200, 110, 255), IM_COL32(80, 150, 255, 255), IM_COL32(255, 110, 110, 255)};
    for (uint32_t i = 0; i < 5; i++) {
        float every = 9 + (float)i * 2.7f, u = t / every + (float)i * 0.37f, n = floorf(u), f = (u - n) * every / 2.6f;
        if (f > 1) continue;
        float x0 = noise((uint32_t)n * 13 + i) * W, x = x0 + f * 420, y = -60 + f * (H * 0.9f);
        ImU32 c = bits[(i + (uint32_t)n) % 5];
        for (int k = 8; k > 0; k--) dl->AddCircleFilled(P(x - (float)k * 13, y - (float)k * 24), (7 - (float)k * 0.7f) * S, fade(c, 0.10f * (1 - f)), 10);
        star(x, y, 13, fade(c, 1 - f * f), fade(WHITE, 0.5f * (1 - f)), t * 5);
    }
    if (dim > 0) dl->AddRectFilled(ImVec2(0, 0), z, IM_COL32(0, 4, 24, (int)(255 * dim)));
}

// ================================================================== settings lists
void rows(const std::string &id, Box b, const std::vector<Row> &list) {
    static std::map<std::string, float> scrolls;
    float &scroll = scrolls[id], total = 0;
    // Long audio descriptions have their own column in the Sound tab.
    const bool audio = id == "page/Sound" && list.size() >= 4;
    const bool side = audio && b.w >= 1080;
    const float height = 74, help_h = side ? 0 : audio ? 220 : 100, vw = side ? 338 : 400;
    if (side) b.w -= 440;
    Box v = {b.x, b.y, b.w, b.h - help_h};
    for (auto &r : list) total += r.heading ? 58 : height;
    float most = fmaxf(0, total - v.h), want = scroll, y = v.y - scroll;
    std::string help;
    dl->PushClipRect(P(v.x - 20, v.y - 4), P(v.x + v.w + 30, v.y + v.h + 2), true);
    for (auto &r : list) {
        if (r.heading) {
            text(SMALL, 25, b.x + 18, y + 34, YELLOW, r.name);
            dl->AddLine(P(b.x + 30 + text_width(SMALL, 25, r.name), y + 35), P(b.x + b.w - 10, y + 35), IM_COL32(255, 255, 255, 60), 2 * S);
            y += 58;
            continue;
        }
        Box q = {b.x, y + 4, b.w, height - 8};
        const bool on = !r.enabled || r.enabled(), shown = q.y + q.h > v.y + 2 && q.y < v.y + v.h - 2, moved = mouse.moved, clicked = mouse.clicked;
        if (!shown) mouse.moved = mouse.clicked = false;  // (out of sight: not under the mouse)
        Item it = item(id + "/" + r.id + r.name, q, (bool)r.step);
        if (!shown) mouse.moved = moved, mouse.clicked = clicked;
        if (it.lit) {
            help = r.help;
            if (q.y < v.y + 10 && !mouse.moved) want = fmaxf(0, scroll - (v.y + 10 - q.y));
            if (q.y + q.h > v.y + v.h - 10 && !mouse.moved) want = fminf(most, scroll + (q.y + q.h - v.y - v.h + 10));
        }
        if (it.glow > 0.02f) {
            ImVec2 a = P(q.x, q.y), z = P(q.x + q.w, q.y + q.h);
            dl->AddRectFilled(a, z, IM_COL32(255, 255, 255, (int)(44 * it.glow)), q.h / 2 * S);
            dl->AddRect(a, z, IM_COL32(120, 250, 255, (int)(230 * it.glow)), q.h / 2 * S, 0, 3 * S);
        }
        ImU32 ink = on ? WHITE : IM_COL32(255, 255, 255, 110);
        float my = q.y + q.h / 2, right = q.x + q.w - 30;
        text(NORMAL, 31, q.x + 34, my, ink, r.name);
        if (r.value && r.bar) {
            float x0 = right - vw + 40, x1 = x0 + (side ? 145 : 212);
            float f = r.bar();
            dl->AddRectFilled(P(x0, my - 7), P(x1, my + 7), IM_COL32(0, 50, 70, 190), 7 * S);
            if (f > 0.01f) dl->AddRectFilled(P(x0, my - 7), P(x0 + (x1 - x0) * f, my + 7), on ? CYAN : IM_COL32(150, 190, 200, 160), 7 * S);
            star(x0 + (x1 - x0) * f, my, 15, on ? YELLOW : IM_COL32(190, 190, 170, 255), WHITE);
            text(SMALL, 28, right - 36, my, ink, r.value(), 1);
            if (on && it.lit && mouse.down && mouse.x >= (x0 - 14) * S && mouse.x <= (x1 + 14) * S && r.step) {  // dragged
                float g = (mouse.x / S - x0) / (x1 - x0);
                for (int k = 0; k < 40 && r.bar() + 0.024f < g; k++) r.step(1);
                for (int k = 0; k < 40 && r.bar() - 0.024f > g; k++) r.step(-1);
                it.chosen = false;
            }
        } else if (r.value) {
            const std::string t = r.value();
            const int s = r.sign ? r.sign() : -1;
            const float sw = s >= 0 ? 50 : 0, tw = text_width(SMALL, 29, t), x = right - vw / 2 - (sw + tw) / 2;
            if (s >= 0) sign(s, x - 6, my, 50);
            text(SMALL, 29, x + sw, my, it.lit && on ? YELLOW : ink, t, 0);
        }
        if (r.step) {  // the arrows
            for (int d = -1; d <= 1; d += 2) {
                float x = d < 0 ? right - vw + 8 : right - 8, s = 11 + 3 * it.glow, k = (float)d;
                ImU32 c = on ? fade(WHITE, 0.45f + 0.55f * it.glow) : IM_COL32(255, 255, 255, 60);
                dl->AddTriangleFilled(P(x - s * 0.7f * k, my - s), P(x + s * 0.8f * k, my), P(x - s * 0.7f * k, my + s), c);
            }
            if (on && it.chosen && !r.choose)  // (a click on the left half goes back; OK and the rest go on)
                it.step = mouse.down && mouse.x < (right - vw / 2) * S && mouse.x > (right - vw - 20) * S ? -1 : 1;
        } else if (r.choose) {
            float x = right - 8, s = 11 + 3 * it.glow;
            dl->AddTriangleFilled(P(x - s * 0.7f, my - s), P(x + s * 0.8f, my), P(x - s * 0.7f, my + s), on ? fade(WHITE, 0.45f + 0.55f * it.glow) : IM_COL32(255, 255, 255, 60));
        }
        if (on && it.step && r.step) r.step(it.step);
        if (on && it.chosen && r.choose) r.choose();
        y += height;
    }
    dl->PopClipRect();
    if (mouse.wheel != 0) want = scroll = fminf(most, fmaxf(0, scroll - mouse.wheel * 90));
    scroll += (fminf(most, want) - scroll) * (1 - expf(-dt * 16));
    if (most > 0) {  // where in it
        float len = v.h * v.h / total, top = v.y + (v.h - len) * (scroll / most);
        dl->AddRectFilled(P(b.x + b.w + 14, top), P(b.x + b.w + 20, top + len), IM_COL32(255, 255, 255, 120), 3 * S);
    }
    if (side) {
        const float x = b.x + b.w + 20;
        dl->AddLine(P(x, b.y), P(x, b.y + b.h), IM_COL32(255, 255, 255, 70), 2 * S);
        text_wrapped(SMALL, 25, x + 24, b.y + 12, 394, SOFT, help);
        return;
    }
    dl->AddLine(P(b.x + 6, v.y + v.h + 10), P(b.x + b.w - 6, v.y + v.h + 10), IM_COL32(255, 255, 255, 70), 2 * S);
    text_wrapped(SMALL, 25, b.x + 22, v.y + v.h + 20, b.w - 44, SOFT, help);
}
}  // namespace ui
