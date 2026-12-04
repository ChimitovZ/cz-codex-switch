#include "store.h"
#include "picojson.h"
#include <sddl.h>
#include <wincrypt.h>
#include <objbase.h>
#include <algorithm>
#include <sstream>
#include <string_view>

namespace {

constexpr DWORD maxFile = 1024 * 1024;

struct Local {
    HLOCAL value = nullptr;
    ~Local() { if (value) LocalFree(value); }
};

struct PrivateAccess {
    Local descriptor;
    SECURITY_ATTRIBUTES attributes{sizeof(attributes), nullptr, FALSE};

    explicit PrivateAccess(bool directory) {
        HANDLE raw;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &raw)) winError(L"Не удалось определить пользователя Windows");
        Handle token(raw);
        DWORD size = 0;
        GetTokenInformation(token.value, TokenUser, nullptr, 0, &size);
        std::vector<BYTE> buffer(size);
        if (!GetTokenInformation(token.value, TokenUser, buffer.data(), size, &size)) winError(L"Не удалось получить SID");
        LPWSTR sid = nullptr;
        if (!ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(buffer.data())->User.Sid, &sid))
            winError(L"Не удалось получить SID");
        Local sidMemory{sid};
        const auto rule = std::wstring(directory ? L"D:P(A;OICI;FA;;;" : L"D:P(A;;FA;;;") + sid + L")";
        if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(rule.c_str(), SDDL_REVISION_1,
                reinterpret_cast<PSECURITY_DESCRIPTOR*>(&descriptor.value), nullptr))
            winError(L"Не удалось создать правила доступа");
        attributes.lpSecurityDescriptor = descriptor.value;
    }
};

void privateDirectory(const fs::path& path) {
    PrivateAccess security(true);
    if (!CreateDirectoryW(path.c_str(), &security.attributes) && GetLastError() != ERROR_ALREADY_EXISTS)
        winError(L"Не удалось создать папку профилей");
    const auto flags = GetFileAttributesW(path.c_str());
    if (flags == INVALID_FILE_ATTRIBUTES || !(flags & FILE_ATTRIBUTE_DIRECTORY) || (flags & FILE_ATTRIBUTE_REPARSE_POINT))
        throw Failure{L"Папка хранилища недоступна или является ссылкой."};
    if (!SetFileSecurityW(path.c_str(), DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION,
                          security.attributes.lpSecurityDescriptor))
        winError(L"Не удалось ограничить доступ к папке профилей");
}

std::optional<std::string> readFile(const fs::path& path) {
    Handle file(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (!file) {
        const auto error = GetLastError();
        if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND) return std::nullopt;
        winError(L"Не удалось прочитать файл учётных данных", error);
    }
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(file.value, &info)) winError(L"Не удалось проверить файл учётных данных");
    if (info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY))
        throw Failure{L"Файл учётных данных является ссылкой или папкой."};
    if (info.nFileSizeHigh || info.nFileSizeLow > maxFile)
        throw Failure{L"Файл учётных данных слишком большой."};
    std::string bytes(info.nFileSizeLow, '\0');
    DWORD count = 0;
    if (!ReadFile(file.value, bytes.data(), info.nFileSizeLow, &count, nullptr) || count != info.nFileSizeLow)
        throw Failure{L"Файл учётных данных изменился во время чтения. Повторите операцию."};
    return bytes;
}

