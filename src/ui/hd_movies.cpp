// The HD movies page's model: see hd_movies.h.
#include "hd_movies.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <map>
#include <sstream>
#include <utility>

namespace dq8::hdmovies {
namespace {
constexpr const char *kManifest = "hd-movies.txt";
// The movie formats the game plays from mods/movies, matched without regard to case.
constexpr const char *kExtensions[] = {".mp4", ".mkv", ".webm", ".mov", ".avi"};
// The recipe of a movie the program made (RECEITA_FILMES in tools/hdmovies/pasta_filmes.py).
constexpr const char *kMovieRecipe = "1";
constexpr size_t kGroups = static_cast<size_t>(Group::Count);

constexpr Movie kCatalogue[] = {
    // 4:3, in group order
    {"L5_CI_B", "Level-5 logo", Group::Opening, Shape::Standard, 270},
    {"TAKA_N", "Title video", Group::Opening, Shape::Standard, 750},
    {"P01", "Opening", Group::Opening, Shape::Standard, 3390},
    {"TOPO", "Prologue", Group::Opening, Shape::Standard, 2361},
    {"1905", "The altar", Group::Story, Shape::Standard, 1010},
    {"602_2", "The castle", Group::Story, Shape::Standard, 1540},
    {"605", "The stairway of light", Group::Story, Shape::Standard, 3830},
    {"A06_2", "The castle and the thorns", Group::Story, Shape::Standard, 1100},
    {"END", "The End", Group::Story, Shape::Standard, 370},
    {"E904/904_A1", "Panther ride, morning", Group::Travel, Shape::Standard, 180},
    {"E904/904_A2", "Panther ride, noon", Group::Travel, Shape::Standard, 180},
    {"E904/904_A3", "Panther ride, evening", Group::Travel, Shape::Standard, 180},
    {"E904/904_A4", "Panther ride, night", Group::Travel, Shape::Standard, 180},
    {"E904/904_B1", "Panther call refused, morning", Group::Travel, Shape::Standard, 220},
    {"E904/904_B2", "Panther call refused, noon", Group::Travel, Shape::Standard, 220},
    {"E904/904_B3", "Panther call refused, evening", Group::Travel, Shape::Standard, 220},
    {"E904/904_B4", "Panther call refused, night", Group::Travel, Shape::Standard, 220},
    {"STAFF", "Ending credits", Group::Credits, Shape::Standard, 14720},
    {"EV/URA", "Alternate ending credits", Group::Credits, Shape::Standard, 14720},
    // 16:9, the same movies in the same order
    {"L5_CI_W", "Level-5 logo", Group::Opening, Shape::Wide, 270},
    {"TAKA_W", "Title video", Group::Opening, Shape::Wide, 750},
    {"P01_W", "Opening", Group::Opening, Shape::Wide, 3390},
    {"TOPO_W", "Prologue", Group::Opening, Shape::Wide, 2361},
    {"1905_W", "The altar", Group::Story, Shape::Wide, 1010},
    {"602_2_W", "The castle", Group::Story, Shape::Wide, 1540},
    {"605_W", "The stairway of light", Group::Story, Shape::Wide, 3830},
    {"A06_2_W", "The castle and the thorns", Group::Story, Shape::Wide, 1100},
    {"END_W", "The End", Group::Story, Shape::Wide, 370},
    {"E904/904_A1_W", "Panther ride, morning", Group::Travel, Shape::Wide, 180},
    {"E904/904_A2_W", "Panther ride, noon", Group::Travel, Shape::Wide, 180},
    {"E904/904_A3_W", "Panther ride, evening", Group::Travel, Shape::Wide, 180},
    {"E904/904_A4_W", "Panther ride, night", Group::Travel, Shape::Wide, 180},
    {"E904/904_B1_W", "Panther call refused, morning", Group::Travel, Shape::Wide, 220},
    {"E904/904_B2_W", "Panther call refused, noon", Group::Travel, Shape::Wide, 220},
    {"E904/904_B3_W", "Panther call refused, evening", Group::Travel, Shape::Wide, 220},
    {"E904/904_B4_W", "Panther call refused, night", Group::Travel, Shape::Wide, 220},
    {"STAFF_W", "Ending credits", Group::Credits, Shape::Wide, 14720},
    {"EV/URA_W", "Alternate ending credits", Group::Credits, Shape::Wide, 14720},
};
static_assert(std::size(kCatalogue) == kMovieCount, "the catalogue holds 38 movies");

// ASCII lower case; the names the game reads are ASCII.
std::string lower(std::string text) {
    for (char &c : text) {
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
    }
    return text;
}

bool movieExtension(const std::string &ext) {
    for (const char *known : kExtensions) {
        if (ext == known)
            return true;
    }
    return false;
}

// The catalogue position of a rel, or -1.
int indexOf(const std::string &rel) {
    const auto all = catalogue();
    for (size_t i = 0; i < all.size(); ++i) {
        if (rel == all[i].rel)
            return static_cast<int>(i);
    }
    return -1;
}

bool wanted(ShapeChoice choice, Shape shape) {
    return choice == ShapeChoice::Both || (choice == ShapeChoice::Standard && shape == Shape::Standard) ||
           (choice == ShapeChoice::Wide && shape == Shape::Wide);
}

bool contains(const std::vector<std::string> &names, const std::string &rel) {
    return std::find(names.begin(), names.end(), rel) != names.end();
}

std::string readWhole(const std::filesystem::path &file) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(file, ec))
        return std::string();
    std::ifstream in(file, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

// A number with a fixed count of decimals.
std::string fixedText(double value, int decimals) {
    std::ostringstream out;
    out << std::fixed << std::setprecision(decimals) << value;
    return out.str();
}

constexpr uint64_t kGigabyteFrom = 995000000u; // from here on sizes are shown in GB
} // namespace

std::span<const Movie> catalogue() { return kCatalogue; }

Estimate estimate(std::span<const Movie *const> movies, uint64_t storedMsPerFrame) {
    Estimate result;
    result.first = storedMsPerFrame == 0;
    const uint64_t pace = result.first ? kReferenceMsPerFrame : storedMsPerFrame;
    for (const Movie *movie : movies) {
        if (!movie)
            continue;
        ++result.movies;
        result.frames += movie->frames;
    }
    result.ms = result.frames * pace;
    result.bytes = result.frames * kBytesPerFrame;
    return result;
}

Folder readFolder(const std::string &moviesDir) {
    namespace fs = std::filesystem;
    Folder folder;
    if (moviesDir.empty())
        return folder;
    const fs::path root = hdart::pathFromUtf8(moviesDir);

    // The manifest: the movies this program made, by rel, with their size and the time they took. Only a manifest
    // of version 1 is read; any other is treated as none, so every file is the user's.
    struct MadeMovie {
        uint64_t bytes;
        uint64_t ms;
    };
    std::map<std::string, MadeMovie> made; // by lower-case rel
    uint64_t pace = 0;
    const auto pairs = hdart::keyValues(readWhole(root / kManifest));
    bool versionOne = false;
    for (const auto &[key, value] : pairs)
        versionOne = versionOne || (key == "version" && value == "1");
    if (versionOne) {
        for (const auto &[key, value] : pairs) {
            if (key == "ms_per_frame") {
                hdart::parseNumber(value, pace);
            } else if (key.rfind("movie.", 0) == 0) {
                // movie.<rel>=<recipe> <bytes> <ms>
                std::istringstream in(value);
                std::string recipe, bytes, ms;
                uint64_t size = 0, spent = 0;
                if ((in >> recipe >> bytes >> ms) && recipe == kMovieRecipe && hdart::parseNumber(bytes, size) &&
                    hdart::parseNumber(ms, spent))
                    made[lower(key.substr(6))] = {size, spent};
            }
        }
    }

    // One walk of the folder: every movie file, by its path without extension in lower case. The work folders
    // (names starting with '_') are not the movies' own, and are left out.
    struct FoundFile {
        std::string ext;
        uint64_t size;
    };
    std::map<std::string, std::vector<FoundFile>> files;
    std::error_code ec;
    fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec);
    for (; !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        const fs::directory_entry &entry = *it;
        std::error_code entryEc;
        if (entry.is_directory(entryEc)) {
            const std::string name = hdart::pathToUtf8(entry.path().filename());
            if (!name.empty() && name.front() == '_')
                it.disable_recursion_pending();
            continue;
        }
        if (!entry.is_regular_file(entryEc))
            continue;
        std::vector<std::string> parts;
        for (const fs::path &part : entry.path().lexically_relative(root))
            parts.push_back(hdart::pathToUtf8(part));
        if (parts.empty())
            continue;
        std::string &last = parts.back();
        const size_t dot = last.rfind('.');
        if (dot == std::string::npos || dot == 0)
            continue;
        const std::string ext = lower(last.substr(dot));
        if (!movieExtension(ext))
            continue;
        last.erase(dot);
        std::string key;
        for (size_t i = 0; i < parts.size(); ++i) {
            if (i > 0)
                key += '/';
            key += lower(parts[i]);
        }
        const uintmax_t size = entry.file_size(entryEc);
        if (entryEc)
            continue;
        files[key].push_back({ext, static_cast<uint64_t>(size)});
    }

