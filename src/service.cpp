#include "service.hpp"
#include "contracts.hpp"
#include <algorithm>
#include <charconv>
#include <cmath>
#include <iostream>
#include <sstream>
namespace rt {
using namespace std::chrono;
using namespace std::chrono_literals;
i64 service_ms() {
    static const auto origin = steady_clock::now();
    static const auto epoch = utc();
    return epoch + duration_cast<milliseconds>(steady_clock::now() - origin).count();
}
Service::Service(J c) : backend(open_store(c)), db(*backend), cfg(std::move(c)), workers(cfg, cv) {}
void Service::start() {
    require(!loop.joinable(), "service already started");
    StorageBackend::Tx tx(db);
    policy = db.serial("policy");
    sim = db.get("sim", 0.0).get<double>();
    db.rows("UPDATE ledger SET status='unknown' WHERE status='reserved'");
    // A crashed process has no surviving lease. Do not blindly repeat paid work.
    if (modern(cfg)) {
        realtime = RealtimeClock(cfg.at("clock").at("scale"));
        db.rows("UPDATE groups_v2 SET state=json_set(state,'$.observed',0) WHERE "
                "json_extract(spec,'$.clock')='realtime'");
        for (auto &t : db.rows("SELECT id FROM tasks WHERE state='Running'"))
            finish(t["id"], "Unknown", "unknown_outcome", service_ms());
        auto fingerprint = digest(cfg.at("models"));
        if (db.get("models", fingerprint) != fingerprint) {
            for (auto &t : db.rows("SELECT id FROM tasks WHERE state IN ('Prepared','Backoff')"))
                finish(t["id"], "Failed", "provider_changed", service_ms());
        }
        db.put("models", fingerprint);
        prune(service_ms());
    } else
        db.rows("UPDATE tasks SET state='Failed',error='unknown_outcome' WHERE state='Running'");
    configure();
    tx.commit();
    last = checkpoint = sample = steady_clock::now();
    loop = std::jthread([this](std::stop_token st) { drive(st); });
}
Service::~Service() {
    if (!loop.joinable())
        return;
    loop.request_stop();
    cv.notify_all();
    loop.join();
    for (auto &f : flights)
        f.cancel.request_stop();
}
void Service::configure() {
    for (int t = 0; t < 3; t++) {
        auto &d = domains[t];
        d.ctrl = controller(cfg);
        auto a = db.get("credit" + level(t), nullptr);
        if (!a.is_null())
            d.credit = {a["cursor"], a["deficit"].get<std::array<double, pools>>(), a["replenished"],
                        a.value("borrowed", false)};
    }
}
void Service::account(int tier) {
    auto &a = domains[tier].credit;
    db.put("credit" + level(tier), {{"cursor", a.cursor},
                                    {"deficit", a.deficit},
                                    {"replenished", a.replenished},
                                    {"borrowed", a.borrowed}});
}
void Service::drive(std::stop_token stop) {
    Lock lock(mutex);
    try {
        while (!stop.stop_requested() && !failed) {
            auto now = steady_clock::now();
            StorageBackend::Tx tx(db);
            if (modern(cfg)) {
                auto ms = service_ms();
                if (now - checkpoint >= 250ms) {
                    prune(ms);
                    tick_groups();
                    checkpoint = now;
                }
                for (auto &t : db.rows("SELECT id FROM tasks WHERE state IN "
                                       "('Prepared','Backoff','Running') AND deadline<=?",
                                       {ms})) {
                    for (auto &f : flights)
                        if (f.id == t["id"])
                            f.cancel.request_stop();
                    finish(t["id"], "TimedOut", "deadline", ms);
                }
                db.rows("UPDATE tasks SET state='Prepared' WHERE state='Backoff' AND again<=?", {ms});
            } else {
                advance(now);
                promote(service_ms());
            }
            for (auto it = flights.begin(); it != flights.end();) {
                if (it->result.wait_for(0ms) == std::future_status::ready) {
                    complete(*it, it->result.get(), service_ms());
                    it = flights.erase(it);
                } else
                    ++it;
            }
            tx.commit();
            auto &c = cfg["scheduler"]["controller"];
            if (now - sample >= seconds(c["sample_real_seconds"].get<int>()) &&
                c.value("enabled", true)) {
                sample = now;
                for (int t = 0; t < 3; t++) {
                    auto &d = domains[t];
                    double u = double(d.running) / cfg["models"][level(t)]["slots"].get<int>();
                    double alpha =
                        c["sample_real_seconds"].get<double>() / c["window_real_seconds"].get<double>();
                    d.utilization = d.samples ? d.utilization * (1 - alpha) + alpha * u : u;
                    if (++d.samples >= 1 / alpha)
                        d.ctrl.sample(d.utilization);
                }
            }
            if (!paused && !draining)
                for (int t = 0; t < 3; t++)
                    dispatch(t, service_ms());
            cv.wait_for(lock, flights.empty() ? 100ms : 10ms);
        }
        if (!failed) {
            StorageBackend::Tx tx(db);
            if (!modern(cfg))
                save();
            else
                prune(service_ms());
            tx.commit();
        }
    } catch (const std::exception &) {
        failed = true;
        cv.notify_all();
        std::cerr << "scheduler stopped due to internal failure\n";
    }
}
J Service::diagnostics() {
    return {{"ready", !failed && !draining && !paused},
            {"paused", paused},
            {"draining", draining},
            {"policy_version", policy},
            {"inflight", flights.size()},
            {"sim_seconds", sim},
            {"states", db.rows("SELECT state,count(*) AS n FROM tasks GROUP BY state")},
            {"billing", db.rows("SELECT day,kind,status,sum(amount) AS amount,count(*) AS calls FROM "
                                "ledger GROUP BY day,kind,status ORDER BY day DESC LIMIT 32")}};
}
J Service::manage(string op, J next) {
    Lock lock(mutex);
    if (op == "ready")
        return {{"ready", !failed && !paused && !draining}};
    require(!failed, "storage unavailable", 503);
    if (op == "pause")
        paused = true;
    else if (op == "drain")
        draining = true;
    else if (op == "resume")
        paused = draining = false;
    else if (op == "checkpoint") {
        require(cfg.at("storage").at("driver") == "sqlite", "no persistent database", 409);
        if (modern(cfg))
            require(
                flights.empty() &&
                    db.one(
                          "SELECT 1 FROM tasks WHERE state IN ('Prepared','Running','Backoff') LIMIT 1")
                        .is_null(),
                "finish pending computations before export", 409);
        StorageBackend::Tx tx(db);
        if (!modern(cfg))
            save();
        else
            prune(service_ms());
        tx.commit();
        db.rows("PRAGMA wal_checkpoint(TRUNCATE)");
        db.snapshot(cfg["storage"]["path"].get<string>() + ".backup." + std::to_string(service_ms()),
                    modern(cfg));
    } else if (op == "reload") {
        require(next.value("profiles", J{}) == cfg.value("profiles", J{}), "restart required", 409);
        require(modern(next) == modern(cfg), "version", 409);
        if (modern(cfg))
            require(next.at("skills") == cfg.at("skills"), "restart required", 409);
        for (auto k : {"interface", "storage", "models", "activation", "clock", "mode"})
            require(next.at(k) == cfg.at(k), "restart required", 409);
        StorageBackend::Tx tx(db);
        auto revision = db.serial("policy");
        tx.commit();
        cfg = std::move(next);
        policy = revision;
        configure();
    } else
        require(op == "diagnose", "unknown operation", 404);
    cv.notify_all();
    return diagnostics();
}
string Service::metrics() {
    Lock lock(mutex);
    std::ostringstream o;
    o << "runtime_activation_total " << activated << "\nruntime_admission_total " << counts.admitted
      << "\nruntime_inference_total " << dispatched << "\nruntime_completion_total " << counts.completed
      << "\nruntime_rejected_total " << counts.rejected << "\nruntime_retry_total " << counts.retries
      << "\nruntime_tokens_total " << counts.tokens << "\nruntime_deferred_requests_total "
      << throttled + deferred << "\n";
    auto samples = selection_us;
    auto n = std::min(selections, samples.size());
    if (n) {
        auto rank = (n * 99 + 99) / 100 - 1;
        std::nth_element(samples.begin(), samples.begin() + rank, samples.begin() + n);
        o << "runtime_selection_p99_us " << samples[rank] << "\nruntime_selection_samples " << n
          << "\n";
    }
    o << "runtime_candidates_total " << activated << "\nruntime_deferred_total " << deferred
      << "\nruntime_merged_total " << merged << "\nruntime_dispatch_total " << dispatched
      << "\nruntime_invalidations_total " << invalidated << "\nruntime_throttled_total " << throttled
      << "\nruntime_interactive_max_wait_ms " << max_block_ms << "\n";
    for (int t = 0; t < 3; ++t) {
        auto &d = domains[t];
        int slots = cfg.at("models").at(level(t)).at("slots");
        o << "runtime_utilization{tier=\"" << level(t) << "\"} " << double(d.running) / slots
          << "\nruntime_slots{tier=\"" << level(t) << "\"} " << slots << "\n";
        o << "runtime_running{tier=\"" << level(t) << "\"} " << d.running
          << "\nruntime_admission_ratio{tier=\"" << level(t) << "\"} " << d.ctrl.limit
          << "\nruntime_circuit_open{tier=\"" << level(t) << "\"} " << (d.reopen > service_ms())
          << "\n";
    }
    return o.str();
}
} // namespace rt
