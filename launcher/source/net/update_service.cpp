// Update check and on-console update (see UpdateService in mkw/services.h). The parsing and
// version rules are in release_check.cpp.
#include "mkw/services.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <vector>

#include <curl/curl.h>
#include <nlohmann/json.hpp>
#include <switch.h>

#include "data/fsutil.h"
#include "data/game_paths.h"
#include "data/zip_extract.h"

using json = nlohmann::json;

namespace mkw {
namespace {

constexpr const char* kReleasesApi = "https://api.github.com/repos/KawaiiBunga/KartPadNX/releases?per_page=10";
// The update server's current address (a Cloudflare tunnel; start-builder rewrites it on each start).
constexpr const char* kServerFile =
    "https://api.github.com/repos/KawaiiBunga/KartPadNX/contents/server.txt?ref=builder-url";
constexpr const char* kRetroRewindFeed = "https://update.rwfc.net/RetroRewind/RetroRewindVersion.txt";
constexpr const char* kUserAgent = "MKW-Launcher";
constexpr const char* kUpdateDir = "sdmc:/switch/mkw-launcher/update";
// Testing: an update server address on the SD card instead of the one on GitHub (http allowed);
// with it the check always offers that server's build.
constexpr const char* kServerOverride = "sdmc:/switch/mkw-launcher/update-server.txt";

std::string ReadFile(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    std::stringstream buf;
    buf << in.rdbuf();
    return in ? buf.str() : std::string();
}

// Lower-case hex SHA-256 of a file and its size, or "" if it cannot be read.
std::string FileSha256(const std::string& path, uint64_t* sizeOut) {
    FILE* fp = fopen(path.c_str(), "rb");
    if (!fp) return {};
    Sha256Context ctx;
    sha256ContextCreate(&ctx);
    std::vector<char> buffer(1 << 20);
    size_t n;
    uint64_t total = 0;
    while ((n = fread(buffer.data(), 1, buffer.size(), fp)) > 0) {
        sha256ContextUpdate(&ctx, buffer.data(), n);
        total += n;
    }
    const bool ok = ferror(fp) == 0;
    fclose(fp);
    if (!ok) return {};
    uint8_t hash[SHA256_HASH_SIZE];
    sha256ContextGetHash(&ctx, hash);
    char hex[SHA256_HASH_SIZE * 2 + 1];
    for (int i = 0; i < SHA256_HASH_SIZE; i++) snprintf(hex + i * 2, 3, "%02x", hash[i]);
    if (sizeOut) *sizeOut = total;
    return hex;
}

std::string Text(const json& j, const char* key) {
    const auto it = j.find(key);
    return it != j.end() && it->is_string() ? it->get<std::string>() : std::string();
}

class UpdateServiceImpl : public UpdateService {
    std::mutex m_mutex;
    JobStatus m_status;
    UpdateInfo m_latest;
    std::thread m_worker;
    std::atomic<bool> m_cancel{false};
    bool m_socket_init_ok = false;
    bool m_installed = false;
    bool m_showProgress = false;  // downloads report their fraction

    void Set(const std::string& stage, float fraction) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_status.stage = stage;
        m_status.fraction = fraction;
    }

    void Finish(JobStatus::State state, const std::string& msg) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_status.state = m_cancel.load() ? JobStatus::State::Cancelled : state;
        m_status.fraction = 1.0f;
        m_status.stage = "Done";
        m_status.message = m_cancel.load() ? "Cancelled" : msg;
    }

    void Fail(const std::string& msg) { Finish(JobStatus::State::Failed, msg); }

    // The Retro Rewind version the bundled game was built from, or "".
    static std::string GameRetroRewind() {
        for (const auto& p : Payloads().List())
            if (p.variant == Variant::RetroRewind) return p.rrVersion;
        return {};
    }

    static size_t WriteString(void* contents, size_t size, size_t nmemb, void* userp) {
        static_cast<std::string*>(userp)->append(static_cast<char*>(contents), size * nmemb);
        return size * nmemb;
    }

    static size_t WriteFile(void* ptr, size_t size, size_t nmemb, void* userdata) {
        return fwrite(ptr, size, nmemb, static_cast<FILE*>(userdata));
    }

    static int Progress(void* p, curl_off_t dltotal, curl_off_t dlnow, curl_off_t, curl_off_t) {
        auto* self = static_cast<UpdateServiceImpl*>(p);
        if (self->m_cancel.load()) return 1;
        if (self->m_showProgress && dltotal > 0) {
            std::lock_guard<std::mutex> lock(self->m_mutex);
            self->m_status.fraction = static_cast<float>(dlnow) / static_cast<float>(dltotal);
        }
        return 0;
    }

