#include "update.h"
#include "picojson.h"
#include <winhttp.h>
#include <bcrypt.h>
#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <string_view>

namespace {

constexpr DWORD maxReleaseBytes = 16 * 1024 * 1024;
constexpr auto repo = L"/ChimitovZ/cz-codex-switch";
constexpr auto assetName = L"CzCodexSwitch.exe";
constexpr auto assetNameUtf8 = "CzCodexSwitch.exe";
constexpr auto finishArgument = L"--complete-update=";

struct Internet {
    HINTERNET value;
    explicit Internet(HINTERNET handle) : value(handle) {
        if (!value) winError(L"Не удалось подключиться к GitHub");
    }
    ~Internet() { WinHttpCloseHandle(value); }
    Internet(const Internet&) = delete;
    Internet& operator=(const Internet&) = delete;
};

std::wstring assetPath(const std::wstring& tag) {
    return std::wstring(repo) + L"/releases/download/" + tag + L"/" + assetName;
}

std::string getHttps(const wchar_t* host, const std::wstring& path, DWORD limit, bool asset) {
    Internet session(WinHttpOpen(L"CZ Codex Switch", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                 WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0));
    if (!WinHttpSetTimeouts(session.value, 5000, 5000, 5000, 10000))
        winError(L"Не удалось настроить тайм-аут GitHub");
    Internet connection(WinHttpConnect(session.value, host, INTERNET_DEFAULT_HTTPS_PORT, 0));
    Internet request(WinHttpOpenRequest(connection.value, L"GET", path.c_str(), nullptr,
        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE));
    DWORD redirect = asset ? WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP : WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
    DWORD autologon = WINHTTP_AUTOLOGON_SECURITY_LEVEL_HIGH;
    if (!WinHttpSetOption(request.value, WINHTTP_OPTION_REDIRECT_POLICY, &redirect, sizeof(redirect)) ||
        !WinHttpSetOption(request.value, WINHTTP_OPTION_AUTOLOGON_POLICY, &autologon, sizeof(autologon)))
        winError(L"Не удалось настроить соединение с GitHub");
    const auto headers = asset ? L"Accept: application/octet-stream\r\n"
                               : L"Accept: application/vnd.github+json\r\nX-GitHub-Api-Version: 2022-11-28\r\n";
    if (!WinHttpSendRequest(request.value, headers, DWORD(-1), WINHTTP_NO_REQUEST_DATA, 0, 0, 0)
        || !WinHttpReceiveResponse(request.value, nullptr)) winError(L"GitHub не ответил");
    DWORD status = 0, length = sizeof(status);
    if (!WinHttpQueryHeaders(request.value, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                             WINHTTP_HEADER_NAME_BY_INDEX, &status, &length, WINHTTP_NO_HEADER_INDEX))
        winError(L"Не удалось проверить ответ GitHub");
    if (status == 404 && !asset) return {};
    if (status != 200) throw Failure{L"GitHub вернул ошибку HTTP " + std::to_wstring(status) + L"."};

    std::string result;
    const auto deadline = GetTickCount64() + 30000;
    while (GetTickCount64() < deadline) {
        char buffer[16384];
        DWORD size = 0;
        if (!WinHttpReadData(request.value, buffer, sizeof(buffer), &size)) winError(L"Загрузка с GitHub прервалась");
        if (!size) return result;
        if (result.size() + size > limit) throw Failure{L"Ответ GitHub превышает ожидаемый размер."};
        result.append(buffer, size);
    }
    throw Failure{L"Загрузка с GitHub заняла слишком много времени."};
}

std::string stringField(const picojson::value& object, const char* field) {
    if (!object.is<picojson::object>()) return {};
    const auto& value = object.get(field);
    return value.is<std::string>() ? value.get<std::string>() : std::string{};
}

std::optional<std::array<unsigned, 3>> version(std::string_view tag) {
    if (!tag.starts_with('v')) return std::nullopt;
    tag.remove_prefix(1);
    std::array<unsigned, 3> parts{};
    for (size_t i = 0; i < parts.size(); ++i) {
        const auto separator = tag.find('.');
        if ((i + 1 == parts.size()) != (separator == std::string_view::npos)) return std::nullopt;
        const auto part = tag.substr(0, separator);
        if (part.empty() || (part.size() > 1 && part.front() == '0')) return std::nullopt;
        const auto [end, error] = std::from_chars(part.data(), part.data() + part.size(), parts[i]);
        if (error != std::errc{} || end != part.data() + part.size()) return std::nullopt;
        if (separator != std::string_view::npos) tag.remove_prefix(separator + 1);
    }
    return parts;
}

std::string sha256(const std::string& bytes) {
    BCRYPT_ALG_HANDLE algorithm{};
    if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0)
        throw Failure{L"Не удалось открыть алгоритм SHA-256."};
    std::array<UCHAR, 32> hash{};
    const auto status = BCryptHash(algorithm, nullptr, 0,
        reinterpret_cast<PUCHAR>(const_cast<char*>(bytes.data())), static_cast<ULONG>(bytes.size()),
        hash.data(), static_cast<ULONG>(hash.size()));
    BCryptCloseAlgorithmProvider(algorithm, 0);
    if (status < 0) throw Failure{L"Не удалось вычислить SHA-256 обновления."};
    constexpr char hex[] = "0123456789abcdef";
    std::string value;
    for (const auto byte : hash) {
        value += hex[byte >> 4];
        value += hex[byte & 15];
    }
    return value;
}

