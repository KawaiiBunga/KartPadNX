#include <filesystem>
#include <fstream>
#include <iterator>
#include "switch.h"
#include "mkw/services.h"
#include <thread>
#include <chrono>
#include <iostream>
#include <map>
#include <vector>
#include <string>
#include <sodium.h>
#include <curl/curl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <cstring>
#include <cstdarg>

using namespace mkw;

// Mocks
unsigned char mock_key[32];
unsigned char mock_priv[64];

struct MockCurl {
    std::string url;
    void* write_data;
    size_t (*write_func)(void*, size_t, size_t, void*);
};
std::map<CURL*, MockCurl> curl_handles;

std::string mock_manifest_resp;
std::string mock_sig_resp;
std::string mock_nro_data;
std::string mock_releases_resp;
bool was_manifest_fetched = false;

// The games a launcher bundles: the updater unpacks those not yet unpacked before it swaps the launcher.
struct FakePayloads : PayloadService {
    std::vector<PayloadInfo> games;
    JobStatus::State unpackResult = JobStatus::State::Succeeded;
    int unpacks = 0;
    std::vector<PayloadInfo> List() override { return games; }
    bool StartUnpack(Variant) override { ++unpacks; return true; }
    JobStatus Poll() override { JobStatus s; s.state = unpackResult; return s; }
    bool LaunchGame(Variant, const std::string&, std::string*) override { return false; }
    bool RemoveUnpacked() override { return false; }
} fake_payloads;
PayloadService& mkw::Payloads() { return fake_payloads; }
const char* mkw::VariantDisplayName(Variant v) { return v == Variant::RetroRewind ? "Retro Rewind" : "Vanilla"; }

int mock_curl_http_code = 200;
CURLcode mock_curl_res = CURLE_OK;
bool was_nro_downloaded = false;

extern "C" {
    CURL* curl_easy_init() {
        CURL* c = (CURL*)(new int(1)); // dummy ptr
        curl_handles[c] = MockCurl();
        return c;
    }
    CURLcode curl_easy_setopt(CURL* c, CURLoption opt, ...) {
        va_list ap;
        va_start(ap, opt);
        if (opt == CURLOPT_URL) curl_handles[c].url = va_arg(ap, char*);
        else if (opt == CURLOPT_WRITEFUNCTION) {
            typedef size_t (*WriteFunc)(void*, size_t, size_t, void*);
            curl_handles[c].write_func = va_arg(ap, WriteFunc);
        }
        else if (opt == CURLOPT_WRITEDATA) curl_handles[c].write_data = va_arg(ap, void*);
        va_end(ap);
        return CURLE_OK;
    }
    CURLcode curl_easy_perform(CURL* c) {
        if (mock_curl_res != CURLE_OK) return mock_curl_res;
        auto& handle = curl_handles[c];
        std::string resp;
        if (handle.url.find("api.github.com/repos/KawaiiBunga/KartPadNX/releases") != std::string::npos) resp = mock_releases_resp;
        else if (handle.url.find("manifest.json.sig") != std::string::npos) resp = mock_sig_resp;
        else if (handle.url.find("manifest.json") != std::string::npos) {
            resp = mock_manifest_resp;
            was_manifest_fetched = true;
        }
        else if (handle.url.find("mock_nro") != std::string::npos) {
            resp = mock_nro_data;
            was_nro_downloaded = true;
        }

        if (!resp.empty() && handle.write_func) {
            handle.write_func((void*)resp.data(), 1, resp.size(), handle.write_data);
        }
        return CURLE_OK;
    }
    CURLcode curl_easy_getinfo(CURL* c, CURLINFO info, ...) {
        va_list ap;
        va_start(ap, info);
        if (info == CURLINFO_RESPONSE_CODE) {
            typedef long* LongPtr;
            LongPtr code = va_arg(ap, LongPtr);
            *code = mock_curl_http_code;
        }
        va_end(ap);
        return CURLE_OK;
    }
    void curl_easy_cleanup(CURL* c) {
        curl_handles.erase(c);
        delete (int*)c;
    }
}

