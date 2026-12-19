#pragma once
namespace ui {
// Hooks eglSwapBuffers (to draw the panel) and AInputQueue_getEvent (to feed it touches).
// Safe to call once the engine library is loaded. Logs how many import slots were redirected.
void install();
}
