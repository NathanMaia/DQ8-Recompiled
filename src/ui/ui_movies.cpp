// The HD movies page's body: see ui_movies.h. It uses the menu's widgets, and its sizes are in units of the font,
// so it scales with the player's interface scale.
#include "ui/ui_movies.h"

#include "ui/ui_glyphs.h"
#include "ui/ui_style.h"
#include "ui/ui_widgets.h"

#include <imgui.h>
#include <imgui_internal.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <functional>
#include <string>
#include <vector>

namespace dq8::ui {
namespace {
using hdmovies::Group;
using hdmovies::Movie;
using hdmovies::Presence;
using hdmovies::Shape;
using hdmovies::ShapeChoice;
using hdmovies::View;

// The movies play at 30 frames a second, so a movie's running time is its frame count over that.
constexpr uint64_t kFramesPerSecond = 30;
constexpr size_t kGroupCount = static_cast<size_t>(Group::Count);
constexpr size_t kFilterCount = 5;

constexpr const char *kShapeLabels[] = {"4:3", "16:9", "Both"};
// The filter's levels: the name on the control, the help under it, and the technical name in its tooltip.
constexpr const char *kFilterLabels[] = {"Off", "Low", "Medium", "High", "Ultra"};
constexpr const char *kFilterHelp[] = {
    "Off: the movies as they are on the disc.",
    "Low: smoother, for older graphics cards.",
    "Medium: fewer compression blocks.",
    "High: clean lines, for most graphics cards.",
    "Ultra: the sharpest, for fast graphics cards.",
};
constexpr const char *kFilterDetails[] = {
    "0 - Off",
    "1 - Low (FSR1 2x)",
    "2 - Medium (Restore + FSR1)",
    "3 - High (Neural 2x)",
    "4 - Ultra (Neural 4x)",
};

// ---- text ------------------------------------------------------------------

std::string twoDigits(uint64_t value) { return (value < 10 ? "0" : "") + std::to_string(value); }

// "3:46", or "1:02:05" from an hour on.
std::string clockOf(uint64_t seconds) {
    if (seconds >= 3600)
        return std::to_string(seconds / 3600) + ":" + twoDigits(seconds / 60 % 60) + ":" + twoDigits(seconds % 60);
    return std::to_string(seconds / 60) + ":" + twoDigits(seconds % 60);
}

// The running time of a movie of this many frames, to the nearest second.
std::string runningTime(uint64_t frames) { return clockOf((frames + kFramesPerSecond / 2) / kFramesPerSecond); }

// "1,540": thousands separated by commas.
std::string grouped(uint64_t value) {
    const std::string digits = std::to_string(value);
    std::string out;
    for (size_t i = 0; i < digits.size(); ++i) {
        if (i > 0 && (digits.size() - i) % 3 == 0)
            out += ',';
        out += digits[i];
    }
    return out;
}

// "1 movie", "17 movies".
std::string plural(uint64_t count, const char *one, const char *many) {
    return std::to_string(count) + " " + (count == 1 ? one : many);
}

// Whole megabytes, as the run's disk figures show them: "245 MB".
std::string wholeMegabytes(uint64_t bytes) { return std::to_string((bytes + 500000u) / 1000000u) + " MB"; }

// What a run has used of what it needs: "245 of 480 MB".
std::string usedOf(uint64_t used, uint64_t total) {
    if (total >= 995000000u)
        return hdmovies::roundedSize(used) + " of " + hdmovies::roundedSize(total);
    return std::to_string((used + 500000u) / 1000000u) + " of " + hdmovies::roundedSize(total);
}

// The drive letter of a folder such as "F:\Movies": "F". Empty when the folder names no drive.
std::string driveOf(const std::string &folder) {
    if (folder.size() < 2 || folder[1] != ':' || !std::isalpha(static_cast<unsigned char>(folder[0])))
        return std::string();
    return std::string(1, static_cast<char>(std::toupper(static_cast<unsigned char>(folder[0]))));
}

// The time of day that is `ms` from now, on the page's clock, to the nearest minute: "15:10". The times are
// estimates, so the minute is as close as the page says.
std::string clockAhead(double now, uint64_t ms) {
    const double minutes = (now + static_cast<double>(ms) / 1000.0) / 60.0;
    return hdmovies::clockAt(static_cast<uint64_t>(std::llround(minutes)) * 60u);
}

// ---- the catalogue and the selection ---------------------------------------

const Movie *movieNamed(const std::string &rel) {
    for (const Movie &movie : hdmovies::catalogue()) {
        if (rel == movie.rel)
            return &movie;
    }
    return nullptr;
}

// The movie's place in the catalogue, which is its place in Folder::presence.
size_t placeOf(const Movie *movie) { return static_cast<size_t>(movie - hdmovies::catalogue().data()); }

bool listed(const std::vector<std::string> &rels, const std::string &rel) {
    return std::find(rels.begin(), rels.end(), rel) != rels.end();
}

// The movies of a shape choice in the groups asked for, in order of work.
std::vector<const Movie *> selectionOf(ShapeChoice choice, const std::array<bool, 4> &groups) {
    std::vector<const Movie *> out;
    for (const Movie &movie : hdmovies::catalogue()) {
        const bool shapeWanted = choice == ShapeChoice::Both ||
                                 (choice == ShapeChoice::Standard && movie.shape == Shape::Standard) ||
                                 (choice == ShapeChoice::Wide && movie.shape == Shape::Wide);
        if (shapeWanted && groups[static_cast<size_t>(movie.group)])
            out.push_back(&movie);
    }
    return out;
}

// The movies named by a list of rels, in the list's order. A rel the catalogue does not hold is left out.
std::vector<const Movie *> moviesNamed(const std::vector<std::string> &rels) {
    std::vector<const Movie *> out;
    for (const std::string &rel : rels) {
        if (const Movie *movie = movieNamed(rel))
            out.push_back(movie);
    }
    return out;
}

// The movies of the list that are not in the folder yet.
std::vector<const Movie *> notThere(const std::vector<const Movie *> &movies, const hdmovies::Folder &folder) {
    std::vector<const Movie *> out;
    for (const Movie *movie : movies) {
        if (folder.presence[placeOf(movie)] == Presence::Missing)
            out.push_back(movie);
    }
    return out;
}

// ---- a run ----------------------------------------------------------------

// The pace a run works at: the pace it has measured, or the reference pace until its first block.
uint64_t paceOf(const hdart::Snapshot &job) {
    return job.movies.msPerFrame ? job.movies.msPerFrame : hdmovies::kReferenceMsPerFrame;
}

// The frames still to make in a run's selection. The movie in progress counts from the frame it has reached.
uint64_t framesLeft(const hdart::Snapshot &job) {
    uint64_t left = 0;
    for (const Movie *movie : moviesNamed(job.movies.selected)) {
        if (listed(job.movies.made, movie->rel))
            continue;
        const uint64_t done =
            job.movies.current == movie->rel ? std::min<uint64_t>(job.movies.frame, movie->frames) : 0;
        left += movie->frames - done;
    }
    return left;
}

// How many movies of the run's selection are made.
size_t madeInRun(const hdart::Snapshot &job) {
    size_t made = 0;
    for (const std::string &rel : job.movies.selected) {
        if (listed(job.movies.made, rel))
            ++made;
    }
    return made;
}

// The generator's speed: frames a second, or "measuring" until it has measured one.
std::string speedOf(const hdart::Snapshot &job) {
    if (job.movies.msPerFrame == 0)
        return "measuring";
    char text[32];
    std::snprintf(text, sizeof(text), "%.1f frames/s", 1000.0 / static_cast<double>(job.movies.msPerFrame));
    return text;
}

// ---- drawing ---------------------------------------------------------------

ImVec4 colourOf(ImU32 packed) { return ImGui::ColorConvertU32ToFloat4(packed); }

// The font at a size in units of the base size, as the rest of the menu sets its text.
void pushSize(float units) { ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * units); }

// Wraps text at the edge of its space: the one a row gave to its text, or the window's.
void pushWrap() {
    const float given = ImGui::GetCurrentWindow()->DC.TextWrapPos;
    ImGui::PushTextWrapPos(given > 0.0f ? given : 0.0f);
}

// The page is too narrow for the columns of its tables beside the names.
bool narrowPage() { return ImGui::GetContentRegionAvail().x < em(27.0f); }

// A help line: muted and a little smaller than the text above it, wrapped at the edge of its space.
void helpText(const std::string &text) {
    pushSize(0.84f);
    pushWrap();
    ImGui::TextDisabled("%s", text.c_str());
    ImGui::PopTextWrapPos();
    ImGui::PopFont();
}

// A note after the text just drawn, muted and smaller, on that text's baseline. mainUnits is the size of that text.
void sideNote(const std::string &text, float gap, float mainUnits = 1.0f) {
    ImGui::SameLine(0.0f, gap);
    const float base = ImGui::GetStyle().FontSizeBase;
    ImGui::PushFont(nullptr, base * mainUnits);
    const float mainAscent = ImGui::GetFontBaked()->Ascent;
    ImGui::PopFont();
    pushSize(0.84f);
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + std::round(mainAscent - ImGui::GetFontBaked()->Ascent));
    ImGui::TextDisabled("%s", text.c_str());
    ImGui::PopFont();
}

