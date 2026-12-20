#pragma once
#include "executor.hpp"
#include "store.hpp"
#include <condition_variable>
#include <future>
#include <list>
#include <mutex>
#include <thread>
namespace rt {
class Service {
    using Lock = std::unique_lock<std::mutex>;
    std::mutex mutex;
    std::condition_variable cv;
    Store db;
    J cfg;
    Executor workers;
    i64 policy;
    bool paused = false, draining = false, failed = false, dirty = true;
    struct Flight {
        i64 id;
        int tier, pool;
        MonoTime started;
        std::stop_source cancel;
        std::future<Completion> result;
    };
    std::list<Flight> flights;
    struct Domain {
        Account credit;
        Controller ctrl;
        int running{}, failures{};
        i64 reopen{};
        double utilization{};
        int samples{};
    };
    std::array<Domain, 3> domains{};
    struct Group {
        string key;
        std::vector<Id> ids;
        Activation sampler;
        std::set<Id> used;
    };
    std::vector<Group> groups;
    TimerWheel wheel;
    double sim{};
    MonoTime last, checkpoint, sample;
    i64 activated{}, deferred{}, merged{}, dispatched{}, invalidated{}, throttled{}, max_block_ms{};
    std::array<double, 4096> selection_us{};
    std::size_t selections{};
    std::jthread loop;
    void drive(std::stop_token);
    void rebuild();
    void advance(MonoTime now);
    void save();
    void promote(i64 now);
    void dispatch(int tier, i64 now);
    bool reserve_rate(const string &ns, int tier, int tokens, i64 now);
    void complete(Flight &job, Completion result, i64 now);
    void account(int tier);
    void configure();
    void room(J agent);
    J submit(string ns, J agent, string reason, int pool, i64 deadline, J summary, J ctx = {},
             string merge = "", J parent = {});
    J emit(string ns, string name, const J &body);
    J direct(string ns, string key, const J &body);
    J call(string ns, string op, string id, const J &body, string key);
    J poll(string ns, i64 after);
    J diagnostics();

  public:
    explicit Service(J cfg);
    void start();
    ~Service();
    J invoke(string ns, string op, string id, J body, string key);
    J manage(string op, J next = {});
    string metrics();
};
} // namespace rt
