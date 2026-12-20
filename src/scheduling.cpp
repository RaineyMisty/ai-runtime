#include "contracts.hpp"
#include "service.hpp"
#include <algorithm>
#include <charconv>
#include <cmath>
#include <iostream>
#include <sstream>
namespace rt {
using namespace std::chrono;
using namespace std::chrono_literals;
bool Service::reserve_rate(const string &ns, int tier, int tokens, i64 now) {
    if (!cfg["scheduler"].contains("rate_limits"))
        return true;
    auto &limits = cfg["scheduler"]["rate_limits"];
    std::vector<std::pair<string, Bucket>> pending;
    auto debit = [&](string key, string field, int period, int units) {
        double capacity = limits.at(field);
        auto prior = db.get(key, {{"balance", capacity}, {"as_of", now}});
        auto next = Bucket{prior["balance"], prior["as_of"]}.debit(now, capacity, period, units);
        if (!next)
            return false;
        pending.emplace_back(key, *next);
        return true;
    };
    if (!debit("rate/global", "instance_rps", 1000, 1) ||
        !debit("rate/ns/" + ns, "namespace_rps", 1000, 1) ||
        !debit("rate/tier/" + level(tier), "tier_rps", 1000, 1) ||
        !debit("rate/tokens/" + ns, "namespace_tokens_per_minute", 60000, tokens))
        return false;
    for (auto &[key, next] : pending)
        db.put(key, {{"balance", next.balance}, {"as_of", next.as_of_ms}});
    return true;
}
void Service::dispatch(int tier, i64 now) {
    auto &d = domains[tier];
    auto m = cfg["models"][level(tier)];
    int slots = m["slots"];
    if (d.running >= slots || now < d.reopen || (d.failures >= 3 && d.running))
        return;
    auto choosing = steady_clock::now();
    Scheduler scheduler(shares(cfg), d.credit);
    auto ready = db.rows(
        R"(SELECT t.id,t.pool,t.deadline,t.created,coalesce(a.vr,0) AS vr FROM tasks t LEFT JOIN agents a ON a.id=t.agent WHERE t.state='Prepared' AND t.tier=?)",
        {tier});
    for (auto &r : ready) {
        double vr = r["vr"];
        if (modern(cfg) && r["created"].get<i64>() <= now - cfg["scheduler"]["aging_ms"].get<i64>())
            vr = -1e18;
        scheduler.enqueue({r["id"], r["pool"], vr, r["deadline"]});
    }
    bool first_pick = true;
    while (scheduler.size() && d.running < slots) {
        if (!first_pick)
            choosing = steady_clock::now();
        first_pick = false;
        bool allow = d.running < std::max(1, int(std::ceil(slots * d.ctrl.limit)));
        auto w = scheduler.dispatch(allow);
        if (!w) {
            ++throttled;
            break;
        }
        selection_us[selections++ % selection_us.size()] =
            duration<double, std::micro>(steady_clock::now() - choosing).count();
        StorageBackend::Tx tx(db);
        now = service_ms();
        auto t = db.one("SELECT * FROM tasks WHERE id=?", {w->id});
        if (t["deadline"] <= now) {
            tx.commit();
            continue;
        }
        auto ctx = J::parse(t.at("ctx").get<string>());
        int attempt = t["attempt"].get<int>() + 1;
        auto kind = t["agent"].is_null() ? "task" : "agent";
        auto fail = [&](string error) {
            if (modern(cfg))
                finish(w->id, "Failed", error, now);
            else
                db.rows("UPDATE tasks SET state='Failed',error=? WHERE id=?", {error, w->id});
        };
        auto amount = m.value("flat_micro_usd", 0);
        if (m["provider"] == "cloud" &&
            (!cfg["billing"]["allow_paid"].get<bool>() || !ctx.value("allow_cloud", false))) {
            fail("cloud_disabled");
            tx.commit();
            continue;
        }
        int input = modern(cfg)
                        ? ctx.at("routes").at(level(tier)).at("estimated_input_tokens").get<int>()
                        : int(ctx.dump().size()) + 64;
        if (modern(cfg))
            ctx["tier"] = level(tier);
        int output = ctx.value("max_output", cfg["models"][level(tier)]["max_output"].get<int>());
        if (input > m["max_input"] || output > cfg["models"][level(tier)]["max_output"]) {
            fail("capacity_changed");
            tx.commit();
            continue;
        }
        auto day = utc() / 86400000;
        if (amount) {
            if (modern(cfg) && ctx.at("compute").contains("max_cost_micro_usd")) {
                auto prior = db.one("SELECT coalesce(sum(amount),0) n FROM ledger WHERE id=?", {w->id});
                if (!affordable(ctx.at("compute").at("max_cost_micro_usd"), prior.at("n"), amount)) {
                    fail("request_budget");
                    tx.commit();
                    continue;
                }
            }
            auto used = db.one("SELECT coalesce(sum(amount),0) AS n FROM ledger WHERE day=? AND kind=?",
                               {day, kind})["n"]
                            .get<i64>();
            if (!affordable(cfg["billing"]["daily_micro_usd"][kind], used, amount)) {
                fail("budget");
                tx.commit();
                continue;
            }
        }
        if (!reserve_rate(t["ns"], tier, input + output, now)) {
            db.rows("UPDATE tasks SET state='Backoff',again=?,error='rate_limit' WHERE id=?",
                    {now + 250, w->id});
            ++throttled;
            tx.commit();
            continue;
        }
        db.rows("INSERT INTO ledger VALUES(?,?,?,?,?,'reserved',?,NULL)",
                {w->id, attempt, day, kind, amount, tier});
        db.rows("UPDATE tasks SET state='Running',attempt=? WHERE id=?", {attempt, w->id});
        d.credit = scheduler.account();
        account(tier);
        tx.commit();
        if (w->pool == 0)
            max_block_ms = std::max(max_block_ms, now - t["created"].get<i64>());
        m["max_output"] = output;
        Inference job{m,
                      cfg["mock"],
                      ctx,
                      std::to_string(t.at("id").get<i64>()),
                      attempt,
                      int(std::min<i64>(30000, w->deadline - now)),
                      cfg["clock"]["seed"]};
        std::stop_source source;
        auto start = steady_clock::now();
        auto future = workers.submit(std::move(job), source.get_token());
        flights.push_back({w->id, tier, w->pool, start, std::move(source), std::move(future)});
        ++d.running;
        ++dispatched;
        if (modern(cfg)) {
            if (attempt == 1)
                ++counts.admitted;
            else
                ++counts.retries;
        }
        if (d.failures >= 3)
            break;
    }
}
void Service::complete(Flight &job, Completion r, i64 now) {
    auto &d = domains[job.tier];
    --d.running;
    auto t = db.one("SELECT * FROM tasks WHERE id=?", {job.id});
    auto active = t["state"] == "Running";
    auto elapsed = duration<double, std::milli>(steady_clock::now() - job.started).count();
    auto cost = std::clamp(elapsed / cfg["mock"]["mean_service_ms"].get<double>(), .05, 1024.);
    Scheduler s(shares(cfg), d.credit);
    s.settle(job.pool, 1, cost);
    d.credit = s.account();
    account(job.tier);
    db.rows("UPDATE agents SET vr=vr+?/weight WHERE id=?", {cost, t["agent"]});
    db.rows("UPDATE ledger SET status=?,usage=? WHERE id=? AND attempt=?",
            {r.uncertain ? "unknown" : "settled", r.usage.dump(), job.id, t["attempt"]});
    if (modern(cfg))
        counts.tokens +=
            r.usage.is_object() ? r.usage.value("input", i64{}) + r.usage.value("output", i64{}) : 0;
    if (!active)
        return;
    if (r.error.empty()) {
        d.failures = 0;
        d.reopen = 0;
    } else if (++d.failures >= 3)
        d.reopen = now + 2000;
    if (modern(cfg)) {
        complete_v2(t, job.tier, r, now);
        return;
    }
    if (t["deadline"] <= now) {
        db.rows("UPDATE tasks SET state='Expired',error='deadline' WHERE id=?", {job.id});
        return;
    }
    auto ctx = J::parse(t.at("ctx").get<string>());
    if (r.error.empty()) {
        J result = {{"action", r.action},
                    {"result_id", std::to_string(t.at("id").get<i64>())},
                    {"read_set", ctx["read_set"]},
                    {"tier", level(job.tier)},
                    {"usage", r.usage}};
        db.rows("UPDATE tasks SET state='AwaitingCommit',result=?,seq=?,error=NULL WHERE id=?",
                {result.dump(), db.serial("seq"), job.id});
        cv.notify_all();
        return;
    }
    int tier = job.tier;
    bool retry = t["attempt"] < t["attempt_limit"];
    if (retry && r.error == "invalid") {
        auto next = route(tier + 1, int(ctx.dump().size() + 64), ctx.value("max_output", 1),
                          ctx.value("allow_cloud", false), capabilities(cfg));
        if (t["upgrade_limit"] == 0 || !next || *next != tier + 1)
            retry = false;
        else
            tier = *next;
    }
    if (r.uncertain && cfg["models"][level(tier)].value("flat_micro_usd", 0) > 0)
        retry = false;
    db.rows("UPDATE tasks SET state=?,error=?,again=?,tier=? WHERE id=?",
            {retry ? "Backoff" : "Failed", r.error, now + 200, tier, job.id});
}

} // namespace rt