fs::path processPath(HANDLE process) {
    std::wstring path(32768, L'\0');
    DWORD length = static_cast<DWORD>(path.size());
    if (!QueryFullProcessImageNameW(process, 0, path.data(), &length)) winError(L"Не удалось найти текущий EXE");
    path.resize(length);
    return path;
}

bool start(const fs::path& exe, const wchar_t* arguments, HANDLE parent = nullptr, HANDLE ready = nullptr) {
    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof(STARTUPINFOW);
    auto command = L"\"" + exe.wstring() + L"\" " + arguments;
    PROCESS_INFORMATION process{};
    const auto dir = exe.parent_path();
    if (parent) {
        SIZE_T size = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
        if (!size) return false;
        std::vector<std::byte> storage(size);
        startup.StartupInfo.cb = sizeof(startup);
        startup.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
        if (!InitializeProcThreadAttributeList(startup.lpAttributeList, 1, 0, &size)) return false;
        HANDLE inherited[] = {parent, ready};
        const auto set = UpdateProcThreadAttribute(startup.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                                    inherited, sizeof(inherited), nullptr, nullptr);
        const auto launched = set && CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, TRUE,
            EXTENDED_STARTUPINFO_PRESENT, nullptr, dir.c_str(), &startup.StartupInfo, &process);
        DeleteProcThreadAttributeList(startup.lpAttributeList);
        if (!launched) return false;
    } else if (!CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, FALSE, 0, nullptr,
                               dir.c_str(), &startup.StartupInfo, &process)) return false;
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return true;
}

} // namespace

std::optional<UpdateRelease> newerRelease(const std::string& json) {
    if (json.empty()) return std::nullopt;
    picojson::value root;
    if (!picojson::parse(root, json).empty() || !root.is<picojson::object>())
        throw Failure{L"GitHub вернул некорректное описание релиза."};
    const auto tag = stringField(root, "tag_name");
    const auto latest = version(tag);
    const auto installed = version("v1.2.0");
    if (!latest) throw Failure{L"Номер версии GitHub имеет неподдерживаемый формат."};
    if (*latest <= *installed) return std::nullopt;
    if ((root.get("draft").is<bool>() && root.get("draft").get<bool>()) ||
        (root.get("prerelease").is<bool>() && root.get("prerelease").get<bool>()))
        return std::nullopt;
    const auto& assets = root.get("assets");
    if (assets.is<picojson::array>()) {
        for (const auto& asset : assets.get<picojson::array>()) {
            if (stringField(asset, "name") != assetNameUtf8 || stringField(asset, "state") != "uploaded") continue;
            const auto url = wide(stringField(asset, "browser_download_url"));
            const auto digest = stringField(asset, "digest");
            const auto& size = asset.get("size");
            if (url != L"https://github.com" + assetPath(wide(tag)) || digest.size() != 71 ||
                !digest.starts_with("sha256:") || digest.find_first_not_of("0123456789abcdef", 7) != std::string::npos ||
                !size.is<double>() || !std::isfinite(size.get<double>()) || size.get<double>() < 1 ||
                size.get<double>() > maxReleaseBytes || std::floor(size.get<double>()) != size.get<double>())
                break;
            return UpdateRelease{wide(tag), digest.substr(7), static_cast<DWORD>(size.get<double>())};
        }
    }
    throw Failure{L"В новом релизе отсутствует совместимый EXE с контрольной суммой."};
}