// The same note, or a help line under the text when the note does not fit beside it.
void noteBesideOrBelow(const std::string &text) {
    const float right = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
    pushSize(0.84f);
    const float width = ImGui::CalcTextSize(text.c_str()).x;
    ImGui::PopFont();
    if (ImGui::GetItemRectMax().x + em(0.45f) + width <= right)
        sideNote(text, em(0.45f));
    else
        helpText(text);
}

// A warning line: its sign, then the text in `colour`, and `rest` after it in muted text. Warnings and errors always
// carry the sign, so the colour is not the only cue.
void warnText(const std::string &text, ImU32 colour, const std::string &rest = std::string()) {
    pushSize(0.84f);
    icon(Icon::Warning, ImGui::GetFontSize() * 1.05f, colour);
    ImGui::SameLine(0.0f, em(0.35f));
    pushWrap();
    ImGui::TextColored(colourOf(colour), "%s", text.c_str());
    if (!rest.empty()) {
        ImGui::SameLine(0.0f, em(0.3f));
        ImGui::TextDisabled("%s", rest.c_str());
    }
    ImGui::PopTextWrapPos();
    ImGui::PopFont();
}

void errorText(const std::string &text) { warnText(text, palette::kBad); }

// The heading of a card. A good result carries a check, and a warning a warning sign.
void cardTitle(const std::string &title, ProgressCard::Tone tone) {
    const bool done = tone == ProgressCard::Tone::Good;
    const bool warn = tone == ProgressCard::Tone::Warning;
    pushSize(1.25f);
    if (done || warn) {
        icon(done ? Icon::Check : Icon::Warning, em(0.95f), done ? palette::kGood : palette::kWarn);
        ImGui::SameLine(0.0f, em(0.4f));
    }
    ImGui::TextColored(colourOf(done ? palette::kGood : palette::kText), "%s", title.c_str());
    ImGui::PopFont();
}

