#include "routing.hpp"
#include "service.hpp"
#include <algorithm>
namespace rt {
using namespace std::chrono_literals;
static J parse_json(const J &v) {
    return J::parse(v.get_ref<const string &>());
}
static bool pending(const J &r) {
    return r.at("state") == "Queued" || r.at("state") == "Running" || r.at("state") == "Retry";
}
J Service::status(string ns, string key) {
    auto row = db.one(
        R"(SELECT t.id,t.state,t.deadline,t.tier,t.attempt,t.result,t.error,r.ended FROM requests r JOIN tasks t ON t.id=r.task WHERE r.ns=? AND r.key=?)",
        {ns, key});
    require(!row.is_null(), "request not found", 404);
    auto id = row.at("id").get<i64>();
    string state = row.at("state");
    if (state == "Prepared")
        state = "Queued";
    if (state == "Backoff")
        state = "Retry";
    J response = {{"request_id", key},
                  {"state", state},
                  {"attempt", row.at("attempt")},
                  {"tier", level(row.at("tier"))},
                  {"deadline_ms", row.at("deadline")}};
    if (!row.at("error").is_null() && row.at("error") != "")
        response["error"] = row.at("error");
    if (state == "Completed") {
        if (transient.contains(id))
            response.update(transient.at(id));
        else if (!row.at("result").is_null() &&
                 row.at("ended").get<i64>() + 1000 * cfg["retention"]["inference_output"].get<i64>() >
                     service_ms())
            response.update(parse_json(row.at("result")));
        else
            response["output_expired"] = true;
    }
    return response;
}
J Service::await_request(Lock &lock, string ns, string key, bool async) {
    auto current = status(ns, key);
    if (async || !pending(current))
        return current;
    i64 task = db.one("SELECT task FROM requests WHERE ns=? AND key=?", {ns, key}).at("task");
    ++waiters[task];
    struct Guard {
        Service &s;
        i64 task;
        ~Guard() {
            if (--s.waiters.at(task) == 0) {
                s.waiters.erase(task);
                s.transient.erase(task);
            }
        }
    } guard{*this, task};
    auto deadline = current.at("deadline_ms").get<i64>();
    while (pending(current)) {
        require(!failed, "storage unavailable", 503);
        if (draining)
            return current;
        auto left = deadline - service_ms();
        if (left <= 0) {
            StorageBackend::Tx tx(db);
            finish(task, "TimedOut", "deadline", service_ms());
            tx.commit();
            for (auto &flight : flights)
                if (flight.id == task)
                    flight.cancel.request_stop();
        } else
            cv.wait_for(lock, std::chrono::milliseconds(left));
        current = status(ns, key);
    }
    return current;
}
J Service::compute(Lock &lock, string ns, string agent, J body, string key, bool estimate, bool async) {
    auto start = service_ms();
    auto hash = digest(J::array({agent, body}));
    auto replay = [&]() {
        auto prior = db.one("SELECT digest FROM requests WHERE ns=? AND key=?", {ns, key});
        if (prior.is_null())
            return false;
        require(prior.at("digest") == hash, "idempotency conflict", 409);
        return true;
    };
    if (!estimate && replay())
        return await_request(lock, ns, key, async);
    require(estimate || (!paused && !draining), "admission paused", 503);
    auto binding = agent.empty() ? J(nullptr) : skill_for(ns, agent, body);
    J snapshot = {{"models", cfg.at("models")},
                  {"billing", {{"allow_paid", cfg.at("billing").at("allow_paid")}}}};
    // Model-specific tokenizers may use disk or network. No writer lock or
    // transaction survives this section. Recheck binding, policy and key below.
    lock.unlock();
    J ctx;
    try {
        if (agent.empty())
            ctx = compile_request(body);
        else {
            auto skill = parse_json(binding.at("spec"));
            ctx = compile_request(body, &skill);
        }
        measure(snapshot, ctx);
    } catch (...) {
        lock.lock();
        throw;
    }
    lock.lock();
    if (!estimate && replay())
        return await_request(lock, ns, key, async);
    require(!failed && (estimate || (!paused && !draining)), "admission unavailable", 503);
    if (!agent.empty())
        require(skill_for(ns, agent, body) == binding, "binding changed", 409);
    auto &exec = ctx.at("execution");
    auto &compute = ctx.at("compute");
    auto pool = compute.value(
        "pool", agent.empty() ? string("standard")
                              : parse_json(binding.at("agent")).value("resource_profile", "standard"));
    auto group = int(std::ranges::find(classes, pool) - classes.begin());
    auto &sched = cfg.at("scheduler");
    i64 timeout = exec.value(
        "timeout_ms",
        sched.at("deadline_real_ms").at(group < 2 ? "interactive" : "background").get<i64>());
    auto now = service_ms();
    require(start + timeout > now, "estimation timeout", 408);
    std::array<bool, 3> free{};
    auto kind = agent.empty() ? "task" : "agent";
    i64 budget = cfg["billing"]["daily_micro_usd"][kind];
    auto spent = db.one("SELECT coalesce(sum(amount),0) n FROM ledger WHERE day=? AND kind=?",
                        {utc() / 86400000, kind})
                     .at("n")
                     .get<i64>();
    for (int i = 0; i < 3; i++) {
        auto &d = domains[i];
        free[i] = d.running < cfg["models"][level(i)]["slots"] && d.reopen <= now;
        if (cfg["models"][level(i)]["provider"] == "cloud" && cfg["billing"]["allow_paid"] != true)
            ctx["routes"].erase(level(i));
    }
    auto plan = recommend(cfg, ctx, free, start + timeout - now, std::max<i64>(0, budget - spent));
    auto queued = db.one("SELECT count(*) n,coalesce(sum(ns=?),0) own FROM tasks WHERE state IN "
                         "('Prepared','Running','Backoff')",
                         {ns});
    bool full =
        queued["n"] >= sched.at("max_ready") || queued["own"] >= sched.at("namespace_queue_limit");
    if (estimate) {
        if (full || paused || draining)
            plan["capacity_available"] = false;
        return plan;
    }
    require(!full, "queue full", 429);
    require(!ctx["routes"].empty(), "no eligible model", 422);
    require(!plan["recommended_tier"].is_null(), "budget", 429);
    int tier = plan.at("recommended_tier").get<string>().back() - '1';
    auto attempts = std::min(exec.value("max_attempts", 1), sched.at("max_model_attempts").get<int>());
    bool upgrade = exec.value("allow_escalation", false) && cfg["routing"]["max_upgrades"] == 1;
    StorageBackend::Tx tx(db);
    auto task = db.one(
        R"(INSERT INTO tasks(ns,agent,reason,state,pool,created,deadline,policy,ctx,tier,attempt_limit,upgrade_limit)
        VALUES(?,?,?,'Prepared',?,?,?,?,?,?,?,?) RETURNING id)",
        {ns, agent.empty() ? J(nullptr) : binding.at("id"), agent.empty() ? "infer" : "invoke", group,
         start, start + timeout, policy, ctx.dump(), tier, attempts, int(upgrade)});
    db.rows("INSERT INTO requests(ns,key,digest,task) VALUES(?,?,?,?)", {ns, key, hash, task.at("id")});
    tx.commit();
    cv.notify_all();
    return await_request(lock, ns, key, async);
}
void Service::complete_v2(const J &task, int tier, const Completion &r, i64 now) {
    auto id = task.at("id").get<i64>();
    auto ctx = parse_json(task.at("ctx"));
    if (task.at("deadline") <= now) {
        finish(id, "TimedOut", "deadline", now);
        return;
    }
    if (r.error.empty()) {
        J result = {{"output", r.action},
                    {"usage", r.usage},
                    {"mode", ctx["output"]["mode"]},
                    {"model", cfg["models"][level(tier)]["model"]}};
        for (auto key : {"read_set", "skill_version"})
            if (ctx.contains(key))
                result[key] = ctx[key];
        if (ctx["output"].contains("schema_version"))
            result["schema_version_output"] = ctx["output"]["schema_version"];
        finish(id, "Completed", "", now, result);
        return;
    }
    auto paid = cfg["models"][level(tier)].value("flat_micro_usd", 0) > 0;
    bool retry = task.at("attempt") < task.at("attempt_limit") && !(paid && r.uncertain);
    if (r.error == "invalid") {
        retry = retry && task.at("upgrade_limit") == 1 && tier < 2 &&
                ctx["routes"].contains(level(tier + 1));
        if (retry)
            ++tier;
    }
    if (retry)
        db.rows("UPDATE tasks SET state='Backoff',error=?,again=?,tier=? WHERE id=?",
                {r.error, now + 200, tier, id});
    else
        finish(id, r.uncertain ? "Unknown" : "Failed", r.error, now);
}
J Service::v2(string ns, string op, string id, string sub, J body, string key, bool async) {
    if (op == "batch") {
        fields(body, {"items"});
        auto &items = body.at("items");
        require(items.is_array() && items.size() <= 128, "batch limit");
        J results = J::array();
        for (auto &item : items) {
            try {
                auto target = item.contains("agent_id") ? identifier(item.at("agent_id")) : "";
                bool enqueue = async;
                {
                    Lock lock(mutex);
                    enqueue = enqueue || cfg.at("retention").at("inference_output") != 0;
                }
                auto r = v2(ns, target.empty() ? "infer" : "invoke", target, "", item.at("request"),
                            identifier(item.at("request_id")), enqueue);
                results.push_back({{"status", 200}, {"result", r}});
            } catch (const Error &e) {
                results.push_back({{"status", e.status}, {"error", e.what()}});
            } catch (const J::exception &) {
                results.push_back({{"status", 422}, {"error", "invalid batch entry"}});
            }
        }
        if (!async)
            for (auto &entry : results)
                if (entry.contains("result") && pending(entry.at("result"))) {
                    Lock lock(mutex);
                    entry["result"] =
                        await_request(lock, ns, entry.at("result").at("request_id"), false);
                }
        return {{"items", results}};
    }
    Lock lock(mutex);
    try {
        require(!failed, "storage unavailable", 503);
        if (!id.empty())
            identifier(id);
        if (!sub.empty())
            identifier(sub);
        if (op == "status")
            return status(ns, id);
        if (op == "infer" || op == "invoke" || op == "estimate") {
            if (op == "estimate" && body.contains("agent_id")) {
                id = identifier(body.at("agent_id"));
                body.erase("agent_id");
            }
            return compute(lock, ns, id, std::move(body), identifier(key), op == "estimate", async);
        }
        if (op == "models") {
            J result = J::array();
            for (int i = 0; i < 3; ++i) {
                auto &m = cfg.at("models").at(level(i));
                result.push_back({{"tier", level(i)},
                                  {"model", m.at("model")},
                                  {"capabilities", provider(m).capabilities(m)},
                                  {"available_slots", m.at("slots").get<int>() - domains[i].running},
                                  {"max_input_tokens", m.at("max_input")},
                                  {"max_output_tokens", m.at("max_output")},
                                  {"context_window", m.at("context_window")},
                                  {"circuit_open", domains[i].reopen > service_ms()}});
            }
            return {{"models", result}};
        }
        require(!draining, "draining", 503);
        StorageBackend::Tx tx(db);
        J response;
        if (op == "cancel") {
            auto task = db.one("SELECT r.task,r.ended FROM requests r WHERE ns=? AND key=?", {ns, id});
            require(!task.is_null(), "request not found", 404);
            if (task["ended"].is_null()) {
                finish(task.at("task"), "Cancelled", "cancelled", service_ms());
                for (auto &f : flights)
                    if (f.id == task.at("task"))
                        f.cancel.request_stop();
            }
            response = status(ns, id);
        } else if (op.starts_with("act_")) {
            if (!sub.empty())
                body["agent_id"] = sub;
            response = activation(ns, op.substr(4), id, body, key);
        } else
            response = registry(ns, op, id, sub, body);
        tx.commit();
        cv.notify_all();
        return response;
    } catch (const StorageFailure &) {
        failed = true;
        throw Error(503, "storage unavailable");
    } catch (const Error &e) {
        if (e.status == 429 || e.status == 503)
            ++counts.rejected;
        throw;
    }
}
} // namespace rt
