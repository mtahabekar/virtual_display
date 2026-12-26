#pragma once
#include <atomic>
#include <chrono>
#include <cstdint>
namespace quest {
// Detects a worker stuck inside a driver call, which can neither throw nor be
// joined. The worker extends its deadline; another thread checks it.
class Watchdog {
public:
    using Clock = std::chrono::steady_clock; // does not advance during suspend
    void expect(std::chrono::milliseconds within, Clock::time_point now = Clock::now()) {
        deadline = (now + within).time_since_epoch().count();
    }
    void finish() { deadline = 0; }
    bool expired(Clock::time_point now = Clock::now()) const {
        const auto limit = deadline.load();
        return limit && now.time_since_epoch().count() > limit;
    }
private:
    std::atomic<Clock::rep> deadline{0};
};
}
