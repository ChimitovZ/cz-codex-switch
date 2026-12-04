#pragma once
#include "store.h"
#include <atomic>
#include <cstdint>
#include <mutex>
#include <thread>

struct QuotaWindow {
    int remaining;
    std::optional<int64_t> resetsAt;
};
struct QuotaLimits {
    std::optional<QuotaWindow> fiveHours;
    std::optional<QuotaWindow> week;
};

std::wstring formatQuotaReset(int64_t resetsAt, int64_t now);
struct QuotaResult {
    fs::path file;
    std::optional<QuotaLimits> limits;
};

class QuotaRefresh {
public:
    QuotaRefresh(Store store, fs::path executable, std::vector<Profile> profiles);
    ~QuotaRefresh();
    bool finished() const { return finished_; }
    std::vector<QuotaResult> take();

private:
    std::atomic<bool> stop_{false};
    std::atomic<bool> finished_{false};
    std::mutex mutex_;
    std::vector<QuotaResult> ready_;
    std::thread worker_;
};
