#pragma once
#include "config.hpp"
#include <memory>
#include <sqlite3.h>
namespace rt {
struct StorageFailure : std::runtime_error {
    using std::runtime_error::runtime_error;
};
class Store {
    std::unique_ptr<sqlite3, decltype(&sqlite3_close_v2)> db{nullptr, sqlite3_close_v2};
    void check(int rc) {
        if (rc != SQLITE_OK)
            throw StorageFailure(sqlite3_errmsg(db.get()));
    }
    void exec(const char *sql) {
        check(sqlite3_exec(db.get(), sql, nullptr, nullptr, nullptr));
    }

  public:
    explicit Store(const string &path) {
        sqlite3 *p = nullptr;
        auto rc =
            sqlite3_open_v2(path.c_str(), &p, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr);
        db.reset(p);
        check(rc);
        exec("PRAGMA locking_mode=EXCLUSIVE; PRAGMA journal_mode=WAL; PRAGMA synchronous=FULL; PRAGMA "
             "trusted_schema=OFF;");
        if (one("PRAGMA user_version").at("user_version") > 1)
            throw StorageFailure("newer schema");
        exec(R"SQL(
        BEGIN IMMEDIATE;
        CREATE TABLE IF NOT EXISTS agents(
          id INTEGER PRIMARY KEY,ns TEXT,name TEXT,version INTEGER,spec TEXT,profile TEXT,
          weight INTEGER,period INTEGER,due INTEGER,enabled INTEGER,vr REAL DEFAULT 0,UNIQUE(ns,name));
        CREATE TABLE IF NOT EXISTS tasks(
          id INTEGER PRIMARY KEY AUTOINCREMENT, ns TEXT NOT NULL,agent INTEGER,version INTEGER,
          reason TEXT,state TEXT,pool INTEGER,created INTEGER,deadline INTEGER,policy INTEGER,
          nonce TEXT,ctx TEXT,tier INTEGER DEFAULT 0,attempt INTEGER DEFAULT 0,
          result TEXT,ack TEXT,error TEXT,again INTEGER DEFAULT 0,seq INTEGER,
          hops INTEGER,root TEXT,merge_key TEXT,summary TEXT,attempt_limit INTEGER,upgrade_limit INTEGER);
        CREATE UNIQUE INDEX IF NOT EXISTS owner ON tasks(agent)
          WHERE state IN ('Ready','Prepared','Running','Backoff','AwaitingCommit');
        CREATE INDEX IF NOT EXISTS inbox ON tasks(agent,state,id);
        CREATE INDEX IF NOT EXISTS dispatch ON tasks(state,tier,again);
        CREATE INDEX IF NOT EXISTS poll ON tasks(ns,state,seq);
        CREATE INDEX IF NOT EXISTS expiry ON tasks(deadline) WHERE state IN ('Queued','Ready','Prepared','Running','Backoff','AwaitingCommit');
        CREATE TABLE IF NOT EXISTS receipts(ns TEXT,scope TEXT,key TEXT,body TEXT,response TEXT, PRIMARY KEY(ns,scope,key));
        CREATE TABLE IF NOT EXISTS ledger(id INTEGER,attempt INTEGER,day INTEGER,kind TEXT,amount INTEGER,
          status TEXT,tier INTEGER,usage TEXT,PRIMARY KEY(id,attempt));
        CREATE INDEX IF NOT EXISTS budget ON ledger(day,kind);
        CREATE TABLE IF NOT EXISTS meta(key TEXT PRIMARY KEY,value TEXT);
        PRAGMA user_version=1;
        COMMIT;
        )SQL");
    }
    struct Tx {
        Store &store;
        bool active = true;
        explicit Tx(Store &s) : store(s) {
            store.exec("BEGIN IMMEDIATE");
        }
        Tx(const Tx &) = delete;
        void commit() {
            store.exec("COMMIT");
            active = false;
        }
        ~Tx() {
            if (active)
                sqlite3_exec(store.db.get(), "ROLLBACK", nullptr, nullptr, nullptr);
        }
    };
    using Args = std::initializer_list<J>;
    J rows(const char *sql, Args args = {}) {
        sqlite3_stmt *stmt = nullptr;
        check(sqlite3_prepare_v2(db.get(), sql, -1, &stmt, nullptr));
        std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> guard(stmt, sqlite3_finalize);
        int pos = 0;
        for (auto &a : args) {
            ++pos;
            if (a.is_null())
                check(sqlite3_bind_null(stmt, pos));
            else if (a.is_number_integer() || a.is_boolean())
                check(sqlite3_bind_int64(stmt, pos, a.get<i64>()));
            else if (a.is_number_float())
                check(sqlite3_bind_double(stmt, pos, a.get<double>()));
            else {
                auto &v = a.get_ref<const string &>();
                check(sqlite3_bind_text(stmt, pos, v.data(), static_cast<int>(v.size()),
                                        SQLITE_TRANSIENT));
            }
        }
        if (pos != sqlite3_bind_parameter_count(stmt))
            throw StorageFailure("bind count");
        J out = J::array();
        for (;;) {
            int rc = sqlite3_step(stmt);
            if (rc == SQLITE_DONE)
                return out;
            if (rc != SQLITE_ROW)
                check(rc);
            J row = J::object();
            for (int i = 0; i < sqlite3_column_count(stmt); ++i) {
                auto &v = row[sqlite3_column_name(stmt, i)];
                switch (sqlite3_column_type(stmt, i)) {
                case SQLITE_INTEGER:
                    v = sqlite3_column_int64(stmt, i);
                    break;
                case SQLITE_FLOAT:
                    v = sqlite3_column_double(stmt, i);
                    break;
                case SQLITE_TEXT:
                    v = string(reinterpret_cast<const char *>(sqlite3_column_text(stmt, i)),
                               sqlite3_column_bytes(stmt, i));
                    break;
                default:
                    v = nullptr;
                }
            }
            out.push_back(std::move(row));
        }
    }
    J one(const char *sql, Args args = {}) {
        auto r = rows(sql, args);
        return r.empty() ? J{} : std::move(r[0]);
    }
    J get(string key, J fallback) {
        auto r = one("SELECT value FROM meta WHERE key=?", {key});
        return r.is_null() ? fallback : J::parse(r["value"].get<string>());
    }
    void put(string key, const J &value) {
        rows("INSERT OR REPLACE INTO meta VALUES(?,?)", {key, value.dump()});
    }
    i64 serial(string key) {
        auto v = get(key, 0).get<i64>() + 1;
        put(key, v);
        return v;
    }
};
} // namespace rt