// A row: `left` draws at the left, and `control` at the right, centred on the taller of the two. Where the page is too
// narrow for both, the control goes under the text.
void rowWith(float controlWidth, float controlHeight, const std::function<void()> &left,
             const std::function<void()> &control) {
    const ImVec2 origin = ImGui::GetCursorScreenPos();
    const float width = ImGui::GetContentRegionAvail().x;
    const float beside = width - controlWidth - em(1.2f);
    if (beside < em(8.0f)) {
        ImGui::PushTextWrapPos(0.0f);
        left();
        ImGui::PopTextWrapPos();
        control();
        return;
    }
    const float textWidth = beside;
    ImGui::BeginGroup();
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + textWidth);
    left();
    ImGui::PopTextWrapPos();
    ImGui::EndGroup();
    const float height = std::max(ImGui::GetItemRectSize().y, controlHeight);
    ImGui::SetCursorScreenPos(ImVec2(origin.x + width - controlWidth, origin.y + (height - controlHeight) * 0.5f));
    control();
    ImGui::SetCursorScreenPos(origin);
    ImGui::Dummy(ImVec2(width, height));
}

// How a button is coloured: Primary is the gold action of a card, Normal is the plain one, Quiet has no fill.
enum class Kind : uint8_t { Primary, Normal, Quiet };

float buttonHeight(bool big) { return big ? em(2.5f) : em(2.05f); }

// The width of a button with an icon and a label, as pageButton draws it.
float buttonWidth(const char *label) {
    return em(0.75f) * 2.0f + em(0.95f) + em(0.45f) + ImGui::CalcTextSize(label).x;
}

// A button with an icon before its label. id keeps the button's identity while its label changes, so the focus
// stays on it. Returns true when it is pressed.
bool pageButton(const char *id, const char *label, Icon glyph, Kind kind, bool big = false, bool enabled = true) {
    ImU32 fill = IM_COL32(255, 255, 255, 26), hover = IM_COL32(255, 255, 255, 46), active = IM_COL32(255, 255, 255, 62);
    ImU32 ink = palette::kText;
    switch (kind) {
    case Kind::Primary:
        fill = IM_COL32(244, 203, 82, 235);
        hover = IM_COL32(255, 214, 107, 255);
        active = IM_COL32(255, 224, 130, 255);
        ink = IM_COL32(16, 20, 44, 255);
        break;
    case Kind::Quiet:
        fill = IM_COL32(255, 255, 255, 0);
        hover = IM_COL32(255, 255, 255, 20);
        active = IM_COL32(255, 255, 255, 34);
        ink = palette::kTextMuted;
        break;
    case Kind::Normal:
        break;
    }
    const float height = buttonHeight(big), width = buttonWidth(label);
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    ImGui::PushStyleColor(ImGuiCol_Button, colourOf(fill));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, colourOf(hover));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, colourOf(active));
    ImGui::PushID(id);
    ImGui::BeginDisabled(!enabled);
    const bool pressed = ImGui::Button("##button", ImVec2(width, height));
    ImGui::EndDisabled();
    ImGui::PopID();
    ImGui::PopStyleColor(3);

    ImDrawList *list = ImGui::GetWindowDrawList();
    const ImU32 shown = withAlpha(ink, enabled ? 1.0f : 0.45f);
    const float glyphSize = em(0.95f);
    drawIcon(list, glyph, ImVec2(pos.x + em(0.75f) + glyphSize * 0.5f, pos.y + height * 0.5f), glyphSize, shown);
    const ImVec2 text = ImGui::CalcTextSize(label);
    list->AddText(ImVec2(pos.x + em(0.75f) + glyphSize + em(0.45f), std::floor(pos.y + (height - text.y) * 0.5f)),
                  shown, label);
    return pressed;
}

// Puts the button named `label` beside the last item, or leaves it on the next line when it does not fit there.
void besideIfFits(const char *label) {
    const float right = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
    if (ImGui::GetItemRectMax().x + em(0.5f) + buttonWidth(label) <= right)
        ImGui::SameLine(0.0f, em(0.5f));
}

// A checkbox in the page's style: a gold box with a dark tick while it is on.
void checkBox(const char *id, bool *value) {
    const float size = em(1.1f);
    const float frame = ImGui::GetFrameHeight();
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + (frame - size) * 0.5f);
    const ImVec2 min = ImGui::GetCursorScreenPos();
    ImGui::PushID(id);
    if (ImGui::InvisibleButton("##box", ImVec2(size, size), ImGuiButtonFlags_EnableNav))
        *value = !*value;
    ImGui::PopID();
    const ImVec2 max(min.x + size, min.y + size);
    ImDrawList *list = ImGui::GetWindowDrawList();
    const float rounding = size * 0.27f;
    if (*value) {
        list->AddRectFilled(min, max, palette::kGold, rounding);
        drawIcon(list, Icon::Check, ImVec2(min.x + size * 0.5f, min.y + size * 0.5f), size * 0.8f,
                 IM_COL32(16, 20, 44, 255));
    } else {
        list->AddRect(min, max, IM_COL32(158, 168, 204, 255), rounding, 1.5f);
    }
}

