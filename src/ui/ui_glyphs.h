// Vector drawings for the menu: icons, the PS2 pad's button marks, what a
// binding asks the player to press, and a DualShock 2 lit by live input.
// Drawn rather than loaded, so they stay sharp at any scale and ship nothing.
#pragma once

#include "gfx/backends/sdlgpu/sdlgpu_input.h"
#include "gfx/gs/gs_button_icons.h"
#include "ui/ui_settings.h"

#include <imgui.h>
#include <string>
#include <vector>

namespace dq8::ui {

enum class Icon : uint8_t {
    Display, Sound, SoundOff, Controls, Interface, Crown, Camera, Pause, Play,
    Keyboard, Info, Chart, Close, Folder, Link, Speed, Check, Warning, Reset, Disc, Wrench, Gear, Copy, Film
};

void drawIcon(ImDrawList *list, Icon icon, ImVec2 center, float size, ImU32 color);
// Lays out an icon-sized item and draws the icon in it.
void icon(Icon icon, float size, ImU32 color);

// A PS2 input as the pad itself marks it.
void drawPadGlyph(ImDrawList *list, gfx::PadInput input, ImVec2 center, float size);

// What a binding asks the player to press, as their keyboard or controller
// type labels it. Chips are `height` tall; the width depends on the label.
float bindingChipWidth(const gfx::PadBinding &binding, SDL_GamepadType type, float height);
void drawBindingChip(ImDrawList *list, const gfx::PadBinding &binding, SDL_GamepadType type,
                     ImVec2 min, float height, float alpha = 1.0f);
std::string bindingLabel(const gfx::PadBinding &binding, SDL_GamepadType type);
const char *controllerFamilyName(SDL_GamepadType type);
// The button art that matches a controller type: PlayStation and GameCube
// keep the game's own, Switch gets Nintendo's, and every other type Xbox's.
gfx::GsButtonIcons buttonIconsFor(SDL_GamepadType type);
// The controller the player is using: the active one that last pressed a
// button or moved an axis past its dead zone, else the first active one. Null
// when no controller plays the game.
const gfx::ControllerInfo *controllerInUse(const std::vector<gfx::ControllerInfo> &controllers,
                                           SDL_JoystickID lastUsed);
// The controller that last did something the game reads: a button press, or an
// axis past its dead zone (a stick) or its threshold (a trigger). Other events
// keep `lastUsed`.
SDL_JoystickID noteControllerUse(SDL_JoystickID lastUsed, const SDL_Event &event, float stickDeadZone,
                                 float triggerThreshold);
// The art a setting asks for. Auto follows the controller in use, and keeps the
// game's own art when no controller plays the game or the selection is None.
gfx::GsButtonIcons resolveButtonIcons(ButtonIcons setting, gfx::ControllerSelection selection,
                                      const std::vector<gfx::ControllerInfo> &controllers,
                                      SDL_JoystickID lastUsed);

// A DualShock 2 fitted into the box, lit by `pad`. `highlight` rings one
// input, or none when it is PadInput::Count.
void drawPadDiagram(ImDrawList *list, ImVec2 min, ImVec2 size, const gfx::PadSnapshot &pad,
                    gfx::PadInput highlight);

} // namespace dq8::ui
