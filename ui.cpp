// On-screen panel: Dear ImGui (OpenGL ES 3) drawn from a hooked eglSwapBuffers, touch from a hooked
// AInputQueue_getEvent. Android only.
//
// Touch model: the first finger that lands on the panel is "claimed" by its pointer id and followed until
// it lifts. Other fingers (game joystick, build buttons) are never read as the panel's finger and are never
// swallowed, so the panel keeps working while the game is being played.
#include "ui.hpp"

#include <EGL/egl.h>
#include <android/input.h>
#include <dlfcn.h>

#include <algorithm>
#include <chrono>
#include <cfloat>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include "backends/imgui_impl_opengl3.h"
#include "got_hook.hpp"
#include "imgui.h"
#include "log.hpp"
#include "shared_state.hpp"

namespace {

using SwapFn = EGLBoolean (*)(EGLDisplay, EGLSurface);
using GetEventFn = int32_t (*)(AInputQueue*, AInputEvent**);
using FinishFn = void (*)(AInputQueue*, AInputEvent*, int);

SwapFn g_origSwap = nullptr;
GetEventFn g_origGetEvent = nullptr;
FinishFn g_origFinish = nullptr;

// kind: 0 move, 1 down, 2 up, 3 cancel (release without activating anything)
struct Touch { float x, y; int kind; };
constexpr size_t kMaxQueuedTouches = 256;
std::mutex g_touchMutex;
std::vector<Touch> g_touches;
struct Rect { float x0, y0, x1, y1; };
std::vector<Rect> g_rects;      // panel rectangles of the last drawn frame (padded), guarded by g_touchMutex
int32_t g_claimedId = -1;       // pointer id of the finger that began on the panel, -1 = none; guarded by g_touchMutex

bool g_open = false;
bool g_inited = false;
EGLContext g_ctx = EGL_NO_CONTEXT;
std::chrono::steady_clock::time_point g_last;

// Callers hold g_touchMutex. Only moves may be dropped when the queue is full: a lost up would leave a stuck press.
void queueTouch(float x, float y, int kind) {
    if (kind == 0 && g_touches.size() >= kMaxQueuedTouches) return;
    g_touches.push_back({x, y, kind});
}

bool insideAnyRect(float x, float y) {
    for (const Rect& r : g_rects)
        if (x >= r.x0 && x <= r.x1 && y >= r.y0 && y <= r.y1) return true;
    return false;
}

bool findPointerIndex(const AInputEvent* ev, size_t count, int32_t id, size_t& index) {
    for (size_t i = 0; i < count; ++i) {
        if (AMotionEvent_getPointerId(ev, i) == id) { index = i; return true; }
    }
    return false;
}

// Returns true if the event was consumed by the panel and must not reach the game.
bool handleInput(const AInputEvent* ev) {
    if (AInputEvent_getType(ev) != AINPUT_EVENT_TYPE_MOTION) return false;
    const int32_t raw = AMotionEvent_getAction(ev);
    const int action = raw & AMOTION_EVENT_ACTION_MASK;
    const size_t count = AMotionEvent_getPointerCount(ev);
    if (count == 0) return false;
    const size_t actionIndex = static_cast<size_t>((raw & AMOTION_EVENT_ACTION_POINTER_INDEX_MASK) >>
                                                   AMOTION_EVENT_ACTION_POINTER_INDEX_SHIFT);

    std::lock_guard<std::mutex> g(g_touchMutex);
    switch (action) {
    case AMOTION_EVENT_ACTION_DOWN:
    case AMOTION_EVENT_ACTION_POINTER_DOWN: {
        if (action == AMOTION_EVENT_ACTION_DOWN && g_claimedId != -1) {  // first finger down: older state is stale
            queueTouch(0.0f, 0.0f, 3);
            g_claimedId = -1;
        }
        if (g_claimedId != -1) return false;  // panel already follows a finger; this one belongs to the game
        const size_t i = (action == AMOTION_EVENT_ACTION_DOWN) ? 0 : actionIndex;
        if (i >= count) return false;
        const float x = AMotionEvent_getX(ev, i), y = AMotionEvent_getY(ev, i);
        if (!insideAnyRect(x, y)) return false;
        g_claimedId = AMotionEvent_getPointerId(ev, i);
        queueTouch(x, y, 1);
        return true;
    }
    case AMOTION_EVENT_ACTION_MOVE: {
        if (g_claimedId == -1) return false;
        size_t i = 0;
        if (!findPointerIndex(ev, count, g_claimedId, i)) {  // our finger vanished without an up event
            queueTouch(0.0f, 0.0f, 3);
            g_claimedId = -1;
            return false;
        }
        queueTouch(AMotionEvent_getX(ev, i), AMotionEvent_getY(ev, i), 0);
        // A move event carries every finger. With other fingers down the game must still get it.
        return count == 1;
    }
    case AMOTION_EVENT_ACTION_UP:
    case AMOTION_EVENT_ACTION_POINTER_UP: {
        if (g_claimedId == -1) return false;
        const size_t i = (action == AMOTION_EVENT_ACTION_UP) ? 0 : actionIndex;
        if (i >= count || AMotionEvent_getPointerId(ev, i) != g_claimedId) return false;
        queueTouch(AMotionEvent_getX(ev, i), AMotionEvent_getY(ev, i), 2);
        g_claimedId = -1;
        return true;
    }
    case AMOTION_EVENT_ACTION_CANCEL:
        if (g_claimedId != -1) {
            queueTouch(0.0f, 0.0f, 3);
            g_claimedId = -1;
        }
        return false;  // the game must see the cancel too
    default:
        return false;
    }
}

int32_t hkGetEvent(AInputQueue* q, AInputEvent** ev) {
    for (;;) {
        const int32_t r = g_origGetEvent(q, ev);
        if (r < 0 || !*ev) return r;
        if (!handleInput(*ev)) return r;
        if (g_origFinish) g_origFinish(q, *ev, 1);  // swallowed: report it as handled, fetch the next one
    }
}

// Records the current window's rectangle, grown by a margin so a finger that lands slightly off still hits it.
void noteRect(std::vector<Rect>& rects) {
    const ImVec2 p = ImGui::GetWindowPos(), s = ImGui::GetWindowSize();
    const float pad = std::max(ImGui::GetStyle().TouchExtraPadding.x, 16.0f);
    rects.push_back({p.x - pad, p.y - pad, p.x + s.x + pad, p.y + s.y + pad});
}

void drawPanel(float w, float h, std::vector<Rect>& rects) {
    constexpr ImGuiWindowFlags kBare = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                       ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings;
    ImGui::SetNextWindowPos(ImVec2(16, 16), ImGuiCond_Always);
    ImGui::Begin("##toggle", nullptr, kBare);
    if (ImGui::Button(g_open ? "UE  [x]" : "UE")) g_open = !g_open;
    noteRect(rects);
    ImGui::End();
    if (!g_open) return;

    ImGui::SetNextWindowPos(ImVec2(w * 0.04f, h * 0.14f), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSize(ImVec2(w * 0.62f, h * 0.74f), ImGuiCond_FirstUseEver);
    ImGui::Begin("UE Dumper", &g_open, ImGuiWindowFlags_NoSavedSettings);
    noteRect(rects);

    auto& st = shared::state();
    std::string phase, outDir;
    std::vector<std::pair<std::string, std::string>> offsets;
    {
        std::lock_guard<std::mutex> lk(st.m);
        phase = st.phase; outDir = st.outDir; offsets = st.offsets;
    }
    ImGui::TextWrapped("Status: %s", phase.c_str());
    if (!outDir.empty()) ImGui::TextWrapped("Output: %s", outDir.c_str());
    if (ImGui::Button("Run finder + dump", ImVec2(-FLT_MIN, 0.0f))) st.runRequested = true;

    if (ImGui::CollapsingHeader("Offsets", ImGuiTreeNodeFlags_DefaultOpen)) {
        if (offsets.empty()) ImGui::TextUnformatted("none yet");
        else if (ImGui::BeginTable("off", 2, ImGuiTableFlags_RowBg | ImGuiTableFlags_Borders)) {
            for (const auto& [k, v] : offsets) {
                ImGui::TableNextRow();
                ImGui::TableNextColumn(); ImGui::TextUnformatted(k.c_str());
                ImGui::TableNextColumn(); ImGui::TextUnformatted(v.c_str());
            }
            ImGui::EndTable();
        }
    }
    if (ImGui::CollapsingHeader("Log", ImGuiTreeNodeFlags_DefaultOpen)) {
        const auto lines = ulog::snapshot();
        ImGui::BeginChild("log", ImVec2(0, 0), ImGuiChildFlags_Border);
        for (const auto& l : lines) ImGui::TextWrapped("%s", l.c_str());

        // Finger drag scrolls the log (ImGui only scrolls with a wheel or the scrollbar by default).
        const ImGuiIO& io = ImGui::GetIO();
        const ImVec2 cp = io.MouseClickedPos[0], wp = ImGui::GetWindowPos(), ws = ImGui::GetWindowSize();
        const bool startedHere = cp.x >= wp.x && cp.x <= wp.x + ws.x && cp.y >= wp.y && cp.y <= wp.y + ws.y;
        if (startedHere && ImGui::IsMouseDragging(ImGuiMouseButton_Left, 4.0f))
            ImGui::SetScrollY(ImGui::GetScrollY() - io.MouseDelta.y);
        else if (ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 1.0f)
            ImGui::SetScrollHereY(1.0f);
        ImGui::EndChild();
    }
    ImGui::End();
}

void initImGui(float height) {
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.ConfigWindowsMoveFromTitleBarOnly = true;  // a finger on the panel body must not drag the whole panel
    ImGui::StyleColorsDark();
    const float scale = std::clamp(height / 540.0f, 1.5f, 4.0f);  // uncalibrated: adjust to taste
    ImGuiStyle& st = ImGui::GetStyle();
    st.ScaleAllSizes(scale);
    st.FramePadding      = ImVec2(12.0f * scale, 10.0f * scale);  // taller buttons, headers and title bar
    st.ItemSpacing       = ImVec2(10.0f * scale, 12.0f * scale);
    st.ItemInnerSpacing  = ImVec2(8.0f * scale, 6.0f * scale);
    st.WindowPadding     = ImVec2(10.0f * scale, 10.0f * scale);
    st.TouchExtraPadding = ImVec2(8.0f * scale, 8.0f * scale);    // bigger hit area than the drawn widget
    st.ScrollbarSize     = 20.0f * scale;
    st.GrabMinSize       = 20.0f * scale;
    io.FontGlobalScale = scale;
    ImGui_ImplOpenGL3_Init("#version 300 es");
    g_last = std::chrono::steady_clock::now();
    g_inited = true;
}

void renderFrame(EGLDisplay d, EGLSurface s) {
    const EGLContext ctx = eglGetCurrentContext();
    if (ctx == EGL_NO_CONTEXT) return;
    EGLint w = 0, h = 0;
    eglQuerySurface(d, s, EGL_WIDTH, &w);
    eglQuerySurface(d, s, EGL_HEIGHT, &h);
    if (w <= 0 || h <= 0) return;

    if (g_inited && ctx != g_ctx) {  // GL context was recreated: backend objects are gone
        ImGui_ImplOpenGL3_Shutdown();
        ImGui::DestroyContext();
        g_inited = false;
    }
    if (!g_inited) { initImGui(static_cast<float>(h)); g_ctx = ctx; }

    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2(static_cast<float>(w), static_cast<float>(h));
    const auto now = std::chrono::steady_clock::now();
    io.DeltaTime = std::max(1e-4f, std::chrono::duration<float>(now - g_last).count());
    g_last = now;

    std::vector<Touch> touches;
    {
        std::lock_guard<std::mutex> lk(g_touchMutex);
        touches.swap(g_touches);
    }
    for (const Touch& t : touches) {
        if (t.kind == 3) {  // cancelled: leave the widget first so releasing does not click it
            io.AddMousePosEvent(-FLT_MAX, -FLT_MAX);
            io.AddMouseButtonEvent(0, false);
            continue;
        }
        io.AddMousePosEvent(t.x, t.y);
        if (t.kind == 1) io.AddMouseButtonEvent(0, true);
        if (t.kind == 2) { io.AddMouseButtonEvent(0, false); io.AddMousePosEvent(-FLT_MAX, -FLT_MAX); }
    }

    ImGui_ImplOpenGL3_NewFrame();
    ImGui::NewFrame();
    std::vector<Rect> rects;
    drawPanel(static_cast<float>(w), static_cast<float>(h), rects);
    ImGui::Render();
    ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
    {
        std::lock_guard<std::mutex> lk(g_touchMutex);
        g_rects.swap(rects);
    }
}

EGLBoolean hkSwap(EGLDisplay d, EGLSurface s) {
    renderFrame(d, s);
    return g_origSwap(d, s);
}

}  // namespace

namespace ui {

void install() {
    void* egl = dlopen("libEGL.so", RTLD_NOW);
    void* android = dlopen("libandroid.so", RTLD_NOW);
    g_origSwap = reinterpret_cast<SwapFn>(egl ? dlsym(egl, "eglSwapBuffers") : nullptr);
    g_origGetEvent = reinterpret_cast<GetEventFn>(android ? dlsym(android, "AInputQueue_getEvent") : nullptr);
    g_origFinish = reinterpret_cast<FinishFn>(android ? dlsym(android, "AInputQueue_finishEvent") : nullptr);
    if (!g_origSwap || !g_origGetEvent) {
        ulog::write("ui: cannot resolve eglSwapBuffers / AInputQueue_getEvent, panel disabled");
        return;
    }
    const int swaps = gothook::patchAll("eglSwapBuffers", reinterpret_cast<void*>(&hkSwap));
    const int inputs = gothook::patchAll("AInputQueue_getEvent", reinterpret_cast<void*>(&hkGetEvent));
    ulog::write("ui: eglSwapBuffers slots hooked=%d, AInputQueue_getEvent slots hooked=%d", swaps, inputs);
    if (swaps == 0) ulog::write("ui: no module imports eglSwapBuffers (Vulkan renderer?), panel will not draw");
    if (inputs == 0) ulog::write("ui: no module imports AInputQueue_getEvent, touch will not reach the panel");
}

}  // namespace ui
