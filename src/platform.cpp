#include "platform.h"
#include <appmodel.h>
#include <commdlg.h>
#include <shellapi.h>
#include <shlobj.h>
#include <tlhelp32.h>
#include <algorithm>
#include <memory>
#include <sstream>
#include <string_view>

namespace {

constexpr auto family = L"OpenAI.Codex_2p2nqsd0c76g0";
constexpr auto appsFolder = L"shell:AppsFolder\\OpenAI.Codex_2p2nqsd0c76g0!App";

std::vector<fs::path> packageRoots() {
    UINT32 count = 0, size = 0;
    if (GetPackagesByPackageFamily(family, &count, nullptr, &size, nullptr) != ERROR_INSUFFICIENT_BUFFER)
        return {};
    std::vector<PWSTR> names(count);
    std::vector<wchar_t> text(size);
    if (GetPackagesByPackageFamily(family, &count, names.data(), &size, text.data()) != ERROR_SUCCESS)
        return {};
    std::vector<fs::path> roots;
    for (UINT32 i = 0; i < count; ++i) {
        UINT32 length = 0;
        if (GetPackagePathByFullName(names[i], &length, nullptr) != ERROR_INSUFFICIENT_BUFFER) continue;
        std::wstring path(length, L'\0');
        if (GetPackagePathByFullName(names[i], &length, path.data()) == ERROR_SUCCESS)
            roots.emplace_back(path.c_str());
    }
    return roots;
}

bool regularFile(const fs::path& file) {
    std::error_code error;
    return fs::is_regular_file(file, error);
}

std::vector<wchar_t> isolatedEnvironment(const fs::path& home) {
    auto* raw = GetEnvironmentStringsW();
    if (!raw) winError(L"Не удалось получить окружение Windows");
    const auto release = [](wchar_t* value) { FreeEnvironmentStringsW(value); };
    const std::unique_ptr<wchar_t, decltype(release)> original(raw, release);
    std::vector<std::wstring> values;
    for (auto* entry = raw; *entry; entry += wcslen(entry) + 1) {
        const std::wstring_view pair(entry);
        const auto key = pair.substr(0, pair.find(L'=', 1));
        constexpr const wchar_t* excluded[] = {
            L"CODEX_HOME", L"CODEX_SQLITE_HOME", L"CODEX_LOG_DIR",
            L"CODEX_API_KEY", L"OPENAI_API_KEY", L"CODEX_ACCESS_TOKEN", L"OPENAI_BASE_URL", L"CHATGPT_BASE_URL",
            L"OPENAI_IDENTITY_TOKEN_FILE", L"OPENAI_IDENTITY_PROVIDER_ID", L"OPENAI_FEDERATION_RULE_ID",
            L"CODEX_REFRESH_TOKEN_URL_OVERRIDE", L"CODEX_REVOKE_TOKEN_URL_OVERRIDE",
            L"CODEX_APP_SERVER_LOGIN_CLIENT_ID"
        };
        const std::wstring variable(key);
        if (std::any_of(std::begin(excluded), std::end(excluded), [&variable](const auto* name) {
            return _wcsicmp(variable.c_str(), name) == 0;
        })) continue;
        values.emplace_back(pair);
    }
    values.push_back(L"CODEX_HOME=" + home.wstring());
    values.push_back(L"CODEX_SQLITE_HOME=" + home.wstring());
    values.push_back(L"CODEX_LOG_DIR=" + home.wstring());
    std::sort(values.begin(), values.end(), [](const auto& a, const auto& b) {
        return _wcsicmp(a.c_str(), b.c_str()) < 0;
    });
    std::vector<wchar_t> block;
    for (const auto& value : values) block.insert(block.end(), value.c_str(), value.c_str() + value.size() + 1);
    block.push_back(L'\0');
    return block;
}

bool isDesktopProcess(HANDLE process) {
    wchar_t name[256]{};
    UINT32 length = static_cast<UINT32>(std::size(name));
    return GetPackageFamilyName(process, &length, name) == ERROR_SUCCESS && !_wcsicmp(name, family);
}

} // namespace

fs::path knownFolder(REFGUID folder) {
    PWSTR path = nullptr;
    if (FAILED(SHGetKnownFolderPath(folder, KF_FLAG_DEFAULT, nullptr, &path)))
        throw Failure{L"Не удалось определить пользовательскую папку Windows."};
    const std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> owned(path, CoTaskMemFree);
    return fs::path(path);
}

