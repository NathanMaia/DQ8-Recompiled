// The HD movies page's body, drawn the same in the launcher and in the overlay. It draws what it is given and
// returns what the player asked for: it reads no disk and starts nothing. The caller holds the job and the folder,
// starts the run or opens the folder for the actions it gets back, and saves the settings the page changes.
#pragma once

#include "ui/hd_movies.h"
#include "ui/hdart_job.h"

#include <array>
#include <string>
#include <vector>

namespace dq8::ui {

// What the page draws from. The pointers are the page's own settings: the switch and the filter are drawn, and
// changed, only when they are set.
struct MoviesPage {
    bool inGame = false;                   // the overlay: its texts say the game is running
    std::string problem;                   // why the movies cannot be made here; empty when they can
    hdart::Snapshot job;                   // the movies job, as its client reads it
    hdmovies::Folder folder;               // the movies folder, as hdmovies::readFolder gives it
    hdmovies::ShapeSetting shapeSetting = hdmovies::ShapeSetting::Follow;
    int gameWide = -1;                     // the game's Screen Size: -1 not seen yet, 0 normal (4:3), 1 wide (16:9)
    bool otherJob = false;                 // HD art is being made; HD movies can start when it ends
    std::string startError;                // why the last start failed; empty when none
    std::string stopError;                 // why the last forced stop failed; empty when none
    std::string moviesDir;                 // where the movies are made; its drive is named when the disk is full
    std::string log;                       // the generator's log, for Show details
    bool cancelSent = false;               // a stop was asked of a hung job and has not taken effect yet
    bool *hdMovies = nullptr;              // the HD movies switch; not drawn when null
    int *filter = nullptr;                 // the movie filter's level, 0 (Off) to 4 (Ultra); not drawn when null
};

// What the page keeps from one frame to the next: the player's choices on it.
struct MoviesState {
    bool shapePicked = false;              // the player picked the shape; until then it follows the game
    hdmovies::ShapeChoice shape{};         // 4:3, 16:9 or both
    std::array<bool, 4> groups{true, true, true, false}; // Opening, Story, Travel, Credits
    bool choosing = false;                 // the selection is open again after a run that stopped or failed
    bool details = false;                  // Show details is open
};

// What the player asked for on the page this frame.
struct MoviesActions {
    std::vector<const hdmovies::Movie *> start; // the movies to make, in order of work
    std::vector<std::string> startNames;        // the rel of each movie in start, in the same order
    bool stop = false;                     // stop the run, for now
    bool forceStop = false;                // end a hung generator
    bool openFolder = false;               // show the movies folder
    bool settingsChanged = false;          // the HD movies switch or the filter changed: the caller saves them
};

// Draws the page's body in the current window. now is the local time of day in seconds from midnight, for the
// "ready around" times. Nothing is started here: the caller acts on the returned actions.
MoviesActions drawMoviesPage(const MoviesPage &page, MoviesState &state, double now);

} // namespace dq8::ui
