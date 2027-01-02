#include "ui/ui_widgets.h"

#include "ui/ui_style.h"

#include <algorithm>
#include <cctype>
#include <cfloat>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <string>

namespace dq8::ui {
namespace {
ImU32 mix(ImU32 a, ImU32 b, float t) {
    const ImVec4 x = ImGui::ColorConvertU32ToFloat4(a), y = ImGui::ColorConvertU32ToFloat4(b);
    return ImGui::ColorConvertFloat4ToU32(ImVec4(x.x + (y.x - x.x) * t, x.y + (y.y - x.y) * t,
                                                 x.z + (y.z - x.z) * t, x.w + (y.w - x.w) * t));
}

// Eases a per-item value toward its target, for small animations.
float animate(ImGuiID id, float target, float speed = 14.0f) {
    float &value = *ImGui::GetStateStorage()->GetFloatRef(id, target);
    value += (target - value) * std::min(1.0f, ImGui::GetIO().DeltaTime * speed);
    if (std::fabs(target - value) < 0.002f)
        value = target;
    return value;
}

void centeredText(ImDrawList *list, ImVec2 min, ImVec2 max, ImU32 color, const char *text) {
    const ImVec2 size = ImGui::CalcTextSize(text);
    list->AddText(ImVec2(std::floor((min.x + max.x - size.x) * 0.5f), std::floor((min.y + max.y - size.y) * 0.5f)),
                  color, text);
}
} // namespace

bool beginWindow(const char *name, bool *open, ImGuiWindowFlags flags) {
    const bool visible = ImGui::Begin(name, open, flags);
    if (visible)
        decorateWindow();
    return visible;
}

bool toggle(const char *id, bool *value) {
    const float frame = ImGui::GetFrameHeight();
    const float height = std::floor(frame * 0.8f);
    const float width = std::floor(height * 1.9f);
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    // InvisibleButton leaves keyboard and gamepad navigation out unless asked.
    const bool pressed = ImGui::InvisibleButton(id, ImVec2(width, frame), ImGuiButtonFlags_EnableNav);
    if (pressed)
        *value = !*value;
    const float t = animate(ImGui::GetItemID(), *value ? 1.0f : 0.0f);
    const bool hovered = ImGui::IsItemHovered();

    ImDrawList *list = ImGui::GetWindowDrawList();
    const ImVec2 min(pos.x, pos.y + (frame - height) * 0.5f);
    const ImVec2 max(min.x + width, min.y + height);
    const ImU32 off = IM_COL32(255, 255, 255, hovered ? 48 : 34);
    list->AddRectFilled(min, max, mix(off, withAlpha(palette::kGold, 0.92f), t), height * 0.5f);
    list->AddRect(min, max, IM_COL32(255, 255, 255, 70), height * 0.5f, 1.0f);
    const float radius = height * 0.5f - 3.0f;
    const ImVec2 knob(min.x + height * 0.5f + (width - height) * t, min.y + height * 0.5f);
    list->AddCircleFilled(ImVec2(knob.x, knob.y + 1.0f), radius, IM_COL32(0, 0, 10, 90));
    list->AddCircleFilled(knob, radius, mix(IM_COL32(205, 210, 230, 255), IM_COL32(255, 255, 255, 255), t));
    return pressed;
}

bool segmented(const char *id, int *value, const char *const *labels, int count, const bool *enabled,
               float fixedWidth) {
    ImGui::PushID(id);
    const float width = fixedWidth > 0.0f ? fixedWidth : ImGui::GetContentRegionAvail().x;
    const float height = ImGui::GetFrameHeight();
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    const float rounding = ImGui::GetStyle().FrameRounding;
    ImDrawList *list = ImGui::GetWindowDrawList();
    list->AddRectFilled(pos, ImVec2(pos.x + width, pos.y + height), IM_COL32(255, 255, 255, 16), rounding);

    const float segment = width / static_cast<float>(count);
    bool changed = false;
    for (int index = 0; index < count; ++index) {
        const bool chosen = *value == index;
        const bool usable = !enabled || enabled[index];
        const ImVec2 at(pos.x + segment * index, pos.y);
        ImGui::SetCursorScreenPos(at);
        ImGui::PushID(index);
        ImGui::BeginDisabled(!usable);
        if (ImGui::InvisibleButton("##choice", ImVec2(segment, height), ImGuiButtonFlags_EnableNav) && !chosen) {
            *value = index;
            changed = true;
        }
        const bool hovered = ImGui::IsItemHovered();
        ImGui::EndDisabled();
        ImGui::PopID();

        const ImVec2 min(at.x + 2.0f, at.y + 2.0f), max(at.x + segment - 2.0f, at.y + height - 2.0f);
        if (chosen) {
            list->AddRectFilled(min, max, IM_COL32(244, 203, 82, 50), rounding - 1.0f);
            list->AddRect(min, max, palette::kGold, rounding - 1.0f, 1.5f);
        } else if (hovered && usable) {
            list->AddRectFilled(min, max, palette::kHover, rounding - 1.0f);
        }
        const ImU32 color = chosen ? palette::kGold : usable ? palette::kText : withAlpha(palette::kTextMuted, 0.6f);
        list->PushClipRect(min, max, true);
        centeredText(list, min, max, color, labels[index]);
        list->PopClipRect();
    }
    ImGui::SetCursorScreenPos(pos);
    ImGui::Dummy(ImVec2(width, height));
    ImGui::PopID();
    return changed;
}

void sectionHeader(const char *title) {
    std::string upper(title);
    std::transform(upper.begin(), upper.end(), upper.begin(),
                   [](unsigned char letter) { return static_cast<char>(std::toupper(letter)); });
    ImGui::Dummy(ImVec2(0.0f, em(0.3f)));
    const float right = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
    ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 0.82f);
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(palette::kGold));
    ImGui::TextUnformatted(upper.c_str());
    ImGui::PopStyleColor();
    ImGui::PopFont();
    const ImVec2 min = ImGui::GetItemRectMin(), max = ImGui::GetItemRectMax();
    const float y = std::floor((min.y + max.y) * 0.5f) + 0.5f;
    if (max.x + em(0.6f) < right)
        ImGui::GetWindowDrawList()->AddLine(ImVec2(max.x + em(0.6f), y), ImVec2(right, y),
                                            withAlpha(palette::kGold, 0.28f), 1.0f);
}

