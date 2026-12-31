#include "gfx/backends/sdlgpu/sdlgpu_input.h"
#include <array>
#include <cstdio>
#include <stdexcept>
#include <vector>

using dq8::gfx::SdlPadInput;
namespace {
void require(bool ok, const char *message) {
    if (!ok) throw std::runtime_error(std::string(message) + ": " + SDL_GetError());
}
void events(SdlPadInput &pad) {
    SDL_Event event;
    while (SDL_PollEvent(&event)) pad.handleEvent(event);
}
struct Report { uint32_t held, pressed, sticks; };
Report read(SdlPadInput &pad, const bool *keys = nullptr, bool focused = true) {
    events(pad);
    pad.poll(keys, focused);
    Report r{};
    pad.read(r.held, r.pressed, r.sticks);
    return r;
}
SDL_JoystickID attach(const char *name = "DQ8 test controller") {
    SDL_VirtualJoystickDesc desc{};
    SDL_INIT_INTERFACE(&desc);
    desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
    desc.naxes = SDL_GAMEPAD_AXIS_COUNT;
    desc.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
    desc.axis_mask = (1u << SDL_GAMEPAD_AXIS_COUNT) - 1u;
    desc.button_mask = (1u << SDL_GAMEPAD_BUTTON_COUNT) - 1u;
    desc.name = name;
    const auto id = SDL_AttachVirtualJoystick(&desc);
    require(id != 0u, "attach virtual gamepad");
    return id;
}
// Plays only the controller with this id, with the model and serial it reports
// and the device picked for this session, so no other pad feeds the sticks.
bool playOnly(SdlPadInput &pad, SDL_JoystickID id) {
    for (const auto &info : pad.controllers()) {
        if (info.id != id)
            continue;
        dq8::gfx::PadConfig config = pad.config();
        config.controllers = dq8::gfx::ControllerSelection::One;
        config.controllerGuid = info.guid;
        config.controllerSerial = info.serial;
        config.controllerInstance = info.id;
        pad.setConfig(config);
        return true;
    }
    return false;
}
} // namespace

