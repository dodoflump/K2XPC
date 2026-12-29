// K2XPC's launcher: the window that opens when the exe starts without arguments (docs/K2XPC.md). The player points it at their
// own copy of the game; it shows the version found and the one required, checks the EBOOT, builds the game module on first launch,
// and returns the EBOOT to start.
#pragma once
#include <cstdlib>
#include <filesystem>
#include <string>

struct LaunchChoice { bool play = false; std::filesystem::path eboot, user, disc, dlc[10]; int code = 0; }; // eboot: update 1.29's; disc: the folder holding PS3_GAME; dlc: map packs 1 to 9, empty when not there; code: what the program ends with when it does not play
// The options for other launchers (docs/K2XPC.md, "Started by another launcher"): --game=PATH --update=FOLDER --dlc1=FILE .. --dlc3=FILE, with --play or --prepare. Paths given here are used instead of the data folder's.
struct LaunchGiven { bool play = false, prepare = false; std::filesystem::path game, update, dlc[4]; };
LaunchChoice launcher_run(bool direct = false, const LaunchGiven& given = {}); // direct: K2XPC.exe --play (the skip-launcher exe): no window when everything is ready
int launcher_prepare(const LaunchGiven& given); // --prepare: builds what is missing, without a window; what the program ends with
// RecompLauncher started this: updates come from it, and it shows what is missing in its own window
inline bool by_recomplauncher() { const char* e = getenv("RECOMPLAUNCHER"); return e && *e == '1' && !e[1]; }
