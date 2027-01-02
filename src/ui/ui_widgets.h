// The menu's controls, in the game's style. All work with mouse, keyboard
// and gamepad navigation, since each is built on an ImGui item.
#pragma once

#include "ui/ui_glyphs.h"

#include <imgui.h>

#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace dq8::ui {

// Begin() plus the Dragon Quest window edge and shadow.
bool beginWindow(const char *name, bool *open, ImGuiWindowFlags flags);

// An on/off switch.
bool toggle(const char *id, bool *value);
// A row of mutually exclusive choices, filling the width it is given, or `fixedWidth` when that is above 0.
// `enabled` may be null; a disabled choice is shown but cannot be picked.
bool segmented(const char *id, int *value, const char *const *labels, int count,
               const bool *enabled = nullptr, float fixedWidth = 0.0f);

void sectionHeader(const char *title);
// A two-column table of settings: the label (with an optional chip such as
// "Experimental" beside it, and help underneath) on the left, the control on
// the right.
bool beginSettings(const char *id);
void settingRow(const char *label, const char *help = nullptr, const char *chipText = nullptr);
void endSettings();
// A small rounded label after the item before it, or on the next line when
// it does not fit beside it. Call after SameLine().
void chip(const char *text, ImU32 color);

// The settings window's page list: the selected entry carries the cursor. status, when given, is a short text at
// the right, such as a percentage. done puts a check there, or colours the status green.
bool navItem(const char *label, Icon icon, bool selected, const char *status = nullptr, bool done = false);

// A card that reports a job: a title with a note, a percentage at the right, a bar, up to four stats and a footer.
struct ProgressCard {
    enum class Tone : uint8_t { Working, Good, Warning } tone = Tone::Working;
    std::string title, note;
    int percent = -1; // -1 with bar: a band sliding along the bar, for a job whose size is not known yet
    bool bar = true;
    std::vector<std::pair<std::string, std::string>> stats; // up to 4: label, value
};
// A bordered box whose edge takes the tone's colour. body draws what it holds, across the box's width.
void cardBox(const char *id, ProgressCard::Tone tone, const std::function<void()> &body);
// The card as described above. A Good or Warning title carries a check or warning sign. footer draws below the stats.
void progressCard(const char *id, const ProgressCard &info, const std::function<void()> &footer = {});
// A menu entry that shows the triangle cursor when hovered or focused.
bool menuItem(const char *label, const char *shortcut = nullptr, bool selected = false, bool enabled = true);
// The same for an entry that opens a submenu; EndMenu() when it returns true.
bool beginSubmenu(const char *label);
// A button with an icon before its label.
bool iconButton(const char *label, Icon icon, bool primary = false);

// A small keycap, inline, for shortcut hints.
void keycap(const char *text);
void mutedText(const char *format, ...) IM_FMTARGS(1);

} // namespace dq8::ui