void atomicWrite(const fs::path& path, const std::string& bytes,
                 const std::optional<std::string>* expected = nullptr) {
    const auto temp = path.parent_path() / (L".cz-" + guid() + L".tmp");
    PrivateAccess security(false);
    Handle file(CreateFileW(temp.c_str(), GENERIC_WRITE, 0, &security.attributes,
                            CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!file) winError(L"Не удалось создать временный файл");
    try {
        DWORD written = 0;
        if (!WriteFile(file.value, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr)
            || written != bytes.size() || !FlushFileBuffers(file.value))
            winError(L"Не удалось сохранить учётные данные");
        file.reset();
        if (expected && readFile(path) != *expected)
            throw Failure{L"Codex изменил данные входа. Закройте Codex и повторите переключение."};
        const auto flags = MOVEFILE_WRITE_THROUGH | (expected && !expected->has_value() ? 0 : MOVEFILE_REPLACE_EXISTING);
        if (!MoveFileExW(temp.c_str(), path.c_str(), flags)) winError(L"Не удалось заменить файл учётных данных");
    } catch (...) {
        file.reset();
        DeleteFileW(temp.c_str());
        throw;
    }
}

std::string protect(const std::string& bytes, bool encrypt) {
    if (bytes.empty()) throw Failure{L"Файл учётных данных пуст."};
    DATA_BLOB input{static_cast<DWORD>(bytes.size()), reinterpret_cast<BYTE*>(const_cast<char*>(bytes.data()))};
    DATA_BLOB output{};
    const auto ok = encrypt
        ? CryptProtectData(&input, L"CZ Codex Switch", nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &output)
        : CryptUnprotectData(&input, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &output);
    if (!ok) winError(encrypt ? L"DPAPI не удалось зашифровать профиль" : L"DPAPI не удалось открыть профиль");
    Local allocated{output.pbData};
    std::string result(reinterpret_cast<char*>(output.pbData), output.cbData);
    if (!encrypt) SecureZeroMemory(output.pbData, output.cbData);
    return result;
}

picojson::value parseJson(const std::string& bytes) {
    // Limit nesting before the small recursive JSON parser sees input. Quotes and escapes
    // are tracked so that braces inside JWTs and other strings never count as nesting.
    unsigned depth = 0;
    bool quoted = false, escaped = false;
    for (const char ch : bytes) {
        if (quoted) {
            if (escaped) escaped = false;
            else if (ch == '\\') escaped = true;
            else if (ch == '"') quoted = false;
        } else if (ch == '"') quoted = true;
        else if (ch == '{' || ch == '[') {
            if (++depth > 32) throw Failure{L"Неподдерживаемый формат файла учётных данных."};
        } else if ((ch == '}' || ch == ']') && depth) --depth;
    }
    picojson::value value;
    std::string parseError;
    const auto end = picojson::parse(value, bytes.begin(), bytes.end(), &parseError);
    if (!parseError.empty()) throw Failure{L"Неподдерживаемый формат файла учётных данных."};
    if (!value.is<picojson::object>() || bytes.find_first_not_of(" \t\r\n", end - bytes.begin()) != std::string::npos)
        throw Failure{L"Неподдерживаемый формат файла учётных данных."};
    return value;
}

std::string field(const picojson::value& object, const std::string& key) {
    if (!object.is<picojson::object>()) return {};
    const auto& item = object.get(key);
    return item.is<std::string>() ? item.get<std::string>() : std::string{};
}

picojson::value jwtClaims(const std::string& token) {
    const auto start = token.find('.');
    if (start == std::string::npos) throw Failure{L"В файле отсутствует удостоверение ChatGPT."};
    const auto end = token.find('.', start + 1);
    if (end == std::string::npos || end <= start + 1 || end - start > 32768)
        throw Failure{L"Неподдерживаемый формат удостоверения ChatGPT."};
    auto base64 = token.substr(start + 1, end - start - 1);
    std::replace(base64.begin(), base64.end(), '-', '+');
    std::replace(base64.begin(), base64.end(), '_', '/');
    while (base64.size() % 4) base64 += '=';
    DWORD size = 0;
    if (!CryptStringToBinaryA(base64.data(), static_cast<DWORD>(base64.size()), CRYPT_STRING_BASE64 | CRYPT_STRING_STRICT,
                             nullptr, &size, nullptr, nullptr))
        throw Failure{L"Не удалось прочитать удостоверение ChatGPT."};
    std::string bytes(size, '\0');
    if (!CryptStringToBinaryA(base64.data(), static_cast<DWORD>(base64.size()), CRYPT_STRING_BASE64 | CRYPT_STRING_STRICT,
                             reinterpret_cast<BYTE*>(bytes.data()), &size, nullptr, nullptr))
        throw Failure{L"Не удалось прочитать удостоверение ChatGPT."};
    bytes.resize(size);
    return parseJson(bytes);
}

Identity identity(const std::string& bytes) {
    const auto auth = parseJson(bytes);
    const auto mode = field(auth, "auth_mode");
    const auto& tokens = auth.get("tokens");
    if ((!mode.empty() && mode != "chatgpt") || field(tokens, "access_token").empty()
        || field(tokens, "refresh_token").empty())
        throw Failure{L"Поддерживаются профили ChatGPT с файловым входом Codex."};
    // These local claims label and distinguish snapshots. Codex handles authentication.
    const auto claims = jwtClaims(field(tokens, "id_token"));
    const auto& details = claims.get("https://api.openai.com/auth");
    auto user = field(details, "chatgpt_user_id");
    if (user.empty()) user = field(claims, "sub");
    auto workspace = field(tokens, "account_id");
    if (workspace.empty()) workspace = field(details, "chatgpt_account_id");
    if (user.empty() || workspace.empty())
        throw Failure{L"В файле не удалось определить аккаунт и рабочее пространство ChatGPT."};
    auto display = wide(field(claims, "email"));
    if (display.empty()) display = L"Аккаунт ChatGPT";
    for (auto& ch : display) if (ch < 32 || ch == 127) ch = L' ';
    if (display.size() > 200) display.resize(200);
    return {user, workspace, display};
}

std::string profileBytes(const fs::path& file) {
    const auto bytes = readFile(file);
    if (!bytes) throw Failure{L"Сохранённый профиль больше недоступен."};
    return protect(*bytes, false);
}

std::string trim(std::string source) {
    const auto begin = source.find_first_not_of(" \t\r");
    if (begin == std::string::npos) return {};
    return source.substr(begin, source.find_last_not_of(" \t\r") - begin + 1);
}

} // namespace

