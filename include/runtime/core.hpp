#pragma once
#include <array>
#include <chrono>
#include <compare>
#include <cstdint>
#include <expected>
#include <functional>
#include <optional>
#include <queue>
#include <set>
#include <string>
#include <vector>

namespace runtime {
using Id = std::int64_t;
using MonoTime = std::chrono::steady_clock::time_point;
struct SimTime {
    std::uint64_t seconds;
};
struct AgentControlBlock {
    Id row;
    std::uint64_t generation;
    SimTime next;
    double service;
    double weight;
};
struct Random {
    std::uint64_t state;
    std::uint64_t next();
    double uniform();
    double exponential();
};
class Fenwick {
    std::vector<double> tree, values;

  public:
    explicit Fenwick(std::size_t n);
    void set(std::size_t i, double value);
    double total() const;
    std::size_t pick(double mass) const;
};
enum class Density { independent, fixed, shuffle };
struct ClockState {
    Random stream;
    double hazard;
    std::uint64_t draws;
};
class Activation {
    Density mode;
    double mean, baseline;
    Fenwick active;
    std::vector<double> weights;
    ClockState state;

  public:
    Activation(std::vector<double> weights, Density mode, double mean, double baseline,
               ClockState checkpoint);
    void update(std::size_t i, double weight);
    double rate() const;
    double until() const;
    std::size_t draw();
    ClockState checkpoint() const {
        return state;
    }
    void restore_epoch(const std::vector<Id> &ids, std::set<Id> &used);
    // Intervals are piecewise constant. Advance before changing weights.
    void advance(double seconds, const std::function<void(double, std::size_t)> &emit);
};
struct Timer {
    std::uint64_t due;
    Id id;
    std::uint64_t generation;
    auto operator<=>(const Timer &) const = default;
};
class TimerWheel {
    using Bucket = std::vector<Timer>;
    std::array<Bucket, 1024> buckets;
    std::priority_queue<Timer, Bucket, std::greater<>> overflow;
    std::uint64_t tick{};
    void place(Timer timer);

  public:
    explicit TimerWheel(SimTime now = {}) : tick(now.seconds) {}
    void schedule(Timer t);
    // Generation checks implement lazy cancellation at the owner.
    std::vector<Timer> advance(SimTime now);
};
constexpr int pools = 6;
using Shares = std::array<int, pools>;
struct Work {
    Id id;
    int pool;
    double vruntime;
    std::int64_t deadline;
    int cost = 1;
};
struct Account {
    int cursor{};
    std::array<double, pools> deficit{};
    bool replenished{};
    bool borrowed{};
};
class Scheduler {
    struct Later {
        bool operator()(const Work &a, const Work &b) const;
    };
    std::array<std::priority_queue<Work, std::vector<Work>, Later>, pools> queues;
    Shares shares;
    Account balance;
    std::size_t count{};

  public:
    explicit Scheduler(Shares shares, Account initial = {});
    void enqueue(Work w);
    std::size_t size() const {
        return count;
    }
    Account account() const {
        return balance;
    }
    std::optional<Work> dispatch(bool background = true);
    void settle(int pool, double estimated, double actual);
};
struct Controller {
    int target, high, low, cut, recover, high_windows, low_windows;
    double limit = 1;
    int hot{}, cold{};
    void sample(double utilization);
};
struct Bucket {
    double balance;
    std::int64_t as_of_ms;
    // Return a tentative debit. The caller commits all dimensions together.
    std::optional<Bucket> debit(std::int64_t now, double capacity, double period_ms,
                                double units) const;
};
struct Capability {
    int input, output;
    bool enabled, external;
};
enum class RouteError { unauthorized, capacity };
std::expected<int, RouteError> route(int minimum, int input, int output, bool consent,
                                     const std::array<Capability, 3> &models);
bool affordable(std::int64_t limit, std::int64_t spent, std::int64_t reserve);
} // namespace runtime
