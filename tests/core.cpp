#include <algorithm>
#include <cmath>
#include <iostream>
#include <runtime/clock.hpp>
#include <runtime/core.hpp>
#include <runtime/math.hpp>
#include <set>
#include <stdexcept>
using namespace runtime;
#define CHECK(x)                                                                                       \
    do {                                                                                               \
        if (!(x))                                                                                      \
            throw std::runtime_error(#x);                                                              \
    } while (false)
static void timers() {
    TimerWheel wheel;
    Random r{17};
    std::vector<Timer> expected, actual;
    for (Id i = 1; i <= 30000; i++) {
        Timer t{1 + r.next() % 75000, i, r.next()};
        expected.push_back(t);
        wheel.schedule(t);
    }
    for (std::uint64_t t = 0; t <= 75000; t += 25) {
        auto batch = wheel.advance({t});
        for (auto &item : batch)
            CHECK(item.due <= t && item.due + 25 > t);
        actual.insert(actual.end(), batch.begin(), batch.end());
    }
    std::sort(expected.begin(), expected.end());
    CHECK(actual == expected);
    wheel.schedule({1ULL << 40, 4, 1});
    wheel.schedule({1ULL << 40, 2, 1});
    auto last = wheel.advance({1ULL << 40});
    CHECK(last.size() == 2 && last.front().id == 2);
}
static void activation() {
    Fenwick f(6);
    f.set(4, 2);
    f.set(2, 3);
    CHECK(f.pick(0) == 2 && f.pick(3) == 4);
    Activation a({1, 2}, Density::independent, 10, 2, {{17}, 1, 0});
    a.advance(2, [](double, auto) { CHECK(false); });
    a.update(1, 0);
    CHECK(std::abs(a.until() - 4) < 1e-8);
    auto b = Activation({1, 0}, Density::independent, 10, 2, a.checkpoint());
    std::vector<double> x, y;
    a.advance(1000, [&](double t, auto) { x.push_back(t); });
    b.advance(1000, [&](double t, auto) { y.push_back(t); });
    CHECK(x == y && x.size() > 60);
    Activation shuffle({1, 1, 1, 1}, Density::shuffle, 1, 4, {{42}, 0, 0});
    std::set<int> epoch;
    shuffle.advance(100, [&](double, int i) {
        CHECK(epoch.insert(i).second);
        if (epoch.size() == 4)
            epoch.clear();
    });
    for (auto mode : {Density::independent, Density::fixed}) {
        for (auto n : {12, 40})
            for (auto mean : {60, 120}) {
                double count = 0;
                for (unsigned seed = 1; seed <= 30; seed++) {
                    Activation clock(std::vector<double>(n, 1), mode, mean, 12, {{seed}, 0, 0});
                    clock.advance(7 * 86400, [&](double, auto) { ++count; });
                }
                double expected = 30. * 7 * 86400 * (mode == Density::fixed ? 12 : n) / mean;
                CHECK(std::abs(count - expected) < 5 * std::sqrt(expected));
            }
    }
}
static void fair() {
    Shares shares{2000, 1000, 1400, 1750, 2100, 1750};
    Scheduler s(shares);
    for (int p = 0; p < pools; p++)
        for (int j = 0; j < 10000; j++)
            s.enqueue({j, p, double(j), 0, 1 + p % 3});
    Shares served{};
    for (int i = 0; i < 20000; i++) {
        auto w = s.dispatch().value();
        served[w.pool] += w.cost;
    }
    double total = 0;
    for (auto cost : served)
        total += cost;
    for (int i = 0; i < 6; ++i)
        CHECK(std::abs(served[i] - total * shares[i] / 10000) < 6);
    Scheduler loan(shares);
    loan.enqueue({1, 4, 0, 0});
    loan.enqueue({2, 4, 0, 0});
    CHECK(loan.dispatch()->pool == 4);
    loan.enqueue({3, 0, 0, 0});
    CHECK(loan.dispatch()->pool == 0);
    Controller ctrl{65, 85, 55, 20, 2, 3, 6};
    for (int i = 0; i < 3; ++i)
        ctrl.sample(.9);
    CHECK(ctrl.limit == .8);
    for (int i = 0; i < 6; ++i)
        ctrl.sample(.2);
    CHECK(ctrl.limit > .8 && ctrl.limit < 1);
}
int main() {
    Random left{71}, right{71};
    CHECK(math::uniform(left) == math::uniform(right));
    CHECK(math::bernoulli(left, 1) && !math::bernoulli(right, 0));
    CHECK(math::gaussian(left) == math::gaussian(right));
    auto times = math::poisson_process(left, 3, 100, 1000);
    CHECK(times == math::poisson_process(right, 3, 100, 1000) && times.size() > 200 &&
          times.size() < 400);
    auto unique = math::sample(left, std::array<double, 4>{1, 0, 2, 3}, 3, false);
    std::sort(unique.begin(), unique.end());
    CHECK(unique == std::vector<std::size_t>({0, 2, 3}));
    CHECK(math::decay(4, 0, 100) == 4 && math::crosses(1, math::accumulate(1, 2), 3));
    CHECK(math::periodic(1, 10, 3) == 3 && math::cooled(5, 9, 4));
    math::Window window(5);
    CHECK(window.add(0, 2) == 2 && window.add(1, 3) == 5 && window.add(5, 4) == 7);
    SimulationClock clock;
    clock.advance(Ticks{5});
    CHECK(clock.read().count() == 5);
    clock.reset(Ticks{3});
    CHECK(clock.read().count() == 3);
    timers();
    activation();
    fair();
    CHECK(!affordable(INT64_MAX, INT64_MAX - 1, 2));
    CHECK(affordable(5, 0, 5) && !affordable(5, 5, 5));
    Bucket bucket{0, 1000};
    CHECK(!bucket.debit(999, 10, 1000, 1));
    CHECK(bucket.debit(1500, 10, 1000, 4)->balance == 1);
    std::array<Capability, 3> caps{
        {{128, 10, true, false}, {1024, 100, true, false}, {4096, 200, true, true}}};
    CHECK(route(0, 500, 40, false, caps).value() == 1);
    CHECK(!route(0, 4000, 100, false, caps));
    std::cout << "kernel ok, AgentControlBlock bytes=" << sizeof(AgentControlBlock) << '\n';
}