// Text set at the right of the space left in the row or the cell.
void rightText(const std::string &text, bool muted) {
    const float width = ImGui::CalcTextSize(text.c_str()).x;
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.0f, ImGui::GetContentRegionAvail().x - width));
    if (muted)
        ImGui::TextDisabled("%s", text.c_str());
    else
        ImGui::TextUnformatted(text.c_str());
}

// ---- the page --------------------------------------------------------------

// What each part of the page draws from, and where its answers go.
struct Frame {
    const MoviesPage &page;
    MoviesState &state;
    MoviesActions &actions;
    double now;
    Shape mainShape;
};

// Starts these movies: the whole list goes to the run in order, and the selection closes.
void startMovies(Frame &f, const std::vector<const Movie *> &movies) {
    for (const Movie *movie : movies) {
        f.actions.start.push_back(movie);
        f.actions.startNames.push_back(movie->rel);
    }
    f.state.choosing = false;
}

// The log and the error of a stopped or failed run, shown under Show details.
void detailsBlock(const MoviesPage &page) {
    if (!page.job.error.empty())
        errorText(page.job.error);
    ImGui::BeginChild("##log", ImVec2(0.0f, em(7.5f)), ImGuiChildFlags_Borders);
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextDisabled("%s", page.log.empty() ? "Nothing was written to the log yet." : page.log.c_str());
    ImGui::PopTextWrapPos();
    ImGui::EndChild();
}

// The HD movies switch and the filter, under IN THE GAME. Without the switch, the section is the choice's filter.
void inGameSection(Frame &f, bool withSwitch) {
    const MoviesPage &page = f.page;
    sectionHeader("In the game");
    const float frame = ImGui::GetFrameHeight();
    if (withSwitch && page.hdMovies) {
        const float width = std::floor(std::floor(frame * 0.8f) * 1.9f); // the width toggle() draws
        rowWith(width, frame,
                [] {
                    ImGui::TextUnformatted("HD movies");
                    helpText("Plays the HD version when there is one.");
                },
                [&] {
                    if (toggle("##hd-movies", page.hdMovies))
                        f.actions.settingsChanged = true;
                });
        ImGui::Dummy(ImVec2(0.0f, em(0.2f)));
    }
    if (page.filter) {
        const char *label = withSwitch ? "Filter for the other movies" : "Movie filter";
        const float width = std::min(em(23.0f), ImGui::GetContentRegionAvail().x * (narrowPage() ? 1.0f : 0.6f));
        const int level = std::clamp(*page.filter, 0, static_cast<int>(kFilterCount) - 1);
        rowWith(width, frame,
                [&] {
                    ImGui::TextUnformatted(label);
                    helpText(kFilterHelp[level]);
                },
                [&] {
                    int choice = level;
                    const ImVec2 at = ImGui::GetCursorScreenPos();
                    if (segmented("##filter", &choice, kFilterLabels, static_cast<int>(kFilterCount), nullptr, width)) {
                        *page.filter = choice;
                        f.actions.settingsChanged = true;
                    }
                    // The technical name of the level under the pointer.
                    if (ImGui::IsMouseHoveringRect(at, ImVec2(at.x + width, at.y + frame))) {
                        const float share = width / static_cast<float>(kFilterCount);
                        const int index = std::clamp(static_cast<int>((ImGui::GetIO().MousePos.x - at.x) / share), 0,
                                                     static_cast<int>(kFilterCount) - 1);
                        ImGui::SetTooltip("%s", kFilterDetails[index]);
                    }
                });
    }
}

// The screen shape the run makes. A warning when the game's Screen Size will not play it.
void shapeRow(Frame &f) {
    const MoviesPage &page = f.page;
    const ShapeChoice choice = f.state.shape;
    std::string help;
    bool warn = false;
    if (hdmovies::shapeMismatch(choice, page.gameWide)) {
        warn = true;
        help = page.gameWide == 1 ? "The game's Screen Size is 16:9, so it will not play the 4:3 movies."
                                  : "The game's Screen Size is 4:3, so it will not play the 16:9 movies.";
    } else if (choice == (f.mainShape == Shape::Wide ? ShapeChoice::Wide : ShapeChoice::Standard) &&
               (page.gameWide >= 0 || page.shapeSetting != hdmovies::ShapeSetting::Follow)) {
        help = std::string(choice == ShapeChoice::Wide ? "16:9" : "4:3") + " matches your Aspect ratio setting.";
    }
    const float width = std::min(em(14.7f), ImGui::GetContentRegionAvail().x);
    rowWith(width, ImGui::GetFrameHeight(),
            [&] {
                ImGui::TextUnformatted("Screen shape");
                if (!help.empty()) {
                    if (warn)
                        warnText(help, palette::kWarn);
                    else
                        helpText(help);
                }
            },
            [&] {
                int value = static_cast<int>(f.state.shape);
                if (segmented("##shape", &value, kShapeLabels, 3, nullptr, width)) {
                    f.state.shape = static_cast<ShapeChoice>(value);
                    f.state.shapePicked = true;
                }
            });
}

