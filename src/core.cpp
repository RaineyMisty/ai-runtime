#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>
#include <runtime/core.hpp>
#include <stdexcept>
#include <tuple>
#include <utility>

namespace runtime {
std::uint64_t Random::next() {
    auto z = (state += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}
double Random::uniform() {
    return static_cast<double>(next() >> 11) * 0x1.0p-53;
}
double Random::exponential() {
    return -std::log1p(-std::max(uniform(), 0x1.0p-53));
}

Fenwick::Fenwick(std::size_t n) : tree(n + 1), values(n) {}
void Fenwick::set(std::size_t i, double v) {
    if (!std::isfinite(v) || v < 0)
        throw std::invalid_argument("weight");
    auto delta = v - values.at(i);
    values[i] = v;
    for (++i; i < tree.size(); i += i & -i)
        tree[i] += delta;
}
double Fenwick::total() const {
    double sum = 0;
    for (auto i = values.size(); i; i -= i & -i)
        sum += tree[i];
    return sum;
}
std::size_t Fenwick::pick(double mass) const {
    if (!(mass >= 0 && mass < total()))
        throw std::out_of_range("mass");
    std::size_t i = 0;
    for (auto step = std::bit_floor(values.size()); step; step >>= 1) {
        auto j = i + step;
        if (j < tree.size() && tree[j] <= mass) {
            mass -= tree[j];
            i = j;
        }
    }
    return i;
}

Activation::Activation(std::vector<double> w, Density m, double interval, double base,
                       ClockState checkpoint)
    : mode(m), mean(interval), baseline(base), active(w.size()), weights(std::move(w)),
      state(checkpoint) {
    if (!(mean > 0 && baseline > 0 && std::isfinite(mean) && std::isfinite(baseline) &&
          state.hazard >= 0 && std::isfinite(state.hazard)))
        throw std::invalid_argument("clock");
    if (!state.hazard)
        state.hazard = state.stream.exponential();
    for (std::size_t i = 0; i < weights.size(); ++i)
        active.set(i, weights[i]);
}
void Activation::update(std::size_t i, double w) {
    active.set(i, w);
    weights[i] = w;
}
void Activation::restore_epoch(const std::vector<Id> &ids, std::set<Id> &used) {
    if (ids.size() != weights.size())
        throw std::invalid_argument("epoch");
    std::set<Id> live;
    for (auto id : ids)
        if (used.contains(id))
            live.insert(id);
    if (live.size() == ids.size())
        live.clear();
    used = std::move(live);
    for (std::size_t i = 0; i < ids.size(); i++)
        active.set(i, used.contains(ids[i]) ? 0 : weights[i]);
}
double Activation::rate() const {
    double mass = active.total();
    if (mass <= 0)
        return 0;
    return (mode == Density::independent ? mass : baseline) / mean;
}
double Activation::until() const {
    return rate() ? state.hazard / rate() : std::numeric_limits<double>::infinity();
}
std::size_t Activation::draw() {
    const auto total = active.total();
    if (!(total > 0))
        throw std::invalid_argument("empty sampler");
    auto index = active.pick(std::min(std::nextafter(total, 0.), state.stream.uniform() * total));
    if (mode == Density::shuffle) {
        active.set(index, 0);
        if (active.total() <= 0)
            for (std::size_t k = 0; k < weights.size(); ++k)
                active.set(k, weights[k]);
    }
    ++state.draws;
    return index;
}
void Activation::advance(double seconds, const std::function<void(double, std::size_t)> &emit) {
    if (seconds < 0 || !std::isfinite(seconds))
        throw std::invalid_argument("elapsed");
    double offset = 0;
    while (true) {
        auto wait = until();
        if (wait > seconds) {
            state.hazard =
                std::max(std::numeric_limits<double>::min(), state.hazard - seconds * rate());
            return;
        }
        seconds -= wait;
        offset += wait;
        auto i = draw();
        state.hazard = state.stream.exponential();
        emit(offset, i);
    }
}

void TimerWheel::place(Timer t) {
    auto delta = t.due - tick;
    if (delta >= 1ULL << 32) {
        overflow.push(t);
        return;
    }
    unsigned level = delta < 256 ? 0 : delta < 65536 ? 1 : delta < 16777216 ? 2 : 3;
    buckets[level * 256 + ((t.due >> (8 * level)) & 255)].push_back(t);
}
void TimerWheel::schedule(Timer t) {
    if (t.due <= tick)
        throw std::invalid_argument("past timer");
    place(t);
}
std::vector<Timer> TimerWheel::advance(SimTime now) {
    if (now.seconds < tick)
        throw std::invalid_argument("clock reversal");
    Bucket due;
    if (now.seconds - tick > 4096) {
        // Re-bucket once for a large jump, including overflow entries.
        Bucket pending;
        for (auto &b : buckets) {
            pending.insert(pending.end(), b.begin(), b.end());
            b.clear();
        }
        tick = now.seconds;
        while (!overflow.empty() && overflow.top().due <= tick) {
            due.push_back(overflow.top());
            overflow.pop();
        }
        for (auto t : pending)
            if (t.due <= tick)
                due.push_back(t);
            else
                place(t);
    } else
        while (tick < now.seconds) {
            ++tick;
            while (!overflow.empty() && overflow.top().due - tick < (1ULL << 32)) {
                auto t = overflow.top();
                overflow.pop();
                place(t);
            }
            for (int l = 3; l >= 1; --l) {
                if (tick & ((1ULL << (8 * l)) - 1))
                    continue;
                auto b = std::exchange(buckets[l * 256 + ((tick >> (8 * l)) & 255)], Bucket{});
                for (auto t : b)
                    place(t);
            }
            auto &b = buckets[tick & 255];
            due.insert(due.end(), b.begin(), b.end());
            b.clear();
        }
    std::sort(due.begin(), due.end());
    return due;
}

bool Scheduler::Later::operator()(const Work &a, const Work &b) const {
    return std::tie(a.vruntime, a.deadline, a.id) > std::tie(b.vruntime, b.deadline, b.id);
}
Scheduler::Scheduler(Shares s, Account a) : shares(s), balance(a) {
    if (a.cursor < 0 || a.cursor >= pools ||
        std::ranges::any_of(s, [](int x) { return x <= 0 || x > 10000; }))
        throw std::invalid_argument("shares");
}
void Scheduler::enqueue(Work w) {
    if (w.cost <= 0 || w.cost > 1024 || !std::isfinite(w.vruntime))
        throw std::invalid_argument("cost");
    queues.at(w.pool).push(w);
    ++count;
}
std::optional<Work> Scheduler::dispatch(bool background) {
    if (!count || (!background && queues[0].empty() && queues[1].empty()))
        return {};
    // Empty queues lend their quantum. Return a borrowed slot immediately
    // to interactive work if it was idle during the previous round.
    if (!queues[0].empty() && balance.borrowed) {
        balance.borrowed = false;
        auto w = queues[0].top();
        queues[0].pop();
        --count;
        balance.deficit[0] = std::max(-2048., balance.deficit[0] - w.cost);
        return w;
    }
    for (;;) {
        int i = balance.cursor;
        auto &q = queues[i];
        auto &d = balance.deficit[i];
        if (q.empty())
            d = 0;
        else if (background || i < 2) {
            if (!balance.replenished)
                d = std::min(2048., d + shares[i] / 1000.);
            if (d + 1e-9 >= q.top().cost) {
                auto w = q.top();
                q.pop();
                --count;
                balance.borrowed = i != 0 && queues[0].empty();
                d -= w.cost;
                balance.replenished = true;
                if (q.empty()) {
                    d = 0;
                    balance.cursor = (i + 1) % pools;
                    balance.replenished = false;
                }
                return w;
            }
        }
        balance.cursor = (i + 1) % pools;
        balance.replenished = false;
    }
}
void Scheduler::settle(int pool, double estimated, double actual) {
    auto &d = balance.deficit.at(pool);
    d = std::clamp(d + estimated - actual, -2048., 2048.);
}
void Controller::sample(double u) {
    hot = u * 100 >= high ? hot + 1 : 0;
    cold = u * 100 < low ? cold + 1 : 0;
    if (hot >= high_windows) {
        limit = std::max(.01, limit * (1. - cut / 100.));
        hot = 0;
    }
    if (cold >= low_windows)
        limit = std::min(1., limit + double(recover) / target);
}
std::expected<int, RouteError> route(int minimum, int input, int output, bool consent,
                                     const std::array<Capability, 3> &models) {
    if (minimum < 0 || input < 0 || output < 1)
        return std::unexpected(RouteError::capacity);
    for (int i = minimum; i < 3; ++i) {
        auto m = models[i];
        if (!m.enabled || input > m.input || output > m.output)
            continue;
        if (m.external && !consent)
            return std::unexpected(RouteError::unauthorized);
        return i;
    }
    return std::unexpected(RouteError::capacity);
}
std::optional<Bucket> Bucket::debit(std::int64_t now, double capacity, double period_ms,
                                    double units) const {
    if (!(capacity > 0 && period_ms > 0 && units > 0 && balance >= 0))
        return {};
    auto delta = std::max(0., double(now) - double(as_of_ms));
    auto available = std::min(capacity, balance + delta * capacity / period_ms);
    if (available < units)
        return {};
    return Bucket{available - units, std::max(now, as_of_ms)};
}
bool affordable(std::int64_t limit, std::int64_t spent, std::int64_t reserve) {
    return spent >= 0 && reserve >= 0 && spent <= limit && reserve <= limit - spent;
}
} // namespace runtime
