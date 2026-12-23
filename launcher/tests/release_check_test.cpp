// Host test for the update check: the newest GitHub release, tag comparison, the update server's address
// and the Retro Rewind update zips to apply.
#include <iostream>
#include <string>

#include "mkw/services.h"

namespace {

int g_failures = 0;

void Expect(bool cond, const char* what) {
    std::cout << (cond ? "PASS " : "FAIL ") << what << '\n';
    if (!cond) ++g_failures;
}

}  // namespace

int main() {
    using mkw::NewestRelease;
    const std::string list = R"([
        {"tag_name": "0.7.0-Beta", "draft": true},
        {"tag_name": "0.6.1", "draft": false, "prerelease": true},
        {"tag_name": "0.6.0", "draft": false},
        {"tag_name": "0.5.0-Beta", "draft": false},
        {"tag_name": "nightly", "draft": false}
    ])";

    mkw::UpdateInfo r = NewestRelease(list, "0.6.0");
    Expect(r.available && r.version == "0.6.1", "a newer pre-release is offered; drafts and non-version tags are not");
    Expect(!NewestRelease(list, "0.6.1").available, "same version: nothing to offer");
    Expect(!NewestRelease(list, "0.7.0").available, "running a newer build than any release: nothing to offer");
    Expect(NewestRelease(list, "0.5.0").available, "older launcher: offered");

    Expect(!NewestRelease(R"([{"tag_name": "v0.6.0-Beta"}])", "0.6.0").available, "v prefix and -Beta suffix compare equal");
    Expect(NewestRelease(R"([{"tag_name": "0.10.0"}])", "0.9.3").available, "numbers compare as numbers, not text");
    Expect(NewestRelease(R"([{"tag_name": "0.6"}, {"tag_name": "0.6.0.1"}])", "0.6.0").version == "0.6.0.1",
           "missing parts count as 0; the highest tag wins whatever the order");
    Expect(mkw::OlderRetroRewind("6.14.3", "6.14.0") == "6.14.0" && mkw::OlderRetroRewind("6.14.0", "6.14.3") == "6.14.0" &&
               mkw::OlderRetroRewind("6.14.3", "") == "6.14.3",
           "the older of the Retro Rewind files and the game decides if there is an update");
    Expect(!NewestRelease("not json", "0.6.0").available, "bad response: nothing to offer");
    Expect(!NewestRelease(R"({"message": "API rate limit exceeded"})", "0.6.0").available, "error object: nothing to offer");

    const mkw::UpdateInfo n = NewestRelease(R"J([
        {"tag_name": "0.6.1", "body": "## 0.6.1\r\n- Fix"},
        {"tag_name": "0.6.2", "body": "## 0.6.2\n### Launcher\n- **Bold** `code` [link](https://x.y/z) (#4)"},
        {"tag_name": "0.6.0", "body": "## 0.6.0"},
        {"tag_name": "0.6.3", "body": null}
    ])J", "0.6.0");
    Expect(n.version == "0.6.3" && n.notes == "0.6.2\nLauncher\n- Bold code link (#4)\n\n0.6.1\n- Fix",
           "notes: every newer release, newest first, as plain text; empty and older ones left out");
    Expect(NewestRelease(list, "0.6.1").notes.empty(), "no update: no notes");

    Expect(mkw::VersionNewer("6.14.0", "6.13.5") && !mkw::VersionNewer("6.13.5", "6.14.0") &&
               !mkw::VersionNewer("6.14.0", "6.14.0") && !mkw::VersionNewer("local checkout", "0.6.0"),
           "VersionNewer: by numbers; equal and number-less are not newer");

    using mkw::UpdateServerAddress;
    Expect(UpdateServerAddress("https://abc-def.trycloudflare.com\n") == "https://abc-def.trycloudflare.com",
           "server.txt: address trimmed");
    Expect(UpdateServerAddress("  https://x.example:8443/ ") == "https://x.example:8443", "port kept, trailing slash dropped");
    Expect(UpdateServerAddress("closed\n").empty() && UpdateServerAddress("").empty(), "closed or empty: no server");
    Expect(UpdateServerAddress("http://x.example").empty(), "plain http refused");
    Expect(UpdateServerAddress("https://x.example/path?q").empty() && UpdateServerAddress("https://").empty(),
           "paths, queries and empty hosts refused");

    const std::string feed =
        "6.13.4 https://cdn.update.rwfc.net/RetroRewind/zip/6.13.4.zip /6.13.4.zip Assets\n"
        "6.13.5 https://cdn.update.rwfc.net/RetroRewind/zip/6.13.5.zip /6.13.5.zip Assets\r\n"
        "6.14.0 https://evil.example/6.14.0.zip /6.14.0.zip Assets\n"
        "6.14.0 https://cdn.update.rwfc.net/RetroRewind/zip/6.14.0.zip /6.14.0.zip Assets\n"
        "6.14.1 https://cdn.update.rwfc.net/RetroRewind/zip/6.14.1.zip /6.14.1.zip Assets\n"
        "\n";
    const auto steps = mkw::RetroRewindSteps(feed, "6.13.4", "6.14.0");
    Expect(steps.size() == 2 && steps[0].version == "6.13.5" && steps[1].version == "6.14.0" &&
               steps[1].url == "https://cdn.update.rwfc.net/RetroRewind/zip/6.14.0.zip",
           "RR steps: after installed, up to the target, oldest first, Retro Rewind's CDN only");
    Expect(mkw::RetroRewindSteps(feed, "6.14.1", "6.14.1").empty(), "RR already current: nothing to apply");

    std::cout << (g_failures ? "FAILED" : "OK") << '\n';
    return g_failures ? 1 : 0;
}