// The choice table: one row per group, with the movies in it, the time they take and the disk they need.
void groupTable(Frame &f) {
    const MoviesPage &page = f.page;
    // On a narrow page the time and the disk go under the name instead of in columns of their own.
    const bool narrow = narrowPage();
    if (!ImGui::BeginTable("##groups", narrow ? 2 : 4, ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_NoSavedSettings))
        return;
    ImGui::TableSetupColumn("check", ImGuiTableColumnFlags_WidthFixed, em(2.1f));
    ImGui::TableSetupColumn("movies", ImGuiTableColumnFlags_WidthStretch);
    if (!narrow) {
        ImGui::TableSetupColumn("time", ImGuiTableColumnFlags_WidthFixed, em(6.8f));
        ImGui::TableSetupColumn("disk", ImGuiTableColumnFlags_WidthFixed, em(5.6f));
        ImGui::TableNextRow();
        pushSize(0.82f);
        ImGui::TableSetColumnIndex(1);
        ImGui::TextDisabled("Movies");
        ImGui::TableSetColumnIndex(2);
        rightText("Time to make", true);
        ImGui::TableSetColumnIndex(3);
        rightText("Disk", true);
        ImGui::PopFont();
    }

    for (size_t group = 0; group < kGroupCount; ++group) {
        std::array<bool, 4> only{};
        only[group] = true;
        const std::vector<const Movie *> movies = selectionOf(f.state.shape, only);
        const hdmovies::Estimate est = hdmovies::estimate(notThere(movies, page.folder), page.folder.msPerFrame);
        uint64_t frames = 0;
        for (const Movie *movie : movies)
            frames += movie->frames;
        const bool on = f.state.groups[group];

        ImGui::TableNextRow();
        ImGui::PushID(static_cast<int>(group));
        ImGui::TableSetColumnIndex(0);
        checkBox("##group", &f.state.groups[group]);
        ImGui::TableSetColumnIndex(1);
        ImGui::AlignTextToFramePadding();
        if (on)
            ImGui::TextUnformatted(hdmovies::groupTitle(static_cast<Group>(group)));
        else
            ImGui::TextDisabled("%s", hdmovies::groupTitle(static_cast<Group>(group)));
        if (ImGui::IsItemClicked()) // the name works as the box's label
            f.state.groups[group] = !f.state.groups[group];
        noteBesideOrBelow(plural(movies.size(), "movie", "movies") + ", " + runningTime(frames) +
                          (group == 3 ? ", scrolling text" : ""));
        if (narrow) {
            helpText(hdmovies::duration(est.ms) + " to make, " + hdmovies::roundedSize(est.bytes));
        } else {
            ImGui::TableSetColumnIndex(2);
            ImGui::AlignTextToFramePadding();
            rightText(hdmovies::duration(est.ms), !on);
            ImGui::TableSetColumnIndex(3);
            ImGui::AlignTextToFramePadding();
            rightText(hdmovies::roundedSize(est.bytes), !on);
        }
        ImGui::PopID();
    }
    ImGui::EndTable();
}

// At the top of the page, why the last run is not there to show: its generator ended before it named its movies.
void lostRunLine(const MoviesPage &page) {
    if (page.startError.empty() && page.job.state == hdart::State::Error && page.job.movies.selected.empty() &&
        !page.job.error.empty())
        errorText(page.job.error);
}

// The estimate of the selection, and the button that makes it.
void summaryCard(Frame &f) {
    const MoviesPage &page = f.page;
    const std::vector<const Movie *> movies = selectionOf(f.state.shape, f.state.groups);
    const std::vector<const Movie *> todo = notThere(movies, page.folder);
    const hdmovies::Estimate est = hdmovies::estimate(todo, page.folder.msPerFrame);
    std::string reason;
    if (page.otherJob)
        reason = "HD art is being made. HD movies can start when it ends.";
    else if (movies.empty())
        reason = "Choose at least one group.";
    else if (todo.empty())
        reason = "Everything selected is already there.";
    const bool canStart = reason.empty();

    cardBox("summary", ProgressCard::Tone::Working, [&] {
        rowWith(buttonWidth("Make HD movies"), buttonHeight(true),
                [&] {
                    if (canStart) {
                        pushSize(1.25f);
                        ImGui::TextUnformatted(hdmovies::aboutTime(est.ms).c_str());
                        ImGui::PopFont();
                        sideNote("ready around " + clockAhead(f.now, est.ms), em(0.5f), 1.25f);
                        std::string note =
                            plural(est.movies, "movie", "movies") + ", " + hdmovies::roundedSize(est.bytes) + ".";
                        if (est.first)
                            note += " First estimate: it adjusts once it starts.";
                        helpText(note);
                    } else if (page.otherJob) {
                        warnText(reason, palette::kWarn);
                    } else {
                        helpText(reason);
                    }
                },
                [&] {
                    if (pageButton("make", "Make HD movies", Icon::Play, Kind::Primary, true, canStart))
                        startMovies(f, movies);
                });
    });
    if (!page.startError.empty())
        errorText(page.startError);
}

// The choice: the shape, the groups, the estimate, and the filter.
void chooseBody(Frame &f) {
    const MoviesPage &page = f.page;
    lostRunLine(page);
    shapeRow(f);
    sectionHeader("What to make");
    groupTable(f);
    summaryCard(f);
    if (page.inGame)
        warnText("The game is running and may stutter.", palette::kWarn,
                 "For a smooth game, make them from the launcher.");
    else
        helpText("Optional. You can stop at any time and continue later.");
    if (f.state.choosing && pageButton("cancel-choice", "Cancel", Icon::Close, Kind::Quiet))
        f.state.choosing = false;
    if (page.filter)
        inGameSection(f, false);
}

// The page when the movies cannot be made here: the reason, and the options of the game that still work.
void unavailableBody(Frame &f) {
    warnText(f.page.problem, palette::kWarn);
    helpText("The movie filter still works.");
    inGameSection(f, true);
}

