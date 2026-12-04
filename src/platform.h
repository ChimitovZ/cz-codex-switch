#pragma once
#include "store.h"

fs::path knownFolder(REFGUID folder);
fs::path findCodex();
fs::path chooseCodex(HWND parent);
struct LoginProcess {
    Handle process, job;
    explicit operator bool() const { return bool(process); }
    void reset() { job.reset(); process.reset(); }
};
LoginProcess launchLogin(const fs::path& executable, const fs::path& isolatedHome);
struct QuotaServer {
    LoginProcess child;
    Handle input, output;
};
QuotaServer launchQuotaServer(const fs::path& executable, const fs::path& isolatedHome, bool useCatalog);
bool canOpenDesktop();
void openDesktop();

struct Sessions {
    std::vector<DWORD> desktop;
    bool otherCodex = false;
};
Sessions findSessions();
void requestDesktopClose(const std::vector<DWORD>& desktop);
