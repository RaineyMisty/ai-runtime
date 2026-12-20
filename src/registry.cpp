#include "contracts.hpp"
#include "service.hpp"
#include <algorithm>
namespace rt {
void Service::seed(string ns) {
    StorageBackend::Tx tx(db);
    for (auto &definition : cfg.at("skills"))
        registry(ns, "publish", "", "", definition);
    tx.commit();
}
void Service::bind(string ns, string id, string skill, string version) {
    require(!db.one("SELECT 1 FROM agents WHERE ns=? AND name=?", {ns, id}).is_null(),
            "agent not found", 404);
    auto row =
        db.one("SELECT status FROM skills WHERE ns=? AND name=? AND version=?", {ns, skill, version});
    require(!row.is_null(), "skill not found", 404);
    require(row.at("status") == "active", "version unavailable", 409);
    db.rows("INSERT OR REPLACE INTO bindings VALUES(?,?,?,?)", {ns, id, skill, version});
}
J Service::skill_for(string ns, string agent, const J &request) {
    string name = identifier(request.at("skill"));
    auto row = db.one(
        R"(SELECT a.id,a.spec AS agent,s.spec,s.version FROM agents a JOIN bindings b ON a.ns=b.ns AND a.name=b.agent
        JOIN skills s ON s.ns=b.ns AND s.name=b.skill AND s.version=b.version
        WHERE a.ns=? AND a.name=? AND b.skill=? AND a.enabled=1 AND s.status!='deleted')",
        {ns, agent, name});
    require(!row.is_null(), "active binding not found", 404);
    if (request.contains("version"))
        require(row.at("version") == request.at("version"), "binding version conflict", 409);
    return row;
}
J Service::registry(string ns, string op, string id, string sub, const J &body) {
    if (op == "publish" || op == "validate_skill") {
        validate_skill(body);
        string name = identifier(body.at("id")), ver = identifier(body.at("version"));
        require(id.empty() || id == name, "skill id mismatch");
        if (op == "validate_skill")
            return {{"valid", true}};
        auto hash = digest(body);
        auto old = db.one("SELECT digest,status FROM skills WHERE ns=? AND name=? AND version=?",
                          {ns, name, ver});
        if (old.is_null())
            db.rows("INSERT INTO skills VALUES(?,?,?,?,?,'active')",
                    {ns, name, ver, body.dump(), hash});
        else
            require(old.at("digest") == hash && old.at("status") != "deleted", "immutable version",
                    409);
        return {
            {"id", name}, {"version", ver}, {"status", old.is_null() ? J("active") : old.at("status")}};
    }
    if (op == "skill") {
        auto rows = db.rows("SELECT version,spec,status FROM skills WHERE ns=? AND name=? AND "
                            "status!='deleted' ORDER BY rowid",
                            {ns, id});
        require(!rows.empty(), "skill not found", 404);
        for (auto &row : rows) {
            row["definition"] = J::parse(row.at("spec").get<string>());
            row.erase("spec");
            row["bindings"] =
                db.one("SELECT count(*) n FROM bindings WHERE ns=? AND skill=? AND version=?",
                       {ns, id, row.at("version")})
                    .at("n");
        }
        return {{"id", id}, {"versions", rows}};
    }
    if (op == "deprecate" || op == "delete_skill") {
        auto row =
            db.one("SELECT status FROM skills WHERE ns=? AND name=? AND version=?", {ns, id, sub});
        require(!row.is_null() && row.at("status") != "deleted", "version not found", 404);
        if (op == "delete_skill") {
            require(db.one("SELECT 1 FROM bindings WHERE ns=? AND skill=? AND version=? LIMIT 1",
                           {ns, id, sub})
                        .is_null(),
                    "version still bound", 409);
            db.rows("UPDATE skills SET status='deleted',spec=NULL WHERE ns=? AND name=? AND version=?",
                    {ns, id, sub});
        } else
            db.rows("UPDATE skills SET status='deprecated' WHERE ns=? AND name=? AND version=?",
                    {ns, id, sub});
        return {
            {"id", id}, {"version", sub}, {"status", op == "delete_skill" ? "deleted" : "deprecated"}};
    }
    if (op == "bind" || op == "unbind") {
        if (op == "bind") {
            fields(body, {"version"});
            bind(ns, id, sub, identifier(body.at("version")));
        } else
            db.rows("DELETE FROM bindings WHERE ns=? AND agent=? AND skill=?", {ns, id, sub});
        return {{"agent_id", id}, {"skill", sub}, {"bound", op == "bind"}};
    }
    if (op == "agents") {
        fields(body, {"items"});
        auto &items = body.at("items");
        require(items.is_array() && !items.empty() && items.size() <= 500, "agent batch");
        for (auto item : items) {
            auto name = identifier(item.at("id"));
            item.erase("id");
            registry(ns, "agent", name, "", item);
        }
        return {{"registered", items.size()}};
    }
    auto old = db.one("SELECT id,version,spec FROM agents WHERE ns=? AND name=?", {ns, id});
    if (op == "get_agent") {
        require(!old.is_null(), "agent not found", 404);
        auto spec = J::parse(old.at("spec").get<string>());
        spec["id"] = id;
        spec["groups"] = J::array();
        for (auto &row :
             db.rows("SELECT group_id FROM members WHERE ns=? AND name=? ORDER BY group_id", {ns, id}))
            spec["groups"].push_back(row.at("group_id"));
        spec["skills"] = db.rows(
            "SELECT skill,version FROM bindings WHERE ns=? AND agent=? ORDER BY skill", {ns, id});
        return spec;
    }
    require(op == "agent", "not found", 404);
    fields(body,
           {"revision", "weight", "groups", "resource_profile", "metadata_ref", "status", "skills"});
    auto revision = integer(body.value("revision", J(1)), 1);
    auto status = body.value("status", "active");
    require(status == "active" || status == "disabled", "status");
    auto weight = integer(body.value("weight", J(1)), 1, 10000);
    if (body.contains("metadata_ref"))
        require(body.at("metadata_ref").is_string() &&
                    body.at("metadata_ref").get_ref<const string &>().size() <= 1024,
                "metadata_ref");
    if (body.contains("resource_profile"))
        require(std::ranges::find(classes, body.at("resource_profile").get<string>()) != classes.end(),
                "resource profile");
    J spec = body;
    spec.erase("skills");
    spec["revision"] = revision;
    auto reply = J{{"id", id}, {"revision", revision}};
    if (!old.is_null()) {
        if (old.at("spec") == spec.dump()) {
            if (body.contains("skills")) {
                require(body.at("skills").is_array() && body.at("skills").size() <= 128, "skills");
                for (auto &ref : body.at("skills"))
                    require(
                        !db.one("SELECT 1 FROM bindings WHERE ns=? AND agent=? AND skill=? AND "
                                "version=?",
                                {ns, id, identifier(ref.at("skill")), identifier(ref.at("version"))})
                             .is_null(),
                        "agent binding conflict", 409);
            }
            return reply;
        }
        require(revision > old.at("version"), "agent revision conflict", 409);
        if (body.contains("groups") || status == "disabled") {
            for (auto &group :
                 db.rows("SELECT group_id FROM members WHERE ns=? AND name=?", {ns, id})) {
                unlocked_group(ns, group.at("group_id"));
                db.rows("UPDATE groups_v2 SET revision=revision+1 WHERE ns=? AND name=?",
                        {ns, group.at("group_id")});
            }
            db.rows("DELETE FROM members WHERE ns=? AND name=?", {ns, id});
            db.rows("DELETE FROM signals WHERE ns=? AND name=?", {ns, id});
        }
    }
    db.rows(R"(INSERT INTO agents(ns,name,version,spec,weight,enabled) VALUES(?,?,?,?,?,?)
        ON CONFLICT(ns,name) DO UPDATE SET version=excluded.version,spec=excluded.spec,weight=excluded.weight,enabled=excluded.enabled)",
            {ns, id, revision, spec.dump(), weight, int(status == "active")});
    if (body.contains("groups")) {
        require(body.at("groups").is_array() && body.at("groups").size() <= 128, "groups");
        if (status == "active")
            for (auto &group : body.at("groups")) {
                add_member(ns, identifier(group), id, {{"weight", weight}});
                db.rows("UPDATE groups_v2 SET revision=revision+1 WHERE ns=? AND name=?", {ns, group});
            }
    }
    if (body.contains("skills")) {
        require(body.at("skills").is_array() && body.at("skills").size() <= 128, "skills");
        for (auto &ref : body.at("skills"))
            bind(ns, id, identifier(ref.at("skill")), identifier(ref.at("version")));
    }
    return reply;
}
} // namespace rt
