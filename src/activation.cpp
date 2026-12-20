#include "contracts.hpp"
#include "service.hpp"
#include <algorithm>
#include <cmath>
#include <runtime/math.hpp>
#include <utility>
namespace rt {
namespace {
J decode(const J &j) {
    return J::parse(j.get_ref<const string &>());
}
double bounded(const J &x, double lo, double hi) {
    require(x.is_number() && x.get<double>() >= lo && x.get<double>() <= hi, "numeric range");
    return x.get<double>();
}
J group_spec(const J &cfg, const J &b, J prior) {
    auto &defaults = cfg.at("activation");
    if (prior.is_null()) {
        prior = J::object();
        for (auto k : {"mode", "density", "mean_ticks", "period_ticks"})
            prior[k] = defaults.at(k);
        prior["seed"] = cfg.at("clock").at("seed");
        prior["clock"] = cfg.at("clock").at("source");
    }
    for (auto &[k, v] : b.items())
        if (k != "members" && k != "group_id" && k != "revision")
            prior[k] = v;
    fields(prior, {"mode", "mean_ticks", "density", "period_ticks", "seed", "clock", "stochastic",
                   "threshold", "cooldown_ticks", "decay_per_tick"});
    string mode = prior.at("mode"), clock = prior.at("clock");
    require(mode == "independent_rate" || mode == "fixed_density" || mode == "shuffle_epoch",
            "density mode");
    require(clock == "realtime" || clock == "simulation" || clock == "external", "clock");
    integer(prior.at("seed"), 0, INT64_MAX);
    integer(prior.at("period_ticks"));
    bounded(prior.at("density"), .0001, 1e6);
    bounded(prior.at("mean_ticks"), .0001, 1e12);
    bounded(prior.value("threshold", J(1)), 0, 1e15);
    bounded(prior.value("decay_per_tick", J(0)), 0, 1e6);
    integer(prior.value("cooldown_ticks", J(0)));
    require(prior.value("stochastic", J(true)).is_boolean(), "stochastic");
    return prior;
}
struct Population {
    std::vector<string> names;
    std::vector<Id> ids;
    std::vector<double> weights;
    std::vector<std::uint64_t> periods;
    explicit Population(const J &members) {
        for (auto &m : members) {
            names.push_back(m.at("name"));
            ids.push_back(m.at("rowid"));
            weights.push_back(m.at("weight"));
            periods.push_back(m.at("period"));
        }
    }
};
// A page stops at an exact event boundary. Persist the residual hazard and
// the last periodic member at that instant, so no event is drawn speculatively.
J page(const J &spec, J &st, const Population &p, bool sample, int limit, double end) {
    auto mode = spec.at("mode") == "shuffle_epoch"   ? Density::shuffle
                : spec.at("mode") == "fixed_density" ? Density::fixed
                                                     : Density::independent;
    Activation stream(p.weights, mode, spec.at("mean_ticks"), spec.at("density"),
                      {{st.at("stream")}, st.at("hazard"), st.at("draws")});
    auto used = st.at("used").get<std::set<Id>>();
    if (mode == Density::shuffle)
        stream.restore_epoch(p.ids, used);
    J items = J::array();
    double tick = st.at("tick"), origin = st.value("origin", tick);
    auto record = [&](std::size_t index, string kind) {
        items.push_back(
            {{"agent_id", p.names.at(index)}, {"offset_ticks", tick - origin}, {"kind", kind}});
        if (mode == Density::shuffle && kind != "periodic") {
            used.insert(p.ids.at(index));
            if (used.size() == p.ids.size())
                used.clear();
        }
    };
    bool more = false;
    if (sample) {
        require(!p.ids.empty(), "no eligible members", 409);
        record(stream.draw(), "sample");
    } else {
        auto floor = std::uint64_t(tick);
        TimerWheel wheel({floor});
        std::priority_queue<Timer, std::vector<Timer>, std::greater<>> timers;
        for (std::size_t i = 0; i < p.ids.size(); ++i) {
            auto period = p.periods[i] ? p.periods[i] : spec.at("period_ticks").get<std::uint64_t>();
            if (!period)
                continue;
            if (st.contains("period_after") && i > st.at("period_after").get<std::size_t>() &&
                floor % period == 0)
                timers.push({floor, Id(i), period});
            else
                wheel.schedule({(floor / period + 1) * period, Id(i), period});
        }
        for (auto timer : wheel.advance({std::uint64_t(end)}))
            timers.push(timer);
        auto enabled = spec.value("stochastic", true);
        while (true) {
            auto wait = enabled ? stream.until() : INFINITY;
            auto next = timers.empty() ? INFINITY : double(timers.top().due);
            bool random = wait <= end - tick && wait <= next - tick;
            if (!random && next > end) {
                if (enabled)
                    stream.advance(end - tick,
                                   [](double, auto) { throw std::logic_error("event ordering"); });
                tick = end;
                st.erase("period_after");
                break;
            }
            if (int(items.size()) == limit) {
                more = true;
                break;
            }
            if (random) {
                tick += wait;
                st.erase("period_after");
                stream.advance(wait, [&](double, std::size_t i) { record(i, "stochastic"); });
            } else {
                if (enabled)
                    stream.advance(next - tick,
                                   [](double, auto) { throw std::logic_error("timer ordering"); });
                tick = next;
                auto timer = timers.top();
                timers.pop();
                record(timer.id, "periodic");
                st["period_after"] = timer.id;
                timer.due += timer.generation;
                if (timer.due <= end)
                    timers.push(timer);
            }
        }
    }
    auto state = stream.checkpoint();
    st["tick"] = tick;
    st["stream"] = state.stream.state;
    st["hazard"] = state.hazard;
    st["draws"] = state.draws;
    st["used"] = used;
    return {{"activations", items}, {"has_more", more}};
}
} // namespace
void Service::unlocked_group(string ns, string group) {
    auto g =
        db.one("SELECT json_extract(state,'$.pending') pending FROM groups_v2 WHERE ns=? AND name=?",
               {ns, group});
    require(!g.is_null(), "group not found", 404);
    require(g.at("pending").is_null(), "advance in progress", 409);
}
void Service::add_member(string ns, string group, string name, const J &spec) {
    unlocked_group(ns, group);
    fields(spec, {"agent_id", "weight", "period_ticks"});
    auto weight = integer(spec.value("weight", J(1)), 1, 10000),
         period = integer(spec.value("period_ticks", J(0)));
    db.rows(
        R"(INSERT INTO members(ns,group_id,name,weight,period) VALUES(?,?,?,?,?) ON CONFLICT(ns,group_id,name)
    DO UPDATE SET weight=excluded.weight,period=excluded.period)",
        {ns, group, name, weight, period});
    require(db.one("SELECT count(*) n FROM members WHERE ns=? AND group_id=?", {ns, group}).at("n") <=
                cfg["activation"]["max_members"],
            "member limit", 429);
}
J Service::activation(string ns, string op, string id, J b, string key, bool automatic) {
    if (id.empty())
        id = identifier(b.at("group_id"));
    if (b.contains("group_id"))
        require(b.at("group_id") == id, "group id mismatch");
    auto g = db.one("SELECT * FROM groups_v2 WHERE ns=? AND name=?", {ns, id});
    auto &opts = cfg["activation"];
    bool create = op == "create_group";
    if (!create)
        require(!g.is_null(), "group not found", 404);
    else {
        require(g.is_null(), "group exists", 409);
        require(db.one("SELECT count(*) n FROM groups_v2 WHERE ns=?", {ns}).at("n") <
                    opts["max_groups"],
                "group limit", 429);
    }
    i64 revision = create ? 0 : g.at("revision").get<i64>();
    J st = create ? J{} : decode(g.at("state")), spec = create ? J{} : decode(g.at("spec"));
    if (op == "group")
        return {{"group_id", id},
                {"revision", revision},
                {"policy", spec},
                {"tick", st["tick"]},
                {"draws", st["draws"]},
                {"pending", st.value("pending", J(nullptr))},
                {"queued", st["queue"].size()},
                {"members",
                 db.one("SELECT count(*) n FROM members WHERE ns=? AND group_id=?", {ns, id}).at("n")}};
    if (create || op == "update_group") {
        if (!create) {
            unlocked_group(ns, id);
            if (b.contains("revision"))
                require(b["revision"] == revision, "group revision", 409);
            require(!b.contains("seed") || b["seed"] == spec["seed"], "seed is immutable", 409);
            if (b.contains("mode") && b["mode"] != spec["mode"])
                st["used"] = J::array();
        }
        spec = group_spec(cfg, b, spec);
        if (create) {
            auto seed = spec["seed"].get<std::uint64_t>();
            if (!b.contains("seed"))
                for (unsigned char c : J::array({ns, id}).dump())
                    seed = (seed ^ c) * 1099511628211ULL;
            st = {{"tick", 0.}, {"stream", seed},     {"hazard", 0.},
                  {"draws", 0}, {"used", J::array()}, {"queue", J::array()}};
        }
        st["observed"] = realtime.read().count();
        db.rows("INSERT OR REPLACE INTO groups_v2 VALUES(?,?,?,?,?)",
                {ns, id, spec.dump(), st.dump(), ++revision});
        if (b.contains("members")) {
            require(b["members"].is_array() && b["members"].size() <= opts["max_members"], "members");
            db.rows("DELETE FROM members WHERE ns=? AND group_id=?", {ns, id});
            db.rows("DELETE FROM signals WHERE ns=? AND group_id=?", {ns, id});
            std::set<string> names;
            for (auto &m : b["members"]) {
                auto name = identifier(m.at("agent_id"));
                require(names.insert(name).second, "duplicate member");
                fields(m, {"agent_id", "weight", "period_ticks"});
                db.rows("INSERT INTO members(ns,group_id,name,weight,period) VALUES(?,?,?,?,?)",
                        {ns, id, name, integer(m.value("weight", J(1)), 1, 10000),
                         integer(m.value("period_ticks", J(0)))});
            }
        }
        return {{"group_id", id}, {"next_revision", revision}};
    }
    if (op == "member" || op == "remove_member") {
        unlocked_group(ns, id);
        auto name = identifier(b.at("agent_id"));
        if (op == "member")
            add_member(ns, id, name, b);
        else {
            db.rows("DELETE FROM members WHERE ns=? AND group_id=? AND name=?", {ns, id, name});
            db.rows("DELETE FROM signals WHERE ns=? AND group_id=? AND name=?", {ns, id, name});
        }
        db.rows("UPDATE groups_v2 SET revision=revision+1 WHERE ns=? AND name=?", {ns, id});
        return {{"group_id", id}, {"next_revision", revision + 1}};
    }
    auto cursor = integer(b.value("cursor", J(0)), 0, INT64_MAX);
    auto canonical = b;
    canonical.erase("cursor");
    auto hash = digest(J::array({op, canonical}));
    auto now = service_ms();
    if (!automatic) {
        identifier(key);
        auto cached = db.one("SELECT * FROM pages WHERE ns=? AND group_id=? AND key=? AND cursor=?",
                             {ns, id, key, cursor});
        if (!cached.is_null()) {
            require(cached["digest"] == hash, "advance conflict", 409);
            return decode(cached["page"]);
        }
        if (cursor)
            require(st.value("pending", "") == key && st.value("cursor", i64{}) == cursor &&
                        st.at("digest") == hash,
                    "invalid continuation", 409);
        else if (op != "drain_events")
            require(!st.contains("pending"), "group busy", 409);
    }
    J response = {{"activations", J::array()}};
    double tick = st.at("tick");
    if (op == "signal") {
        fields(b, {"group_id", "agent_id", "value"});
        string agent = identifier(b.at("agent_id"));
        require(!db.one("SELECT 1 FROM members WHERE ns=? AND group_id=? AND name=?", {ns, id, agent})
                     .is_null(),
                "unknown member", 404);
        auto prev =
            db.one("SELECT * FROM signals WHERE ns=? AND group_id=? AND name=?", {ns, id, agent});
        double from = prev.is_null() ? 0
                                     : math::decay(prev.at("value"), spec.value("decay_per_tick", 0.),
                                                   tick - prev.at("at_tick").get<double>());
        auto value = math::accumulate(from, bounded(b.at("value"), -1e12, 1e12));
        double fired = prev.is_null() ? -1e15 : prev.at("fired").get<double>();
        if (math::crosses(from, value, spec.value("threshold", 1.)) &&
            tick - fired >= spec.value("cooldown_ticks", 0.)) {
            fired = tick;
            response["activations"].push_back(
                {{"agent_id", agent}, {"kind", "threshold"}, {"offset_ticks", 0}});
        }
        db.rows("INSERT OR REPLACE INTO signals VALUES(?,?,?,?,?,?)",
                {ns, id, agent, value, tick, fired});
        response["value"] = value;
    } else if (op == "drain_events") {
        response["activations"] = std::exchange(st["queue"], J::array());
    } else {
        fields(b, {"group_id", "delta_ticks", "page_size", "cursor"});
        bool sample = op == "sample";
        require(sample || automatic || spec["clock"] != "realtime",
                "externally advanced clock required", 409);
        auto limit = integer(b.value("page_size", opts["page_size"]), 1, 1024);
        auto delta = sample ? 0 : integer(b.at("delta_ticks"), 0, 1000000000000LL);
        if (!cursor && !st.contains("pending")) {
            ExternalClock external(Ticks{i64(tick)});
            SimulationClock simulator(Ticks{i64(tick)});
            ExternalClock &driver = spec["clock"] == "simulation" ? simulator : external;
            driver.advance(Ticks{delta});
            st["origin"] = tick;
            st["end"] = driver.read().count();
            require(st["end"] <= 1e13, "clock overflow");
        }
        auto members = db.rows("SELECT id AS rowid,name,weight,period FROM members WHERE ns=? AND "
                               "group_id=? ORDER BY name",
                               {ns, id});
        if (automatic) {
            limit = std::min<i64>(limit, opts["max_pending"].get<i64>() - i64(st["queue"].size()));
            if (limit <= 0) {
                ++deferred;
                return {};
            }
        }
        response = page(spec, st, Population(members), sample, int(limit), st.at("end"));
        if (response["has_more"] == true) {
            st["pending"] = key;
            st["digest"] = hash;
            st["cursor"] = cursor + 1;
            response["next_cursor"] = cursor + 1;
        } else
            for (auto k : {"pending", "origin", "end", "digest", "cursor"})
                st.erase(k);
        if (automatic) {
            for (auto &event : response["activations"])
                st["queue"].push_back(event);
            st["observed"] = realtime.read().count();
        }
    }
    response["group_id"] = id;
    response["tick"] = st.at("tick");
    response["next_revision"] = ++revision;
    db.rows("UPDATE groups_v2 SET revision=?,state=? WHERE ns=? AND name=?",
            {revision, st.dump(), ns, id});
    if (!automatic) {
        response["request_id"] = key;
        i64 ttl = std::max(cfg["retention"]["idempotency"].get<i64>(),
                           cfg["retention"]["activation_history"].get<i64>());
        db.rows("INSERT INTO pages VALUES(?,?,?,?,?,?,?)",
                {ns, id, key, cursor, hash, response.dump(), now + ttl * 1000});
    }
    if (op != "drain_events")
        activated += response["activations"].size();
    return response;
}
void Service::tick_groups() {
    if (paused || draining)
        return;
    auto now = realtime.read().count();
    for (auto &g : db.rows(
             "SELECT ns,name,json_extract(state,'$.observed') observed,json_extract(state,'$.pending') "
             "pending FROM groups_v2 WHERE json_extract(spec,'$.clock')='realtime'")) {
        auto delta = now - g["observed"].get<i64>();
        if (delta > 0 || !g["pending"].is_null())
            activation(g["ns"], "advance", g["name"], {{"delta_ticks", std::max<i64>(0, delta)}},
                       "internal", true);
    }
}
} // namespace rt
