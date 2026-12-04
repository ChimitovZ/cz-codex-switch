#pragma once
#include "store.h"

constexpr auto appVersion = L"1.2.0";

struct UpdateRelease {
    std::wstring tag;
    std::string digest;
    DWORD size;
};

std::optional<UpdateRelease> newerRelease(const std::string& json);
std::optional<UpdateRelease> checkUpdate();
fs::path downloadUpdate(const Store& store, const UpdateRelease& release);
void launchUpdate(const fs::path& executable);

// Called before taking the single-instance lock. Returns true if the replacement was launched.
bool completeUpdate(const wchar_t* arguments);