// Stop for now, which the run's own button and the hung card both use, with its stop error.
void stopButton(Frame &f) {
    const hdart::Snapshot &job = f.page.job;
    const bool stopping = job.state == hdart::State::Cancelling;
    if (pageButton("stop", stopping ? "Stopping..." : "Stop for now", Icon::Pause, Kind::Normal, false,
                   !stopping && !f.page.cancelSent))
        f.actions.stop = true;
}

// The buttons of a hung run: stop for now, then force stop, with what the last attempt said.
void hungFooter(Frame &f) {
    const MoviesPage &page = f.page;
    const bool sent = page.cancelSent;
    const bool stopping = page.job.state == hdart::State::Cancelling;
    const char *label = stopping ? "Stopping..." : (sent ? "Stop sent" : "Stop for now");
    if (pageButton("stop", label, Icon::Pause, Kind::Normal, false, !stopping && !sent))
        f.actions.stop = true;
    besideIfFits("Force stop");
    if (pageButton("force-stop", "Force stop", Icon::Warning, Kind::Normal))
        f.actions.forceStop = true;
    if (sent)
        warnText("Stop sent. It has not stopped yet, because the generator is not answering.", palette::kWarn);
    if (!page.stopError.empty()) {
        errorText(page.stopError);
        // forceStop puts the by-hand hint in the error where it applies; any other error gets it here.
        const std::string hint = hdart::manualStopHint(hdart::JobKind::Movies);
        if (page.stopError.find(hint) == std::string::npos)
            helpText(hint.substr(1));
    }
}

// One group of the queue, at its right: a tick when it is ready, a bar while it is being made, or when it starts.
void queueStatus(Frame &f, const hdmovies::GroupProgress &group) {
    if (group.total > 0 && group.done == group.total) {
        const std::string text = "Ready to watch";
        const float glyph = ImGui::GetTextLineHeight() * 0.85f;
        const float width = glyph + em(0.35f) + ImGui::CalcTextSize(text.c_str()).x;
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.0f, ImGui::GetContentRegionAvail().x - width));
        icon(Icon::Check, glyph, palette::kGood);
        ImGui::SameLine(0.0f, em(0.35f));
        ImGui::TextColored(colourOf(palette::kGood), "%s", text.c_str());
    } else if (group.fraction > 0.0) {
        const float width = em(7.0f), height = em(0.45f);
        const float line = ImGui::GetTextLineHeight();
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.0f, ImGui::GetContentRegionAvail().x - width));
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() + (line - height) * 0.5f);
        const ImVec2 min = ImGui::GetCursorScreenPos();
        ImGui::Dummy(ImVec2(width, height));
        ImDrawList *list = ImGui::GetWindowDrawList();
        list->AddRectFilled(min, ImVec2(min.x + width, min.y + height), IM_COL32(255, 255, 255, 26), height * 0.5f);
        const float share = std::clamp(static_cast<float>(group.fraction), 0.0f, 1.0f);
        if (share > 0.0f)
            list->AddRectFilled(min, ImVec2(min.x + width * share, min.y + height), palette::kGold, height * 0.5f);
    } else if (group.startsInMs > 0) {
        rightText("Starts around " + clockAhead(f.now, group.startsInMs), true);
    } else {
        rightText("Starts now", true);
    }
}

// The groups of the run, each with how many of its movies are ready and where it stands.
void queueTable(Frame &f) {
    const std::vector<hdmovies::GroupProgress> groups = hdmovies::queue(f.page.job);
    if (groups.empty())
        return;
    sectionHeader("Queue");
    const bool narrow = narrowPage();
    if (!ImGui::BeginTable("##queue", narrow ? 2 : 3, ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_NoSavedSettings))
        return;
    ImGui::TableSetupColumn("group", ImGuiTableColumnFlags_WidthStretch);
    if (!narrow)
        ImGui::TableSetupColumn("count", ImGuiTableColumnFlags_WidthFixed, em(3.6f));
    ImGui::TableSetupColumn("status", ImGuiTableColumnFlags_WidthFixed, em(11.0f));
    for (const hdmovies::GroupProgress &group : groups) {
        ImGui::TableNextRow();
        ImGui::PushID(static_cast<int>(group.group));
        ImGui::TableSetColumnIndex(0);
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextUnformatted(hdmovies::groupTitle(group.group));
        ImGui::PopTextWrapPos();
        const std::string count = std::to_string(group.done) + " of " + std::to_string(group.total);
        if (narrow) {
            helpText(count);
            ImGui::TableSetColumnIndex(1);
        } else {
            ImGui::TableSetColumnIndex(1);
            rightText(count, true);
            ImGui::TableSetColumnIndex(2);
        }
        queueStatus(f, group);
        ImGui::PopID();
    }
    ImGui::EndTable();
}

// The movie in progress, its frame, and how long it has left.
void nowRow(const hdart::Snapshot &job) {
    const Movie *current = movieNamed(job.movies.current);
    if (!current)
        return;
    sectionHeader("Now");
    const uint64_t frame = std::min<uint64_t>(job.movies.frame, current->frames);
    const std::string frameText = "frame " + grouped(frame) + " of " + grouped(current->frames);
    const std::string left = hdmovies::duration(job.movies.etaMs) + " left in this movie";
    rowWith(ImGui::CalcTextSize(left.c_str()).x, ImGui::GetTextLineHeight(),
            [&] {
                ImGui::TextUnformatted(current->title);
                sideNote(frameText, em(0.45f));
            },
            [&] { ImGui::TextDisabled("%s", left.c_str()); });
}