bool beginSettings(const char *id) {
    if (!ImGui::BeginTable(id, 2, ImGuiTableFlags_None))
        return false;
    const float available = ImGui::GetContentRegionAvail().x;
    ImGui::TableSetupColumn("label", ImGuiTableColumnFlags_WidthFixed,
                            std::clamp(available * 0.38f, em(8.0f), em(15.0f)));
    ImGui::TableSetupColumn("value", ImGuiTableColumnFlags_WidthStretch);
    return true;
}

void settingRow(const char *label, const char *help, const char *chipText) {
    ImGui::TableNextRow(ImGuiTableRowFlags_None, ImGui::GetFrameHeight() + em(0.35f));
    ImGui::TableNextColumn();
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(label);
    if (chipText) {
        ImGui::SameLine(0.0f, em(0.5f));
        chip(chipText, palette::kWarn);
    }
    if (help) {
        ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 0.84f);
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(palette::kTextMuted));
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextUnformatted(help);
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();
        ImGui::PopFont();
    }
    ImGui::TableNextColumn();
    ImGui::SetNextItemWidth(-FLT_MIN);
}

void endSettings() { ImGui::EndTable(); }

bool navItem(const char *label, Icon kind, bool selected, const char *status, bool done) {
    const float height = em(2.3f);
    const float width = ImGui::GetContentRegionAvail().x;
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    ImGui::PushID(label);
    const bool pressed = ImGui::InvisibleButton("##page", ImVec2(width, height), ImGuiButtonFlags_EnableNav);
    ImGui::PopID();
    const bool hovered = ImGui::IsItemHovered();
    const float y = pos.y + height * 0.5f;

    ImDrawList *list = ImGui::GetWindowDrawList();
    const ImVec2 max(pos.x + width, pos.y + height);
    const float rounding = ImGui::GetStyle().FrameRounding;
    if (selected)
        list->AddRectFilled(pos, max, IM_COL32(255, 255, 255, 20), rounding);
    else if (hovered)
        list->AddRectFilled(pos, max, palette::kHover, rounding);
    if (selected)
        drawCursor(list, ImVec2(pos.x + em(1.05f), y), em(0.62f));
    const ImU32 color = selected || hovered ? palette::kText : palette::kTextMuted;
    drawIcon(list, kind, ImVec2(pos.x + em(2.05f), y), em(1.1f), selected ? palette::kGold : color);
    const ImVec2 text = ImGui::CalcTextSize(label);
    list->AddText(ImVec2(pos.x + em(3.0f), std::floor(y - text.y * 0.5f)), color, label);
    if (status) {
        ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 0.8f);
        const ImVec2 size = ImGui::CalcTextSize(status);
        list->AddText(ImVec2(pos.x + width - em(0.75f) - size.x, std::floor(y - size.y * 0.5f)),
                      done ? palette::kGood : palette::kGold, status);
        ImGui::PopFont();
    } else if (done) {
        drawIcon(list, Icon::Check, ImVec2(pos.x + width - em(0.75f), y), em(0.8f), palette::kGood);
    }
    return pressed;
}

