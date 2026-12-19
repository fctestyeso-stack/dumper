// On-screen panel: Dear ImGui (OpenGL ES 3) drawn from a hooked eglSwapBuffers, touch from a hooked
// AInputQueue_getEvent. Android only.
#include "ui.hpp"

#include <EGL/egl.h>
#include <android/input.h>
#include <dlfcn.h>

#include <algorithm>
#include <chrono>
#include <cfloat>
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

struct Touch { float x, y; int kind; };  // kind: 0 move, 1 down, 2 up
std::mutex g_touchMutex;
std::vector<Touch> g_touches;
struct Rect { float x0, y0, x1, y1; };
std::vector<Rect> g_rects;      // panel rectangles of the last drawn frame, guarded by g_touchMutex
bool g_captured = false;        // current touch began on the panel

bool g_open = false;
bool g_inited = false;
EGLContext g_ctx = EGL_NO_CONTEXT;
std::chrono::steady_clock::time_point g_last;

// Returns true if the event was consumed by the panel.
bool handleInput(const AInputEvent* ev) {
    if (AInputEvent_getType(ev) != AINPUT_EVENT_TYPE_MOTION) return false;
    const int action = AMotionEvent_getAction(ev) & AMOTION_EVENT_ACTION_MASK;
    const float x = AMotionEvent_getX(ev, 0), y = AMotionEvent_getY(ev, 0);
    std::lock_guard<std::mutex> g(g_touchMutex);
    if (action == AMOTION_EVENT_ACTION_DOWN) {
        g_captured = false;
        for (const Rect& r : g_rects)
            if (x >= r.x0 && x <= r.x1 && y >= r.y0 && y <= r.y1) g_captured = true;
        if (g_captured) g_touches.push_back({x, y, 1});
        return g_captured;
    }
    if (!g_captured) return false;
    if (action == AMOTION_EVENT_ACTION_MOVE) g_touches.push_back({x, y, 0});
    else if (action == AMOTION_EVENT_ACTION_UP || action == AMOTION_EVENT_ACTION_CANCEL) {
        g_touches.push_back({x, y, 2});
        g_captured = false;
        return true;
    }
    return true;
}

int32_t hkGetEvent(AInputQueue* q, AInputEvent** ev) {
    for (;;) {
        const int32_t r = g_origGetEvent(q, ev);
        if (r < 0 || !*ev) return r;
        if (!handleInput(*ev)) return r;
        if (g_origFinish) g_origFinish(q, *ev, 1);  // swallowed: report it as handled, fetch the next one
    }
}

void noteRect(std::vector<Rect>& rects) {
    const ImVec2 p = ImGui::GetWindowPos(), s = ImGui::GetWindowSize();
    rects.push_back({p.x, p.y, p.x + s.x, p.y + s.y});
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
    if (ImGui::Button("Run finder + dump")) st.runRequested = true;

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
        if (ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 1.0f) ImGui::SetScrollHereY(1.0f);
        ImGui::EndChild();
    }
    ImGui::End();
}

void initImGui(float height) {
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    ImGui::StyleColorsDark();
    const float scale = std::clamp(height / 540.0f, 1.5f, 4.0f);  // uncalibrated: adjust to taste
    ImGui::GetStyle().ScaleAllSizes(scale);
    ImGui::GetStyle().ScrollbarSize = 14.0f * scale;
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