// The run in progress, or hung: the card with the time left, then what is being made and the queue.
void runBody(Frame &f, bool hung) {
    const MoviesPage &page = f.page;
    const hdart::Snapshot &job = page.job;
    const uint64_t framesNow = framesLeft(job);
    // The generator's own estimate counts down between blocks; the frame count moves only when a block ends.
    const uint64_t msLeft = job.hasEta ? job.etaMs : framesNow * paceOf(job);
    ProgressCard info;
    info.tone = hung ? ProgressCard::Tone::Warning : ProgressCard::Tone::Working;
    if (hung) {
        info.title = "The generator is not responding";
        info.note = "It has not reported for " + std::to_string(hdart::Heartbeat::kStallMs / 1000) + " seconds.";
    } else {
        info.title = framesNow > 0 ? hdmovies::timeLeft(msLeft) : std::string("Working...");
        if (framesNow > 0)
            info.note = "Ready around " + clockAhead(f.now, msLeft) + "." +
                        (job.movies.msPerFrame ? " Based on the speed measured on this computer."
                                               : " First estimate: it adjusts as it goes.");
    }
    info.percent = job.percent;
    info.bar = true;
    info.stats.push_back(
        {"Movies done", std::to_string(madeInRun(job)) + " of " + std::to_string(job.movies.selected.size())});
    info.stats.push_back({"Elapsed", clockOf(job.elapsedMs / 1000)});
    info.stats.push_back({"Speed", speedOf(job)});
    if (job.movies.diskTotal > 0)
        info.stats.push_back({"Disk used", usedOf(job.movies.diskUsed, job.movies.diskTotal)});

    if (hung)
        progressCard("run", info, [&f] { hungFooter(f); });
    else
        progressCard("run", info);
    nowRow(job);
    queueTable(f);
    if (!hung) {
        stopButton(f);
        ImGui::SameLine(0.0f, em(0.8f));
        helpText(page.inGame ? "Finished movies already play in HD. The game may stutter until this ends."
                             : "Finished movies are kept. You can close the launcher or play: this keeps going.");
    }
}

// The run stopped: by the player, by a full disk, or by a problem. Continue keeps what is made.
void stoppedBody(Frame &f) {
    const MoviesPage &page = f.page;
    const hdart::Snapshot &job = page.job;
    const bool disk = job.movies.diskStop;
    const bool byPlayer = job.state == hdart::State::Cancelled && !disk;
    const uint64_t msLeft = framesLeft(job) * paceOf(job);
    const uint64_t need = job.movies.diskNeeded > job.movies.diskFree ? job.movies.diskNeeded - job.movies.diskFree : 0;

    ProgressCard info;
    info.tone = byPlayer ? ProgressCard::Tone::Working : ProgressCard::Tone::Warning;
    if (disk) {
        info.title = "Stopped: the disk is almost full";
        const std::string drive = driveOf(page.moviesDir);
        info.note = "Free about " + hdmovies::roundedSize(need + 5000000u) + // rounded up to 10 MB
                    (drive.empty() ? std::string() : " on drive " + drive) +
                    ", then continue. Nothing already made was lost.";
    } else {
        info.title = byPlayer ? "Stopped" : "Stopped by a problem";
        info.note = "Nothing already made was lost. Continue when you want.";
    }
    info.percent = job.percent;
    info.bar = true;
    info.stats.push_back(
        {"Movies done", std::to_string(madeInRun(job)) + " of " + std::to_string(job.movies.selected.size())});
    info.stats.push_back({"Still to make", "about " + hdmovies::duration(msLeft)});
    if (disk) {
        info.stats.push_back({"Needs", hdmovies::roundedSize(need + 5000000u) + " more"});
        info.stats.push_back({"Free now", wholeMegabytes(job.movies.diskFree)});
    } else {
        info.stats.push_back({"Elapsed", clockOf(job.elapsedMs / 1000)});
    }

    progressCard("stopped", info, [&f] {
        const MoviesPage &shown = f.page;
        if (pageButton("continue", "Continue", Icon::Play, Kind::Primary, false, !shown.otherJob))
            startMovies(f, moviesNamed(shown.job.movies.selected));
        besideIfFits("Open folder");
        if (pageButton("open", "Open folder", Icon::Folder, Kind::Normal))
            f.actions.openFolder = true;
        const char *details = f.state.details ? "Hide details" : "Show details";
        besideIfFits(details);
        if (pageButton("details", details, Icon::Interface, Kind::Quiet))
            f.state.details = !f.state.details;
        besideIfFits("Change selection");
        if (pageButton("change", "Change selection", Icon::Gear, Kind::Quiet))
            f.state.choosing = true;
        if (shown.otherJob)
            warnText("HD art is being made. HD movies can start when it ends.", palette::kWarn);
        if (!shown.startError.empty())
            errorText(shown.startError);
    });
    if (f.state.details)
        detailsBlock(page);
    inGameSection(f, true);
    const size_t made = static_cast<size_t>(std::count_if(
        page.folder.presence.begin(), page.folder.presence.end(), [](Presence p) { return p != Presence::Missing; }));
    if (made > 0)
        helpText(made == 1 ? std::string("The finished movie already plays in HD. The others use the filter.")
                           : "The " + std::to_string(made) +
                                 " finished movies already play in HD. The others use the filter.");
}