namespace {
// The colour of a card's edge for its tone.
ImU32 toneEdge(ProgressCard::Tone tone) {
    switch (tone) {
    case ProgressCard::Tone::Good:
        return withAlpha(palette::kGood, 0.45f);
    case ProgressCard::Tone::Warning:
        return withAlpha(palette::kWarn, 0.55f);
    case ProgressCard::Tone::Working:
        break;
    }
    return withAlpha(palette::kGold, 0.45f);
}

// Sets the font to a size in units of the base size, and pops it: the same sizes as the rest of the menu.
void pushSize(float units) { ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * units); }

// A bar with a band sliding along it, as the HD art page draws an unknown job.
void slidingBand(ImDrawList *list, ImVec2 min, ImVec2 max, ImU32 color) {
    const float width = max.x - min.x, height = max.y - min.y;
    const float band = width * 0.28f;
    const float travel = std::fmod(static_cast<float>(ImGui::GetTime()) * 0.6f, 1.0f);
    const float left = min.x - band + travel * (width + band);
    list->PushClipRect(min, max, true);
    list->AddRectFilled(ImVec2(left, min.y), ImVec2(left + band, max.y), color, height * 0.5f);
    list->PopClipRect();
}
} // namespace

void cardBox(const char *id, ProgressCard::Tone tone, const std::function<void()> &body) {
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::ColorConvertU32ToFloat4(IM_COL32(255, 255, 255, 13)));
    ImGui::PushStyleColor(ImGuiCol_Border, ImGui::ColorConvertU32ToFloat4(toneEdge(tone)));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(em(0.9f), em(0.8f)));
    // The box sizes to its content. Navigation crosses into it, so its buttons are reached from the page.
    const ImGuiChildFlags flags = ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_NavFlattened;
    if (ImGui::BeginChild(id, ImVec2(ImGui::GetContentRegionAvail().x, 0.0f), flags,
                          ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse))
        body();
    ImGui::EndChild();
    ImGui::PopStyleVar();
    ImGui::PopStyleColor(2);
}

