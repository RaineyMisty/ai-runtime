#include "contracts.hpp"
#include "service.hpp"
namespace rt {
std::unique_ptr<StorageBackend> open_store(const J &cfg) {
    std::unique_ptr<StorageBackend> store =
        std::make_unique<SqliteBackend>(cfg.at("storage").at("path"), modern(cfg));
    if (!modern(cfg))
        return store;
    store->exec(R"SQL(
        CREATE TABLE IF NOT EXISTS skills(ns TEXT,name TEXT,version TEXT,spec TEXT,digest TEXT,status TEXT,PRIMARY KEY(ns,name,version));
        CREATE TABLE IF NOT EXISTS bindings(ns TEXT,agent TEXT,skill TEXT,version TEXT,PRIMARY KEY(ns,agent,skill));
        CREATE INDEX IF NOT EXISTS skill_refs ON bindings(ns,skill,version);
        CREATE TABLE IF NOT EXISTS groups_v2(ns TEXT,name TEXT,spec TEXT,state TEXT,revision INTEGER,PRIMARY KEY(ns,name));
        CREATE TABLE IF NOT EXISTS members(id INTEGER PRIMARY KEY AUTOINCREMENT,ns TEXT,group_id TEXT,name TEXT,weight INTEGER,period INTEGER,UNIQUE(ns,group_id,name));
        CREATE INDEX IF NOT EXISTS memberships ON members(ns,name);
        CREATE TABLE IF NOT EXISTS signals(ns TEXT,group_id TEXT,name TEXT,value REAL,at_tick REAL,fired REAL,PRIMARY KEY(ns,group_id,name));
        CREATE TABLE IF NOT EXISTS pages(ns TEXT,group_id TEXT,key TEXT,cursor INTEGER,digest TEXT,page TEXT,expires INTEGER,PRIMARY KEY(ns,group_id,key,cursor));
        CREATE INDEX IF NOT EXISTS page_ttl ON pages(expires);
        CREATE TABLE IF NOT EXISTS requests(ns TEXT,key TEXT,digest TEXT,task INTEGER UNIQUE,ended INTEGER,PRIMARY KEY(ns,key));
        CREATE INDEX IF NOT EXISTS request_ttl ON requests(ended);
        CREATE TABLE IF NOT EXISTS technical(task INTEGER,at_ms INTEGER,code TEXT);
        CREATE INDEX IF NOT EXISTS logs_ttl ON technical(at_ms);
        PRAGMA user_version=2;
        COMMIT;
    )SQL");
    return store;
}
void Service::prune(i64 now) {
    auto &ttl = cfg.at("retention");
    auto cutoff = [&](string key) { return now - 1000 * ttl.at(key).get<i64>(); };
    db.rows("DELETE FROM technical WHERE at_ms<=?", {cutoff("technical_logs")});
    db.rows("UPDATE tasks SET ctx=NULL WHERE ctx IS NOT NULL AND id IN (SELECT task FROM requests "
            "WHERE ended<=?)",
            {cutoff("inference_input")});
    db.rows("UPDATE tasks SET result=NULL WHERE result IS NOT NULL AND id IN (SELECT task FROM "
            "requests WHERE ended<=?)",
            {cutoff("inference_output")});
    db.rows("UPDATE ledger SET usage=NULL WHERE usage IS NOT NULL AND id IN (SELECT task FROM requests "
            "WHERE ended<=?)",
            {cutoff("usage_ledger")});
    db.rows("DELETE FROM tasks WHERE id IN (SELECT task FROM requests WHERE ended<=?)",
            {cutoff("idempotency")});
    db.rows("DELETE FROM requests WHERE ended<=?", {cutoff("idempotency")});
    db.rows("DELETE FROM pages WHERE expires<=? AND NOT EXISTS (SELECT 1 FROM groups_v2 g WHERE "
            "g.ns=pages.ns AND g.name=pages.group_id AND json_extract(g.state,'$.pending')=pages.key)",
            {now});
    // Keep reservations and the current UTC window even with zero usage retention.
    db.rows("DELETE FROM ledger WHERE day<? AND status='settled'",
            {std::min(utc() / 86400000, cutoff("usage_ledger") / 86400000)});
}
void Service::finish(i64 task, string state, string error, i64 now, J result) {
    auto &ttl = cfg.at("retention");
    if (ttl["inference_output"] == 0 && waiters.contains(task) && !result.is_null())
        transient[task] = result;
    J saved = ttl["inference_output"] == 0 || result.is_null() ? J(nullptr) : J(result.dump());
    db.rows("UPDATE tasks SET state=?,error=?,result=?,ctx=CASE WHEN ?=0 THEN NULL ELSE ctx "
            "END,summary=NULL WHERE id=?",
            {state, error, saved, ttl["inference_input"], task});
    db.rows("UPDATE requests SET ended=? WHERE task=?", {now, task});
    if (ttl["technical_logs"] != 0)
        db.rows("INSERT INTO technical VALUES(?,?,?)", {task, now, state});
    if (state == "Completed")
        ++counts.completed;
    cv.notify_all();
}
} // namespace rt
