#include "quota.h"
#include "platform.h"
#include "picojson.h"
#include <algorithm>
#include <cmath>
#include <fstream>
#include <string_view>

namespace {

struct RpcClosed {};
struct RpcError {};
struct Cancelled {};

const picojson::value& member(const picojson::value& json, const std::string& field) {
    static const picojson::value none;
    return json.is<picojson::object>() ? json.get(field) : none;
}

std::optional<double> number(const picojson::value& json) {
    if (!json.is<double>() || !std::isfinite(json.get<double>())) return std::nullopt;
    return json.get<double>();
}

std::optional<QuotaLimits> quotaLimits(const picojson::value& result) {
    const auto& codex = member(member(result, "rateLimitsByLimitId"), "codex");
    const auto& bucket = codex.is<picojson::object>() ? codex : member(result, "rateLimits");
    const auto& id = member(bucket, "limitId");
    if (id.is<std::string>() && id.get<std::string>() != "codex") return std::nullopt;
    QuotaLimits limits;
    double longestWeek = 0;
    for (const auto* key : {"primary", "secondary"}) {
        const auto& window = member(bucket, key);
        const auto used = number(member(window, "usedPercent"));
        auto duration = number(member(window, "windowDurationMins"));
        if (!duration) duration = number(member(window, "durationMinutes"));
        if (!duration || !used) continue;
        const auto left = static_cast<int>(std::lround(std::clamp(100.0 - *used, 0.0, 100.0)));
        const auto reset = number(member(window, "resetsAt"));
        const auto timestamp = reset && *reset > 0 && *reset <= 253402300799.0
            ? std::optional(static_cast<int64_t>(*reset)) : std::nullopt;
        const QuotaWindow quota{left, timestamp};
        if (*duration == 5 * 60) limits.fiveHours = quota;
        if (*duration >= 6 * 24 * 60 && *duration <= 8 * 24 * 60 && *duration > longestWeek) {
            limits.week = quota;
            longestWeek = *duration;
        }
    }
    if (!limits.fiveHours && !limits.week) return std::nullopt;
    return limits;
}

class Rpc {
public:
    Rpc(const fs::path& executable, const fs::path& home, bool useCatalog,
        const std::atomic<bool>& stop, ULONGLONG deadline)
        : server_(launchQuotaServer(executable, home, useCatalog)), stop_(stop), deadline_(deadline) {}

    ~Rpc() {
        server_.input.reset();
        if (WaitForSingleObject(server_.child.process.value, 200) != WAIT_OBJECT_0) {
            server_.child.job.reset();
            WaitForSingleObject(server_.child.process.value, 1500);
        }
    }

    void send(std::string_view request) const {
        DWORD sent = 0;
        if (stop_) throw Cancelled{};
        if (!WriteFile(server_.input.value, request.data(), static_cast<DWORD>(request.size()), &sent, nullptr)
            || sent != request.size()) throw RpcClosed{};
    }

    picojson::value response(int expectedId) {
        while (!stop_ && GetTickCount64() < deadline_) {
            if (const auto end = pending_.find('\n'); end != std::string::npos) {
                std::string line = pending_.substr(0, end);
                pending_.erase(0, end + 1);
                picojson::value value;
                if (!picojson::parse(value, line).empty()) throw RpcError{};
                const auto id = number(member(value, "id"));
                if (!id || *id != expectedId) continue;
                if (!member(value, "error").is<picojson::null>()) throw RpcError{};
                const auto& result = member(value, "result");
                if (!result.is<picojson::object>()) throw RpcError{};
                return result;
            }
            DWORD available = 0;
            if (!PeekNamedPipe(server_.output.value, nullptr, 0, nullptr, &available, nullptr))
                throw RpcClosed{};
            if (!available) {
                // The pipe can still receive buffered output just before the child exits.
                Sleep(25);
                continue;
            }
            char buffer[4096];
            DWORD count = 0;
            if (!ReadFile(server_.output.value, buffer, std::min<DWORD>(available, sizeof(buffer)), &count, nullptr))
                throw RpcClosed{};
            pending_.append(buffer, count);
            if (pending_.size() > 1024 * 1024) throw RpcError{};
        }
        throw Cancelled{};
    }

private:
    QuotaServer server_;
    const std::atomic<bool>& stop_;
    const ULONGLONG deadline_;
    std::string pending_;
};

bool writeCatalog(const fs::path& home) {
    std::ofstream out(home / L"quota-models.json", std::ios::binary);
    out << R"({"models":[{"slug":"quota-only","display_name":"Quota only","base_instructions":"",
        "description":"Local model catalog for account quota requests","supported_reasoning_levels":[],
        "shell_type":"disabled","visibility":"hide","supported_in_api":false,"priority":0,
        "supports_reasoning_summaries":false,"support_verbosity":false,
        "truncation_policy":{"mode":"tokens","limit":1},"supports_parallel_tool_calls":false,
        "experimental_supported_tools":[]}]})";
    out.close();
    return bool(out);
}

