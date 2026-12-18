/*
 * On-screen controls (Android, from Resistance 2's port): TouchPad.java
 * draws them over the game and sends their state here; this file turns it
 * into an SDL virtual game controller. cellPad reads SDL controllers already, so the game sees an
 * ordinary pad on the first free port, and yields immediately when a physical
 * controller connects.
 */
#ifdef __ANDROID__
#include <SDL2/SDL.h>
#include <jni.h>
#include <atomic>
#include <cstdio>

namespace {

std::atomic<uint32_t> s_buttons{0};
std::atomic<int16_t>  s_axes[SDL_CONTROLLER_AXIS_MAX];
std::atomic<int>      s_instance{-1};

void SDLCALL touch_update(void*)
{
    const int id = s_instance.load();
    SDL_Joystick* js = id >= 0 ? SDL_JoystickFromInstanceID(id) : nullptr;
    if (!js) return;
    const uint32_t b = s_buttons.load();
    for (int i = 0; i < SDL_CONTROLLER_BUTTON_DPAD_RIGHT + 1; i++)
        SDL_JoystickSetVirtualButton(js, i, (b >> i) & 1u);
    for (int a = 0; a < SDL_CONTROLLER_AXIS_MAX; a++)
        SDL_JoystickSetVirtualAxis(js, a, s_axes[a].load());
}

int touch_device_index()
{
    const int id = s_instance.load();
    if (id < 0) return -1;
    const int n = SDL_NumJoysticks();
    for (int i = 0; i < n; i++)
        if (SDL_JoystickGetDeviceInstanceID(i) == id) return i;
    return -1;
}

}  // namespace

extern "C" {

JNIEXPORT jint JNICALL Java_io_github_erikomis_infamous2recomp_TouchPad_nativeAttach(JNIEnv*, jclass)
{
    if (s_instance.load() >= 0) return 1;
    if (!SDL_WasInit(SDL_INIT_GAMECONTROLLER)) return 0;
    /* Released until TouchPad says otherwise: it sends only changes, and an
     * untouched trigger never changes from its released 0. */
    s_axes[SDL_CONTROLLER_AXIS_TRIGGERLEFT].store(-32768);
    s_axes[SDL_CONTROLLER_AXIS_TRIGGERRIGHT].store(-32768);
    SDL_VirtualJoystickDesc d;
    SDL_zero(d);
    d.version = SDL_VIRTUAL_JOYSTICK_DESC_VERSION;
    d.type = SDL_JOYSTICK_TYPE_GAMECONTROLLER;
    d.naxes = SDL_CONTROLLER_AXIS_MAX;
    d.nbuttons = SDL_CONTROLLER_BUTTON_DPAD_RIGHT + 1;
    d.button_mask = (1u << (SDL_CONTROLLER_BUTTON_DPAD_RIGHT + 1)) - 1u;
    d.axis_mask = (1u << SDL_CONTROLLER_AXIS_MAX) - 1u;
    d.name = "Controle na tela";
    d.Update = touch_update;
    const int idx = SDL_JoystickAttachVirtualEx(&d);
    if (idx < 0) {
        fprintf(stderr, "[touch] virtual controller: %s\n", SDL_GetError());
        return 0;
    }
    s_instance.store(SDL_JoystickGetDeviceInstanceID(idx));
    fprintf(stderr, "[touch] on-screen controller attached (instance %d)\n", s_instance.load());
    return 1;
}

JNIEXPORT void JNICALL Java_io_github_erikomis_infamous2recomp_TouchPad_nativeDetach(JNIEnv*, jclass)
{
    const int idx = touch_device_index();
    s_buttons.store(0);
    for (auto& a : s_axes) a.store(0);
    s_axes[SDL_CONTROLLER_AXIS_TRIGGERLEFT].store(-32768);
    s_axes[SDL_CONTROLLER_AXIS_TRIGGERRIGHT].store(-32768);
    if (idx >= 0) SDL_JoystickDetachVirtual(idx);
    if (s_instance.exchange(-1) >= 0) fprintf(stderr, "[touch] on-screen controller detached\n");
}

JNIEXPORT void JNICALL Java_io_github_erikomis_infamous2recomp_TouchPad_nativeState(
    JNIEnv*, jclass, jint buttons, jint lx, jint ly, jint rx, jint ry, jint l2, jint r2)
{
    auto clamp = [](jint v, int lo) { return (int16_t)(v < lo ? lo : v > 32767 ? 32767 : v); };
    s_axes[SDL_CONTROLLER_AXIS_LEFTX].store(clamp(lx, -32768));
    s_axes[SDL_CONTROLLER_AXIS_LEFTY].store(clamp(ly, -32768));
    s_axes[SDL_CONTROLLER_AXIS_RIGHTX].store(clamp(rx, -32768));
    s_axes[SDL_CONTROLLER_AXIS_RIGHTY].store(clamp(ry, -32768));
    /* TouchPad sends a trigger as 0 (released) .. 32767 (pressed). A virtual
     * pad's trigger axis is a full joystick axis that SDL maps -32768..32767
     * onto 0..32767, so a raw 0 reads as half pressed -- above cellPad's
     * press threshold, which held L2 (sprint) and R2 down all the time. */
    auto trigger = [&](jint v) { return (int16_t)(clamp(v, 0) * 2 - 32767); };
    s_axes[SDL_CONTROLLER_AXIS_TRIGGERLEFT].store(trigger(l2));
    s_axes[SDL_CONTROLLER_AXIS_TRIGGERRIGHT].store(trigger(r2));
    s_buttons.store((uint32_t)buttons);
}

}  // extern "C"
#endif