std::optional<UpdateRelease> checkUpdate() {
    return newerRelease(getHttps(L"api.github.com", L"/repos" + std::wstring(repo) + L"/releases/latest",
                                 1024 * 1024, false));
}

fs::path downloadUpdate(const Store& store, const UpdateRelease& release) {
    const auto bytes = getHttps(L"github.com", assetPath(release.tag), release.size, true);
    if (bytes.size() != release.size || sha256(bytes) != release.digest)
        throw Failure{L"Контрольная сумма загруженного обновления не совпала."};
    return store.stageUpdate(bytes);
}

void launchUpdate(const fs::path& executable) {
    HANDLE raw = nullptr;
    if (!DuplicateHandle(GetCurrentProcess(), GetCurrentProcess(), GetCurrentProcess(), &raw,
                         SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, TRUE, 0))
        winError(L"Не удалось подготовить перезапуск");
    Handle parent(raw);
    SECURITY_ATTRIBUTES inheritable{sizeof(inheritable), nullptr, TRUE};
    Handle ready(CreateEventW(&inheritable, TRUE, FALSE, nullptr));
    if (!ready) winError(L"Не удалось подготовить завершение обновления");
    const auto args = std::wstring(finishArgument) + std::to_wstring(reinterpret_cast<UINT_PTR>(parent.value))
        + L"," + std::to_wstring(reinterpret_cast<UINT_PTR>(ready.value));
    if (!start(executable, args.c_str(), parent.value, ready.value))
        throw Failure{L"Не удалось запустить проверенное обновление."};
    if (WaitForSingleObject(ready.value, 5000) != WAIT_OBJECT_0)
        throw Failure{L"Новая версия не подтвердила запуск. Текущая версия остаётся открытой."};
}

bool completeUpdate(const wchar_t* arguments) {
    const std::wstring_view command(arguments);
    if (!command.starts_with(finishArgument)) return false;
    const auto handles = command.substr(std::wstring_view(finishArgument).size());
    const auto split = handles.find(',');
    if (split == std::wstring_view::npos) throw Failure{L"Параметры перезапуска повреждены."};
    const auto parseHandle = [](std::wstring_view value) {
        if (value.empty() || value.find_first_not_of(L"0123456789") != std::wstring_view::npos)
            throw Failure{L"Параметры перезапуска повреждены."};
        return Handle(reinterpret_cast<HANDLE>(static_cast<UINT_PTR>(std::stoull(std::wstring(value)))));
    };
    auto parent = parseHandle(handles.substr(0, split));
    auto ready = parseHandle(handles.substr(split + 1));
    if (!GetProcessId(parent.value) || GetProcessId(parent.value) == GetCurrentProcessId())
        throw Failure{L"Не удалось определить предыдущий процесс переключателя."};
    const auto target = processPath(parent.value);
    const auto source = processPath(GetCurrentProcess());
    if (_wcsicmp(source.c_str(), target.c_str()) == 0)
        throw Failure{L"Пути прежней и новой версий совпадают."};
    if (!SetEvent(ready.value)) winError(L"Не удалось подтвердить запуск новой версии");
    ready.reset();
    if (WaitForSingleObject(parent.value, 30000) != WAIT_OBJECT_0)
        throw Failure{L"Предыдущая версия ещё запущена. Закройте её и попробуйте снова."};
    parent.reset();

    const auto attributes = GetFileAttributesW(target.c_str());
    const auto temp = target.parent_path() / (L".cz-update-" + guid() + L".exe");
    if (attributes != INVALID_FILE_ATTRIBUTES && !(attributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))
        && CopyFileW(source.c_str(), temp.c_str(), TRUE)) {
        if (MoveFileExW(temp.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            if (start(target, L"")) return true;
        } else DeleteFileW(temp.c_str());
    }
    MessageBoxW(nullptr, (L"Не удалось заменить прежний EXE. Новая версия запустится из файла:\n\n" + source.wstring()).c_str(),
                L"CZ Codex Switch", MB_OK | MB_ICONINFORMATION);
    return false;
}