std::optional<QuotaLimits> requestQuota(const fs::path& executable, const fs::path& home, bool& useCatalog,
                                       const std::atomic<bool>& stop) {
    const auto deadline = GetTickCount64() + 20000;
    const auto request = [&](bool catalog) -> std::optional<QuotaLimits> {
        Rpc rpc(executable, home, catalog, stop, deadline);
        try {
            rpc.send(R"({"id":1,"method":"initialize","params":{"clientInfo":{"name":"cz_codex_switch","title":"CZ Codex Switch","version":"1.2.0"}}})" "\n");
            rpc.response(1);
        } catch (const RpcError&) {
            throw RpcClosed{};
        }
        rpc.send(R"({"method":"initialized"})" "\n");
        rpc.send(R"({"id":2,"method":"account/rateLimits/read"})" "\n");
        return quotaLimits(rpc.response(2));
    };

    if (useCatalog && writeCatalog(home)) {
        try {
            return request(true);
        } catch (const RpcClosed&) {
            // Older or newer CLI versions may reject the optional local model catalog.
            if (stop) throw Cancelled{};
            useCatalog = false;
        }
    }
    return request(false);
}

std::optional<QuotaLimits> readQuota(const Store& store, const fs::path& executable, const Profile& profile,
                                    bool& useCatalog, const std::atomic<bool>& stop) {
    std::optional<QuotaLimits> result;
    try {
        const auto stage = store.stageQuota(profile);
        try {
            if (!stop) result = requestQuota(executable, stage.home, useCatalog, stop);
        } catch (...) {
            // A request may fail after the CLI has refreshed and saved the inactive login.
        }
        store.finishQuota(profile, stage);
    } catch (...) {
        result.reset();
    }
    try { store.cleanQuota(); } catch (...) {}
    return result;
}

} // namespace

std::wstring formatQuotaReset(int64_t resetsAt, int64_t now) {
    if (resetsAt <= now) return L"сброс";
    const auto minutes = (resetsAt - now + 59) / 60;
    const auto days = minutes / (24 * 60);
    const auto hours = minutes / 60 % 24;
    if (days) return std::to_wstring(days) + L" д " + std::to_wstring(hours) + L" ч";
    const auto remainder = std::to_wstring(minutes % 60) + L" мин";
    return hours ? std::to_wstring(hours) + L" ч " + remainder : remainder;
}

QuotaRefresh::QuotaRefresh(Store store, fs::path executable, std::vector<Profile> profiles)
    : worker_([this, store = std::move(store), executable = std::move(executable), profiles = std::move(profiles)] {
        bool useCatalog = true;
        for (const auto& profile : profiles) {
            if (stop_) break;
            auto limits = readQuota(store, executable, profile, useCatalog, stop_);
            std::lock_guard lock(mutex_);
            if (!stop_) ready_.push_back({profile.file, std::move(limits)});
        }
        finished_ = true;
    }) {}

QuotaRefresh::~QuotaRefresh() {
    stop_ = true;
    worker_.join();
}

std::vector<QuotaResult> QuotaRefresh::take() {
    std::lock_guard lock(mutex_);
    std::vector<QuotaResult> result;
    result.swap(ready_);
    return result;
}
