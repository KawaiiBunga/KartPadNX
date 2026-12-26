// MKW Launcher service contracts shared by the UI and the backend modules. Each module
// implements its services in its own directory:
//   source/app, source/ui, source/screens  -> UI: calls services, never touches files itself
//   source/disc                            -> DiscService
//   source/payload, source/net             -> PayloadService, UpdateService
//   source/data                            -> SaveService, MiiService, LicenseService, SettingsService (mkw/data.h)
// Services run long work on their own thread and are polled by the UI each frame; no callbacks
// into UI code.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace mkw {

inline constexpr const char* kLauncherTitle = "MKW Launcher";
inline constexpr const char* kLauncherAuthor = "kawaii";
inline constexpr const char* kLauncherVersion = "0.6.3";  // the KartPadNX release; CMakeLists.txt LAUNCHER_VERSION too

inline constexpr const char* kLauncherNroPath = "sdmc:/switch/mkw-launcher.nro";
inline constexpr const char* kLauncherDir = "sdmc:/switch/mkw-launcher";
inline constexpr const char* kGamesDir = "sdmc:/switch/mkw-launcher/.games";
inline constexpr const char* kSavesDir = "sdmc:/switch/mkw-launcher/saves";
inline constexpr const char* kLauncherConfig = "sdmc:/switch/mkw-launcher/config.json";
inline constexpr const char* kGameDataDir = "sdmc:/switch/kartpad/data";

// Where this launcher NRO lives on SD: argv[0] when hbloader passed one, else kLauncherNroPath.
// The game returns to it.
void SetLauncherSelfPath(const char* argv0);
const std::string& LauncherSelfPath();

// An update's downloaded launcher, waiting to replace this one, and the replaced one.
inline constexpr const char* kStagedLauncher = "sdmc:/switch/mkw-launcher/update/mkw-launcher.nro.new";
inline constexpr const char* kPreviousLauncher = "sdmc:/switch/mkw-launcher/update/mkw-launcher.nro.prev";
// Puts `staged` in place of `live` (kept as `previous`). True if it did; on a failure `live` stays.
// Call it before romfsInit: romfs keeps the launcher's own file open, and the Switch refuses to
// rename an open file.
bool SwapInStagedLauncher(const std::string& staged, const std::string& live, const std::string& previous);

enum class Variant : std::uint8_t { Vanilla = 0, RetroRewind = 1 };

const char* VariantId(Variant v);           // "vanilla" | "rr"
const char* VariantDisplayName(Variant v);  // "Vanilla" | "Retro Rewind"

// Progress of a background job. `fraction` < 0 means indeterminate.
struct JobStatus {
    enum class State : std::uint8_t { Idle, Running, Succeeded, Failed, Cancelled };
    State state = State::Idle;
    float fraction = -1.0f;
    std::string stage;    // short label for the UI, e.g. "Decrypting partition"
    std::string message;  // final result or error, safe to display
};

// ---- Disc import (source/disc) ---------------------------------------------------------
struct DiscCandidate {
    std::string path;      // sdmc:/... .wbfs/.iso file or extracted folder
    bool isExtractedFolder = false;
    std::uint64_t sizeBytes = 0;
};

class DiscService {
public:
    // True when kGameDataDir holds a validated RMCP01 rev0 tree (main.dol + StaticR.rel hashes).
    virtual bool HasValidGameData() = 0;
    virtual std::vector<DiscCandidate> ScanForSources() = 0;  // sd:/iso, sd:/wbfs, sd:/ root, etc.
    virtual bool StartImport(const DiscCandidate& source) = 0;
    virtual bool StartVerify() = 0;  // re-hash existing data
    virtual JobStatus Poll() = 0;
    virtual void Cancel() = 0;

    // Retro Rewind: user-supplied RetroRewind6 folder.
    virtual bool HasValidRetroRewind(std::string* versionOut) = 0;
    virtual bool StartRetroRewindImport(const std::string& folderPath) = 0;
    virtual ~DiscService() = default;
};

