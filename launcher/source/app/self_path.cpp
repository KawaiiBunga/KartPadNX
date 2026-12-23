#include <cstdio>
#include <string>
#include <sys/stat.h>

#include "mkw/services.h"

namespace mkw {
namespace {

std::string& SelfPath() {
    static std::string path = kLauncherNroPath;
    return path;
}

}  // namespace

void SetLauncherSelfPath(const char* argv0) {
    // hbloader passes the NRO path as argv[0] ("sdmc:/switch/..."). Anything else keeps the default.
    if (argv0 == nullptr) return;
    const std::string p(argv0);
    if (p.rfind("sdmc:/", 0) == 0 && p.size() > 4 && p.compare(p.size() - 4, 4, ".nro") == 0) SelfPath() = p;
}

const std::string& LauncherSelfPath() { return SelfPath(); }

bool SwapInStagedLauncher(const std::string& staged, const std::string& live, const std::string& previous) {
    struct stat st;
    if (stat(staged.c_str(), &st) != 0) return false;
    const bool hadLive = stat(live.c_str(), &st) == 0;
    if (hadLive) {
        remove(previous.c_str());
        if (rename(live.c_str(), previous.c_str()) != 0) return false;
    }
    if (rename(staged.c_str(), live.c_str()) == 0) return true;
    if (hadLive) rename(previous.c_str(), live.c_str());
    return false;
}

}  // namespace mkw
