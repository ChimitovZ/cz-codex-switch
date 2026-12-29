#include "platform.h"
#include "quota.h"
#include "update.h"
#include <future>
#include <map>
#include <ctime>
#include <commctrl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <windowsx.h>
#include <algorithm>
#include <memory>

namespace {

constexpr auto title = L"CZ Codex Switch";
constexpr auto windowClass = L"CZ.CodexSwitch.Main";
constexpr auto instanceName = L"Local\\CZ.CodexSwitch.67574abb-29da-489d-a1a8-42cd0b489c69";
constexpr UINT showWindowMessage = WM_APP + 1;
constexpr UINT trayMessage = WM_APP + 2;
constexpr UINT_PTR operationTimer = 1;
constexpr UINT_PTR quotaResultsTimer = 2;
constexpr UINT_PTR quotaScheduleTimer = 3;
constexpr UINT_PTR updateTimer = 4;
constexpr ULONGLONG quotaInterval = 5 * 60 * 1000;
constexpr int trayAccount = 1000;
constexpr size_t trayAccountLimit = 30;

enum Control {
    add = 100, save, activate, remove, refresh, open, cancel, show, quit, update
};

void message(HWND window, const std::wstring& text, UINT flags = MB_OK | MB_ICONERROR) {
    MessageBoxW(window, text.c_str(), title, flags);
}

struct QuotaDisplay {
    QuotaLimits limits;
    bool pending = false;
    bool failed = false;

    std::wstring text(bool weekly, int64_t now) const {
        const auto value = weekly ? limits.week : limits.fiveHours;
        if (!value) return pending ? L"…" : L"—";
        auto text = std::to_wstring(value->remaining) + L"%" + (failed ? L" *" : L"");
        const auto reset = value->resetsAt ? formatQuotaReset(*value->resetsAt, now) : L"—";
        return text + L" · " + reset;
    }
};

struct Window {
    HINSTANCE instance;
    Store store;
    HWND hwnd{}, heading{}, activeLabel{}, caption{}, list{}, status{};
    HWND addButton{}, saveButton{}, switchButton{}, removeButton{}, refreshButton{}, openButton{}, cancelButton{}, updateButton{};
    HFONT font{}, headlineFont{};
    HICON icon{}, smallIcon{};
    bool inTray = false, desktopInstalled = false, hiddenForTray = false;
    bool rebuilding = false;
    UINT taskbarCreated{};
    UINT dpi = 96;
    std::vector<Profile> profiles;
    std::optional<Identity> current;
    bool canReadCurrent = false, canSwitch = false;
    LoginProcess login;
    std::optional<Profile> pendingSwitch;
    bool reopenDesktop = false;
    ULONGLONG forceAfter = 0;
    ULONGLONG deadline = 0;
    ULONGLONG nextQuota = 0;
    fs::path quotaExecutable;
    std::unique_ptr<QuotaRefresh> quotaRefresh;
    std::map<fs::path, QuotaDisplay> quotas;
    std::future<std::optional<UpdateRelease>> updateCheck;
    std::future<fs::path> updateDownload;

    Window(HINSTANCE application, fs::path home, fs::path data)
        : instance(application), store(std::move(home), std::move(data)) {}
    ~Window() {
        if (font) DeleteObject(font);
        if (headlineFont) DeleteObject(headlineFont);
        if (icon) DestroyIcon(icon);
        if (smallIcon) DestroyIcon(smallIcon);
    }

    bool busy() const { return bool(login) || pendingSwitch.has_value(); }
    int px(int logical) const { return MulDiv(logical, dpi, 96); }

    HWND control(const wchar_t* type, const wchar_t* text, DWORD style, int id = 0, DWORD extended = 0) {
        const auto result = CreateWindowExW(extended, type, text, WS_CHILD | WS_VISIBLE | style,
            0, 0, 1, 1, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), instance, nullptr);
        if (!result) winError(L"Не удалось создать элемент интерфейса");
        return result;
    }