[[noreturn]] void winError(const wchar_t* action, DWORD code) {
    throw Failure{std::wstring(action) + L" (код Windows " + std::to_wstring(code) + L")."};
}

std::wstring wide(const std::string& value) {
    if (value.empty()) return {};
    const auto length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()), nullptr, 0);
    if (!length) return {};
    std::wstring out(length, L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()), out.data(), length);
    return out;
}

std::wstring env(const wchar_t* name) {
    const auto size = GetEnvironmentVariableW(name, nullptr, 0);
    if (!size) return {};
    std::wstring out(size, L'\0');
    const auto length = GetEnvironmentVariableW(name, out.data(), size);
    if (length >= size) return {};
    out.resize(length);
    return out;
}

std::wstring guid() {
    GUID value{};
    if (FAILED(CoCreateGuid(&value))) throw Failure{L"Не удалось создать идентификатор профиля."};
    wchar_t result[39]{};
    StringFromGUID2(value, result, 39);
    return std::wstring(result + 1, 36);
}

Store::Store(fs::path codexHome, fs::path switcherData)
    : home(std::move(codexHome)), data(std::move(switcherData)) {
    if (!home.is_absolute() || !data.is_absolute())
        throw Failure{L"Пути CODEX_HOME и хранилища должны быть абсолютными."};
    privateDirectory(data);
    privateDirectory(data / L"profiles");
}

AccountList Store::list() const {
    AccountList result;
    for (const auto& entry : fs::directory_iterator(data / L"profiles")) {
        if (entry.path().extension() != L".dpapi") continue;
        try {
            result.saved.push_back({entry.path(), identity(profileBytes(entry.path()))});
        } catch (const Failure&) {
            ++result.unreadable;
        }
    }
    std::sort(result.saved.begin(), result.saved.end(), [](const Profile& left, const Profile& right) {
        return left.who.display == right.who.display ? left.who.workspace < right.who.workspace
                                                   : left.who.display < right.who.display;
    });
    return result;
}

void Store::checkFileMode() const {
    const auto config = readFile(home / L"config.toml");
    if (!config) return;
    std::istringstream lines(*config);
    std::string line;
    bool first = true;
    while (std::getline(lines, line)) {
        if (first && line.starts_with("\xEF\xBB\xBF")) line.erase(0, 3);
        first = false;
        line = trim(line);
        if (line.starts_with('[')) break;
        const auto equal = line.find('=');
        if (equal == std::string::npos) continue;
        const auto key = trim(line.substr(0, equal));
        if (key != "cli_auth_credentials_store" && key != "\"cli_auth_credentials_store\"" &&
            key != "'cli_auth_credentials_store'") continue;
        auto value = line.substr(equal + 1);
        value = trim(value.substr(0, value.find('#')));
        if (value != "\"file\"" && value != "'file'")
            throw Failure{L"В config.toml выбрано хранилище, отличное от file. Переключение приостановлено."};
        return;
    }
}

std::optional<Identity> Store::active() const {
    checkFileMode();
    const auto bytes = readFile(auth());
    return bytes ? std::optional(identity(*bytes)) : std::nullopt;
}

