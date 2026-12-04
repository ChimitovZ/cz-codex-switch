#include "platform.h"
#include "quota.h"
#include "update.h"
#include <string_view>
#include <fstream>
#include <iostream>

namespace {

void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

void put(const fs::path& path, const std::string& bytes) {
    std::ofstream out(path, std::ios::binary);
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    require(bool(out), "fixture write");
}

std::string get(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    require(bool(in), "fixture read");
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

std::string credential(const char* claims, const char* workspace, const char* revision) {
    return std::string("{\"auth_mode\":\"chatgpt\",\"tokens\":{\"id_token\":\"header.")
        + claims + ".signature\",\"account_id\":\"" + workspace + "\",\"access_token\":\"" + revision
        + "\",\"refresh_token\":\"synthetic-only\"}}";
}

struct Fixture {
    fs::path root;
    ~Fixture() { std::error_code error; fs::remove_all(root, error); }
};

} // namespace

int wmain(int argc, wchar_t** argv) {
    constexpr auto claimsB = "eyJzdWIiOiJ1c2VyLWIiLCJlbWFpbCI6ImJAZXhhbXBsZS50ZXN0In0";
    if (argc > 1 && std::wstring_view(argv[1]) == L"app-server") {
        try {
            const auto quotaHome = fs::path(env(L"CODEX_HOME"));
            const auto auth = quotaHome / L"auth.json";
            require(quotaHome.filename() == L"usage" && env(L"CODEX_SQLITE_HOME") == quotaHome.wstring(),
                "quota process must use an isolated home and SQLite directory");
            require(env(L"OPENAI_API_KEY").empty() && env(L"OPENAI_BASE_URL").empty(), "quota environment overrides removed");
            for (int i = 2; i < argc; ++i) {
                if (std::wstring_view(argv[i]) == L"model_catalog_json=quota-models.json") {
                    require(fs::is_regular_file(quotaHome / L"quota-models.json"), "local quota model catalog provided");
                    if (!env(L"CZ_QUOTA_FIXTURE_REJECT_CATALOG").empty()) return 8;
                }
            }
            const auto saved = get(auth);
            std::string input;
            require(bool(std::getline(std::cin, input)) && input.find("\"initialize\"") != std::string::npos, "initialize");
            std::cout << "{\"id\":1,\"result\":{}}" << std::endl;
            require(bool(std::getline(std::cin, input)) && input.find("\"initialized\"") != std::string::npos, "initialized");
            require(bool(std::getline(std::cin, input)) && input.find("\"account/rateLimits/read\"") != std::string::npos, "quota request");
            if (saved.find("workspace-a") != std::string::npos) {
                require(saved.find("\"refresh_token\":\"\"") != std::string::npos && saved.find("access-a2") != std::string::npos,
                    "use newest active access token without its refresh token");
                std::cout << R"({"method":"unrelated/event","params":{}})" << '\n'
                    << R"({"id":2,"result":{"rateLimits":{"limitId":"other","primary":{"usedPercent":1,"windowDurationMins":300}},)"
                    << R"("rateLimitsByLimitId":{"codex":{"primary":{"usedPercent":37,"windowDurationMins":10080,"resetsAt":1760002000},)"
                    << R"("secondary":{"usedPercent":100,"windowDurationMins":300,"resetsAt":1760001000}}}}})" << std::endl;
            } else {
                require(saved.find("workspace-b") != std::string::npos && saved.find("synthetic-only") != std::string::npos,
                    "inactive profile uses its own stored credentials");
                put(auth, credential(claimsB, "workspace-b", "access-b-rotated"));
                std::cout << R"({"id":2,"result":{"rateLimits":{"primary":{"usedPercent":20,"durationMinutes":10080},)"
                    << R"("secondary":{"usedPercent":10,"durationMinutes":1440}}}})" << std::endl;
            }
            return 0;
        } catch (const std::exception& error) {
            std::cerr << error.what() << '\n';
            return 3;
        }
    }
    if (argc == 4 && std::wstring_view(argv[1]) == L"-c" &&
        std::wstring_view(argv[2]) == L"cli_auth_credentials_store=file" && std::wstring_view(argv[3]) == L"login") {
        try {
            const auto home = fs::path(env(L"CODEX_HOME"));
            require(home.is_absolute() && env(L"OPENAI_API_KEY").empty(), "isolated login environment");
            put(home / L"auth.json", credential(claimsB, "workspace-b", "access-b"));
            return 0;
        } catch (...) {
            return 2;
        }
    }
    try {
        require(!newerRelease(R"({"tag_name":"v1.2.0"})") &&
                !newerRelease(R"({"tag_name":"v1.1.9"})"), "same and older releases are ignored");
        const auto info = newerRelease(R"({"tag_name":"v1.10.0","assets":[{"name":"CzCodexSwitch.exe","state":"uploaded","size":650000,)"
            R"("digest":"sha256:0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef",)"
            R"("browser_download_url":"https://github.com/ChimitovZ/cz-codex-switch/releases/download/v1.10.0/CzCodexSwitch.exe"}]})");
        require(info && info->tag == L"v1.10.0" && info->size == 650000 && info->digest.size() == 64,
            "new compatible release metadata");
        bool badRelease = false;
        try {
            newerRelease(R"({"tag_name":"v2.0.0","assets":[{"name":"CzCodexSwitch.exe","state":"uploaded","size":1,)"
                R"("digest":"sha256:0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef",)"
                R"("browser_download_url":"https://example.test/CzCodexSwitch.exe"}]})");
        } catch (const Failure&) { badRelease = true; }
        require(badRelease, "do not trust a download outside the project's releases");

        Fixture fixture{fs::temp_directory_path() / (L"cz-switch-tests-" + guid())};
        fs::create_directory(fixture.root);
        const auto home = fixture.root / L"shared";
        fs::create_directories(home / L"sessions");
        const auto config = home / L"config.toml";
        const auto auth = home / L"auth.json";
        const auto session = home / L"sessions" / L"chat.jsonl";
        const auto history = home / L"history.jsonl";
        const auto projectDb = home / L"state_5.sqlite";
        const auto settings = "cli_auth_credentials_store = \"file\"\n[projects]\n";
        put(config, settings);
        put(session, "local chat in sessions");
        put(history, "shared history");
        put(projectDb, "shared project database");

        const Store store(home, fixture.root / L"profiles");
        constexpr auto claimsA = "eyJzdWIiOiJ1c2VyLWEiLCJlbWFpbCI6ImFAZXhhbXBsZS50ZXN0In0";
        const auto a1 = credential(claimsA, "workspace-a", "access-a1");
        const auto a2 = credential(claimsA, "workspace-a", "access-a2");
        const auto b = credential(claimsB, "workspace-b", "access-b");

        require(!store.active(), "initial signed-out state");
        const auto loginHome = store.loginHome();
        SetEnvironmentVariableW(L"OPENAI_API_KEY", L"synthetic-fixture-key");
        wchar_t self[32768]{};
        require(GetModuleFileNameW(nullptr, self, static_cast<DWORD>(std::size(self))) > 0, "test executable path");
        auto login = launchLogin(self, loginHome);
        DWORD exit = 1;
        require(WaitForSingleObject(login.process.value, 5000) == WAIT_OBJECT_0
            && GetExitCodeProcess(login.process.value, &exit) && exit == 0, "login subprocess");
        login.reset();
        store.finishLogin();
        store.cleanLogin();
        require(!fs::exists(loginHome) && !fs::exists(auth), "login must not change the active login");
        auto accounts = store.list();
        require(accounts.saved.size() == 1, "new login saved");
        const auto profileB = accounts.saved.front();
        require(get(profileB.file).find("synthetic-only") == std::string::npos, "stored profile is encrypted");

        store.switchTo(profileB);
        require(get(auth) == b && store.alreadyActive(profileB), "switch when no active login exists");
        put(auth, a1);
        store.saveCurrent();
        accounts = store.list();
        require(accounts.saved.size() == 2, "import active login");
        const auto profileA = accounts.saved.front();
        put(auth, a2);
        store.switchTo(profileA);
        require(get(auth) == a2, "selecting the active account must not restore stale tokens");
        store.switchTo(profileB);
        require(get(auth) == b, "switch A to B");
        require(get(session) == "local chat in sessions" && get(history) == "shared history"
                && get(projectDb) == "shared project database" && get(config) == settings, "shared history and settings");
        store.switchTo(profileA);
        require(get(auth) == a2, "switch back with the refreshed token");
        store.saveCurrent();
        require(store.list().saved.size() == 2, "repeated import must not duplicate a profile");

        SetEnvironmentVariableW(L"OPENAI_BASE_URL", L"https://example.test/ignored");
        SetEnvironmentVariableW(L"CODEX_SQLITE_HOME", home.c_str());
        SetEnvironmentVariableW(L"CZ_QUOTA_FIXTURE_REJECT_CATALOG", L"1");
        {
            QuotaRefresh quotas(store, self, store.list().saved);
            const auto deadline = GetTickCount64() + 10000;
            while (!quotas.finished() && GetTickCount64() < deadline) Sleep(25);
            require(quotas.finished(), "all quotas returned");
            const auto results = quotas.take();
            require(results.size() == 2 && results[0].file == profileA.file && results[1].file == profileB.file, "quotas by profile");
            require(results[0].limits && results[0].limits->fiveHours && results[0].limits->week
                && results[0].limits->fiveHours->remaining == 0 && results[0].limits->week->remaining == 63
                && results[0].limits->fiveHours->resetsAt == 1760001000 && results[0].limits->week->resetsAt == 1760002000,
                "named Codex bucket, reversed windows and exact zero remaining");
            require(results[1].limits && !results[1].limits->fiveHours && results[1].limits->week
                && results[1].limits->week->remaining == 80 && !results[1].limits->week->resetsAt,
                "legacy quota schema and missing five-hour limit");
        }
        require(formatQuotaReset(0, 0) == L"сброс" && formatQuotaReset(1, 0) == L"1 мин"
            && formatQuotaReset(3601, 0) == L"1 ч 1 мин"
            && formatQuotaReset(26 * 3600, 0) == L"1 д 2 ч", "quota countdown formatting");
        require(get(auth) == a2 && !fs::exists(store.data / L"usage"), "quota refresh preserves shared auth and cleans staging");
        store.switchTo(profileB);
        require(get(auth) == credential(claimsB, "workspace-b", "access-b-rotated"), "keep updated inactive credentials");
        store.switchTo(profileA);
        require(get(auth) == a2, "quota polling does not rewrite the active credentials");

        put(config, "cli_auth_credentials_store = \"keyring\"\n");
        bool blocked = false;
        try { store.switchTo(profileB); } catch (const Failure&) { blocked = true; }
        require(blocked && get(auth) == a2, "keyring mode must not replace active file");

        put(config, settings);
        put(profileB.file, "not a DPAPI blob");
        blocked = false;
        try { store.switchTo(profileB); } catch (const Failure&) { blocked = true; }
        require(blocked && get(auth) == a2 && store.list().unreadable == 1, "reject a corrupt saved profile");
        store.remove(profileA);
        require(get(auth) == a2 && store.list().saved.empty(), "removal only deletes the stored copy");
        require(get(session) == "local chat in sessions" && get(history) == "shared history"
                && get(projectDb) == "shared project database", "chat and project history remains shared");
        std::cout << "Store integration tests passed.\n";
        return 0;
    } catch (const Failure& error) {
        std::wcerr << error.message << L'\n';
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
    }
    return 1;
}