    void create() {
        dpi = GetDpiForWindow(hwnd);
        heading = control(L"STATIC", L"Аккаунты Codex", SS_NOPREFIX);
        activeLabel = control(L"STATIC", L"", SS_NOPREFIX | SS_ENDELLIPSIS);
        caption = control(L"STATIC", L"Сохранённые профили", SS_NOPREFIX);
        list = control(WC_LISTVIEWW, L"Сохранённые профили",
                       WS_TABSTOP | LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS | LVS_NOSORTHEADER,
                       0, WS_EX_CLIENTEDGE);
        ListView_SetExtendedListViewStyle(list, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER | LVS_EX_LABELTIP);
        LVCOLUMNW column{};
        column.mask = LVCF_TEXT | LVCF_WIDTH;
        column.cx = 300;
        column.pszText = const_cast<LPWSTR>(L"Аккаунт");
        ListView_InsertColumn(list, 0, &column);
        column.cx = 170;
        column.pszText = const_cast<LPWSTR>(L"Состояние");
        ListView_InsertColumn(list, 1, &column);
        column.cx = 142;
        column.mask |= LVCF_FMT;
        column.fmt = LVCFMT_CENTER;
        column.pszText = const_cast<LPWSTR>(L"5 часов");
        ListView_InsertColumn(list, 2, &column);
        column.pszText = const_cast<LPWSTR>(L"Неделя");
        ListView_InsertColumn(list, 3, &column);

        switchButton = control(L"BUTTON", L"&Переключить", BS_DEFPUSHBUTTON | WS_TABSTOP, activate);
        addButton = control(L"BUTTON", L"&Добавить аккаунт…", BS_PUSHBUTTON | WS_TABSTOP, add);
        saveButton = control(L"BUTTON", L"&Сохранить текущий", BS_PUSHBUTTON | WS_TABSTOP, save);
        removeButton = control(L"BUTTON", L"&Удалить", BS_PUSHBUTTON | WS_TABSTOP, remove);
        openButton = control(L"BUTTON", L"&Открыть Codex", BS_PUSHBUTTON | WS_TABSTOP, open);
        refreshButton = control(L"BUTTON", L"О&бновить лимиты", BS_PUSHBUTTON | WS_TABSTOP, refresh);
        updateButton = control(L"BUTTON", L"Обновить &программу", BS_PUSHBUTTON | WS_TABSTOP, update);
        cancelButton = control(L"BUTTON", L"О&тменить", BS_PUSHBUTTON | WS_TABSTOP, cancel);
        status = control(L"STATIC", L"", SS_NOPREFIX);
        fonts();

        icon = static_cast<HICON>(LoadImageW(instance, MAKEINTRESOURCEW(101), IMAGE_ICON, 32, 32, LR_DEFAULTCOLOR));
        smallIcon = static_cast<HICON>(LoadImageW(instance, MAKEINTRESOURCEW(101), IMAGE_ICON, 16, 16, LR_DEFAULTCOLOR));
        SendMessageW(hwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(icon));
        SendMessageW(hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(smallIcon));
        taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
        addTray();
        desktopInstalled = canOpenDesktop();
        store.cleanLogin();
        store.cleanQuota();
        reload();
        startQuota();
        SetTimer(hwnd, quotaScheduleTimer, 30 * 1000, nullptr);
    }

