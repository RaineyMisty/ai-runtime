#include "service.hpp"
#include <algorithm>
#include <charconv>
#include <cmath>
#include <iostream>
#include <sstream>

namespace rt {
using namespace std::chrono;
using namespace std::chrono_literals;
// Project steady elapsed time onto a persisted epoch for deadlines. The UTC
// billing window is sampled independently, including after a restart.
static i64 service_ms() {
    static const auto origin = steady_clock::now();
    static const auto epoch = utc();
    return epoch + duration_cast<milliseconds>(steady_clock::now() - origin).count();
}
static J parse(const J &v) {
    return J::parse(v.get_ref<const string &>());
}
static void keys(const J &body, std::initializer_list<string> allowed) {
    require(body.is_object(), "object required");
    for (auto &[k, v] : body.items())
        require(std::find(allowed.begin(), allowed.end(), k) != allowed.end(), "unexpected field " + k);
}
static string label(const J &v) {
    auto s = v.get<string>();
    require(!s.empty() && s.size() <= 128 && s.find_first_of("\r\n\0", 0, 3) == string::npos,
            "identifier");
    return s;
}
static i64 number(const J &v, i64 min = 0, i64 max = 1000000000) {
    require(v.is_number_integer() && v >= min && v <= max, "integer out of range");
    return v.get<i64>();
}
static i64 task_id(const string &s) {
    i64 n{};
    auto r = std::from_chars(s.data(), s.data() + s.size(), n);
    require(r.ec == std::errc{} && r.ptr == s.data() + s.size() && n > 0, "task id");
    return n;
}
static string token(const J &t) {
    return std::to_string(t.at("id").get<i64>());
}
static int pool_of(const J &b, string fallback) {
    auto it = std::ranges::find(names, b.value("pool", fallback));
    require(it != names.end(), "pool");
    return int(it - names.begin());
}
static int select(const J &cfg, const J &ctx) {
    keys(ctx, {"material", "read_set", "actions", "min_tier", "allow_cloud", "max_output"});
    require(ctx.at("actions").is_array() && !ctx.at("actions").empty() &&
                ctx.at("actions").size() <= 64,
            "actions");
    for (auto &a : ctx.at("actions"))
        label(a);
    require(ctx.at("read_set").is_object() && ctx.contains("material"), "context");
    auto route = runtime::route(number(ctx.value("min_tier", J(1)), 1, 3) - 1,
                                static_cast<int>(ctx.dump().size() + 64),
                                number(ctx.value("max_output", J(1)), 1, 100000),
                                ctx.value("allow_cloud", false), capabilities(cfg));
    require(bool(route), "context exceeds authorized capacity");
    return *route;
}
Service::Service(J c) : db(c.at("storage").at("path")), cfg(std::move(c)), workers(cfg, cv) {}
void Service::start() {
    require(!loop.joinable(), "service already started");
    Store::Tx tx(db);
    policy = db.serial("policy");
    sim = db.get("sim", 0.0).get<double>();
    db.rows("UPDATE ledger SET status='unknown' WHERE status='reserved'");
    // A crashed process has no surviving lease. Do not blindly repeat paid work.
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
void Service::room(J agent) {
    auto max = cfg["scheduler"]["max_ready"].get<int>();
    auto n = db.one("SELECT count(*) AS n FROM tasks WHERE state IN "
                    "('Queued','Ready','Prepared','Running','Backoff','AwaitingCommit')")["n"];
    require(n < max, "queue full", 429);
    if (!agent.is_null()) {
        auto count =
            db.one("SELECT count(*) AS n FROM tasks WHERE agent=? AND state='Queued'", {agent})["n"];
        require(count < cfg["activation"]["mailbox_limit"], "mailbox full", 429);
    }
}
J Service::submit(string ns, J a, string reason, int pool, i64 deadline, J summary, J ctx, string merge,
                  J parent) {
    auto aid = a.is_null() ? J{} : a.at("id");
    auto version = a.is_null() ? J{} : a.at("version");
    room(aid);
    auto &sched = cfg["scheduler"];
    auto tier = ctx.is_null() ? 0 : select(cfg, ctx);
    int hops = parent.is_null() ? 0 : parent.at("hops").get<int>() + 1;
    string root = parent.is_null() ? "" : parent.at("root").get<string>();
    auto task = db.one(
        R"(INSERT INTO tasks(ns,agent,version,reason,state,pool,created,deadline,policy,nonce,ctx,tier,hops,root,merge_key,summary,attempt_limit,upgrade_limit)
        VALUES(?,?,?,?,?,?,?,?,?,lower(hex(randomblob(16))),?,?,?,?,?,?,?,?) RETURNING id,state)",
        {ns, aid, version, reason, ctx.is_null() ? "Queued" : "Prepared", pool, service_ms(), deadline,
         policy, ctx.dump(), tier, hops, root, merge, summary.dump(), sched["max_model_attempts"],
         cfg["routing"]["max_upgrades"]});
    if (root.empty())
        db.rows("UPDATE tasks SET root=? WHERE id=?", {token(task), task["id"]});
    return {{"task_id", token(task)}, {"state", task["state"]}};
}
J Service::direct(string ns, string key, const J &b) {
    keys(b, {"context", "pool", "ttl_ms"});
    label(key);
    auto old = db.one("SELECT * FROM receipts WHERE ns=? AND scope='task' AND key=?", {ns, key});
    if (!old.is_null()) {
        require(old["body"] == b.dump(), "idempotency conflict", 409);
        return parse(old["response"]);
    }
    int pool = pool_of(b, "interactive");
    auto ttl = number(
        b.value("ttl_ms", cfg["scheduler"]["deadline_real_ms"][pool < 2 ? "interactive" : "research"]),
        1, 100000000);
    auto r = submit(ns, nullptr, "task", pool, service_ms() + ttl, nullptr, b.at("context"));
    db.rows("INSERT INTO receipts VALUES(?,'task',?,?,?)", {ns, key, b.dump(), r.dump()});
    return r;
}
J Service::emit(string ns, string name, const J &b) {
    keys(b, {"event_id", "type", "strength", "merge_key", "version", "ttl_ms", "pool",
             "parent_result_id", "source", "object"});
    auto key = label(b.at("event_id"));
    auto scope = "event/" + name;
    auto old = db.one("SELECT * FROM receipts WHERE ns=? AND scope=? AND key=?", {ns, scope, key});
    if (!old.is_null()) {
        require(old["body"] == b.dump(), "event conflict", 409);
        return parse(old["response"]);
    }
    auto a = db.one("SELECT * FROM agents WHERE ns=? AND name=? AND enabled=1", {ns, name});
    require(!a.is_null(), "not found", 404);
    require(a["version"] == number(b.at("version"), 1), "stale version", 409);
    auto type = label(b.at("type"));
    auto strength = b.value("strength", 1.);
    require(strength >= 0 && strength <= 1, "strength");
    int pool = pool_of(b, "situation");
    auto ttl =
        number(b.value("ttl_ms",
                       cfg["scheduler"]["deadline_real_ms"][pool < 2 ? "interactive" : "background"]),
               1, 100000000);
    J parent;
    if (b.contains("parent_result_id")) {
        parent = db.one("SELECT hops,root FROM tasks WHERE ns=? AND id=? AND state='accepted'",
                        {ns, task_id(label(b.at("parent_result_id")))});
        require(!parent.is_null(), "parent not accepted", 409);
        require(parent["hops"] < cfg["activation"].value("max_hops", 8), "propagation limit", 409);
    }
    J receipt;
    if (pool >= 2 && strength < cfg["activation"].value("threshold", 0.0)) {
        receipt = {{"state", "filtered"}};
    } else {
        J summary = {{"first", key},
                     {"last", key},
                     {"count", 1},
                     {"peak", strength},
                     {"type", type},
                     {"source", b.value("source", "")},
                     {"object", b.value("object", "")}};
        string merge;
        J prev;
        if (b.contains("merge_key")) {
            merge = J::array({label(b.at("merge_key")), type, summary["source"], summary["object"],
                              pool, parent})
                        .dump();
            prev = db.one("SELECT id,summary FROM tasks WHERE agent=? AND state='Queued' AND "
                          "merge_key=? AND deadline>? AND created>=? ORDER BY id DESC LIMIT 1",
                          {a["id"], merge, service_ms(), service_ms() - 1000});
        }
        if (!prev.is_null()) {
            auto v = parse(prev["summary"]);
            v["count"] = v["count"].get<int>() + 1;
            v["last"] = key;
            v["peak"] = std::max(strength, v["peak"].get<double>());
            db.rows("UPDATE tasks SET summary=?,deadline=min(deadline,?) WHERE id=?",
                    {v.dump(), service_ms() + ttl, prev["id"]});
            receipt = {{"task_id", token(prev)}, {"state", "Queued"}};
            ++merged;
        } else
            receipt = submit(ns, a, "event", pool, service_ms() + ttl, summary, {}, merge, parent);
    }
    db.rows("INSERT INTO receipts VALUES(?,?,?,?,?)", {ns, scope, key, b.dump(), receipt.dump()});
    return receipt;
}
J Service::call(string ns, string op, string id, const J &b, string key) {
    if (op == "agent") {
        keys(b, {"version", "profile", "weight", "period_sim_seconds", "status"});
        auto version = number(b.at("version"), 1);
        string profile = b.value("profile", "");
        require(profile.empty() || std::any_of(cfg["profiles"].begin(), cfg["profiles"].end(),
                                               [&](auto &p) { return p["name"] == profile; }),
                "profile");
        auto weight = number(b.value("weight", J(1)), 1, 1000);
        auto period = number(b.value("period_sim_seconds", J(0)));
        string status = b.value("status", "active");
        require(status == "active" || status == "sleeping" || status == "revoked" ||
                    status == "deleted",
                "status");
        auto a = db.one("SELECT * FROM agents WHERE ns=? AND name=?", {ns, id});
        if (!a.is_null()) {
            if (a["spec"] == b.dump())
                return b;
            require(version > a["version"] && parse(a["spec"]).value("status", "") != "deleted",
                    "agent conflict", 409);
            db.rows("UPDATE tasks SET state='stale',error='agent_changed' WHERE agent=? AND state IN "
                    "('Queued','Ready','Prepared','Running','Backoff','AwaitingCommit')",
                    {a["id"]});
            invalidated += 1;
        }
        db.rows(
            R"(INSERT INTO agents(ns,name,version,spec,profile,weight,period,due,enabled) VALUES(?,?,?,?,?,?,?,?,?)
        ON CONFLICT(ns,name) DO UPDATE SET version=excluded.version,spec=excluded.spec,profile=excluded.profile,
        weight=excluded.weight,period=excluded.period,due=excluded.due,enabled=excluded.enabled)",
            {ns, id, version, b.dump(), profile, weight, period, period ? i64(sim) + period : 0,
             status == "active" ? 1 : 0});
        if (!dirty)
            save();
        dirty = true;
        return b;
    }
    if (op == "event")
        return emit(ns, id, b);
    if (op == "task")
        return direct(ns, key, b);
    auto t = db.one("SELECT * FROM tasks WHERE ns=? AND id=?", {ns, task_id(id)});
    require(!t.is_null(), "not found", 404);
    if (op == "get") {
        J r = {{"task_id", id},
               {"state", t["state"]},
               {"version", t["version"]},
               {"attempt", t["attempt"]},
               {"error", t["error"]},
               {"policy_version", t["policy"]},
               {"tier", level(t["tier"])},
               {"root", t["root"]},
               {"deadline_ms", t["deadline"]}};
        if (!t["ack"].is_null())
            r["ack"] = parse(t["ack"]);
        if (t["state"] == "AwaitingCommit" || t["state"] == "accepted")
            r["result"] = parse(t["result"]);
        return r;
    }
    if (op == "cancel") {
        if (t["state"] == "Cancelled")
            return {{"state", "Cancelled"}};
        require(t["state"] == "Queued" || t["state"] == "Ready" || t["state"] == "Prepared" ||
                    t["state"] == "Running" || t["state"] == "Backoff",
                "already delivered", 409);
        db.rows("UPDATE tasks SET state='Cancelled' WHERE id=?", {t["id"]});
        for (auto &f : flights)
            if (f.id == t["id"])
                f.cancel.request_stop();
        return {{"state", "Cancelled"}};
    }
    if (op == "context") {
        keys(b, {"nonce", "context"});
        require(t["nonce"] == b.at("nonce") && !t["agent"].is_null(), "bad nonce", 409);
        auto &ctx = b.at("context");
        if (t["ctx"] != "null") {
            require(t["ctx"] == ctx.dump(), "context conflict", 409);
            return {{"task_id", id}};
        }
        require(t["state"] == "Ready" && t["deadline"] > service_ms(), "inactive", 409);
        auto tier = select(cfg, ctx);
        db.rows("UPDATE tasks SET state='Prepared',ctx=?,tier=? WHERE id=?",
                {ctx.dump(), tier, t["id"]});
        return {{"task_id", id}};
    }
    require(op == "ack", "not found", 404);
    keys(b, {"status", "commit_ref"});
    if (!t["ack"].is_null()) {
        require(t["ack"] == b.dump(), "receipt conflict", 409);
        return b;
    }
    string status = b.at("status");
    require(status == "accepted" || status == "stale" || status == "rejected" || status == "expired",
            "ack");
    if (status == "accepted")
        label(b.at("commit_ref"));
    require(t["state"] == "AwaitingCommit" && (status != "accepted" || t["deadline"] > service_ms()),
            "inactive result", 409);
    db.rows("UPDATE tasks SET ack=?,state=? WHERE id=?", {b.dump(), status, t["id"]});
    if (status == "stale" && !t["agent"].is_null() && t["deadline"] > service_ms()) {
        auto a = db.one("SELECT * FROM agents WHERE id=?", {t["agent"]});
        submit(ns, a, "reobserve", t["pool"], t["deadline"], parse(t["summary"]));
    }
    return b;
}
J Service::poll(string ns, i64 after) {
    J items = J::array();
    auto rows = db.rows(R"(SELECT t.*,a.name FROM tasks t LEFT JOIN agents a ON a.id=t.agent
      WHERE t.ns=? AND t.state IN ('Ready','AwaitingCommit') AND t.seq>? AND t.deadline>? ORDER BY t.seq LIMIT 32)",
                        {ns, after, service_ms()});
    for (auto &t : rows) {
        J r = {{"task_id", token(t)}, {"agent_id", t["name"]},        {"version", t["version"]},
               {"cursor", t["seq"]},  {"deadline_ms", t["deadline"]}, {"root", t["root"]},
               {"hops", t["hops"]}};
        if (t["state"] == "Ready") {
            r["kind"] = "context";
            r["nonce"] = t["nonce"];
            r["reason"] = t["reason"];
            r["summary"] = parse(t["summary"]);
        } else {
            r["kind"] = "result";
            r["result"] = parse(t["result"]);
        }
        after = t["seq"];
        items.push_back(std::move(r));
    }
    return {{"items", items}, {"cursor", after}};
}
J Service::invoke(string ns, string op, string id, J body, string key) {
    if (op == "batch" || op == "tasks") {
        keys(body, {"items"});
        require(body.at("items").is_array() && body.at("items").size() <= 256, "batch");
        J out = J::array();
        for (auto &item : body.at("items")) {
            try {
                auto result =
                    op == "batch"
                        ? invoke(ns, "event", label(item.at("agent_id")), item.at("event"), "")
                        : invoke(ns, "task", "", item.at("task"), label(item.at("key")));
                out.push_back({{"status", 200}, {"receipt", result}});
            } catch (const Error &e) {
                out.push_back({{"status", e.status}, {"error", e.what()}});
            } catch (const J::exception &) {
                out.push_back({{"status", 422}});
            }
        }
        return {{"items", out}};
    }
    Lock lock(mutex);
    try {
        require(!failed, "storage unavailable", 503);
        if (op == "poll") {
            keys(body, {"cursor", "wait_ms"});
            auto after = number(body.value("cursor", J(0)), 0, INT64_MAX);
            auto end =
                steady_clock::now() + milliseconds(number(body.value("wait_ms", J(0)), 0, 10000));
            auto r = poll(ns, after);
            while (r["items"].empty() && !draining && steady_clock::now() < end) {
                cv.wait_until(lock, end);
                r = poll(ns, after);
            }
            return r;
        }
        if (op == "get")
            return call(ns, op, id, body, key);
        require(!draining || op == "ack" || op == "cancel", "draining", 503);
        Store::Tx tx(db);
        auto r = call(ns, op, id, body, key);
        tx.commit();
        cv.notify_all();
        return r;
    } catch (const StorageFailure &) {
        failed = true;
        throw Error(503, "storage unavailable");
    }
}
void Service::save() {
    db.put("sim", sim);
    for (auto &g : groups) {
        auto state = g.sampler.checkpoint();
        db.put(g.key, {{"rng", state.stream.state},
                       {"hazard", state.hazard},
                       {"draws", state.draws},
                       {"used", g.used}});
    }
}
void Service::rebuild() {
    wheel = TimerWheel({std::uint64_t(sim)});
    groups.clear();
    std::map<std::pair<string, string>, std::vector<AgentControlBlock>> members;
    for (auto &a :
         db.rows("SELECT * FROM agents WHERE enabled=1 AND (profile<>'' OR period>0) ORDER BY id")) {
        if (a["period"] > 0)
            wheel.schedule({std::max(a["due"].get<std::uint64_t>(), std::uint64_t(sim) + 1), a["id"],
                            a["version"]});
        if (a["profile"] != "")
            members[{a["ns"], a["profile"]}].push_back(
                {a["id"], a["version"], {}, a["vr"], a["weight"]});
    }
    for (auto &[pair, actors] : members) {
        string key = "group/" + J::array({pair.first, pair.second}).dump();
        auto saved = db.get(key, nullptr);
        std::uint64_t seed = cfg["clock"]["seed"];
        for (unsigned char c : key)
            seed = (seed ^ c) * 1099511628211ULL;
        ClockState state{{seed}, 0, 0};
        std::set<Id> used;
        if (!saved.is_null()) {
            state = {{saved["rng"]}, saved["hazard"], saved["draws"]};
            used = saved["used"].get<std::set<Id>>();
        }
        std::vector<Id> ids;
        std::vector<double> weights;
        for (auto &a : actors) {
            ids.push_back(a.row);
            weights.push_back(a.weight);
        }
        for (auto &p : cfg["profiles"])
            if (p["name"] == pair.second) {
                Activation sampler(weights, density(cfg), p["mean_sim_seconds"], p["count"], state);
                if (density(cfg) == Density::shuffle)
                    sampler.restore_epoch(ids, used);
                groups.push_back({key, std::move(ids), std::move(sampler), std::move(used)});
                break;
            }
    }
    dirty = false;
}
void Service::advance(MonoTime now) {
    if (paused || draining) {
        last = now;
        return;
    }
    if (dirty)
        rebuild();
    auto elapsed = duration<double>(now - last).count() * cfg["clock"]["scale"].get<double>();
    last = now;
    sim += elapsed;
    bool changed = false;
    auto generate = [&](Id id, string reason) {
        ++activated;
        changed = true;
        auto a = db.one("SELECT * FROM agents WHERE id=? AND enabled=1", {id});
        if (a.is_null())
            return;
        try {
            if (!db.one("SELECT 1 FROM tasks WHERE agent=? AND reason=? AND state='Queued'",
                        {id, reason})
                     .is_null()) {
                ++merged;
                return;
            }
            submit(a["ns"], a, reason, reason == "periodic" ? 2 : 5,
                   service_ms() + cfg["scheduler"]["deadline_real_ms"]["background"].get<i64>(),
                   nullptr);
        } catch (const Error &e) {
            if (e.status != 429)
                throw;
            ++deferred;
        }
    };
    for (auto &t : wheel.advance({std::uint64_t(sim)})) {
        auto a =
            db.one("SELECT * FROM agents WHERE id=? AND version=? AND enabled=1", {t.id, t.generation});
        if (a.is_null())
            continue;
        if (a["period"] == 0)
            continue;
        generate(t.id, "periodic");
        t.due = std::uint64_t(sim) + a["period"].get<std::uint64_t>();
        db.rows("UPDATE agents SET due=? WHERE id=?", {t.due, t.id});
        wheel.schedule(t);
    }
    for (auto &g : groups)
        g.sampler.advance(elapsed, [&](double, std::size_t i) {
            if (density(cfg) == Density::shuffle) {
                g.used.insert(g.ids.at(i));
                if (g.used.size() == g.ids.size())
                    g.used.clear();
            }
            generate(g.ids.at(i), "autonomous");
        });
    if (changed || now - checkpoint >= 1s) {
        save();
        checkpoint = now;
    }
}
void Service::promote(i64 now) {
    db.rows("UPDATE tasks SET state='Expired',error='deadline' WHERE deadline<=? AND state IN "
            "('Queued','Ready','Prepared','Running','Backoff','AwaitingCommit')",
            {now});
    db.rows("UPDATE tasks SET state='Prepared' WHERE state='Backoff' AND again<=?", {now});
    auto queued = db.rows(R"(SELECT min(q.id) AS id FROM tasks q WHERE q.state='Queued' AND NOT EXISTS
        (SELECT 1 FROM tasks a WHERE a.agent=q.agent AND a.state IN ('Ready','Prepared','Running','Backoff','AwaitingCommit'))
        GROUP BY q.agent LIMIT 256)");
    for (auto &q : queued)
        db.rows("UPDATE tasks SET state='Ready',seq=? WHERE id=?", {db.serial("seq"), q["id"]});
    if (!queued.empty())
        cv.notify_all();
}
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
        R"(SELECT t.id,t.pool,t.deadline,coalesce(a.vr,0) AS vr FROM tasks t LEFT JOIN agents a ON a.id=t.agent WHERE t.state='Prepared' AND t.tier=?)",
        {tier});
    for (auto &r : ready)
        scheduler.enqueue({r["id"], r["pool"], r["vr"], r["deadline"]});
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
        Store::Tx tx(db);
        now = service_ms();
        auto t = db.one("SELECT * FROM tasks WHERE id=?", {w->id});
        if (t["deadline"] <= now) {
            tx.commit();
            continue;
        }
        auto ctx = parse(t["ctx"]);
        int attempt = t["attempt"].get<int>() + 1;
        auto kind = t["agent"].is_null() ? "task" : "agent";
        auto amount = m.value("flat_micro_usd", 0);
        if (m["provider"] == "cloud" &&
            (!cfg["billing"]["allow_paid"].get<bool>() || !ctx.value("allow_cloud", false))) {
            db.rows("UPDATE tasks SET state='Failed',error='cloud_disabled' WHERE id=?", {w->id});
            tx.commit();
            continue;
        }
        int input = int(ctx.dump().size()) + 64;
        int output = ctx.value("max_output", cfg["models"][level(tier)]["max_output"].get<int>());
        if (input > m["max_input"] || output > cfg["models"][level(tier)]["max_output"]) {
            db.rows("UPDATE tasks SET state='Failed',error='capacity_changed' WHERE id=?", {w->id});
            tx.commit();
            continue;
        }
        auto day = utc() / 86400000;
        if (amount) {
            auto used = db.one("SELECT coalesce(sum(amount),0) AS n FROM ledger WHERE day=? AND kind=?",
                               {day, kind})["n"]
                            .get<i64>();
            if (!affordable(cfg["billing"]["daily_micro_usd"][kind], used, amount)) {
                db.rows("UPDATE tasks SET state='Failed',error='budget' WHERE id=?", {w->id});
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
                      token(t),
                      attempt,
                      int(std::min<i64>(30000, w->deadline - now)),
                      cfg["clock"]["seed"]};
        std::stop_source source;
        auto start = steady_clock::now();
        auto future = workers.submit(std::move(job), source.get_token());
        flights.push_back({w->id, tier, w->pool, start, std::move(source), std::move(future)});
        ++d.running;
        ++dispatched;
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
    if (!active)
        return;
    if (r.error.empty()) {
        d.failures = 0;
        d.reopen = 0;
    } else if (++d.failures >= 3)
        d.reopen = now + 2000;
    if (t["deadline"] <= now) {
        db.rows("UPDATE tasks SET state='Expired',error='deadline' WHERE id=?", {job.id});
        return;
    }
    auto ctx = parse(t["ctx"]);
    if (r.error.empty()) {
        J result = {{"action", r.action},
                    {"result_id", token(t)},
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
void Service::drive(std::stop_token stop) {
    Lock lock(mutex);
    try {
        while (!stop.stop_requested() && !failed) {
            auto now = steady_clock::now();
            Store::Tx tx(db);
            advance(now);
            promote(service_ms());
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
            Store::Tx tx(db);
            save();
            tx.commit();
        }
    } catch (const std::exception &e) {
        failed = true;
        std::cerr << "scheduler stopped: " << e.what() << '\n';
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
        Store::Tx tx(db);
        save();
        tx.commit();
        db.rows("PRAGMA wal_checkpoint(TRUNCATE)");
        db.rows("VACUUM INTO ?",
                {cfg["storage"]["path"].get<string>() + ".backup." + std::to_string(service_ms())});
    } else if (op == "reload") {
        for (auto k : {"interface", "storage", "models", "profiles", "activation", "clock", "mode"})
            require(next.at(k) == cfg.at(k), "restart required", 409);
        Store::Tx tx(db);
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
        o << "runtime_running{tier=\"" << level(t) << "\"} " << d.running
          << "\nruntime_admission_ratio{tier=\"" << level(t) << "\"} " << d.ctrl.limit
          << "\nruntime_circuit_open{tier=\"" << level(t) << "\"} " << (d.reopen > service_ms())
          << "\n";
    }
    return o.str();
}
} // namespace rt
