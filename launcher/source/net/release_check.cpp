// The update check's parsing and version rules, kept apart from the network code so they are
// host-tested (tests/release_check_test.cpp).
#include "mkw/services.h"

#include <algorithm>
#include <cctype>
#include <sstream>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

using json = nlohmann::json;

namespace mkw {
namespace {

// "v0.6.0-Beta" -> {0, 6, 0}: the dotted numbers after an optional v, up to the first other character.
std::vector<long> VersionNumbers(const std::string& tag) {
    std::vector<long> parts;
    size_t i = (!tag.empty() && (tag[0] == 'v' || tag[0] == 'V')) ? 1 : 0;
    while (i < tag.size() && std::isdigit(static_cast<unsigned char>(tag[i]))) {
        long n = 0;
        while (i < tag.size() && std::isdigit(static_cast<unsigned char>(tag[i]))) n = n * 10 + (tag[i++] - '0');
        parts.push_back(n);
        if (i + 1 < tag.size() && tag[i] == '.' && std::isdigit(static_cast<unsigned char>(tag[i + 1]))) ++i;
        else break;
    }
    return parts;
}

// a < b, missing parts counting as 0.
bool OlderThan(const std::vector<long>& a, const std::vector<long>& b) {
    for (size_t i = 0; i < std::max(a.size(), b.size()); ++i) {
        const long x = i < a.size() ? a[i] : 0, y = i < b.size() ? b[i] : 0;
        if (x != y) return x < y;
    }
    return false;
}

std::string Text(const json& j, const char* key) {
    const auto it = j.find(key);
    return it != j.end() && it->is_string() ? it->get<std::string>() : std::string();
}

}  // namespace

bool VersionNewer(const std::string& a, const std::string& b) {
    const std::vector<long> va = VersionNumbers(a);
    return !va.empty() && OlderThan(VersionNumbers(b), va);
}

std::string OlderRetroRewind(const std::string& files, const std::string& game) {
    return !game.empty() && VersionNewer(files, game) ? game : files;
}

UpdateInfo NewestRelease(const std::string& releasesJson, const char* current) {
    UpdateInfo newest;
    struct Rel {
        std::vector<long> v;
        std::string tag, body;
    };
    std::vector<Rel> newer;
    const std::vector<long> cur = VersionNumbers(current);
    const json list = json::parse(releasesJson, nullptr, false);
    if (!list.is_array()) return newest;
    for (const auto& rel : list) {
        if (!rel.is_object() || rel.value("draft", false)) continue;
        Rel r{VersionNumbers(Text(rel, "tag_name")), Text(rel, "tag_name"), Text(rel, "body")};
        if (!r.v.empty() && OlderThan(cur, r.v)) newer.push_back(std::move(r));
    }
    if (newer.empty()) return newest;
    std::stable_sort(newer.begin(), newer.end(), [](const Rel& a, const Rel& b) { return OlderThan(b.v, a.v); });
    newest.available = true;
    newest.version = newer.front().tag;
    for (const Rel& r : newer) {
        const std::string text = PlainNotes(r.body);
        if (text.empty()) continue;
        if (!newest.notes.empty()) newest.notes += "\n\n";
        newest.notes += text;
    }
    return newest;
}

std::string PlainNotes(const std::string& markdown) {
    std::istringstream in(markdown);
    std::string out, line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        size_t h = 0;
        while (h < line.size() && line[h] == '#') ++h;
        if (h > 0 && h < line.size() && line[h] == ' ') line = line.substr(h + 1);
        std::string clean;
        for (size_t i = 0; i < line.size(); ++i) {
            if (line.compare(i, 2, "**") == 0) {
                ++i;
                continue;
            }
            if (line[i] == '`') continue;
            if (line[i] == ']' && i + 1 < line.size() && line[i + 1] == '(') {  // [text](url) -> text
                const size_t close = line.find(')', i);
                const size_t open = clean.rfind('[');
                if (close != std::string::npos && open != std::string::npos) {
                    clean.erase(open, 1);
                    i = close;
                    continue;
                }
            }
            clean += line[i];
        }
        out += clean + "\n";
    }
    while (!out.empty() && (out.back() == '\n' || out.back() == ' ')) out.pop_back();
    return out;
}

std::string UpdateServerAddress(const std::string& text) {
    std::string s = text;
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
    s.erase(0, s.find_first_not_of(" \t\r\n"));
    while (!s.empty() && s.back() == '/') s.pop_back();
    const std::string scheme = "https://";
    if (s.compare(0, scheme.size(), scheme) != 0 || s.size() == scheme.size()) return {};
    for (size_t i = scheme.size(); i < s.size(); ++i) {
        const char c = s[i];
        if (!std::isalnum(static_cast<unsigned char>(c)) && c != '.' && c != '-' && c != ':') return {};
    }
    return s;
}

std::vector<RetroRewindStep> RetroRewindSteps(const std::string& feed, const std::string& installed,
                                              const std::string& target) {
    std::vector<RetroRewindStep> steps;
    std::istringstream in(feed);
    std::string line;
    while (std::getline(in, line)) {
        std::istringstream row(line);
        RetroRewindStep step;
        if (!(row >> step.version >> step.url)) continue;
        if (step.url.rfind("https://cdn.update.rwfc.net/", 0) != 0) continue;
        if (VersionNewer(step.version, installed) && !VersionNewer(step.version, target)) steps.push_back(step);
    }
    return steps;
}

}  // namespace mkw