    // Each catalogue movie: made when the manifest names it and <rel>.mp4 has its size; otherwise the user's when
    // a file sits at <rel> or, for the name alone, at the top of the folder; otherwise missing.
    const auto all = catalogue();
    for (size_t i = 0; i < all.size(); ++i) {
        const std::string rel = all[i].rel;
        const std::string relKey = lower(rel);
        const size_t slash = relKey.rfind('/');
        const std::string nameKey = slash == std::string::npos ? relKey : relKey.substr(slash + 1);
        const auto madeIt = made.find(relKey);
        bool ours = false, users = false;
        uint64_t bytes = 0;
        if (const auto found = files.find(relKey); found != files.end()) {
            for (const FoundFile &file : found->second) {
                bytes += file.size;
                if (file.ext == ".mp4" && madeIt != made.end() && file.size == madeIt->second.bytes)
                    ours = true;
                else
                    users = true;
            }
        }
        if (nameKey != relKey) {
            if (const auto found = files.find(nameKey); found != files.end()) {
                for (const FoundFile &file : found->second) {
                    bytes += file.size;
                    users = true;
                }
            }
        }
        if (ours) {
            folder.presence[i] = Presence::Made;
            folder.ms += madeIt->second.ms;
        } else if (users) {
            folder.presence[i] = Presence::Users;
        }
        if (ours || users)
            folder.bytes += bytes;
    }
    folder.msPerFrame = pace;
    return folder;
}