void progressCard(const char *id, const ProgressCard &info, const std::function<void()> &footer) {
    ImGui::PushID(id);
    cardBox("card", info.tone, [&] {
        const float width = ImGui::GetContentRegionAvail().x;
        const ImVec2 top = ImGui::GetCursorScreenPos();
        const bool working = info.tone == ProgressCard::Tone::Working;
        const bool done = info.tone == ProgressCard::Tone::Good;
        const bool warn = info.tone == ProgressCard::Tone::Warning;
        // The big figure while the job works; a smaller heading once it is done or has stopped.
        const float titleUnits = working ? 1.75f : 1.25f;
        char percentText[16] = "";
        float percentWidth = 0.0f, percentHeight = 0.0f;
        if (info.percent >= 0) {
            std::snprintf(percentText, sizeof(percentText), "%d%%", info.percent);
            pushSize(titleUnits);
            percentWidth = ImGui::CalcTextSize(percentText).x;
            percentHeight = ImGui::GetTextLineHeight();
            ImGui::PopFont();
        }
        const float textWidth = width - (percentWidth > 0.0f ? percentWidth + em(1.5f) : 0.0f);

        ImGui::BeginGroup();
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + textWidth);
        pushSize(titleUnits);
        if (done || warn) {
            icon(done ? Icon::Check : Icon::Warning, em(0.95f), done ? palette::kGood : palette::kWarn);
            ImGui::SameLine(0.0f, em(0.4f));
        }
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(done ? palette::kGood : palette::kText));
        ImGui::TextUnformatted(info.title.c_str());
        ImGui::PopStyleColor();
        ImGui::PopFont();
        if (!info.note.empty()) {
            pushSize(0.88f);
            ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(palette::kTextMuted));
            ImGui::TextUnformatted(info.note.c_str());
            ImGui::PopStyleColor();
            ImGui::PopFont();
        }
        ImGui::PopTextWrapPos();
        ImGui::EndGroup();
        float rowBottom = ImGui::GetItemRectMax().y;

        if (percentWidth > 0.0f) {
            pushSize(titleUnits);
            ImGui::SetCursorScreenPos(ImVec2(top.x + width - percentWidth, top.y));
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(palette::kGold), "%s", percentText);
            ImGui::PopFont();
            rowBottom = std::max(rowBottom, top.y + percentHeight);
        }
        ImGui::SetCursorScreenPos(ImVec2(top.x, rowBottom));
        ImGui::Dummy(ImVec2(width, em(0.55f)));

        if (info.bar) {
            const float height = em(0.7f);
            const ImVec2 min = ImGui::GetCursorScreenPos();
            const ImVec2 max(min.x + width, min.y + height);
            ImGui::Dummy(ImVec2(width, height));
            ImDrawList *list = ImGui::GetWindowDrawList();
            list->AddRectFilled(min, max, IM_COL32(255, 255, 255, 26), height * 0.5f);
            const ImU32 fill = warn ? palette::kWarn : palette::kGold;
            if (info.percent >= 0) {
                const float share = std::clamp(static_cast<float>(info.percent) / 100.0f, 0.0f, 1.0f);
                if (share > 0.0f)
                    list->AddRectFilled(min, ImVec2(min.x + width * share, max.y), fill, height * 0.5f);
            } else {
                slidingBand(list, min, max, withAlpha(fill, 0.85f));
            }
            ImGui::Dummy(ImVec2(0.0f, em(0.6f)));
        }

        if (!info.stats.empty()) {
            const size_t count = std::min<size_t>(info.stats.size(), 4);
            // As many columns as the widest figure leaves room for; the others go in the next line.
            float widest = 0.0f;
            for (size_t i = 0; i < count; ++i) {
                pushSize(0.82f);
                widest = std::max(widest, ImGui::CalcTextSize(info.stats[i].first.c_str()).x);
                ImGui::PopFont();
                widest = std::max(widest, ImGui::CalcTextSize(info.stats[i].second.c_str()).x);
            }
            size_t columns = count;
            while (columns > 1 && width / static_cast<float>(columns) < widest + em(1.0f))
                columns = columns > 2 ? 2 : 1;
            const size_t lines = (count + columns - 1) / columns;
            const float column = width / static_cast<float>(columns);
            const ImVec2 at = ImGui::GetCursorScreenPos();
            pushSize(0.82f);
            const float labelHeight = ImGui::GetTextLineHeight();
            ImGui::PopFont();
            const float valueHeight = ImGui::GetTextLineHeight();
            const float lineHeight = labelHeight + valueHeight + em(0.5f);
            ImDrawList *list = ImGui::GetWindowDrawList();
            for (size_t i = 0; i < count; ++i) {
                const float x = at.x + column * static_cast<float>(i % columns);
                const float y = at.y + lineHeight * static_cast<float>(i / columns);
                list->AddLine(ImVec2(x, y), ImVec2(x, y + labelHeight + valueHeight),
                              IM_COL32(255, 255, 255, 41), 1.0f);
                ImGui::SetCursorScreenPos(ImVec2(x + em(0.6f), y));
                pushSize(0.82f);
                ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(palette::kTextMuted));
                ImGui::TextUnformatted(info.stats[i].first.c_str());
                ImGui::PopStyleColor();
                ImGui::PopFont();
                ImGui::SetCursorScreenPos(ImVec2(x + em(0.6f), y + labelHeight));
                ImGui::TextUnformatted(info.stats[i].second.c_str());
            }
            ImGui::SetCursorScreenPos(ImVec2(at.x, at.y + lineHeight * static_cast<float>(lines) - em(0.5f)));
            ImGui::Dummy(ImVec2(width, 0.0f));
        }

        if (footer) {
            ImGui::Dummy(ImVec2(0.0f, em(0.6f)));
            footer();
        }
    });
    ImGui::PopID();
}

namespace {
// The cursor beside the item just submitted, in the menu window `list` draws to.
// Menu entries reach half the item spacing left of their text; the cursor
// goes by the text, clear of the window's edge.
void menuCursor(ImDrawList *list, ImVec2 windowMin, ImVec2 windowSize) {
    const ImVec2 min = ImGui::GetItemRectMin(), max = ImGui::GetItemRectMax();
    const float text = min.x + std::floor(ImGui::GetStyle().ItemSpacing.x * 0.5f);
    list->PushClipRect(windowMin, ImVec2(windowMin.x + windowSize.x, windowMin.y + windowSize.y), false);
    drawCursor(list, ImVec2(text - em(0.4f), (min.y + max.y) * 0.5f), em(0.55f));
    list->PopClipRect();
}
} // namespace

