// Host test for zipx::ExtractInto (Retro Rewind update zips): only the prefix's entries, written over
// an existing folder, the `last` entry written last. The fixture zip comes from run-host-tests.sh.
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>

#include "data/zip_extract.h"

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

}  // namespace

int main(int argc, char** argv) {
    const std::string dir = argc > 1 ? argv[1] : "zipx";
    const std::string dest = dir + "/RetroRewind6";
    std::string error;
    const int n = mkw::zipx::ExtractInto(dir + "/update.zip", "RetroRewind6/", dest, "version.txt", error);
    Expect(n == 3, "three files under RetroRewind6/ written");
    Expect(Read(dest + "/version.txt") == "6.14.0", "version.txt replaced");
    Expect(Read(dest + "/Tracks/a.szs") == std::string(5000, 'A'), "deflated file in a new folder");
    Expect(Read(dest + "/Binaries/Code.pul") == "new code", "existing file replaced");
    Expect(Read(dest + "/keep.txt") == "untouched", "files not in the zip stay");
    Expect(Read(dest + "/riivolution/RetroRewind6.xml") == "<missing>" && Read(dir + "/riivolution/RetroRewind6.xml") == "<missing>",
           "entries outside the prefix skipped");
    Expect(mkw::zipx::ExtractInto(dir + "/missing.zip", "RetroRewind6/", dest, "version.txt", error) == -1 && !error.empty(),
           "missing zip: -1 with an error");
    Expect(mkw::zipx::ExtractInto(dir + "/evil.zip", "RetroRewind6/", dest, "", error) == -1 &&
               Read(dir + "/escaped.txt") == "<missing>",
           "'..' entries refused before anything is written");
    std::cout << (g_failures ? "FAILED" : "OK") << '\n';
    return g_failures ? 1 : 0;
}