Profile Store::save(const std::string& bytes, const Identity& who) const {
    const auto accounts = list();
    const auto match = std::find_if(accounts.saved.begin(), accounts.saved.end(),
        [&who](const Profile& profile) { return profile.who == who; });
    const auto file = match == accounts.saved.end() ? data / L"profiles" / (guid() + L".dpapi") : match->file;
    atomicWrite(file, protect(bytes, true));
    return {file, who};
}

void Store::saveCurrent() const {
    checkFileMode();
    const auto bytes = readFile(auth());
    if (!bytes) throw Failure{L"Активный auth.json отсутствует. Сначала войдите через Codex или добавьте профиль."};
    save(*bytes, identity(*bytes));
}

fs::path Store::loginHome() const {
    cleanLogin();
    const auto path = data / L"login";
    privateDirectory(path);
    return path;
}

static void cleanTemporary(const fs::path& path) {
    const auto flags = GetFileAttributesW(path.c_str());
    if (flags == INVALID_FILE_ATTRIBUTES) {
        const auto error = GetLastError();
        if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND) return;
        winError(L"Не удалось проверить временную папку", error);
    }
    if (flags & FILE_ATTRIBUTE_REPARSE_POINT)
        throw Failure{L"Временная папка входа является ссылкой."};
    std::error_code error;
    fs::remove_all(path, error);
    if (error) throw Failure{L"Не удалось очистить временную папку входа."};
}

void Store::cleanLogin() const { cleanTemporary(data / L"login"); }
void Store::cleanQuota() const { cleanTemporary(data / L"usage"); }

StagedQuota Store::stageQuota(const Profile& profile) const {
    checkFileMode();
    auto encrypted = readFile(profile.file);
    if (!encrypted) throw Failure{L"Сохранённый профиль больше недоступен."};
    auto credentials = protect(*encrypted, false);
    if (identity(credentials) != profile.who) throw Failure{L"Сохранённый профиль изменился."};

    if (const auto live = readFile(auth())) {
        const auto active = identity(*live);
        if (active == profile.who) credentials = *live;
        if (active.user == profile.who.user) {
            // The desktop or CLI owns refresh for the active login and its workspaces.
            auto copy = parseJson(credentials);
            copy.get("tokens").get("refresh_token") = picojson::value(std::string{});
            credentials = copy.serialize();
            encrypted.reset();
        }
    }

    cleanQuota();
    const auto folder = data / L"usage";
    privateDirectory(folder);
    atomicWrite(folder / L"auth.json", credentials);
    return {folder, std::move(encrypted)};
}

void Store::finishQuota(const Profile& profile, const StagedQuota& stage) const {
    if (!stage.originalEncrypted) return;
    const auto refreshed = readFile(stage.home / L"auth.json");
    if (!refreshed || *refreshed == protect(*stage.originalEncrypted, false)) return;
    if (identity(*refreshed) != profile.who) throw Failure{L"Codex вернул вход для другого аккаунта."};
    atomicWrite(profile.file, protect(*refreshed, true), &stage.originalEncrypted);
}

fs::path Store::stageUpdate(const std::string& bytes) const {
    const auto updates = data / L"updates";
    privateDirectory(updates);
    const auto directory = updates / guid();
    privateDirectory(directory);
    const auto file = directory / L"CzCodexSwitch.exe";
    atomicWrite(file, bytes);
    return file;
}

void Store::finishLogin() const {
    const auto bytes = readFile(data / L"login" / L"auth.json");
    if (!bytes) throw Failure{L"Codex завершил вход без auth.json. Проверьте настройки хранения входа."};
    save(*bytes, identity(*bytes));
}

bool Store::alreadyActive(const Profile& target) const {
    const auto current = active();
    return current && *current == target.who;
}

void Store::switchTo(const Profile& target) const {
    checkFileMode();
    const auto outgoing = readFile(auth());
    const auto current = outgoing ? std::optional(identity(*outgoing)) : std::nullopt;
    const auto incoming = profileBytes(target.file);
    if (identity(incoming) != target.who) throw Failure{L"Сохранённый профиль изменился. Обновите список."};
    if (current && *current == target.who) return;
    if (outgoing) save(*outgoing, *current);
    fs::create_directories(home);
    atomicWrite(auth(), incoming, &outgoing);
}

void Store::remove(const Profile& target) const {
    if (!DeleteFileW(target.file.c_str())) winError(L"Не удалось удалить сохранённый профиль");
}