    void fonts() {
        const auto oldFont = font, oldHeading = headlineFont;
        NONCLIENTMETRICSW metrics{};
        metrics.cbSize = sizeof(metrics);
        if (SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof(metrics), &metrics, 0, dpi))
            font = CreateFontIndirectW(&metrics.lfMessageFont);
        else font = CreateFontW(-px(14), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0,
                                CLEARTYPE_QUALITY, 0, L"Segoe UI");
        headlineFont = CreateFontW(-px(28), 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0,
                                   CLEARTYPE_QUALITY, 0, L"Segoe UI");
        const auto apply = [](HWND control, HFONT value) {
            SendMessageW(control, WM_SETFONT, reinterpret_cast<WPARAM>(
                value ? value : GetStockObject(DEFAULT_GUI_FONT)), TRUE);
        };
        apply(heading, headlineFont);
        for (auto item : {activeLabel, caption, list, status, addButton, saveButton, switchButton,
                          removeButton, refreshButton, openButton, updateButton, cancelButton}) apply(item, font);
        if (oldFont) DeleteObject(oldFont);
        if (oldHeading) DeleteObject(oldHeading);
    }

    void layout() const {
        if (!list) return;
        RECT rect{};
        GetClientRect(hwnd, &rect);
        const int edge = px(24), gap = px(8), buttonHeight = px(36);
        const int w = rect.right - edge * 2;
        const int primary = px(140), secondary = px(160), small = px(104);
        const int y1 = rect.bottom - px(142), y2 = y1 + buttonHeight + gap;
        const auto move = [](HWND control, int x, int y, int width, int height) {
            SetWindowPos(control, nullptr, x, y, std::max(0, width), std::max(0, height),
                         SWP_NOZORDER | SWP_NOACTIVATE);
        };
        move(heading, edge, px(20), w, px(38));
        move(activeLabel, edge, px(64), w, px(24));
        move(caption, edge, px(106), w, px(22));
        move(list, edge, px(132), w, y1 - px(148));
        const int stateWidth = px(110), quotaWidth = px(142);
        ListView_SetColumnWidth(list, 0, std::max(px(150), w - stateWidth - quotaWidth * 2
            - GetSystemMetricsForDpi(SM_CXVSCROLL, dpi) - px(5)));
        ListView_SetColumnWidth(list, 1, stateWidth);
        ListView_SetColumnWidth(list, 2, quotaWidth);
        ListView_SetColumnWidth(list, 3, quotaWidth);
        move(switchButton, edge, y1, primary, buttonHeight);
        move(addButton, edge + primary + gap, y1, secondary, buttonHeight);
        move(saveButton, edge + primary + secondary + gap * 2, y1, secondary, buttonHeight);
        move(removeButton, edge + w - small, y1, small, buttonHeight);
        move(openButton, edge, y2, primary, buttonHeight);
        move(refreshButton, edge + primary + gap, y2, secondary, buttonHeight);
        move(updateButton, edge + primary + secondary + gap * 2, y2, secondary, buttonHeight);
        move(cancelButton, edge + w - small, y2, small, buttonHeight);
        move(status, edge, y2 + buttonHeight + px(12), w, px(40));
    }

    int selected() const { return ListView_GetNextItem(list, -1, LVNI_SELECTED); }

    bool isCurrent(const Profile& profile) const { return current && *current == profile.who; }

    void buttons() const {
        const auto index = selected();
        const bool hasSelection = index >= 0 && static_cast<size_t>(index) < profiles.size();
        EnableWindow(switchButton, !busy() && canSwitch && hasSelection && !isCurrent(profiles[index]));
        EnableWindow(addButton, !busy());
        EnableWindow(saveButton, !busy() && canReadCurrent);
        EnableWindow(removeButton, !busy() && hasSelection);
        EnableWindow(refreshButton, !busy() && !quotaRefresh && !profiles.empty());
        EnableWindow(openButton, !busy() && desktopInstalled);
        EnableWindow(updateButton, !busy() && !updateCheck.valid() && !updateDownload.valid());
        ShowWindow(cancelButton, busy() ? SW_SHOWNA : SW_HIDE);
        EnableWindow(cancelButton, busy());
    }

    void setStatus(const std::wstring& value) const {
        SetWindowTextW(status, value.c_str());
        NotifyWinEvent(EVENT_OBJECT_NAMECHANGE, status, OBJID_CLIENT, CHILDID_SELF);
    }

    void paintQuotas() const {
        bool stale = false, missing = false;
        const auto now = static_cast<int64_t>(std::time(nullptr));
        for (size_t i = 0; i < profiles.size(); ++i) {
            const auto entry = quotas.find(profiles[i].file);
            const auto value = entry == quotas.end() ? QuotaDisplay{} : entry->second;
            auto five = value.text(false, now);
            auto week = value.text(true, now);
            ListView_SetItemText(list, static_cast<int>(i), 2, five.data());
            ListView_SetItemText(list, static_cast<int>(i), 3, week.data());
            stale |= value.failed && (value.limits.fiveHours || value.limits.week);
            missing |= !(value.limits.fiveHours && value.limits.week);
        }
        const wchar_t* note = quotaRefresh ? L"  ·  обновляем лимиты…" :
            stale ? L"  ·  * данные прошлого обновления" :
            !profiles.empty() && quotaExecutable.empty() ? L"  ·  для лимитов нужен Codex CLI" :
            missing ? L"  ·  — нет данных" : L"";
        SetWindowTextW(caption, (std::wstring(L"Сохранённые профили") + note).c_str());
    }

    void collectQuota() {
        if (!quotaRefresh) return;
        const bool finished = quotaRefresh->finished();
        const auto results = quotaRefresh->take();
        for (const auto& result : results) {
            auto& item = quotas[result.file];
            item.pending = false;
            item.failed = !result.limits;
            if (result.limits) item.limits = *result.limits;
        }
        if (finished) {
            quotaRefresh.reset();
            KillTimer(hwnd, quotaResultsTimer);
            buttons();
        }
        if (finished || !results.empty()) paintQuotas();
    }

    void stopQuota() {
        if (!quotaRefresh) return;
        collectQuota();
        quotaRefresh.reset();
        KillTimer(hwnd, quotaResultsTimer);
        for (auto& [file, value] : quotas) value.pending = false;
        paintQuotas();
        buttons();
    }

    void startQuota(bool manual = false) {
        if (busy() || quotaRefresh || profiles.empty()) return;
        nextQuota = GetTickCount64() + quotaInterval;
        if (quotaExecutable.empty()) quotaExecutable = manual ? chooseCodex(hwnd) : findCodex();
        if (quotaExecutable.empty()) {
            paintQuotas();
            return;
        }
        if (!SetTimer(hwnd, quotaResultsTimer, 150, nullptr)) return;
        try {
            quotaRefresh = std::make_unique<QuotaRefresh>(store, quotaExecutable, profiles);
        } catch (...) {
            KillTimer(hwnd, quotaResultsTimer);
            throw;
        }
        for (const auto& profile : profiles) quotas[profile.file].pending = true;
        paintQuotas();
        buttons();
    }

    void reload(const std::wstring& notice = {}, const fs::path& select = {}) {
        const auto index = selected();
        const auto keep = !select.empty() ? select :
            index >= 0 && static_cast<size_t>(index) < profiles.size() ? profiles[index].file : fs::path{};
        auto accounts = store.list();
        desktopInstalled = canOpenDesktop();
        current.reset();
        canReadCurrent = false;
        canSwitch = false;
        std::wstring issue;
        try {
            current = store.active();
            canReadCurrent = current.has_value();
            canSwitch = true;
        } catch (const Failure& error) {
            issue = error.message;
        }
        profiles = std::move(accounts.saved);
        std::erase_if(quotas, [this](const auto& entry) {
            return std::none_of(profiles.begin(), profiles.end(), [&entry](const Profile& profile) {
                return profile.file == entry.first;
            });
        });
        rebuilding = true;
        SendMessageW(list, WM_SETREDRAW, FALSE, 0);
        ListView_DeleteAllItems(list);
        int selectedRow = -1;
        for (size_t i = 0; i < profiles.size(); ++i) {
            const auto& item = profiles[i];
            auto name = item.who.display;
            const auto duplicates = std::count_if(profiles.begin(), profiles.end(), [&name](const Profile& candidate) {
                return candidate.who.display == name;
            });
            if (duplicates > 1) {
                auto tag = wide(item.who.workspace);
                if (tag.size() > 8) tag.erase(0, tag.size() - 8);
                name += L"  ·  " + tag;
            }
            LVITEMW row{};
            row.mask = LVIF_TEXT;
            row.iItem = static_cast<int>(i);
            row.pszText = name.data();
            const auto rowIndex = ListView_InsertItem(list, &row);
            if (rowIndex < 0) continue;
            ListView_SetItemText(list, rowIndex, 1, const_cast<LPWSTR>(isCurrent(item) ? L"Активен" : L"Сохранён"));
            if (item.file == keep) selectedRow = rowIndex;
        }
        SendMessageW(list, WM_SETREDRAW, TRUE, 0);
        if (selectedRow < 0 && !profiles.empty()) selectedRow = 0;
        if (selectedRow >= 0) {
            ListView_SetItemState(list, selectedRow, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
            ListView_SetSelectionMark(list, selectedRow);
            ListView_EnsureVisible(list, selectedRow, FALSE);
        }
        paintQuotas();
        InvalidateRect(list, nullptr, TRUE);
        rebuilding = false;
        SetWindowTextW(activeLabel, current ? (L"Активный вход: " + current->display).c_str() :
            issue.empty() ? L"Активный вход: отсутствует" : L"Активный вход: недоступен");
        if (!issue.empty()) setStatus(issue);
        else if (!notice.empty()) setStatus(notice);
        else if (accounts.unreadable > 0) setStatus(L"Не удалось открыть профили: " + std::to_wstring(accounts.unreadable) + L".");
        else if (profiles.empty()) setStatus(L"Добавьте аккаунт через браузер или сохраните текущий вход.");
        else setStatus(L"Локальная история Codex общая для всех аккаунтов.");
        buttons();
    }

    void addTray() {
        if (!smallIcon) return;
        NOTIFYICONDATAW data{};
        data.cbSize = sizeof(data);
        data.hWnd = hwnd;
        data.uID = 1;
        data.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP | NIF_SHOWTIP;
        data.uCallbackMessage = trayMessage;
        data.hIcon = smallIcon;
        wcscpy_s(data.szTip, title);
        inTray = Shell_NotifyIconW(NIM_ADD, &data);
        if (inTray) {
            data.uVersion = NOTIFYICON_VERSION_4;
            Shell_NotifyIconW(NIM_SETVERSION, &data);
        } else if (hiddenForTray) {
            showMain();
        }
    }

    void deleteTray() const {
        NOTIFYICONDATAW data{};
        data.cbSize = sizeof(data);
        data.hWnd = hwnd;
        data.uID = 1;
        if (inTray) Shell_NotifyIconW(NIM_DELETE, &data);
    }

    void showMain() {
        hiddenForTray = false;
        ShowWindow(hwnd, IsIconic(hwnd) ? SW_RESTORE : SW_SHOW);
        SetForegroundWindow(hwnd);
        if (GetTickCount64() >= nextQuota) startQuota();
        else paintQuotas();
    }

    void trayMenu(WPARAM coordinates) {
        const auto menu = CreatePopupMenu();
        if (!menu) return;
        AppendMenuW(menu, MF_STRING, show, L"Показать аккаунты");
        SetMenuDefaultItem(menu, show, FALSE);
        if (desktopInstalled)
            AppendMenuW(menu, MF_STRING | (busy() ? MF_GRAYED : 0), open, L"Открыть Codex");
        if (!busy() && canSwitch && !profiles.empty()) {
            AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
            const auto count = std::min(profiles.size(), trayAccountLimit);
            for (size_t i = 0; i < count; ++i) {
                std::wstring name;
                for (const auto ch : profiles[i].who.display) {
                    if (ch == L'&') name += L'&';
                    name += ch;
                }
                if (const auto entry = quotas.find(profiles[i].file); entry != quotas.end()) {
                    const auto& value = entry->second;
                    if (value.limits.fiveHours || value.limits.week)
                        name += L"  ·  5 ч " + value.text(false, std::time(nullptr))
                            + L"  /  нед. " + value.text(true, std::time(nullptr));
                }
                const auto flags = MF_STRING | (isCurrent(profiles[i]) ? MF_CHECKED | MF_GRAYED : 0);
                AppendMenuW(menu, flags, trayAccount + i, name.c_str());
            }
        }
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, quit, L"Выход");
        SetForegroundWindow(hwnd);
        const auto action = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON,
            GET_X_LPARAM(coordinates), GET_Y_LPARAM(coordinates), 0, hwnd, nullptr);
        DestroyMenu(menu);
        PostMessageW(hwnd, WM_NULL, 0, 0);
        if (action >= trayAccount && static_cast<size_t>(action - trayAccount) < profiles.size()) {
            showMain();
            startSwitch(profiles[action - trayAccount]);
        } else if (action) dispatch(action);
    }

    void startLogin() {
        const auto executable = chooseCodex(hwnd);
        if (executable.empty()) return;
        stopQuota();
        quotaExecutable = executable;
        try {
            login = launchLogin(executable, store.loginHome());
        } catch (...) {
            store.cleanLogin();
            throw;
        }
        deadline = GetTickCount64() + 10 * 60 * 1000;
        if (!SetTimer(hwnd, operationTimer, 250, nullptr)) {
            stopLogin();
            throw Failure{L"Не удалось начать ожидание входа."};
        }
        setStatus(L"Завершите вход в браузере. Текущий аккаунт Codex остаётся активным.");
        buttons();
        SetFocus(cancelButton);
    }

    void stopLogin() {
        if (login) {
            if (WaitForSingleObject(login.process.value, 0) != WAIT_OBJECT_0) {
                if (!TerminateProcess(login.process.value, ERROR_CANCELLED) && WaitForSingleObject(login.process.value, 0) != WAIT_OBJECT_0)
                    winError(L"Не удалось отменить вход");
                if (WaitForSingleObject(login.process.value, 2000) != WAIT_OBJECT_0)
                    throw Failure{L"Codex ещё завершает вход. Повторите отмену."};
            }
            login.reset();
        }
        store.cleanLogin();
    }

    void switchNow(const Profile& profile, bool reopen) {
        store.switchTo(profile);
        reload(L"Аккаунт переключён.", profile.file);
        if (IsWindowVisible(hwnd)) startQuota();
        if (!reopen) return;
        try {
            openDesktop();
        } catch (const Failure&) {
            setStatus(L"Аккаунт переключён. Запустите Codex Desktop вручную.");
        }
    }

    void startSwitch(const Profile& profile) {
        if (store.alreadyActive(profile)) {
            reload(L"Этот аккаунт уже активен.", profile.file);
            return;
        }
        stopQuota();
        const auto running = findSessions();
        if (running.empty()) {
            switchNow(profile, false);
            return;
        }
        auto prompt = L"Переключить на " + profile.who.display +
            L"?\n\nОставшиеся процессы Codex, включая CLI и расширения IDE, будут завершены принудительно. "
            L"Активные задачи могут прерваться.";
        if (!running.desktop.empty())
            prompt += L"\n\nCodex Desktop закроется и откроется после переключения.";
        if (MessageBoxW(hwnd, prompt.c_str(), title, MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) != IDYES) {
            if (IsWindowVisible(hwnd)) startQuota();
            return;
        }
        pendingSwitch = profile;
        reopenDesktop = !running.desktop.empty();
        forceAfter = GetTickCount64() + (reopenDesktop ? 4000 : 0);
        deadline = forceAfter + 5000;
        if (!SetTimer(hwnd, operationTimer, 250, nullptr)) {
            pendingSwitch.reset();
            throw Failure{L"Не удалось начать ожидание завершения Codex."};
        }
        requestDesktopClose(running.desktop);
        setStatus(L"Завершение процессов Codex…");
        buttons();
        SetFocus(cancelButton);
    }

    void startUpdate() {
        if (updateCheck.valid() || updateDownload.valid() || busy()) return;
        if (!SetTimer(hwnd, updateTimer, 150, nullptr)) winError(L"Не удалось начать проверку обновлений");
        try {
            updateCheck = std::async(std::launch::async, checkUpdate);
        } catch (...) {
            KillTimer(hwnd, updateTimer);
            throw;
        }
        setStatus(L"Проверяем последнюю версию на GitHub…");
        buttons();
    }

    void collectUpdate() {
        using namespace std::chrono_literals;
        if (busy()) return;
        if (updateCheck.valid() && updateCheck.wait_for(0ms) == std::future_status::ready) {
            KillTimer(hwnd, updateTimer);
            setStatus(L"Проверка обновлений завершена.");
            const auto release = updateCheck.get();
            if (!release) {
                setStatus(L"Обновлений для версии " + std::wstring(appVersion) + L" пока нет.");
                buttons();
                return;
            }
            const auto prompt = L"Доступна версия " + release->tag + L". Скачать и перезапустить переключатель?";
            if (MessageBoxW(hwnd, prompt.c_str(), title, MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) != IDYES) {
                setStatus(L"Обновление отложено.");
                buttons();
                return;
            }
            if (!SetTimer(hwnd, updateTimer, 150, nullptr)) winError(L"Не удалось начать загрузку обновления");
            try {
                updateDownload = std::async(std::launch::async, downloadUpdate, store, *release);
            } catch (...) {
                KillTimer(hwnd, updateTimer);
                throw;
            }
            setStatus(L"Скачиваем обновление и проверяем SHA-256…");
            buttons();
        } else if (updateDownload.valid() && updateDownload.wait_for(0ms) == std::future_status::ready) {
            KillTimer(hwnd, updateTimer);
            setStatus(L"Загрузка обновления завершена.");
            const auto executable = updateDownload.get();
            stopQuota();
            launchUpdate(executable);
            DestroyWindow(hwnd);
        }
    }

    void dispatch(int action) {
        if (action == show) { showMain(); return; }
        if (action == cancel) {
            if (login) stopLogin();
            pendingSwitch.reset();
            KillTimer(hwnd, operationTimer);
            reload(L"Операция отменена.");
            if (IsWindowVisible(hwnd)) startQuota();
            SetFocus(list);
            return;
        }
        if (action == quit) {
            if (busy() && MessageBoxW(hwnd, L"Отменить операцию и выйти?", title,
                                      MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) != IDYES) return;
            if (login) stopLogin();
            DestroyWindow(hwnd);
            return;
        }
        if (busy()) return;
        const int index = selected();
        if (action == update) startUpdate();
        if (action == refresh && !quotaRefresh) {
            reload();
            startQuota(true);
        }
        if (action == open && desktopInstalled) openDesktop();
        if (action == add) startLogin();
        if (action == save && canReadCurrent) {
            stopQuota();
            store.saveCurrent();
            reload(L"Текущий аккаунт сохранён.");
            startQuota();
        }
        if ((action == activate || action == remove) && index >= 0 && static_cast<size_t>(index) < profiles.size()) {
            const auto item = profiles[index];
            if (action == activate && canSwitch) startSwitch(item);
            if (action == remove && MessageBoxW(hwnd, (L"Удалить сохранённую копию для " + item.who.display + L"?").c_str(),
                                              title, MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) == IDYES) {
                stopQuota();
                store.remove(item);
                reload(L"Сохранённый профиль удалён.");
                startQuota();
            }
        }
    }

    void tick() {
        if (login) {
            const auto waiting = WaitForSingleObject(login.process.value, 0);
            if (waiting == WAIT_TIMEOUT && GetTickCount64() < deadline) return;
            if (waiting != WAIT_OBJECT_0) {
                dispatch(cancel);
                setStatus(L"Вход не завершился за отведённое время. Попробуйте ещё раз.");
                return;
            }
            DWORD exit = 1;
            GetExitCodeProcess(login.process.value, &exit);
            login.reset();
            KillTimer(hwnd, operationTimer);
            try {
                if (exit) throw Failure{L"Codex не завершил вход. Проверьте браузер и попробуйте ещё раз."};
                store.finishLogin();
            } catch (...) {
                store.cleanLogin();
                buttons();
                throw;
            }
            store.cleanLogin();
            reload(L"Новый аккаунт сохранён. Выберите его и нажмите «Переключить».");
            if (IsWindowVisible(hwnd)) startQuota();
            SetFocus(list);
        } else if (pendingSwitch) {
            const auto running = findSessions();
            const auto now = GetTickCount64();
            if (!running.empty() && now < deadline) {
                if (now >= forceAfter) running.terminateRemaining();
                return;
            }
            const auto target = *pendingSwitch;
            pendingSwitch.reset();
            KillTimer(hwnd, operationTimer);
            buttons();
            SetFocus(list);
            if (!running.empty())
                throw Failure{L"Не удалось завершить все процессы Codex. Проверьте права доступа и автозапуск расширений IDE. Аккаунт не изменён."};
            switchNow(target, reopenDesktop);
        }
    }
};