Shape defaultShape(ShapeSetting setting, int gameWide) {
    switch (setting) {
    case ShapeSetting::Standard:
        return Shape::Standard;
    case ShapeSetting::Wide:
        return Shape::Wide;
    case ShapeSetting::Follow:
        break;
    }
    return gameWide == 1 ? Shape::Wide : Shape::Standard;
}

bool shapeMismatch(ShapeChoice choice, int gameWide) {
    if (choice == ShapeChoice::Both)
        return false;
    if (gameWide == 0)
        return choice == ShapeChoice::Wide;
    if (gameWide == 1)
        return choice == ShapeChoice::Standard;
    return false;
}

View view(bool available, const hdart::Snapshot &job, const Folder &folder, Shape mainShape) {
    if (hdart::jobWorking(job))
        return job.interrupted ? View::Hung : View::Running;
    if (!available)
        return View::Unavailable;
    if (!job.movies.selected.empty()) {
        const bool allThere = std::all_of(job.movies.selected.begin(), job.movies.selected.end(),
                                          [&folder](const std::string &rel) {
                                              const int index = indexOf(rel);
                                              return index >= 0 &&
                                                     folder.presence[static_cast<size_t>(index)] != Presence::Missing;
                                          });
        if (allThere)
            return View::Ready;
    }
    // Failed is a run that went through the whole selection. One that stopped before the end, such as with the disk
    // full, is Stopped even when a movie had failed by then, so that Continue makes the rest.
    if (!job.movies.failed.empty() && !job.movies.diskStop && job.state == hdart::State::Error &&
        std::all_of(job.movies.selected.begin(), job.movies.selected.end(), [&job](const std::string &rel) {
            return contains(job.movies.made, rel) || contains(job.movies.failed, rel);
        }))
        return View::Failed;
    // A run that ended before it named its movies has nothing to continue: the page shows the choice again.
    if (!job.movies.selected.empty() && (job.state == hdart::State::Error || job.state == hdart::State::Cancelled ||
                                         (job.interrupted && !job.alive)))
        return View::Stopped;
    const auto all = catalogue();
    for (size_t i = 0; i < all.size(); ++i) {
        if (all[i].shape == mainShape && folder.presence[i] != Presence::Missing)
            return View::Ready;
    }
    return View::Choose;
}

std::vector<const Movie *> missing(const Folder &folder, ShapeChoice choice, const std::array<bool, 4> &groups) {
    std::vector<const Movie *> out;
    const auto all = catalogue();
    for (size_t i = 0; i < all.size(); ++i) {
        const Movie &movie = all[i];
        if (!wanted(choice, movie.shape) || !groups[static_cast<size_t>(movie.group)])
            continue;
        if (folder.presence[i] == Presence::Missing)
            out.push_back(&movie);
    }
    return out;
}