fs::path findCodex() {
    for (const auto& root : packageRoots()) {
        const auto binary = root / L"app" / L"resources" / L"codex.exe";
        // WindowsApps may expose file attributes while denying execution outside the package.
        Handle executable(CreateFileW(binary.c_str(), FILE_EXECUTE,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr));
        if (executable) return binary;
    }
    const auto desktopBin = knownFolder(FOLDERID_LocalAppData) / L"OpenAI" / L"Codex" / L"bin";
    std::error_code error;
    std::vector<fs::directory_entry> versions;
    for (fs::directory_iterator it(desktopBin, error), end; !error && it != end; it.increment(error))
        versions.push_back(*it);
    std::sort(versions.begin(), versions.end(), [](const auto& a, const auto& b) {
        std::error_code leftError, rightError;
        return a.last_write_time(leftError) > b.last_write_time(rightError);
    });
    for (const auto& version : versions) {
        const auto binary = version.path() / L"codex.exe";
        if (regularFile(binary)) return binary;
    }
    std::wistringstream paths(env(L"PATH"));
    std::wstring line;
    while (std::getline(paths, line, L';')) {
        if (line.size() >= 2 && line.front() == L'"' && line.back() == L'"') line = line.substr(1, line.size() - 2);
        const fs::path directory(line);
        if (!directory.is_absolute()) continue;
        const auto direct = directory / L"codex.exe";
        if (regularFile(direct)) return direct;
        const auto npm = directory / L"node_modules" / L"@openai" / L"codex";
        const auto vendor = L"x86_64-pc-windows-msvc/bin/codex.exe";
        const auto nested = npm / L"node_modules" / L"@openai" / L"codex-win32-x64" / L"vendor" / vendor;
        const auto common = npm.parent_path() / L"codex-win32-x64" / L"vendor" / vendor;
        const auto old = npm / L"vendor" / vendor;
        for (const auto& binary : {nested, common, old}) if (regularFile(binary)) return binary;
    }
    return {};
}

fs::path chooseCodex(HWND parent) {
    if (const auto found = findCodex(); !found.empty()) return found;
    wchar_t path[32768]{};
    OPENFILENAMEW dialog{};
    dialog.lStructSize = sizeof(dialog);
    dialog.hwndOwner = parent;
    dialog.lpstrTitle = L"Выберите официальный codex.exe";
    dialog.lpstrFilter = L"Codex CLI (codex.exe)\0codex.exe\0\0";
    dialog.lpstrFile = path;
    dialog.nMaxFile = static_cast<DWORD>(std::size(path));
    dialog.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_EXPLORER;
    if (!GetOpenFileNameW(&dialog)) return {};
    fs::path executable(path);
    if (_wcsicmp(executable.filename().c_str(), L"codex.exe") || !regularFile(executable))
        throw Failure{L"Выберите исполняемый файл codex.exe из установки OpenAI."};
    return executable;
}

static LoginProcess startCodex(const fs::path& executable, const fs::path& isolatedHome,
                              const std::wstring& arguments, HANDLE input, HANDLE output,
                              HANDLE errorOutput, bool allowBrowser) {
    Handle job(CreateJobObjectW(nullptr, nullptr));
    if (!job) winError(L"Не удалось создать процесс Codex");
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (allowBrowser) limits.BasicLimitInformation.LimitFlags |= JOB_OBJECT_LIMIT_SILENT_BREAKAWAY_OK;
    if (!SetInformationJobObject(job.value, JobObjectExtendedLimitInformation, &limits, sizeof(limits)))
        winError(L"Не удалось настроить процесс Codex");
    auto environment = isolatedEnvironment(isolatedHome);
    auto command = L"\"" + executable.wstring() + L"\" " + arguments;
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = input;
    startup.hStdOutput = output;
    startup.hStdError = errorOutput;
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, TRUE,
                        CREATE_SUSPENDED | CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT, environment.data(),
                        isolatedHome.c_str(), &startup, &process))
        winError(L"Не удалось запустить Codex");
    Handle thread(process.hThread), child(process.hProcess);
    if (!AssignProcessToJobObject(job.value, child.value) || ResumeThread(thread.value) == DWORD(-1)) {
        const auto error = GetLastError();
        TerminateProcess(child.value, ERROR_CANCELLED);
        WaitForSingleObject(child.value, 2000);
        winError(L"Не удалось запустить процесс Codex", error);
    }
    return {std::move(child), std::move(job)};
}

static Handle nullStream() {
    SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
    Handle sink(CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                            &inherit, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!sink) winError(L"Не удалось открыть NUL");
    return sink;
}

LoginProcess launchLogin(const fs::path& executable, const fs::path& isolatedHome) {
    auto sink = nullStream();
    return startCodex(executable, isolatedHome, L"-c cli_auth_credentials_store=file login",
                      sink.value, sink.value, sink.value, true);
}