bool menuItem(const char *label, const char *shortcut, bool selected, bool enabled) {
    const bool pressed = ImGui::MenuItem(label, shortcut, selected, enabled);
    if (enabled && (ImGui::IsItemHovered() || ImGui::IsItemFocused()))
        menuCursor(ImGui::GetWindowDrawList(), ImGui::GetWindowPos(), ImGui::GetWindowSize());
    return pressed;
}

bool beginSubmenu(const char *label) {
    // Taken first: once the submenu is open, it is the current window.
    ImDrawList *list = ImGui::GetWindowDrawList();
    const ImVec2 windowMin = ImGui::GetWindowPos(), windowSize = ImGui::GetWindowSize();
    const bool open = ImGui::BeginMenu(label);
    if (open || ImGui::IsItemHovered() || ImGui::IsItemFocused())
        menuCursor(list, windowMin, windowSize);
    return open;
}

bool iconButton(const char *label, Icon kind, bool primary) {
    const float iconSize = em(0.95f);
    const ImVec2 padding = ImGui::GetStyle().FramePadding;
    const ImVec2 text = ImGui::CalcTextSize(label);
    const ImVec2 size(padding.x * 2.0f + iconSize + em(0.45f) + text.x, ImGui::GetFrameHeight());
    if (primary) {
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.96f, 0.80f, 0.32f, 0.88f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(1.0f, 0.86f, 0.42f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(1.0f, 0.90f, 0.55f, 1.0f));
    }
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    ImGui::PushID(label);
    const bool pressed = ImGui::Button("##button", size);
    ImGui::PopID();
    if (primary)
        ImGui::PopStyleColor(3);
    const ImU32 color = primary ? IM_COL32(16, 20, 44, 255) : palette::kText;
    ImDrawList *list = ImGui::GetWindowDrawList();
    drawIcon(list, kind, ImVec2(pos.x + padding.x + iconSize * 0.5f, pos.y + size.y * 0.5f), iconSize, color);
    list->AddText(ImVec2(pos.x + padding.x + iconSize + em(0.45f), std::floor(pos.y + (size.y - text.y) * 0.5f)),
                  color, label);
    return pressed;
}

void keycap(const char *text) {
    // Laid out one frame tall, so it lines up with framed text beside it.
    const float frame = ImGui::GetFrameHeight();
    ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 0.8f);
    const ImVec2 textSize = ImGui::CalcTextSize(text);
    const float height = std::floor(frame * 0.78f);
    const float width = std::max(height, textSize.x + em(0.8f));
    const ImVec2 at = ImGui::GetCursorScreenPos();
    ImGui::Dummy(ImVec2(width, frame));
    const ImVec2 min(at.x, std::floor(at.y + (frame - height) * 0.5f));
    const ImVec2 max(min.x + width, min.y + height);
    ImDrawList *list = ImGui::GetWindowDrawList();
    const float rounding = height * 0.24f;
    list->AddRectFilled(ImVec2(min.x, min.y + 2.0f), ImVec2(max.x, max.y + 1.0f), IM_COL32(0, 0, 10, 120), rounding);
    list->AddRectFilled(min, max, IM_COL32(255, 255, 255, 34), rounding);
    list->AddRect(min, max, IM_COL32(255, 255, 255, 84), rounding, 1.0f);
    centeredText(list, min, max, palette::kText, text);
    ImGui::PopFont();
}

void chip(const char *text, ImU32 color) {
    // One frame tall, as keycap is, to line up with framed text beside it.
    const float frame = ImGui::GetFrameHeight();
    ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 0.72f);
    const ImVec2 textSize = ImGui::CalcTextSize(text);
    const float height = std::floor(textSize.y + em(0.5f));
    const float width = std::floor(textSize.x + em(1.2f));
    if (ImGui::GetContentRegionAvail().x < width)
        ImGui::NewLine();
    const ImVec2 at = ImGui::GetCursorScreenPos();
    ImGui::Dummy(ImVec2(width, frame));
    const ImVec2 min(at.x, std::floor(at.y + (frame - height) * 0.5f));
    const ImVec2 max(min.x + width, min.y + height);
    ImDrawList *list = ImGui::GetWindowDrawList();
    list->AddRectFilled(min, max, withAlpha(color, 0.14f), height * 0.5f);
    list->AddRect(min, max, withAlpha(color, 0.75f), height * 0.5f, 1.0f);
    centeredText(list, min, max, color, text);
    ImGui::PopFont();
}

void mutedText(const char *format, ...) {
    va_list args;
    va_start(args, format);
    ImGui::TextDisabledV(format, args);
    va_end(args);
}

} // namespace dq8::ui