std::vector<GroupProgress> queue(const hdart::Snapshot &job) {
    // What the selection holds for one group. before counts the frames still to make in the movies ahead of it.
    struct Accumulated {
        bool seen = false;
        bool started = false;
        uint32_t done = 0;
        uint32_t total = 0;
        uint64_t frames = 0;
        uint64_t framesDone = 0;
        uint64_t before = 0;
    };
    std::array<Accumulated, kGroups> acc{};
    const auto all = catalogue();
    const uint64_t pace = job.movies.msPerFrame ? job.movies.msPerFrame : kReferenceMsPerFrame;
    uint64_t remaining = 0; // frames still to make in the movies already counted
    for (const std::string &rel : job.movies.selected) {
        const int index = indexOf(rel);
        if (index < 0)
            continue;
        const Movie &movie = all[static_cast<size_t>(index)];
        Accumulated &group = acc[static_cast<size_t>(movie.group)];
        if (!group.seen) {
            group.seen = true;
            group.before = remaining;
        }
        const bool made = contains(job.movies.made, rel);
        const bool current = !made && rel == job.movies.current;
        const uint64_t doneFrames =
            made ? movie.frames : (current ? std::min<uint64_t>(job.movies.frame, movie.frames) : 0);
        ++group.total;
        if (made)
            ++group.done;
        group.started = group.started || current;
        group.frames += movie.frames;
        group.framesDone += doneFrames;
        if (!contains(job.movies.failed, rel))
            remaining += movie.frames - doneFrames;
    }
    std::vector<GroupProgress> out;
    for (size_t g = 0; g < kGroups; ++g) {
        const Accumulated &group = acc[g];
        if (!group.seen)
            continue;
        const bool started = group.done > 0 || group.started;
        const double fraction =
            group.frames ? static_cast<double>(group.framesDone) / static_cast<double>(group.frames) : 0.0;
        out.push_back({static_cast<Group>(g), group.done, group.total, fraction,
                       started ? 0 : group.before * pace});
    }
    return out;
}

std::vector<Offer> makeMore(const Folder &folder, Shape mainShape) {
    std::vector<Offer> offers;
    const auto all = catalogue();
    for (size_t g = 0; g < kGroups; ++g) {
        Offer offer{groupTitle(static_cast<Group>(g)), {}};
        for (size_t i = 0; i < all.size(); ++i) {
            const Movie &movie = all[i];
            if (static_cast<size_t>(movie.group) == g && movie.shape == mainShape &&
                folder.presence[i] == Presence::Missing)
                offer.movies.push_back(&movie);
        }
        if (!offer.movies.empty())
            offers.push_back(std::move(offer));
    }
    // The other shape is one set. Its credits take longer than the rest of it, so they wait until the rest is there.
    const Shape other = mainShape == Shape::Standard ? Shape::Wide : Shape::Standard;
    const bool wide = other == Shape::Wide;
    Offer set{wide ? "Widescreen set, 16:9" : "Standard set, 4:3", {}};
    Offer credits{wide ? "Ending credits, 16:9" : "Ending credits, 4:3", {}};
    for (size_t i = 0; i < all.size(); ++i) {
        if (all[i].shape == other && folder.presence[i] == Presence::Missing)
            (all[i].group == Group::Credits ? credits : set).movies.push_back(&all[i]);
    }
    if (!set.movies.empty())
        offers.push_back(std::move(set));
    else if (!credits.movies.empty())
        offers.push_back(std::move(credits));
    return offers;
}

std::string duration(uint64_t ms) {
    if (ms < 30000)
        return "under 1 min";
    const uint64_t minutes = (ms + 30000) / 60000; // nearest
    if (minutes < 60)
        return std::to_string(minutes) + " min";
    const uint64_t hours = minutes / 60;
    const uint64_t rest = minutes % 60;
    if (rest == 0)
        return std::to_string(hours) + " h";
    return std::to_string(hours) + " h " + std::to_string(rest) + " min";
}

std::string timeLeft(uint64_t ms) { return duration(ms) + " left"; }

std::string aboutTime(uint64_t ms) { return "About " + duration(ms); }

std::string roundedSize(uint64_t bytes) {
    if (bytes >= kGigabyteFrom)
        return fixedText(static_cast<double>(bytes) / 1e9, 1) + " GB";
    const uint64_t megabytes = (bytes + 5000000u) / 10000000u * 10u; // nearest 10 MB
    return std::to_string(megabytes) + " MB";
}

std::string exactSize(uint64_t bytes) {
    if (bytes >= kGigabyteFrom)
        return fixedText(static_cast<double>(bytes) / 1e9, 2) + " GB";
    return fixedText(static_cast<double>(bytes) / 1e6, 1) + " MB";
}

std::string clockAt(uint64_t secondsOfDay) {
    const uint64_t seconds = secondsOfDay % 86400u;
    const uint64_t hour = seconds / 3600u;
    const uint64_t minute = (seconds % 3600u) / 60u;
    return std::string(hour < 10 ? "0" : "") + std::to_string(hour) + ":" + std::string(minute < 10 ? "0" : "") +
           std::to_string(minute);
}

const char *groupTitle(Group group) {
    switch (group) {
    case Group::Opening:
        return "Opening and prologue";
    case Group::Story:
        return "Story scenes";
    case Group::Travel:
        return "Travel scenes";
    case Group::Credits:
        return "Ending credits";
    case Group::Count:
        break;
    }
    return "";
}

} // namespace dq8::hdmovies
