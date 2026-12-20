#pragma once
#include "executor.hpp"
#include "store.hpp"
#include <condition_variable>
#include <future>
#include <list>
#include <map>
#include <mutex>
#include <runtime/clock.hpp>
#include <thread>
namespace rt {
i64 service_ms();
class Service {
    using Lock = std::unique_lock<std::mutex>;
    std::mutex mutex;
    std::condition_variable cv;
    std::unique_ptr<StorageBackend> backend;
    StorageBackend &db;
    struct Counters {
        i64 admitted{}, completed{}, rejected{}, retries{}, tokens{};
    } counts;
    RealtimeClock realtime{1};
    std::map<i64, int> waiters;
    std::map<i64, J> transient;
    void prune(i64);
    void finish(i64, string, string, i64, J result = nullptr);
    void complete_v2(const J &, int, const Completion &, i64);
    J registry(string ns, string op, string id, string sub, const J &body);
    J skill_for(string ns, string agent, const J &request);
    J activation(string ns, string op, string id, J b, string key, bool automatic = false);
    void tick_groups();
    J compute(Lock &, string ns, string agent, J b, string key, bool estimate, bool async);
    J status(string ns, string key);
    J await_request(Lock &, string ns, string key, bool async);
    void bind(string ns, string id, string skill, string version);
    void add_member(string ns, string group, string id, const J &spec);
    void unlocked_group(string ns, string group);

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
    J v2(string ns, string op, string id, string sub, J b, string key, bool async);
    void seed(string ns);
    void start();
    ~Service();
    J invoke(string ns, string op, string id, J body, string key);
    J manage(string op, J next = {});
    string metrics();
};
} // namespace rt
