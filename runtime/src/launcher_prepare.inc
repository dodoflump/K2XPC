// K2XPC started by another launcher (docs/K2XPC.md, "Started by another launcher"): --prepare, which does without a window what BUILD GAME CODE and PREPARE SHADERS do, and what --play says when something is
// missing. Part of launcher.cpp on Windows and of linux/src/launcher.cpp on Linux, after launcher_data.inc, which finds and judges the files.

// What the program ends with. recomplauncher.json and linux/recomplauncher.json have a line for the player on those --play can give: change them together. The rest only --prepare gives, which says why itself. 0 to 9 and what a crash gives are left out.
enum Ends { ENDS_GAME = 20, ENDS_ISO, ENDS_ARCHIVE, ENDS_UPDATE, ENDS_EBOOT, ENDS_DATA, ENDS_PACK, ENDS_BUILD_FIRST, ENDS_BUILD_FAILED, ENDS_GRAPHICS, ENDS_BUSY, ENDS_FOLDER };
struct Missing { int code = 0; const char* input = ""; std::string why; }; // input: which of the options it is about ("game", "update", "dlc1"), if any

Missing missing(const Info& i) {
    const auto name = [](const fs::path& p) { return "\"" + utf8(p.filename()) + "\""; }; const std::string own = " Decrypt it with your own tools and save it as USRDIR/EBOOT.elf. K2XPC does not decrypt anything.";
    switch (i.status) {
    case Status::ready: return {}; case Status::needs_build: return { ENDS_BUILD_FIRST, "", "The game code is not built yet, or K2XPC changed since. Set the game up again." }; case Status::needs_shaders: return { ENDS_BUILD_FIRST, "", "The shaders have to be prepared again. Set the game up again." };
    case Status::iso_problem: {
#ifndef _WIN32
        return { ENDS_ISO, "game", "K2XPC cannot open .iso files on Linux. Copy the files out of " + name(i.iso) + " and choose the folder that holds PS3_GAME." };
#else
        const IsoState s = iso_look(i.iso).state; return { ENDS_ISO, "game", name(i.iso) + (s == IsoState::encrypted ? " is still encrypted. K2XPC needs a decrypted .iso, or the disc's folder." : s == IsoState::incomplete ? " is incomplete or damaged: files in it are cut off. Copy it again." : s == IsoState::other ? " is not a Killzone 2 disc." : " could not be opened by Windows. Unpack it and choose the folder that holds PS3_GAME.") };
#endif
    }
    case Status::other_disc: return { ENDS_GAME, "game", "This is " + i.sfo.title_id + ". K2XPC needs Killzone 2 from Europe (BCES00081), the USA (BCUS98116) or Asia (BCAS20066)." };
    case Status::bad_archive: { std::string s = i.detail; if (s.ends_with(" Then SCAN AGAIN.")) s.resize(s.size() - 17); for (char& c : s) if (c == '\n') c = ' '; return { ENDS_ARCHIVE, "game", s }; }
    case Status::no_update: return { ENDS_UPDATE, "update", i.detail.empty() ? "Update 1.29 is not in this folder. Choose the folder of the extracted update, which holds USRDIR, or one that holds update 1.29 and update 1.28." : "This is not update 1.29: " + i.detail + "." };
    case Status::no_eboot: return { ENDS_EBOOT, "update", "Update 1.29 is there, but its USRDIR/EBOOT.elf is missing." + own }; case Status::encrypted: return { ENDS_EBOOT, "update", "The update's EBOOT is still encrypted." + own };
    case Status::not_elf: return { ENDS_EBOOT, "update", "The update's EBOOT.elf is not a PS3 program." + own }; case Status::other_copy: return { ENDS_EBOOT, "update", "This EBOOT.elf is not update 1.29's. K2XPC needs the decrypted EBOOT of update 1.29." };
    case Status::no_update_data: if (!i.detail.empty()) return { ENDS_FOLDER, "", "Updates 1.29 and 1.28 could not be put together: " + i.detail };
        return { ENDS_DATA, "update", "Update 1.28's data (added_data_ps3.psarc and patch_data_ps3) is missing. Put the extracted updates 1.29 and 1.28 in one folder, each in a folder of its own, and choose that one." };
    default: return { ENDS_GAME, "game", "Killzone 2 was not found here. Choose the folder that holds PS3_GAME, or a decrypted .iso of the disc." };
    }
}
LaunchChoice not_ready() { Info i; { std::lock_guard g(info_lock); i = info; } const Missing m = missing(i); LaunchChoice c; c.code = m.code; kz_log("launcher: --play, but not ready: %s", m.why.c_str()); return c; }

// Held by the system for as long as the process lives, so nothing is left locked when it is ended
struct OnlyOne {
#ifdef _WIN32
    HANDLE h; explicit OnlyOne(const fs::path& p) : h(CreateFileW(p.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr)) {} ~OnlyOne() { if (ok()) CloseHandle(h); }
    bool ok() const { return h != INVALID_HANDLE_VALUE; } bool taken() const { return GetLastError() == ERROR_SHARING_VIOLATION; }
#else
    int h; bool held; explicit OnlyOne(const fs::path& p) : h(::open(p.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644)), held(h >= 0 && !flock(h, LOCK_EX | LOCK_NB)) {} ~OnlyOne() { if (h >= 0) ::close(h); }
    bool ok() const { return held; } bool taken() const { return h >= 0; }
#endif
};
void tell(double part, const std::string& what) { printf("progress %.3g %s\n", part, what.c_str()); fflush(stdout); }
int stop(int code, const std::string& why, const char* input = "") { fflush(stderr); if (*input) printf("wrong-input %s %s\n", input, why.c_str()); else printf("%s\n", why.c_str()); fflush(stdout); return code; }