// ---- Bundled game payloads (source/payload) ----------------------------------------------
struct PayloadInfo {
    Variant variant;
    bool bundled = false;      // present in romfs
    bool unpacked = false;     // kGamesDir copy exists and matches the bundled SHA-256
    std::string buildStamp;    // "KARTPAD-BUILD 2026-..."
    std::string rrVersion;     // the Retro Rewind it was built from; "" for vanilla and builds before 0.6.1
    std::uint64_t rawSize = 0;
};

class PayloadService {
public:
    virtual std::vector<PayloadInfo> List() = 0;
    virtual bool StartUnpack(Variant v) = 0;  // romfs zstd -> .games/<id>.nro.part -> verify -> rename
    virtual JobStatus Poll() = 0;
    // Writes session.json, calls envSetNextLoad(game, argv) with
    // --variant=<id> --profile=<profileId> --return=<kLauncherNroPath>. Caller then exits the app loop.
    virtual bool LaunchGame(Variant v, const std::string& profileId, std::string* errorOut) = 0;
    // Deletes the unpacked games in kGamesDir; they are unpacked again before the next launch.
    virtual bool RemoveUnpacked() = 0;
    virtual ~PayloadService() = default;
};

// ---- Updates (source/net) -----------------------------------------------------------------
// The check asks GitHub for the newest KartPadNX release and Retro Rewind's own feed for its newest
// version. The update runs on this console: the KartPadNX update server (the owner's PC, reached
// through the address in the repo's builder-url branch) builds the new launcher from this SD card's
// main.dol and StaticR.rel, and Retro Rewind's own update zips bring RetroRewind6 to the version it
// was built for. The game files, saves and settings stay.
struct UpdateInfo {
    bool available = false;  // a newer release, or a newer Retro Rewind than the game or the SD card has
    std::string version;     // the newest release's tag, when newer than kLauncherVersion
    std::string rrVersion;   // the newest Retro Rewind, when newer than rrInstalled
    std::string rrInstalled; // the older of the SD card's RetroRewind6 and the bundled game's, or ""
    std::string notes;       // what's new: every newer release's notes, newest first (PlainNotes text)
};

class UpdateService {
public:
    virtual bool StartCheck() = 0;
    virtual bool StartInstall() = 0;  // build on the update server, download, install; Poll() reports it
    virtual bool RelaunchIntoNewVersion() = 0;  // after an install: start again when the app exits (main.cpp swaps the NRO)
    virtual JobStatus Poll() = 0;
    virtual UpdateInfo Latest() = 0;
    virtual void Cancel() = 0;
    virtual ~UpdateService() = default;
};

// source/net/release_check.cpp (no network: host-tested)
// The newest non-draft release (pre-releases count) in a GitHub releases list, compared with
// `current` by its numbers ("v0.6.0-Beta" = 0.6.0).
// `notes` gets the notes of every release newer than `current`, newest first.
UpdateInfo NewestRelease(const std::string& releasesJson, const char* current);
// Release notes (GitHub markdown) as plain text: no #, **, ` or link targets.
std::string PlainNotes(const std::string& markdown);
// The older of the SD card's RetroRewind6 and the version the bundled game was built from ("" = not
// known): the game only gets online when both are current.
std::string OlderRetroRewind(const std::string& files, const std::string& game);
// a > b by their dotted numbers; a tag without numbers is never newer.
bool VersionNewer(const std::string& a, const std::string& b);
// The update server from the builder-url branch's server.txt: "https://host[:port]", or "" when
// it is closed or the text is not an https address.
std::string UpdateServerAddress(const std::string& text);
// The Retro Rewind update zips to apply, oldest first: feed versions after `installed`, up to and
// including `target`, on Retro Rewind's CDN only.
struct RetroRewindStep {
    std::string version, url;
};
std::vector<RetroRewindStep> RetroRewindSteps(const std::string& feed, const std::string& installed,
                                              const std::string& target);

// ---- Accessors (implemented by each module; a stub returns a fake for UI work) -----------------
DiscService& Disc();
PayloadService& Payloads();
UpdateService& Updates();

}  // namespace mkw