JobStatus WaitForUpdate() {
    while (true) {
        JobStatus status = Updates().Poll();
        if (status.state == JobStatus::State::Succeeded || status.state == JobStatus::State::Failed || status.state == JobStatus::State::Cancelled) {
            return status;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}

void sign_manifest() {
    unsigned char sig[64];
    crypto_sign_detached(sig, NULL, (const unsigned char*)mock_manifest_resp.data(), mock_manifest_resp.size(), mock_priv);
    char b64[256];
    sodium_bin2base64(b64, sizeof(b64), sig, sizeof(sig), sodium_base64_VARIANT_ORIGINAL);
    mock_sig_resp = b64;
}

void reset_mocks() {
    mock_manifest_resp = R"({"schema":1,"version":"1.0.1","changelog":"","components":[{"id":"launcher","file":"launcher.nro","size":5,"sha256":"65a8e27d8879283831b664bd8b7f0ad4","url":"http://mock/mock_nro"}]})";
    
    // Correct sha256 for "hello": 2cf24dba5fb0a30e26e83b2ac5b9e29e1b161e5c1fa7425e73043362938b9824
    // Wait, let's just make sure the mock size/hash matches the mock NRO data
    mock_nro_data = "hello";
    mock_manifest_resp = R"({"schema":1,"version":"1.0.1","changelog":"","components":[{"id":"launcher","file":"launcher.nro","size":5,"sha256":"2cf24dba5fb0a30e26e83b2ac5b9e29e1b161e5c1fa7425e73043362938b9824","url":"http://mock/mock_nro"}]})";
    sign_manifest();

    // Newest first, as GitHub lists them: a draft (skipped), then the newest published release.
    mock_releases_resp = R"([{"draft":true,"tag_name":"draft","assets":[]},
        {"draft":false,"prerelease":true,"tag_name":"0.6.0-Beta","assets":[
          {"name":"KartPadNX-Builder.zip","browser_download_url":"http://mock/KartPadNX-Builder.zip"},
          {"name":"manifest.json","browser_download_url":"http://mock/0.6.0-Beta/manifest.json"},
          {"name":"manifest.json.sig","browser_download_url":"http://mock/0.6.0-Beta/manifest.json.sig"}]}])";
    mock_curl_http_code = 200;
    mock_curl_res = CURLE_OK;
    was_nro_downloaded = false;
    was_manifest_fetched = false;
    fake_payloads = FakePayloads{};

    remove("sdmc:/switch/mkw-launcher/update/mkw-launcher.nro.part");
}