// --prepare: one line "progress 0.42 text" at a time; when a file is wrong "wrong-input game why"; the reason for stopping comes last
int prepare() {
    root = game_install_root(); std::error_code ec; const fs::path out = root / "game", cut = out / "prepare.unfinished"; fs::create_directories(out, ec); config_file = root / "k2xpc.cfg"; load_folder(); tell(0, "Looking at your files");
    OnlyOne one(out / "prepare.lock"); if (!one.ok()) return one.taken() ? stop(ENDS_BUSY, "K2XPC is already being set up. Wait until that is done.") : stop(ENDS_FOLDER, "K2XPC cannot write to its folder: " + utf8(out));
    // RECOMPLAUNCHER_DATA/k2xpc-prepared.txt: the same place on both systems, there when all is done
#ifdef _WIN32
    const wchar_t* data = _wgetenv(L"RECOMPLAUNCHER_DATA");
#else
    const char* data = getenv("RECOMPLAUNCHER_DATA");
#endif
    const fs::path done = data && *data ? fs::path(data) / "k2xpc-prepared.txt" : fs::path(); const auto finished = [&](const char* text) { if (!done.empty()) { std::ofstream f(done, std::ios::trunc); f << "The game code and the shaders are ready.\n"; if (!f.flush()) return stop(ENDS_FOLDER, "K2XPC cannot write to its folder: " + utf8(done)); } tell(1, text); return 0; };
    check(); Info i; for (ULONGLONG said = GetTickCount64();; Sleep(20)) { { std::lock_guard g(info_lock); i = info; } if (i.status != Status::checking && i.status != Status::combining) break; if (GetTickCount64() - said > 30000) { said = GetTickCount64(); tell(0, i.status == Status::combining ? "Putting updates 1.29 and 1.28 together" : "Looking at your files"); } }
    if (const Missing m = missing(i); m.code && m.code != ENDS_BUILD_FIRST) return stop(m.code, m.why, m.input);
    for (int n = 1; n <= 3; n++) if (!pack_wrong[n].empty()) return stop(ENDS_PACK, pack_wrong[n], ("dlc" + std::to_string(n)).c_str());
#ifdef _WIN32
    try { (void)i.folder.string(); (void)i.eboot.string(); for (auto& p : i.dlc.file) (void)p.string(); } catch (const std::exception&) { return stop(ENDS_FOLDER, "A folder's name has letters that K2XPC cannot use on this PC. Move the game and the updates to folders with plain names."); } // the game takes its paths in the system's code page
#endif
    if (i.status == Status::ready && !fs::exists(cut, ec)) return finished("Already built");
    if (!done.empty()) fs::remove(done, ec); if (std::ofstream f(cut, std::ios::trunc); !(f << "A setup that did not end. The next one starts it again.\n").flush()) return stop(ENDS_FOLDER, "K2XPC cannot write to its folder: " + utf8(out));
    static GameBuild b; b.root = root; b.eboot = i.eboot; b.disc = i.folder; b.out = out; b.gpu = root / "userdata/gpu"; b.jobs = build_threads; b.shaders_only = i.status != Status::needs_build; std::copy(std::begin(i.dlc.file), std::end(i.dlc.file), b.dlc);
    std::atomic<bool> over{ false }; bool ok = false; std::thread t([&] { try { ok = game_build_run(b); } catch (const std::exception& e) { std::lock_guard g(b.lock); b.error = e.what(); } over = true; }); std::string last; ULONGLONG said = 0;
    for (; !over; Sleep(100)) {
        const BuildStage s = b.stage; const uint32_t d = b.done, n = b.total; const float at = n ? std::min(1.f, (float)d / n) : 0; const std::string of = n ? " " + std::to_string(d) + " of " + std::to_string(n) : ""; float part = 0; std::string what;
        switch (s) { // how long each takes, about; without the game code the shaders are all there is
        case BuildStage::ppu: part = .02f; what = "Translating the game's PowerPC code"; break; case BuildStage::spu: part = .03f; what = "Translating the SPU programs"; break; case BuildStage::compile: part = .05f + .80f * at; what = "Compiling" + of; break; case BuildStage::link: part = .86f; what = "Linking"; break;
        case BuildStage::shaders: part = b.shaders_only ? .05f : .88f; what = "Collecting the shaders from your copy"; break; case BuildStage::pipelines: part = b.shaders_only ? .4f + .59f * at : .92f + .07f * at; what = "Preparing the shaders" + of; break; default: continue; }
        if (what == last && GetTickCount64() - said < 60000) continue; last = what; said = GetTickCount64(); tell(part, what);
    }
    t.join(); if (ok) { fs::remove(cut, ec); return finished("Ready to play"); }
    const std::string why = b.message(); printf("%s\n", why.c_str()); // with the end of the failed tool's log
    if (why.starts_with("preparing the shaders failed")) return stop(ENDS_GRAPHICS, "The shaders could not be prepared on this graphics card. K2XPC needs a graphics card with Vulkan and its newest driver.");
    return stop(ENDS_BUILD_FAILED, "Building the game failed. The lines above say why.");
}