int main() try {
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    SdlPadInput pad;
    std::string error;
    require(pad.initialize(error), error.c_str());
    // No physical pad feeds the keyboard checks, nor the sticks until the
    // virtual controller is picked below: a pad at rest shifts their values.
    dq8::gfx::PadConfig isolated = pad.config();
    isolated.controllers = dq8::gfx::ControllerSelection::None;
    pad.setConfig(isolated);
    std::array<bool, SDL_SCANCODE_COUNT> keys{};
    keys[SDL_SCANCODE_W] = keys[SDL_SCANCODE_D] = keys[SDL_SCANCODE_J] = true;
    keys[SDL_SCANCODE_UP] = keys[SDL_SCANCODE_R] = keys[SDL_SCANCODE_F] = true;
    auto r = read(pad, keys.data());
    require(r.sticks == 0x0080ff00u && r.held == 0x16u, "keyboard analog and thumb buttons");
    keys[SDL_SCANCODE_S] = keys[SDL_SCANCODE_A] = keys[SDL_SCANCODE_L] = true;
    r = read(pad, keys.data());
    require(r.sticks == 0x80808080u, "opposing keys center sticks");
    r = read(pad, keys.data(), false);
    require(!r.held && !r.pressed && r.sticks == 0x80808080u, "focus loss clears input");
    keys.fill(false);
    SDL_Event tap{};
    tap.type = SDL_EVENT_KEY_DOWN;
    tap.key.scancode = SDL_SCANCODE_X;
    pad.handleEvent(tap);
    r = read(pad, keys.data());
    require(!r.held && r.pressed == 0x4000u, "short keyboard tap is latched");
    require(read(pad).pressed == 0u, "keyboard edge is consumed once");

    auto id = attach();
    SDL_Joystick *joystick = SDL_OpenJoystick(id);
    require(joystick != nullptr, "open virtual joystick");
    SDL_SetJoystickVirtualAxis(joystick, SDL_GAMEPAD_AXIS_LEFT_TRIGGER, -32768);
    SDL_SetJoystickVirtualAxis(joystick, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, -32768);
    read(pad);
    require(SDL_GetGamepadFromID(id) != nullptr, "gamepad hotplug opens device");
    require(playOnly(pad, id), "virtual controller is listed");
    SDL_SetJoystickVirtualAxis(joystick, SDL_GAMEPAD_AXIS_LEFTX, -32768);
    SDL_SetJoystickVirtualAxis(joystick, SDL_GAMEPAD_AXIS_LEFTY, 32767);
    SDL_SetJoystickVirtualAxis(joystick, SDL_GAMEPAD_AXIS_RIGHTX, 32767);
    SDL_SetJoystickVirtualAxis(joystick, SDL_GAMEPAD_AXIS_RIGHTY, -32768);
    SDL_SetJoystickVirtualAxis(joystick, SDL_GAMEPAD_AXIS_LEFT_TRIGGER, 32767);
    SDL_SetJoystickVirtualButton(joystick, SDL_GAMEPAD_BUTTON_SOUTH, true);
    SDL_SetJoystickVirtualButton(joystick, SDL_GAMEPAD_BUTTON_RIGHT_STICK, true);
    r = read(pad);
    require(r.sticks == 0xff0000ffu, "gamepad axis order and full range");
    require(r.held == 0x4104u, "face, trigger and thumb mapping");
    keys[SDL_SCANCODE_E] = true;
    require((read(pad, keys.data()).held & 0x4904u) == 0x4904u, "keyboard and gamepad combine");
    SDL_SetJoystickVirtualButton(joystick, SDL_GAMEPAD_BUTTON_SOUTH, false);
    read(pad);
    SDL_SetJoystickVirtualButton(joystick, SDL_GAMEPAD_BUTTON_EAST, true);
    events(pad);
    SDL_SetJoystickVirtualButton(joystick, SDL_GAMEPAD_BUTTON_EAST, false);
    r = read(pad);
    require(!(r.held & 0x2000u) && (r.pressed & 0x2000u), "short gamepad tap is latched");
    require(!(read(pad).pressed & 0x2000u), "gamepad edge is consumed once");
    SDL_SetJoystickVirtualAxis(joystick, SDL_GAMEPAD_AXIS_LEFTX, 1000);
    require(((read(pad).sticks >> 8u) & 255u) == 128u, "stick drift dead zone");
    // The left stick's diagonals reach the corners of the square; straight
    // directions and drift stay as they were.
    const auto leftStick = [&](Sint16 x, Sint16 y) {
        SDL_SetJoystickVirtualAxis(joystick, SDL_GAMEPAD_AXIS_LEFTX, x);
        SDL_SetJoystickVirtualAxis(joystick, SDL_GAMEPAD_AXIS_LEFTY, y);
        return read(pad).sticks & 0xffffu;
    };
    require(leftStick(23170, 23170) == 0xffffu, "left diagonal (+,+) reaches the corner");
    require(leftStick(-23170, -23170) == 0x0000u, "left diagonal (-,-) reaches the corner");
    require(leftStick(23170, -23170) == 0xff00u, "left diagonal (+,-) reaches the corner");
    require(leftStick(-23170, 23170) == 0x00ffu, "left diagonal (-,+) reaches the corner");
    require(leftStick(20000, 0) == 0xce80u, "left right unchanged");
    require(leftStick(-20000, 0) == 0x3180u, "left left unchanged");
    require(leftStick(0, 20000) == 0x80ceu, "left down unchanged");
    require(leftStick(32767, 0) == 0xff80u, "left full right");
    require(leftStick(0, -32768) == 0x8000u, "left full up");
    require(leftStick(20000, 4000) == 0xce80u, "left minor axis in drift is centred");
    require(leftStick(3500, 3500) == 0x8080u, "left drift on both axes is centred");
    require(leftStick(32767, -32768) == 0xff00u, "left full diagonal (+,-)");
    require(leftStick(30000, 30000) == 0xffffu, "left diagonal past full travel clamps");
    require(leftStick(22000, 22000) == 0xf9f9u, "left diagonal (22000,22000)");
    require(leftStick(-22000, -22000) == 0x0606u, "left diagonal (-22000,-22000)");
    require(leftStick(24000, -12000) == 0xe84bu, "left diagonal (24000,-12000)");
    SDL_SetJoystickVirtualAxis(joystick, SDL_GAMEPAD_AXIS_RIGHTX, 23170);
    SDL_SetJoystickVirtualAxis(joystick, SDL_GAMEPAD_AXIS_RIGHTY, 23170);
    require((read(pad).sticks >> 16u) == 0xdadau, "right diagonal is not squared");
    SDL_SetJoystickVirtualAxis(joystick, SDL_GAMEPAD_AXIS_RIGHTX, 0);
    SDL_SetJoystickVirtualAxis(joystick, SDL_GAMEPAD_AXIS_RIGHTY, 0);
    require(leftStick(0, 0) == 0x8080u, "sticks recentred");
    require(SDL_DetachVirtualJoystick(id), "detach controller");
    SDL_CloseJoystick(joystick);
    r = read(pad);
    require(!r.held && !r.pressed && r.sticks == 0x80808080u, "disconnect clears input");
    id = attach();
    read(pad);
    require(SDL_GetGamepadFromID(id) != nullptr, "controller reconnects");
    require(SDL_DetachVirtualJoystick(id), "detach reconnected controller");
    read(pad);

    const auto bystanderId = attach("DQ8 bystander controller");
    // Two controllers of one model share a GUID: the one picked plays, and
    // only it, until a restart forgets which device that was.
    const auto firstId = attach(), secondId = attach();
    read(pad);
    // The controllers the pad lists, without the bystander. With onePicked, no controller
    // but the two test ones may be playing.
    const auto virtualPads = [&](bool onePicked) {
        auto all = pad.controllers();
        for (const auto &info : all)
            require(!onePicked || !info.active || info.id == firstId || info.id == secondId,
                    "another controller does not play");
        std::erase_if(all, [&](const auto &info) { return info.id != firstId && info.id != secondId; });
        return all;
    };
    auto listed = virtualPads(false);
    require(listed.size() == 2u && listed[0].guid == listed[1].guid, "identical controllers share a GUID");
    dq8::gfx::PadConfig config = pad.config();
    config.controllers = dq8::gfx::ControllerSelection::One;
    config.controllerGuid = listed[1].guid;
    config.controllerSerial = listed[1].serial;
    config.controllerInstance = listed[1].id;
    pad.setConfig(config);
    listed = virtualPads(true);
    require(!listed[0].active && listed[1].active, "the controller picked plays, not the first of its model");
    SDL_Joystick *firstPad = SDL_OpenJoystick(firstId), *secondPad = SDL_OpenJoystick(secondId);
    require(firstPad && secondPad, "open both virtual joysticks");
    SDL_SetJoystickVirtualButton(firstPad, SDL_GAMEPAD_BUTTON_SOUTH, true);
    require(!(read(pad).held & 0x4000u), "the other controller of the model is ignored");
    SDL_SetJoystickVirtualButton(firstPad, SDL_GAMEPAD_BUTTON_SOUTH, false);
    SDL_SetJoystickVirtualButton(secondPad, SDL_GAMEPAD_BUTTON_SOUTH, true);
    require((read(pad).held & 0x4000u) != 0u, "the picked controller reaches the game");
    SDL_SetJoystickVirtualButton(secondPad, SDL_GAMEPAD_BUTTON_SOUTH, false);
    read(pad);
    config.controllerInstance = 0; // as after a restart, with no serial to go by
    pad.setConfig(config);
    listed = virtualPads(true);
    require(listed[0].active && !listed[1].active, "without a serial, the first of the model plays");
    SDL_CloseJoystick(firstPad);
    SDL_CloseJoystick(secondPad);
    require(SDL_DetachVirtualJoystick(firstId) && SDL_DetachVirtualJoystick(secondId), "detach both controllers");
    require(SDL_DetachVirtualJoystick(bystanderId), "detach bystander controller");
    read(pad);
    std::puts("PASS: SDL pad keyboard, analog, buttons, latching, focus, hotplug and the picked controller");
    return 0;
} catch (const std::exception &error) {
    std::fprintf(stderr, "FAIL: %s\n", error.what());
    return 1;
}
