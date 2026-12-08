// psx_menu_provider_imgui.cpp -- SDL input and Dear ImGui presentation for
// recomp-ui's psxrecomp menu provider (recomp_ui_psx_menu.h). The model and
// its wiring to the runtime live in psx_menu_provider.cpp.
#if defined(__has_include)
#if __has_include("psx_menu_host.h")
#define RUI_PSX_HAS_MENU_HOST 1
#endif
#endif

#if defined(RUI_PSX_HAS_MENU_HOST)
#include "psx_menu_provider_internal.h"

#include "imgui.h"
#include "imgui_impl_opengl3.h"

#if defined(LNG_SDL3)
#include <SDL3/SDL.h>
#else
#include <SDL.h>
#endif

#include <cfloat>
#include <cmath>
#include <cstdint>
#include <vector>

namespace rui_psx {
namespace {

ImGuiContext *g_ctx = nullptr;   // GL thread
bool g_gl_ready = false;
uint64_t g_last_ns = 0;
unsigned g_pad_held = 0;         // main thread

// Touch and mouse. The main thread queues taps and drags in window-relative
// coordinates (0..1); draw() feeds them to ImGui as a touch-screen mouse.
// Between taps the pointer stays off-screen, so hover never moves the
// selection under a keyboard or pad player. A drag scrolls the list under
// the finger and cancels the tap.
enum PointerKind { POINTER_MOVE, POINTER_DOWN, POINTER_UP, POINTER_CANCEL };
struct PointerEvent { float x, y; PointerKind kind; bool touch; };
std::vector<PointerEvent> g_pointer_queue;  // under lock()
#if defined(LNG_SDL3)
SDL_FingerID g_finger = 0;       // main thread: the finger driving the menu
bool g_mouse_down = false;       // main thread
#endif
bool g_pointer_active = false;   // GL thread: a press is in progress
bool g_pointer_drag = false;     // GL thread: this press became a drag
ImVec2 g_pointer_start;          // GL thread
ImVec2 g_pointer_last;           // GL thread

void queue_pointer(float x, float y, PointerKind kind, bool touch) {
    if (g_pointer_queue.size() < 256) g_pointer_queue.push_back({x, y, kind, touch});
}

#if defined(LNG_SDL3)
constexpr unsigned kBack = 1u << SDL_GAMEPAD_BUTTON_BACK;
constexpr unsigned kL3 = 1u << SDL_GAMEPAD_BUTTON_LEFT_STICK;
#endif

int key_input(int key) {
    switch (key) {
    case SDLK_UP: return RECOMP_RUNTIME_UI_INPUT_UP;
    case SDLK_DOWN: return RECOMP_RUNTIME_UI_INPUT_DOWN;
    case SDLK_LEFT: return RECOMP_RUNTIME_UI_INPUT_LEFT;
    case SDLK_RIGHT: return RECOMP_RUNTIME_UI_INPUT_RIGHT;
    case SDLK_RETURN: case SDLK_SPACE: case SDLK_KP_ENTER: return RECOMP_RUNTIME_UI_INPUT_ACCEPT;
    case SDLK_ESCAPE: case SDLK_BACKSPACE: return RECOMP_RUNTIME_UI_INPUT_BACK;
    default: return -1;
    }
}

}  // namespace

int sdl_event(const void *p) {
    if (!p) return 0;
    const SDL_Event &e = *static_cast<const SDL_Event *>(p);
    std::lock_guard<std::mutex> lk(lock());
    RecompRuntimeUi *ui = model();
    if (!ui) return 0;
    const bool open = recomp_runtime_ui_is_open(ui) != 0;
#if defined(LNG_SDL3)
    if (e.type == SDL_EVENT_KEY_DOWN) {
        const SDL_Keycode k = e.key.key;
        const bool ctrl = (e.key.mod & SDL_KMOD_CTRL) != 0;
        if (!e.key.repeat && (k == SDLK_F10 || (ctrl && k == SDLK_L))) {
            input(RECOMP_RUNTIME_UI_INPUT_TOGGLE);
            return 1;
        }
        if (!open) return 0;
        const int in = key_input((int)k);
        if (in >= 0) recomp_runtime_ui_handle_input(ui, (RecompRuntimeUiInput)in, 1, e.key.repeat ? 1 : 0);
        return 1;
    }
    if (e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN || e.type == SDL_EVENT_GAMEPAD_BUTTON_UP) {
        const unsigned bit = 1u << e.gbutton.button;
        const bool down = e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN;
        const unsigned before = g_pad_held;
        g_pad_held = down ? (g_pad_held | bit) : (g_pad_held & ~bit);
        if (down && (g_pad_held & (kBack | kL3)) == (kBack | kL3) && (before & (kBack | kL3)) != (kBack | kL3)) {
            input(RECOMP_RUNTIME_UI_INPUT_TOGGLE);
            return 1;
        }
        if (!open) return 0;
        if (down) {
            int in = -1;
            switch (e.gbutton.button) {
            case SDL_GAMEPAD_BUTTON_DPAD_UP: in = RECOMP_RUNTIME_UI_INPUT_UP; break;
            case SDL_GAMEPAD_BUTTON_DPAD_DOWN: in = RECOMP_RUNTIME_UI_INPUT_DOWN; break;
            case SDL_GAMEPAD_BUTTON_DPAD_LEFT: in = RECOMP_RUNTIME_UI_INPUT_LEFT; break;
            case SDL_GAMEPAD_BUTTON_DPAD_RIGHT: in = RECOMP_RUNTIME_UI_INPUT_RIGHT; break;
            case SDL_GAMEPAD_BUTTON_SOUTH: in = RECOMP_RUNTIME_UI_INPUT_ACCEPT; break;
            case SDL_GAMEPAD_BUTTON_EAST: in = RECOMP_RUNTIME_UI_INPUT_BACK; break;
            default: break;
            }
            if (in >= 0) recomp_runtime_ui_handle_input(ui, (RecompRuntimeUiInput)in, 1, 0);
        }
        return 1;
    }
    if (!open) {
        g_finger = 0;
        g_mouse_down = false;
        return 0;
    }
    switch (e.type) {
    case SDL_EVENT_FINGER_DOWN:
        if (!g_finger) {
            g_finger = e.tfinger.fingerID;
            queue_pointer(e.tfinger.x, e.tfinger.y, POINTER_DOWN, true);
        }
        return 1;
    case SDL_EVENT_FINGER_MOTION:
        if (e.tfinger.fingerID == g_finger) queue_pointer(e.tfinger.x, e.tfinger.y, POINTER_MOVE, true);
        return 1;
    case SDL_EVENT_FINGER_UP: case SDL_EVENT_FINGER_CANCELED:
        if (e.tfinger.fingerID == g_finger) {
            g_finger = 0;
            queue_pointer(e.tfinger.x, e.tfinger.y,
                          e.type == SDL_EVENT_FINGER_UP ? POINTER_UP : POINTER_CANCEL, true);
        }
        return 1;
    case SDL_EVENT_MOUSE_BUTTON_DOWN: case SDL_EVENT_MOUSE_BUTTON_UP: case SDL_EVENT_MOUSE_MOTION: {
        // Touch also arrives as synthetic mouse events; the finger path has it.
        const SDL_MouseID which = e.type == SDL_EVENT_MOUSE_MOTION ? e.motion.which : e.button.which;
        const SDL_WindowID wid = e.type == SDL_EVENT_MOUSE_MOTION ? e.motion.windowID : e.button.windowID;
        if (which == SDL_TOUCH_MOUSEID) return 1;
        if (e.type != SDL_EVENT_MOUSE_MOTION && e.button.button != SDL_BUTTON_LEFT) return 1;
        if (e.type == SDL_EVENT_MOUSE_MOTION && !g_mouse_down) return 1;
        SDL_Window *win = SDL_GetWindowFromID(wid);
        int w = 0, h = 0;
        if (!win || !SDL_GetWindowSize(win, &w, &h) || w <= 0 || h <= 0) return 1;
        const float x = e.type == SDL_EVENT_MOUSE_MOTION ? e.motion.x : e.button.x;
        const float y = e.type == SDL_EVENT_MOUSE_MOTION ? e.motion.y : e.button.y;
        const PointerKind kind = e.type == SDL_EVENT_MOUSE_MOTION ? POINTER_MOVE
            : e.type == SDL_EVENT_MOUSE_BUTTON_DOWN ? POINTER_DOWN : POINTER_UP;
        if (kind == POINTER_DOWN) g_mouse_down = true;
        if (kind == POINTER_UP) g_mouse_down = false;
        queue_pointer(x / (float)w, y / (float)h, kind, false);
        return 1;
    }
    default:
        break;
    }
    switch (e.type) {  // the game sees no input while the menu is open
    case SDL_EVENT_KEY_UP: case SDL_EVENT_TEXT_INPUT: case SDL_EVENT_GAMEPAD_AXIS_MOTION:
    case SDL_EVENT_MOUSE_WHEEL:
        return 1;
    default:
        return 0;
    }
#else
    (void)e; (void)open;
    return 0;  // SDL2 hosts: drive it with recomp_ui_psx_menu_input()
#endif
}

namespace {

// GL thread, lock() held, g_ctx current: hand queued taps and drags to ImGui.
void feed_pointer(ImGuiIO &io, float w, float h) {
    // A finger must travel this far before a press counts as a drag.
    const float slop = std::fmax(12.0f, std::fmin(w, h) * 0.02f);
    // ImGui scrolls 5 font heights per wheel step (about; the menu may
    // scale its fonts, then the list moves a little faster or slower).
    const float font = io.Fonts && io.Fonts->Fonts.Size > 0
        ? io.Fonts->Fonts[0]->FontSize * io.FontGlobalScale : 13.0f;
    const float wheel_px = std::fmax(1.0f, 5.0f * font);
    for (const PointerEvent &e : g_pointer_queue) {
        const ImVec2 at(e.x * w, e.y * h);
        io.AddMouseSourceEvent(e.touch ? ImGuiMouseSource_TouchScreen : ImGuiMouseSource_Mouse);
        if (e.kind == POINTER_DOWN) {
            g_pointer_active = true;
            g_pointer_drag = false;
            g_pointer_start = g_pointer_last = at;
            io.AddMousePosEvent(at.x, at.y);
            io.AddMouseButtonEvent(0, true);
            continue;
        }
        if (!g_pointer_active) continue;
        if (e.kind == POINTER_MOVE) {
            if (!g_pointer_drag && std::fabs(at.y - g_pointer_start.y) > slop) g_pointer_drag = true;
            if (g_pointer_drag) {
                io.AddMousePosEvent(at.x, at.y);  // keep the list under the finger hovered
                io.AddMouseWheelEvent(0.0f, (at.y - g_pointer_last.y) / wheel_px);
            }
            g_pointer_last = at;
            continue;
        }
        // Release or cancel. A drag or a cancel must not activate the
        // control under the finger: leave it before letting go.
        if (g_pointer_drag || e.kind == POINTER_CANCEL) io.AddMousePosEvent(-FLT_MAX, -FLT_MAX);
        else io.AddMousePosEvent(at.x, at.y);
        io.AddMouseButtonEvent(0, false);
        g_pointer_active = false;
    }
    g_pointer_queue.clear();
    // Keyboard/controller driven between taps: no mouse position, so hover
    // never moves the model's selection under the player.
    if (!g_pointer_active) io.AddMousePosEvent(-FLT_MAX, -FLT_MAX);
}

}  // namespace

void draw(int w, int h) {
    std::lock_guard<std::mutex> lk(lock());
    RecompRuntimeUi *ui = model();
    if (!ui || !recomp_runtime_ui_is_open(ui) || w <= 0 || h <= 0) return;
    ImGuiContext *prev = ImGui::GetCurrentContext();
    if (!g_ctx) {
        g_ctx = ImGui::CreateContext();
        ImGui::SetCurrentContext(g_ctx);
        ImGui::GetIO().IniFilename = nullptr;
    }
    ImGui::SetCurrentContext(g_ctx);
    if (!g_gl_ready) g_gl_ready = ImGui_ImplOpenGL3_Init(nullptr);
    if (!g_gl_ready) { ImGui::SetCurrentContext(prev); return; }
    ImGuiIO &io = ImGui::GetIO();
    io.DisplaySize = ImVec2((float)w, (float)h);
    io.DisplayFramebufferScale = ImVec2(1, 1);
    feed_pointer(io, (float)w, (float)h);
    const uint64_t now = SDL_GetPerformanceCounter();
    const uint64_t frequency = SDL_GetPerformanceFrequency();
    io.DeltaTime = g_last_ns && now > g_last_ns && frequency
        ? (float)((double)(now - g_last_ns) / (double)frequency) : 1.0f / 60.0f;
    g_last_ns = now;
    ImGui_ImplOpenGL3_NewFrame();
    ImGui::NewFrame();
    recomp_runtime_ui_render_imgui(ui);
    ImGui::Render();
    ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
    ImGui::SetCurrentContext(prev);
}

void release_gl() {
    std::lock_guard<std::mutex> lk(lock());
    if (!g_ctx) return;
    ImGuiContext *prev = ImGui::GetCurrentContext();
    ImGui::SetCurrentContext(g_ctx);
    if (g_gl_ready) ImGui_ImplOpenGL3_Shutdown();
    ImGui::DestroyContext(g_ctx);
    ImGui::SetCurrentContext(prev == g_ctx ? nullptr : prev);
    g_ctx = nullptr;
    g_gl_ready = false;
    g_last_ns = 0;
}

}  // namespace rui_psx

#endif  // RUI_PSX_HAS_MENU_HOST
