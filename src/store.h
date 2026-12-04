#pragma once
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace fs = std::filesystem;

struct Failure { std::wstring message; };
[[noreturn]] void winError(const wchar_t* action, DWORD code = GetLastError());
std::wstring wide(const std::string& value);
std::wstring env(const wchar_t* name);
std::wstring guid();

struct Handle {
    HANDLE value = nullptr;
    explicit Handle(HANDLE value = nullptr) : value(value) {}
    ~Handle() { reset(); }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    Handle(Handle&& other) noexcept : value(other.value) { other.value = nullptr; }
    Handle& operator=(Handle&& other) noexcept {
        if (this != &other) { reset(); value = other.value; other.value = nullptr; }
        return *this;
    }
    explicit operator bool() const { return value && value != INVALID_HANDLE_VALUE; }
    void reset() { if (*this) CloseHandle(value); value = nullptr; }
};

struct Identity {
    std::string user, workspace;
    std::wstring display;
    bool operator==(const Identity& other) const { return user == other.user && workspace == other.workspace; }
};

struct Profile { fs::path file; Identity who; };
struct AccountList { std::vector<Profile> saved; unsigned unreadable = 0; };
struct StagedQuota {
    fs::path home;
    std::optional<std::string> originalEncrypted;
};

class Store {
public:
    fs::path home, data;
    Store(fs::path codexHome, fs::path switcherData);
    AccountList list() const;
    std::optional<Identity> active() const;
    void saveCurrent() const;
    fs::path loginHome() const;
    void cleanLogin() const;
    void finishLogin() const;
    bool alreadyActive(const Profile& target) const;
    void switchTo(const Profile& target) const;
    void remove(const Profile& target) const;
    void checkFileMode() const;
    StagedQuota stageQuota(const Profile& profile) const;
    void finishQuota(const Profile& profile, const StagedQuota& stage) const;
    void cleanQuota() const;
    fs::path stageUpdate(const std::string& bytes) const;

private:
    Profile save(const std::string& bytes, const Identity& who) const;
    fs::path auth() const { return home / L"auth.json"; }
};
