#include "config.hpp"
#include <algorithm>
#include <cmath>
#include <iostream>
#include <numeric>
#include <tuple>
using namespace rt;
struct Arrival {
    double at;
    int group, actor, tier;
    double duration;
};
struct Pool {
    int slots;
    Scheduler scheduler;
    using Done = std::pair<double, Id>;
    std::priority_queue<Done, std::vector<Done>, std::greater<>> ends;
    std::vector<double> waits;
    int expired{}, rejected{}, completed{};
    double busy{};
    Pool(int n, Shares w) : slots(n), scheduler(w) {}
};
int main(int argc, char **argv) {
    try {
        require(argc >= 2,
                "runtime-sim CONFIG [seeds=30] [sim_days=7] [S_count] [density] [event_pct]");
        auto c = config(argv[1]);
        int runs = argc > 2 ? std::stoi(argv[2]) : 30;
        int days = argc > 3 ? std::stoi(argv[3]) : 7;
        int extra = argc > 6 ? std::stoi(argv[6]) : 0;
        require(runs > 0 && runs <= 1000 && days > 0 && days <= 365 && extra >= 0 && extra <= 100,
                "range");
        if (argc > 5) {
            string mode = argv[5];
            require(mode == "independent_rate" || mode == "fixed_density" || mode == "shuffle_epoch",
                    "mode");
            c["activation"]["mode"] = mode;
        }
        double scale = c["clock"]["scale"], horizon = 86400. * days;
        require(scale > 0, "paused simulation");
        double sigma = std::sqrt(std::log1p(std::pow(c["mock"]["service_cv"].get<double>(), 2)));
        require(c.contains("profiles") && (!modern(c) || c.contains("simulation")),
                "simulation workload required");
        auto &target = c[modern(c) ? "simulation" : "routing"]["agent_target_per_mille"];
        double deadline = c["scheduler"]["deadline_real_ms"]["background"].get<double>() / 1000;
        int limit = c["scheduler"]["max_ready"];
        auto profiles = c["profiles"];
        std::cout << "seed,sim_days,scale,mode,extra_pct,actors";
        for (auto &p : profiles)
            std::cout << "," << p["name"].get<string>();
        std::cout << ",arrivals,completed,expired,rejected,p50_wait_s,p95_wait_s,p99_wait_s,max_wait_s,"
                     "L1_util,L2_util,L3_util,dispatch_hash\n";
        for (int run = 0; run < runs; run++) {
            std::uint64_t seed = c["clock"]["seed"].get<unsigned>() + run;
            Random rng{seed ^ 0x52adbeef};
            std::vector<Arrival> events;
            std::vector<int> counts;
            int actors = 0, delta = argc > 4 ? std::stoi(argv[4]) - profiles[0]["count"].get<int>() : 0;
            auto add = [&](double at, int group, int actor) {
                auto u = rng.next() % 1000;
                int tier = u < target["L1"].get<unsigned>()          ? 0
                           : u < 1000 - target["L3"].get<unsigned>() ? 1
                                                                     : 2;
                double z = std::sqrt(2 * rng.exponential()) * std::cos(6.28318530718 * rng.uniform());
                double ms = c["mock"]["mean_service_ms"].get<double>() *
                            std::exp(sigma * z - sigma * sigma / 2);
                events.push_back({at / scale, group, actor, tier, ms / 1000.});
            };
            int g = 0;
            for (auto &p : profiles) {
                int base = p["count"], n = base + (g == 0                                  ? delta
                                                   : std::size_t(g + 1) == profiles.size() ? -delta
                                                                                           : 0);
                require(n > 0 && n <= 1000000, "count");
                Activation clock(std::vector<double>(n, 1), density(c), p["mean_sim_seconds"], base,
                                 {{seed + std::uint64_t(g) * 1000003}, 0, 0});
                require(clock.rate() * horizon < 10000000, "simulation too large");
                int count = 0;
                clock.advance(horizon, [&](double at, int i) {
                    add(at, g, actors + i);
                    ++count;
                    if (extra && rng.next() % 100 < std::uint64_t(extra))
                        add(at, g, actors + i);
                });
                counts.push_back(count);
                actors += n;
                ++g;
            }
            std::sort(events.begin(), events.end(), [](auto &a, auto &b) {
                return std::tie(a.at, a.actor) < std::tie(b.at, b.actor);
            });
            std::vector<double> vr(actors);
            std::uint64_t hash = 1469598103934665603ULL;
            auto pool = [&](int t) { return Pool(c["models"][level(t)]["slots"], shares(c)); };
            std::array<Pool, 3> pools{pool(0), pool(1), pool(2)};
            auto advance = [&](Pool &p, double now) {
                while (!p.ends.empty() && p.ends.top().first <= now) {
                    auto [finish, id] = p.ends.top();
                    p.ends.pop();
                    auto &e = events[id];
                    ++p.completed;
                    vr[e.actor] += e.duration;
                    p.scheduler.settle(
                        5, 1, e.duration / (c["mock"]["mean_service_ms"].get<double>() / 1000.));
                    while (p.scheduler.size()) {
                        auto next = p.scheduler.dispatch()->id;
                        auto &a = events[next];
                        if (finish + a.duration > a.at + deadline) {
                            ++p.expired;
                            continue;
                        }
                        hash = (hash ^ next) * 1099511628211ULL;
                        p.busy += a.duration;
                        p.waits.push_back(finish - a.at);
                        p.ends.emplace(finish + a.duration, next);
                        break;
                    }
                }
            };
            for (std::size_t i = 0; i < events.size(); i++) {
                auto &a = events[i];
                auto &p = pools[a.tier];
                advance(p, a.at);
                if (int(p.scheduler.size()) >= limit) {
                    ++p.rejected;
                    continue;
                }
                p.scheduler.enqueue({Id(i), 5, vr[a.actor], i64((a.at + deadline) * 1000)});
                if (int(p.ends.size()) < p.slots) {
                    auto id = p.scheduler.dispatch()->id;
                    if (a.duration > deadline) {
                        ++p.expired;
                        continue;
                    }
                    hash = (hash ^ id) * 1099511628211ULL;
                    p.busy += a.duration;
                    p.waits.push_back(0);
                    p.ends.emplace(a.at + a.duration, id);
                }
            }
            std::vector<double> waits;
            int completed = 0, expired = 0, rejected = 0;
            for (auto &p : pools) {
                advance(p, INFINITY);
                completed += p.completed;
                expired += p.expired;
                rejected += p.rejected;
                waits.insert(waits.end(), p.waits.begin(), p.waits.end());
            }
            std::sort(waits.begin(), waits.end());
            std::cout << seed << ',' << days << ',' << scale << ','
                      << c["activation"]["mode"].get<string>() << ',' << extra << ',' << actors;
            for (int count : counts)
                std::cout << ',' << count;
            std::cout << ',' << events.size() << ',' << completed << ',' << expired << ',' << rejected;
            for (auto q : {.5, .95, .99, 1.})
                std::cout << ',' << (waits.empty() ? 0 : waits[std::size_t(q * (waits.size() - 1))]);
            for (auto &p : pools)
                std::cout << ',' << p.busy / (p.slots * horizon / scale);
            std::cout << ',' << hash << '\n';
        }
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