QuotaServer launchQuotaServer(const fs::path& executable, const fs::path& isolatedHome, bool useCatalog) {
    const auto makePipe = [](Handle& read, Handle& write, bool childReads) {
        HANDLE incoming = nullptr, outgoing = nullptr;
        SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
        if (!CreatePipe(&incoming, &outgoing, &inherit, 4096)) winError(L"Не удалось создать канал Codex");
        read = Handle(incoming);
        write = Handle(outgoing);
        if (!SetHandleInformation(childReads ? outgoing : incoming, HANDLE_FLAG_INHERIT, 0))
            winError(L"Не удалось настроить канал Codex");
    };
    Handle childInput, parentInput, parentOutput, childOutput;
    makePipe(childInput, parentInput, true);
    makePipe(parentOutput, childOutput, false);
    auto sink = nullStream();
    std::wstring arguments = L"app-server -c cli_auth_credentials_store=file"
        L" -c features.plugins=false -c features.remote_plugin=false"
        L" -c features.apps=false -c features.shell_snapshot=false -c check_for_update_on_startup=false";
    if (useCatalog) arguments += L" -c model_catalog_json=quota-models.json";
    auto child = startCodex(executable, isolatedHome, arguments, childInput.value, childOutput.value, sink.value, false);
    return {std::move(child), std::move(parentInput), std::move(parentOutput)};
}

bool canOpenDesktop() { return !packageRoots().empty(); }

void openDesktop() {
    const auto result = reinterpret_cast<INT_PTR>(ShellExecuteW(nullptr, L"open", appsFolder, nullptr, nullptr, SW_SHOWNORMAL));
    if (result <= 32) winError(L"Не удалось открыть Codex Desktop", static_cast<DWORD>(result));
}

Sessions findSessions() {
    Handle snapshot(CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0));
    if (!snapshot) winError(L"Не удалось проверить запущенные процессы Codex");
    DWORD currentSession = 0;
    if (!ProcessIdToSessionId(GetCurrentProcessId(), &currentSession))
        winError(L"Не удалось определить сеанс Windows");
    Sessions result;
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    if (!Process32FirstW(snapshot.value, &entry)) winError(L"Не удалось перечислить процессы");
    do {
        const bool codex = !_wcsicmp(entry.szExeFile, L"codex.exe");
        const bool chatgpt = !_wcsicmp(entry.szExeFile, L"ChatGPT.exe");
        if (!codex && !chatgpt) continue;
        DWORD session = 0;
        if (!ProcessIdToSessionId(entry.th32ProcessID, &session) || session != currentSession) continue;
        Handle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, entry.th32ProcessID));
        if (process && isDesktopProcess(process.value)) result.desktop.push_back(entry.th32ProcessID);
        else if (codex) result.otherCodex.push_back(entry.th32ProcessID);
    } while (Process32NextW(snapshot.value, &entry));
    if (GetLastError() != ERROR_NO_MORE_FILES) winError(L"Не удалось перечислить процессы");
    return result;
}

void Sessions::terminateRemaining() const {
    // Recheck identity on the same handle used for termination in case a PID was reused.
    auto stop = [](DWORD pid, bool packaged) {
        Handle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_TERMINATE, FALSE, pid));
        if (!process) return;
        DWORD session, current;
        if (!ProcessIdToSessionId(pid, &session) ||
            !ProcessIdToSessionId(GetCurrentProcessId(), &current) || session != current) return;
        wchar_t path[32768];
        DWORD size = static_cast<DWORD>(std::size(path));
        if (!QueryFullProcessImageNameW(process.value, 0, path, &size)) return;
        const auto name = fs::path(path).filename();
        if (isDesktopProcess(process.value) != packaged) return;
        if (!_wcsicmp(name.c_str(), L"codex.exe") ||
            (packaged && !_wcsicmp(name.c_str(), L"ChatGPT.exe")))
            TerminateProcess(process.value, ERROR_CANCELLED);
    };
    for (auto pid : desktop) stop(pid, true);
    for (auto pid : otherCodex) stop(pid, false);
}

void requestDesktopClose(const std::vector<DWORD>& desktop) {
    EnumWindows([](HWND window, LPARAM data) -> BOOL {
        if (!IsWindowVisible(window) || GetWindow(window, GW_OWNER)) return TRUE;
        const auto& pids = *reinterpret_cast<const std::vector<DWORD>*>(data);
        DWORD pid = 0;
        GetWindowThreadProcessId(window, &pid);
        if (std::find(pids.begin(), pids.end(), pid) != pids.end())
            PostMessageW(window, WM_CLOSE, 0, 0);
        return TRUE;
    }, reinterpret_cast<LPARAM>(&desktop));
}