LRESULT CALLBACK procedure(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* app = reinterpret_cast<Window*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        app = static_cast<Window*>(reinterpret_cast<CREATESTRUCTW*>(lParam)->lpCreateParams);
        app->hwnd = hwnd;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(app));
    }
    if (!app) return DefWindowProcW(hwnd, msg, wParam, lParam);
    try {
        if (msg == app->taskbarCreated && app->taskbarCreated) { app->addTray(); return 0; }
        switch (msg) {
        case WM_CREATE: app->create(); return 0;
        case WM_SIZE: app->layout(); return 0;
        case WM_GETMINMAXINFO: {
            auto* minmax = reinterpret_cast<MINMAXINFO*>(lParam);
            minmax->ptMinTrackSize = {app->px(668), app->px(444)};
            return 0;
        }
        case WM_DPICHANGED: {
            app->dpi = HIWORD(wParam);
            app->fonts();
            const auto& bounds = *reinterpret_cast<RECT*>(lParam);
            SetWindowPos(hwnd, nullptr, bounds.left, bounds.top, bounds.right - bounds.left, bounds.bottom - bounds.top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
            return 0;
        }
        case WM_SETTINGCHANGE:
            if (app->list) { app->fonts(); app->layout(); }
            break;
        case WM_COMMAND:
            app->dispatch(LOWORD(wParam));
            return 0;
        case WM_NOTIFY: {
            const auto& event = *reinterpret_cast<NMHDR*>(lParam);
            if (event.hwndFrom == app->list && !app->rebuilding) {
                if (event.code == LVN_ITEMCHANGED) app->buttons();
                if (event.code == NM_DBLCLK || event.code == NM_RETURN)
                    if (IsWindowEnabled(app->switchButton)) app->dispatch(activate);
            }
            break;
        }
        case WM_TIMER:
            if (wParam == operationTimer) app->tick();
            if (wParam == quotaResultsTimer) app->collectQuota();
            if (wParam == updateTimer) app->collectUpdate();
            if (wParam == quotaScheduleTimer && IsWindowVisible(hwnd) && !IsIconic(hwnd)) {
                if (GetTickCount64() >= app->nextQuota) app->startQuota();
                else app->paintQuotas();
            }
            return 0;
        case showWindowMessage:
            app->showMain();
            return 0;
        case trayMessage:
            if (LOWORD(lParam) == WM_CONTEXTMENU) app->trayMenu(wParam);
            if (LOWORD(lParam) == NIN_SELECT || LOWORD(lParam) == NIN_KEYSELECT) app->showMain();
            return 0;
        case WM_CLOSE:
            if (app->inTray) {
                app->hiddenForTray = true;
                ShowWindow(hwnd, SW_HIDE);
            } else app->dispatch(quit);
            return 0;
        case WM_QUERYENDSESSION:
            return TRUE;
        case WM_ENDSESSION:
            if (wParam && app->login) app->login.reset();
            return 0;
        case WM_DESTROY:
            app->stopQuota();
            app->deleteTray();
            PostQuitMessage(0);
            return 0;
        }
    } catch (const Failure& error) {
        message(hwnd, error.message);
        if (app->status) app->buttons();
        return msg == WM_CREATE ? -1 : 0;
    } catch (const std::exception&) {
        message(hwnd, L"Не удалось завершить операцию. Проверьте доступ к папкам Codex.");
        if (app->status) app->buttons();
        return msg == WM_CREATE ? -1 : 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

} // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR arguments, int showCommand) {
    try {
        if (completeUpdate(arguments)) return 0;
        Handle mutex(CreateMutexW(nullptr, FALSE, instanceName));
        if (!mutex) winError(L"Не удалось запустить CZ Codex Switch");
        if (GetLastError() == ERROR_ALREADY_EXISTS) {
            if (const auto other = FindWindowW(windowClass, nullptr)) {
                DWORD pid = 0;
                GetWindowThreadProcessId(other, &pid);
                AllowSetForegroundWindow(pid);
                PostMessageW(other, showWindowMessage, 0, 0);
            }
            return 0;
        }
        const auto com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        if (FAILED(com)) throw Failure{L"Не удалось инициализировать интерфейс Windows."};
        INITCOMMONCONTROLSEX init{sizeof(init), ICC_LISTVIEW_CLASSES | ICC_STANDARD_CLASSES};
        if (!InitCommonControlsEx(&init)) winError(L"Не удалось инициализировать элементы Windows");
        const auto configured = env(L"CODEX_HOME");
        const auto home = configured.empty() ? knownFolder(FOLDERID_Profile) / L".codex" : fs::path(configured);
        const auto configuredData = env(L"CZ_CODEX_SWITCH_DATA_HOME");
        const auto data = configuredData.empty() ? knownFolder(FOLDERID_LocalAppData) / L"CZ Codex Switch"
                                                     : fs::path(configuredData);
        Window app(instance, home, data);
        WNDCLASSEXW klass{};
        klass.cbSize = sizeof(klass);
        klass.lpfnWndProc = procedure;
        klass.hInstance = instance;
        klass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        klass.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BTNFACE + 1);
        klass.lpszClassName = windowClass;
        if (!RegisterClassExW(&klass)) winError(L"Не удалось зарегистрировать главное окно");
        const auto scale = GetDpiForSystem();
        const auto hwnd = CreateWindowExW(WS_EX_CONTROLPARENT, windowClass, title, WS_OVERLAPPEDWINDOW,
            CW_USEDEFAULT, CW_USEDEFAULT, MulDiv(700, scale, 96), MulDiv(498, scale, 96),
            nullptr, nullptr, instance, &app);
        if (!hwnd) return 1;
        ShowWindow(hwnd, showCommand);
        SetFocus(app.list);
        MSG msg{};
        BOOL result;
        while ((result = GetMessageW(&msg, nullptr, 0, 0)) > 0) {
            if (!IsDialogMessageW(hwnd, &msg)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
        }
        CoUninitialize();
        return result < 0 ? 1 : static_cast<int>(msg.wParam);
    } catch (const Failure& error) {
        message(nullptr, error.message);
    } catch (const std::exception&) {
        message(nullptr, L"Не удалось открыть папку профилей.");
    }
    return 1;
}