int main() {
    if (sodium_init() < 0) return 1;
    std::filesystem::create_directories("sdmc:/switch/mkw-launcher/update");
    remove("sdmc:/switch/mkw-launcher.nro");
    crypto_sign_keypair(mock_key, mock_priv);
    
    // Test A: valid manifest + detached sig
    std::cout << "Test A: Valid manifest\n";
    reset_mocks();
    Updates().StartCheck(true);
    if (WaitForUpdate().state != JobStatus::State::Succeeded || !Updates().Latest().available) {
        std::cout << "Test A Failed\n";
        return 1;
    }
    
    // Test B: one flipped byte in manifest.json -> Signature error
    std::cout << "Test B: Flipped byte in manifest\n";
    reset_mocks();
    mock_manifest_resp[10] ^= 1; // flip a bit
    Updates().StartCheck(true);
    if (WaitForUpdate().state != JobStatus::State::Failed) {
        std::cout << "Test B Failed (should have failed sig check)\n";
        return 1;
    }
    
    // Test C: bad base64 / wrong length sig -> Failed
    std::cout << "Test C: Bad base64\n";
    reset_mocks();
    mock_sig_resp = "!!!notbase64!!!";
    Updates().StartCheck(true);
    if (WaitForUpdate().state != JobStatus::State::Failed) {
        std::cout << "Test C Failed\n";
        return 1;
    }
    
    // Test D: download sha mismatch -> failed, .part deleted
    std::cout << "Test D: SHA mismatch\n";
    reset_mocks();
    // Valid check first
    Updates().StartCheck(true);
    WaitForUpdate();
    // Tamper the download data
    mock_nro_data = "tampered";
    Updates().StartDownloadAndInstall();
    if (WaitForUpdate().state != JobStatus::State::Failed) {
        std::cout << "Test D Failed (should have failed sha verification)\n";
        return 1;
    }
    struct stat st;
    if (stat("sdmc:/switch/mkw-launcher/update/mkw-launcher.nro.part", &st) == 0) {
        std::cout << "Test D Failed (part file was not deleted)\n";
        return 1;
    }
    
    // Check happy path download
    std::cout << "Test E: Happy path download\n";
    reset_mocks();
    Updates().StartCheck(true);
    WaitForUpdate();
    // Ensure dir exists
    std::filesystem::create_directories("sdmc:/switch/mkw-launcher/update");
    FILE* dummy = fopen("sdmc:/switch/mkw-launcher.nro", "w");
    if(dummy) { fwrite("old", 1, 3, dummy); fclose(dummy); }
    
    Updates().StartDownloadAndInstall();
    JobStatus status = WaitForUpdate();
    if (status.state != JobStatus::State::Succeeded) {
        std::cout << "Test E Failed (failed to download and install). Reason: " << status.message << "\n";
        return 1;
    }

    {
        std::ifstream in("sdmc:/switch/mkw-launcher.nro");
        std::string installed((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        if (installed != "hello") {
            std::cout << "Test E Failed (installed file content wrong)\n";
            return 1;
        }
    }

    // Test F: the installed launcher already matches the release -> no update offered.
    std::cout << "Test F: Up to date\n";
    reset_mocks();
    Updates().StartCheck(true);
    if (WaitForUpdate().state != JobStatus::State::Succeeded || Updates().Latest().available) {
        std::cout << "Test F Failed (offered an update identical to the installed launcher)\n";
        return 1;
    }

    // Test G: first install with no launcher file at the live path.
    std::cout << "Test G: First install\n";
    reset_mocks();
    remove("sdmc:/switch/mkw-launcher.nro");
    remove("sdmc:/switch/mkw-launcher/update/mkw-launcher.nro.prev");
    Updates().StartCheck(true);
    WaitForUpdate();
    Updates().StartDownloadAndInstall();
    status = WaitForUpdate();
    if (status.state != JobStatus::State::Succeeded) {
        std::cout << "Test G Failed. Reason: " << status.message << "\n";
        return 1;
    }

    // Test H: the newest release has no launcher update files -> up to date, nothing older is offered.
    std::cout << "Test H: Newest release without update files\n";
    reset_mocks();
    mock_releases_resp = R"([{"draft":false,"tag_name":"0.7.0-Beta","assets":[{"name":"KartPadNX-Builder.zip","browser_download_url":"http://mock/b.zip"}]},
        {"draft":false,"tag_name":"0.6.0-Beta","assets":[{"name":"manifest.json","browser_download_url":"http://mock/manifest.json"},
          {"name":"manifest.json.sig","browser_download_url":"http://mock/manifest.json.sig"}]}])";
    Updates().StartCheck(true);
    if (WaitForUpdate().state != JobStatus::State::Succeeded || Updates().Latest().available || was_manifest_fetched) {
        std::cout << "Test H Failed\n";
        return 1;
    }

    // Test I: code_sha256 compares the launcher code only, so the PC builder's launcher (same code, games in
    // its RomFS) is up to date, and a different code is an update.
    std::cout << "Test I: Code hash\n";
    auto nro = [](char code, const std::string& assets) {
        std::string n(0x40, code);
        std::memcpy(&n[0x10], "NRO0", 4);
        const uint32_t size = 0x40;
        std::memcpy(&n[0x18], &size, 4);
        return n + assets;
    };
    auto hex_sha = [](const std::string& data) {
        unsigned char h[crypto_hash_sha256_BYTES];
        crypto_hash_sha256(h, (const unsigned char*)data.data(), data.size());
        char hex[65];
        for (int i = 0; i < 32; ++i) snprintf(hex + i * 2, 3, "%02x", h[i]);
        return std::string(hex);
    };
    auto write_live = [](const std::string& data) {
        std::ofstream out("sdmc:/switch/mkw-launcher.nro", std::ios::binary | std::ios::trunc);
        out << data;
    };
    for (char installed : {'A', 'B'}) {
        reset_mocks();
        mock_nro_data = nro('A', "ASET release romfs");
        mock_manifest_resp = R"({"schema":1,"version":"0.6.0-Beta","changelog":"","components":[{"id":"launcher","file":"mkw-launcher.nro","size":)" +
            std::to_string(mock_nro_data.size()) + R"(,"sha256":")" + hex_sha(mock_nro_data) + R"(","code_sha256":")" +
            hex_sha(mock_nro_data.substr(0, 0x40)) + R"(","url":"http://mock/mock_nro"}]})";
        sign_manifest();
        write_live(nro(installed, "ASET romfs with the games the PC builder packed"));
        Updates().StartCheck(true);
        if (WaitForUpdate().state != JobStatus::State::Succeeded || Updates().Latest().available != (installed != 'A')) {
            std::cout << "Test I Failed (installed code " << installed << ")\n";
            return 1;
        }
    }

    // Test J: bundled games are unpacked before the swap; if that fails nothing is installed.
    std::cout << "Test J: Games kept across the update\n";
    reset_mocks();
    write_live("old launcher with games");
    PayloadInfo bundled;
    bundled.variant = Variant::RetroRewind;
    bundled.bundled = true;
    PayloadInfo ready = bundled;
    ready.variant = Variant::Vanilla;
    ready.unpacked = true;
    Updates().StartCheck(true);
    WaitForUpdate();
    fake_payloads.games = {bundled, ready};
    fake_payloads.unpackResult = JobStatus::State::Failed;
    Updates().StartDownloadAndInstall();
    status = WaitForUpdate();
    {
        std::ifstream in("sdmc:/switch/mkw-launcher.nro");
        std::string live((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        if (status.state != JobStatus::State::Failed || live != "old launcher with games" || was_nro_downloaded) {
            std::cout << "Test J Failed (installed although the games could not be kept)\n";
            return 1;
        }
    }
    fake_payloads.unpackResult = JobStatus::State::Succeeded;
    fake_payloads.unpacks = 0;
    Updates().StartDownloadAndInstall();
    status = WaitForUpdate();
    if (status.state != JobStatus::State::Succeeded || fake_payloads.unpacks != 1) {
        std::cout << "Test J Failed (" << fake_payloads.unpacks << " unpack(s), " << status.message << ")\n";
        return 1;
    }

    std::cout << "Manifest tests passed!\n";
    return 0;
}