    // One HTTP request: the response body into `out` (or `file`), an optional PUT/POST body.
    // Returns the HTTP status, or -1 when the request did not complete.
    long Http(const std::string& url, const char* method, const std::string* body, const std::vector<std::string>& headers,
              std::string* out, FILE* file = nullptr, long timeoutSeconds = 30) {
        if (out) out->clear();
        CURL* curl = curl_easy_init();
        if (!curl) return -1;
        curl_slist* list = nullptr;
        for (const auto& h : headers) list = curl_slist_append(list, h.c_str());
        curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
        curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, list);
        curl_easy_setopt(curl, CURLOPT_USERAGENT, kUserAgent);
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 20L);
        curl_easy_setopt(curl, CURLOPT_TIMEOUT, timeoutSeconds);
        curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, Progress);
        curl_easy_setopt(curl, CURLOPT_XFERINFODATA, this);
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
        if (std::strcmp(method, "GET") != 0) curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, method);
        if (body) {
            curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body->data());
            curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(body->size()));
        }
        if (file) {
            curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, WriteFile);
            curl_easy_setopt(curl, CURLOPT_WRITEDATA, file);
        } else {
            curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, WriteString);
            curl_easy_setopt(curl, CURLOPT_WRITEDATA, out);
        }
        const CURLcode res = curl_easy_perform(curl);
        long code = -1;
        if (res == CURLE_OK) curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
        curl_easy_cleanup(curl);
        curl_slist_free_all(list);
        return code;
    }

    long Get(const std::string& url, std::string& out, const std::vector<std::string>& headers = {}) {
        return Http(url, "GET", nullptr, headers, &out);
    }

    // Downloads `url` to `path` (replacing it), the fraction shown as `stage`. False on any error.
    bool Download(const std::string& url, const std::string& path, const std::string& stage,
                  const std::vector<std::string>& headers = {}) {
        FILE* fp = fopen(path.c_str(), "wb");
        if (!fp) return false;
        setvbuf(fp, nullptr, _IOFBF, 1 << 20);
        Set(stage, 0.0f);
        m_showProgress = true;
        const long code = Http(url, "GET", nullptr, headers, nullptr, fp, 3600);
        m_showProgress = false;
        const bool closed = fclose(fp) == 0;
        if (code != 200 || !closed) {
            remove(path.c_str());
            return false;
        }
        return true;
    }

    // The newest Retro Rewind in its own feed, or "".
    std::string NewestRetroRewind(std::string* feedOut = nullptr) {
        std::string feed;
        if (Get(kRetroRewindFeed, feed) != 200) return {};
        if (feedOut) *feedOut = feed;
        const std::vector<RetroRewindStep> all = RetroRewindSteps(feed, "0", "99999");
        return all.empty() ? std::string() : all.back().version;
    }

    // The SD card's test server address, http allowed, or "".
    static std::string OverrideServer() {
        std::string server = ReadFile(kServerOverride);
        const bool plain = server.rfind("http://", 0) == 0;
        server = UpdateServerAddress(plain ? "https://" + server.substr(7) : server);
        if (plain && !server.empty()) server = "http://" + server.substr(8);
        return server;
    }

    void CheckWorker() {
        if (!m_socket_init_ok) return Fail("Networking is unavailable");
        const bool testServer = !OverrideServer().empty();
        std::string body;
        UpdateInfo latest;
        if (Get(kReleasesApi, body) == 200) latest = NewestRelease(body, kLauncherVersion);
        else if (!testServer) return Fail("Could not reach GitHub");
        if (Disc().HasValidRetroRewind(&latest.rrInstalled)) {
            latest.rrInstalled = OlderRetroRewind(latest.rrInstalled, GameRetroRewind());
            const std::string rr = NewestRetroRewind();
            if (VersionNewer(rr, latest.rrInstalled)) latest.rrVersion = rr;
        }
        if (testServer && latest.version.empty()) latest.version = "(test server)";  // always on offer
        latest.available = !latest.version.empty() || !latest.rrVersion.empty();
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_latest = latest;
        }
        Finish(JobStatus::State::Succeeded, latest.available ? "Update available." : "You have the latest version.");
    }

    void InstallWorker() {
        if (!m_socket_init_ok) return Fail("Networking is unavailable");
        constexpr const char* kClosed = "The update server is closed right now. Try again later.";

        Set("Finding the update server", -1.0f);
        std::string server = OverrideServer();
        if (server.empty()) {
            std::string text;
            if (Get(kServerFile, text, {"Accept: application/vnd.github.raw"}) != 200) return Fail("Could not reach GitHub");
            server = UpdateServerAddress(text);
        }
        std::string body;
        if (server.empty() || Get(server + "/api/status", body) != 200) return Fail(kClosed);
        const json status = json::parse(body, nullptr, false);
        if (!status.is_object() || !status.value("ok", false)) return Fail(kClosed);
        const std::string tag = status.contains("builder") && status["builder"].is_object() ? Text(status["builder"], "tag") : "";
        const std::string rrLatest = status.contains("rr_latest") && status["rr_latest"].is_object()
                                         ? Text(status["rr_latest"], "version") : "";
        std::string rrInstalled;
        const bool hasRR = Disc().HasValidRetroRewind(&rrInstalled);
        // A tag without a version number ("local checkout") is the owner's test server: always build.
        const bool newCode = VersionNewer(tag, kLauncherVersion) || (!tag.empty() && !VersionNewer(tag, "0"));
        const bool newRR = hasRR && VersionNewer(rrLatest, OlderRetroRewind(rrInstalled, GameRetroRewind()));
        if (!newCode && !newRR) return Fail("The update server has nothing newer yet. Try again in a few minutes.");
        if (hasRR && rrInstalled == "unknown")
            return Fail("Can't tell which Retro Rewind version is on the SD card (RetroRewind6/version.txt).");

        // The build: this SD card's game code in, the new launcher out.
        // The server turns away launchers that don't send their version: before 0.6.1 they could not
        // replace themselves.
        const std::string request = json{{"rr", hasRR}, {"launcher", kLauncherVersion}}.dump();
        if (Http(server + "/api/device-jobs", "POST", &request, {"Content-Type: application/json"}, &body) != 201)
            return Fail(ServerError(body, kClosed));
        const json job = json::parse(body, nullptr, false);
        const std::string id = job.is_object() ? Text(job, "id") : "", token = job.is_object() ? Text(job, "token") : "";
        if (id.empty() || token.empty()) return Fail(kClosed);
        const std::string jobUrl = server + "/api/jobs/" + id;
        const std::vector<std::string> auth = {"X-Job-Token: " + token};
        const std::string dvd = paths::DvdRoot();
        for (const auto& [name, path] : {std::pair<std::string, std::string>{"main.dol", dvd + "/sys/main.dol"},
                                         {"StaticR.rel", dvd + "/files/rel/StaticR.rel"}}) {
            Set("Sending " + name, -1.0f);
            const std::string data = ReadFile(path);
            if (data.empty()) return Fail("Can't read " + name + " from the game files on the SD card.");
            std::vector<std::string> h = auth;
            h.push_back("Content-Type: application/octet-stream");
            if (Http(jobUrl + "/file/" + name, "PUT", &data, h, &body, nullptr, 300) != 200)
                return Fail(ServerError(body, "Could not send the game files to the update server."));
        }

        json done;
        for (int misses = 0;;) {
            for (int i = 0; i < 20 && !m_cancel.load(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
            if (m_cancel.load()) return Fail("Cancelled");
            if (Get(jobUrl, body, auth) != 200) {
                if (++misses == 15) return Fail("Lost the update server. Try again later.");
                continue;
            }
            misses = 0;
            const json s = json::parse(body, nullptr, false);
            const std::string state = s.is_object() ? Text(s, "state") : "";
            if (state == "done") {
                done = s;
                break;
            }
            if (state == "failed") return Fail("The update did not build: " + Text(s, "error"));
            if (state == "queued") {
                const int ahead = s.value("queue_position", 1) - 1;
                Set(ahead > 0 ? "Waiting for the update server (" + std::to_string(ahead) + " ahead)"
                              : "Waiting for the update server", -1.0f);
            } else {
                const json& p = s["progress"];
                Set(Text(s, "stage").empty() ? std::string("Building") : Text(s, "stage"),
                    p.is_number() ? p.get<float>() : -1.0f);
            }
        }

        fsx::MakeDirs(kUpdateDir);
        const std::string part = std::string(kUpdateDir) + "/mkw-launcher.nro.part";
        if (!Download(jobUrl + "/nro", part, "Downloading the new launcher", auth))
            return Fail(m_cancel.load() ? "Cancelled" : "The download failed. Try again.");
        uint64_t size = 0;
        const std::string sha = FileSha256(part, &size);
        if (sha.empty() || sha != Text(done, "nro_sha256") || !done["nro_size"].is_number() ||
            size != done["nro_size"].get<uint64_t>()) {
            remove(part.c_str());
            return Fail("The download was damaged. Try again.");
        }

        // Retro Rewind's files to the version the new launcher was built for, from its own CDN. All
        // downloads come before the first change to the SD card's files.
        const auto fail = [&](const std::string& msg, const std::vector<RetroRewindStep>& steps = {}) {
            remove(part.c_str());
            for (const auto& step : steps) remove(ZipPath(step).c_str());
            Fail(msg);
        };
        const std::string rrBuilt = Text(done, "rr_version");
        if (hasRR && VersionNewer(rrInstalled, rrBuilt) && !rrBuilt.empty())
            return fail("The update server built Retro Rewind " + rrBuilt + ", older than this console's " + rrInstalled +
                        ". Try again later.");
        if (hasRR && VersionNewer(rrBuilt, rrInstalled)) {
            std::string feed;
            Set("Finding Retro Rewind " + rrBuilt, -1.0f);
            if (Get(kRetroRewindFeed, feed) != 200) return fail("Could not reach Retro Rewind's update server.");
            const std::vector<RetroRewindStep> steps = RetroRewindSteps(feed, rrInstalled, rrBuilt);
            if (steps.empty() || steps.back().version != rrBuilt)
                return fail("Retro Rewind's update feed has no way from " + rrInstalled + " to " + rrBuilt + ".");
            for (const auto& step : steps)
                if (!Download(step.url, ZipPath(step), "Downloading Retro Rewind " + step.version))
                    return fail("Could not download Retro Rewind " + step.version + ".", steps);
            const std::string dest = paths::RetroRewindRoot() + "/RetroRewind6";
            for (const auto& step : steps) {
                Set("Installing Retro Rewind " + step.version, -1.0f);
                std::string error;
                if (zipx::ExtractInto(ZipPath(step), "RetroRewind6/", dest, "version.txt", error) < 0)
                    return fail("Could not install Retro Rewind " + step.version + " (" + error + ").", steps);
                remove(ZipPath(step).c_str());
            }
        }

        // The new launcher takes this one's place at the next start (SwapInStagedLauncher in main.cpp).
        Set("Installing", -1.0f);
        remove(kStagedLauncher);
        if (rename(part.c_str(), kStagedLauncher) != 0) return fail("Could not save the new launcher. Try again.");
        m_installed = true;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_latest = UpdateInfo{};  // nothing left to offer until the next check
        }
        m_cancel.store(false);  // too late to cancel: everything is in place
        Finish(JobStatus::State::Succeeded, "Update installed. Restarting...");
    }

    static std::string ZipPath(const RetroRewindStep& step) {
        return std::string(kUpdateDir) + "/rr-" + step.version + ".zip";
    }

    // The server's {"error": ...} text, or `fallback`.
    static std::string ServerError(const std::string& body, const char* fallback) {
        const json j = json::parse(body, nullptr, false);
        const std::string e = j.is_object() ? Text(j, "error") : "";
        return e.empty() ? fallback : e;
    }

    bool Start(void (UpdateServiceImpl::*work)(), const char* stage) {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_status.state == JobStatus::State::Running) return false;
        if (m_worker.joinable()) m_worker.join();
        m_cancel.store(false);
        m_status = JobStatus{JobStatus::State::Running, -1.0f, stage, ""};
        m_worker = std::thread(work, this);
        return true;
    }

public:
    UpdateServiceImpl() { m_socket_init_ok = R_SUCCEEDED(socketInitializeDefault()); }

    ~UpdateServiceImpl() override {
        m_cancel.store(true);
        if (m_worker.joinable()) m_worker.join();
        if (m_socket_init_ok) socketExit();
    }

    bool StartCheck() override { return Start(&UpdateServiceImpl::CheckWorker, "Checking for a new version..."); }

    bool StartInstall() override { return Start(&UpdateServiceImpl::InstallWorker, "Starting the update..."); }

    bool RelaunchIntoNewVersion() override {
        if (!m_installed || !envHasNextLoad()) return false;
        const std::string self = LauncherSelfPath();
        return R_SUCCEEDED(envSetNextLoad(self.c_str(), ("\"" + self + "\"").c_str()));
    }

    JobStatus Poll() override {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_status;
    }

    UpdateInfo Latest() override {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_latest;
    }

    void Cancel() override { m_cancel.store(true); }
};

}  // namespace

UpdateService& Updates() {
    static UpdateServiceImpl instance;
    return instance;
}

}  // namespace mkw