// A run that ended with movies not made: what is missing, and the way to make them.
void failedBody(Frame &f) {
    const MoviesPage &page = f.page;
    const hdart::Snapshot &job = page.job;
    ProgressCard info;
    info.tone = ProgressCard::Tone::Warning;
    info.title = plural(job.movies.failed.size(), "movie", "movies") + " could not be made";
    info.note = "The others are ready.";
    info.bar = false;
    progressCard("failed", info, [&f] {
        const MoviesPage &shown = f.page;
        const auto failed = moviesNamed(shown.job.movies.failed);
        for (const Movie *movie : failed)
            ImGui::BulletText("%s", movie->title);
        if (!failed.empty())
            ImGui::Dummy(ImVec2(0.0f, em(0.3f)));
        if (pageButton("retry", "Try again", Icon::Reset, Kind::Primary, false, !shown.otherJob))
            startMovies(f, moviesNamed(shown.job.movies.failed));
        besideIfFits("Open folder");
        if (pageButton("open", "Open folder", Icon::Folder, Kind::Normal))
            f.actions.openFolder = true;
        const char *details = f.state.details ? "Hide details" : "Show details";
        besideIfFits(details);
        if (pageButton("details", details, Icon::Interface, Kind::Quiet))
            f.state.details = !f.state.details;
        // A movie that always fails must not keep the player from making the others.
        besideIfFits("Change selection");
        if (pageButton("change", "Change selection", Icon::Gear, Kind::Quiet))
            f.state.choosing = true;
        if (shown.otherJob)
            warnText("HD art is being made. HD movies can start when it ends.", palette::kWarn);
        if (!shown.startError.empty())
            errorText(shown.startError);
    });
    if (f.state.details)
        detailsBlock(page);
    inGameSection(f, true);
}

// The movies are made: the result, the switch and the filter, and what else can be made.
void readyBody(Frame &f) {
    const MoviesPage &page = f.page;
    const auto all = hdmovies::catalogue();
    size_t present = 0, total = 0;
    for (size_t i = 0; i < all.size(); ++i) {
        if (all[i].shape != f.mainShape)
            continue;
        ++total;
        if (page.folder.presence[i] != Presence::Missing)
            ++present;
    }
    std::string note = std::to_string(present) + " of " + std::to_string(total) + " movies in " +
                       (f.mainShape == Shape::Wide ? "16:9" : "4:3") + ". The folder has " +
                       hdmovies::roundedSize(page.folder.bytes);
    // The folder's size and time cover both shapes.
    note += page.folder.ms > 0 ? ", made in " + hdmovies::duration(page.folder.ms) + " on this computer." : ".";

    lostRunLine(page);
    cardBox("ready", ProgressCard::Tone::Good, [&] {
        rowWith(buttonWidth("Open folder"), buttonHeight(false),
                [&] {
                    cardTitle("HD movies are ready", ProgressCard::Tone::Good);
                    helpText(note);
                },
                [&] {
                    if (pageButton("open", "Open folder", Icon::Folder, Kind::Normal))
                        f.actions.openFolder = true;
                });
    });

    inGameSection(f, true);
    const std::vector<hdmovies::Offer> offers = hdmovies::makeMore(page.folder, f.mainShape);
    if (!offers.empty()) {
        sectionHeader("Make more");
        if (page.otherJob)
            warnText("HD art is being made. HD movies can start when it ends.", palette::kWarn);
        for (const hdmovies::Offer &offer : offers) {
            const hdmovies::Estimate est = hdmovies::estimate(offer.movies, page.folder.msPerFrame);
            rowWith(buttonWidth("Make"), buttonHeight(false),
                    [&] {
                        ImGui::TextUnformatted(offer.title.c_str());
                        sideNote(plural(offer.movies.size(), "movie", "movies"), em(0.45f));
                        helpText(hdmovies::aboutTime(est.ms) + " and " + hdmovies::roundedSize(est.bytes));
                    },
                    [&] {
                        // The offer's title is its identity: the button keeps its focus when the numbers change.
                        if (pageButton(offer.title.c_str(), "Make", Icon::Play, Kind::Normal, false, !page.otherJob))
                            startMovies(f, offer.movies);
                    });
            ImGui::Dummy(ImVec2(0.0f, em(0.2f)));
        }
    }
    if (!page.startError.empty())
        errorText(page.startError);
}

} // namespace

MoviesActions drawMoviesPage(const MoviesPage &page, MoviesState &state, double now) {
    MoviesActions actions;
    const Shape mainShape = hdmovies::defaultShape(page.shapeSetting, page.gameWide);
    if (!state.shapePicked) // follows the game and the Aspect ratio setting until the player picks one
        state.shape = mainShape == Shape::Wide ? ShapeChoice::Wide : ShapeChoice::Standard;
    const View view = hdmovies::view(page.problem.empty(), page.job, page.folder, mainShape);
    if (view != View::Stopped && view != View::Failed) {
        state.choosing = false;
        state.details = false;
    }

    Frame f{page, state, actions, now, mainShape};
    ImGui::PushID("hd-movies");
    switch (view) {
    case View::Unavailable:
        unavailableBody(f);
        break;
    case View::Choose:
        chooseBody(f);
        break;
    case View::Running:
        runBody(f, false);
        break;
    case View::Hung:
        runBody(f, true);
        break;
    case View::Stopped:
        if (state.choosing)
            chooseBody(f);
        else
            stoppedBody(f);
        break;
    case View::Failed:
        if (state.choosing)
            chooseBody(f);
        else
            failedBody(f);
        break;
    case View::Ready:
        readyBody(f);
        break;
    }
    ImGui::PopID();
    return actions;
}

} // namespace dq8::ui
