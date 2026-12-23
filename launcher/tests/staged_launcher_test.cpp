// Host test for SwapInStagedLauncher: an update's downloaded launcher takes the old one's place.
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>

#include "mkw/services.h"

namespace {

int g_failures = 0;

void Expect(bool cond, const char* what) {
    std::cout << (cond ? "PASS " : "FAIL ") << what << '\n';
    if (!cond) ++g_failures;
}

std::string Read(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    std::stringstream b;
    b << in.rdbuf();
    return in ? b.str() : "<missing>";
}

void Write(const std::string& path, const std::string& text) { std::ofstream(path, std::ios::binary) << text; }

}  // namespace

int main() {
    using mkw::SwapInStagedLauncher;
    Write("live.nro", "old");
    Expect(!SwapInStagedLauncher("new", "live.nro", "prev") && Read("live.nro") == "old", "nothing staged: nothing changes");
    Write("new", "new");
    Write("prev", "older");
    Expect(SwapInStagedLauncher("new", "live.nro", "prev"), "staged launcher swapped in");
    Expect(Read("live.nro") == "new" && Read("prev") == "old" && Read("new") == "<missing>", "old one kept as previous");
    Expect(!SwapInStagedLauncher("new", "live.nro", "prev") && Read("live.nro") == "new", "the next start does not swap again");
    Write("new", "newer");
    Expect(!SwapInStagedLauncher("new", "live.nro", "no-such-dir/prev") && Read("live.nro") == "new" && Read("new") == "newer",
           "old one can't move: both stay, to try again at the next start");
    std::filesystem::create_directories("dir.nro/x");  // a rename onto it fails
    Expect(!SwapInStagedLauncher("new", "dir.nro/missing/live.nro", "prev") && Read("new") == "newer", "new one can't move: it stays");
    return g_failures ? 1 : 0;
}
