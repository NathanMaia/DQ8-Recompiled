// The HD movies page's model: the movies the game plays from mods/movies, what a run costs, and what the page
// shows at each moment. Pure: no ImGui and no graphics, so the tests run without them. Only readFolder reads the disk.
#pragma once

#include "hdart_job.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace dq8::hdmovies {

// A movie's picture: the 4:3 one, or the 16:9 one, whose name ends in _W.
enum class Shape : uint8_t { Standard, Wide };
// The shapes a run makes. Both puts every 4:3 movie before the 16:9 ones.
enum class ShapeChoice : uint8_t { Standard, Wide, Both };
// The page's Screen Size: Follow takes the game's own setting (Auto, Native and Stretch), the others are fixed.
enum class ShapeSetting : uint8_t { Follow, Standard, Wide };
enum class Group : uint8_t { Opening, Story, Travel, Credits, Count };

struct Movie {
    const char *rel;   // the path under mods/movies without extension: "P01", "E904/904_A1"
    const char *title;
    Group group;
    Shape shape;
    uint32_t frames;
};

// The 38 movies in order of work: the 4:3 ones in group order, then the 16:9 ones in the same order.
std::span<const Movie> catalogue();
inline constexpr size_t kMovieCount = 38;
// The pace and the size per frame before a run has measured them.
inline constexpr uint64_t kReferenceMsPerFrame = 173, kBytesPerFrame = 29500;

// What a set of movies costs. first: no pace is stored yet, so the reference pace is used.
struct Estimate {
    uint32_t movies = 0;
    uint64_t frames = 0;
    uint64_t ms = 0;
    uint64_t bytes = 0;
    bool first = false;
};
// storedMsPerFrame is the pace the manifest keeps; 0 when there is none.
Estimate estimate(std::span<const Movie *const> movies, uint64_t storedMsPerFrame);

// Made: this program made the movie, and the manifest still names it with the same size. Users: a file of the
// user's, which is never overwritten and counts as ready.
enum class Presence : uint8_t { Missing, Made, Users };
struct Folder {
    std::array<Presence, kMovieCount> presence{}; // by position in catalogue()
    uint64_t bytes = 0;      // size of the files the catalogue's movies have on disk
    uint64_t ms = 0;         // time the made movies took, from the manifest
    uint64_t msPerFrame = 0; // the pace the manifest keeps; 0 when there is none
};
// Reads the folder once, with its manifest hd-movies.txt. A missing or unreadable manifest makes every file the
// user's, which is the safe side: nothing is overwritten.
Folder readFolder(const std::string &moviesDir);

// gameWide is the game's Screen Size: -1 not seen yet, 0 normal (4:3), 1 wide (16:9).
Shape defaultShape(ShapeSetting setting, int gameWide);
// True when the choice cannot be played at the game's Screen Size. Never for Both, nor for an unknown size.
bool shapeMismatch(ShapeChoice choice, int gameWide);

// What the page shows, decided in this order: a job in progress (Running, or Hung when its beat has stopped);
// Unavailable; Ready when the selection is all there; Failed; Stopped; Ready when a movie of mainShape is there;
// otherwise Choose.
enum class View : uint8_t { Unavailable, Choose, Running, Hung, Stopped, Failed, Ready };
View view(bool available, const hdart::Snapshot &job, const Folder &folder, Shape mainShape);
// The movies of the choice, in the groups asked for, that are not there yet.
std::vector<const Movie *> missing(const Folder &folder, ShapeChoice choice, const std::array<bool, 4> &groups);

// How far one group of the run has got. fraction counts frames, done and total count movies. startsInMs is the
// time before the group starts; it is 0 once the group has started.
struct GroupProgress {
    Group group;
    uint32_t done;
    uint32_t total;
    double fraction;
    uint64_t startsInMs;
};
// One entry for each group the run selects, in group order.
std::vector<GroupProgress> queue(const hdart::Snapshot &job);

// What "Make more" offers: the groups with movies of mainShape still missing, then the other shape as one set.
struct Offer {
    std::string title;
    std::vector<const Movie *> movies;
};
std::vector<Offer> makeMore(const Folder &folder, Shape mainShape);

// Texts. Minutes round to the nearest; sizes are decimal, so 1 MB is 1,000,000 bytes.
std::string duration(uint64_t ms);          // "23 min", "1 h 25 min", "under 1 min"
std::string timeLeft(uint64_t ms);          // "23 min left"
std::string aboutTime(uint64_t ms);         // "About 47 min"
std::string roundedSize(uint64_t bytes);    // "480 MB", to 10 MB; "1.2 GB" from 995 MB on
std::string exactSize(uint64_t bytes);      // "478.5 MB"
std::string clockAt(uint64_t secondsOfDay); // "14:20", 24 hours, wrapping at midnight
const char *groupTitle(Group group);

} // namespace dq8::hdmovies
