#include "contracts.hpp"
#include "service.hpp"
#include <atomic>
#include <csignal>
#include <httplib.h>
#include <iostream>
#include <random>
namespace {
using namespace rt;
using namespace std::chrono_literals;
std::atomic_bool stopping{};
static_assert(std::atomic_bool::is_always_lock_free);
void halt(int) {
    stopping = true;
}
using Request = httplib::Request;
using Response = httplib::Response;
struct Gateway {
    Service &runtime;
    bool is_v2;
    size_t max_body;
    std::atomic_int sync_count{};
    string path;
    std::map<string, string> tenants;
    string admin;
    std::atomic_uint64_t seq{};
    std::atomic_int polls{};
    Gateway(Service &service, string file, const J &c)
        : runtime(service), is_v2(modern(c)),
          max_body(c.at("interface").value("max_body_bytes", 65536)), path(std::move(file)) {
        auto credentials = J::parse(read_file(c.at("interface").at("credential_file")));
        admin = credentials.at("admin");
        require(admin.size() >= 16, "admin credential");
        for (auto &[ns, v] : credentials.at("clients").items()) {
            auto secret = v.get<string>();
            require(!ns.empty() && secret.size() >= 16 && secret != admin &&
                        tenants.emplace("Bearer " + secret, ns).second,
                    "invalid credentials");
        }
        require(!tenants.empty(), "no clients");
        if (is_v2)
            for (auto &[token, ns] : tenants)
                runtime.seed(ns);
        seq = std::uint64_t(std::random_device{}()) << 32;
    }
    void handle(const Request &req, Response &res, string op, bool control) {
        auto id = std::to_string(++seq);
        auto trace = req.get_header_value("X-Trace-Id");
        if (trace.size() > 128 || trace.empty())
            trace = id;
        auto respond = [&](J data, int status) {
            data["schema_version"] = is_v2 ? 2 : 1;
            data["request_id"] = id;
            data["trace_id"] = trace;
            res.status = status;
            if (status == 429 || status == 503)
                res.set_header("Retry-After", "1");
            res.set_content(data.dump(), "application/json");
        };
        try {
            if (op == "ready") {
                auto r = runtime.manage(op);
                respond(r, r["ready"] == true ? 200 : 503);
                return;
            }
            auto auth = req.get_header_value("Authorization");
            if (control) {
                require(auth == "Bearer " + admin, "unauthorized", 401);
                auto action = req.matches[1].str();
                J next;
                if (action == "reload" || action == "validate") {
                    next = config(path);
                    if (action == "validate") {
                        respond({{"valid", true}}, 200);
                        return;
                    }
                }
                respond(runtime.manage(action, next), 200);
                return;
            }
            require(tenants.contains(auth), "unauthorized", 401);
            auto body = req.body.empty() ? J::object()
                                         : J::parse(req.body, [](int depth, J::parse_event_t, J &) {
                                               require(depth <= 32, "JSON nesting limit");
                                               return true;
                                           });
            require(body.is_object(), "object required");
            if (body.contains("schema_version")) {
                require(body["schema_version"] == (is_v2 ? 2 : 1), "schema_version");
                body.erase("schema_version");
            }
            string target = req.matches.size() > 1 ? req.matches[1].str() : "";
            struct Guard {
                std::atomic_int *n;
                ~Guard() {
                    if (n)
                        --*n;
                }
            } guard{nullptr};
            if (is_v2) {
                string sub = req.matches.size() > 2 ? req.matches[2].str() : "";
                auto key = req.get_header_value("Idempotency-Key");
                if (body.contains("request_id")) {
                    auto client = identifier(body.at("request_id"));
                    require(key.empty() || client == key, "conflicting request ID", 409);
                    key = client;
                    body.erase("request_id");
                }
                if (key.empty())
                    key = id;
                id = identifier(key);
                bool async = req.get_header_value("Prefer") == "respond-async";
                if (!async && (op == "infer" || op == "invoke" || op == "batch")) {
                    ++sync_count;
                    guard.n = &sync_count;
                    require(sync_count <= 12, "synchronous capacity", 429);
                }
                auto data = runtime.v2(tenants.at(auth), op, target, sub, body, key, async);
                id = data.value("request_id", id);
                respond(data, async && (op == "infer" || op == "invoke" || op == "batch") ? 202 : 200);
                return;
            }
            if (op == "poll") {
                ++polls;
                guard.n = &polls;
                require(polls <= 8, "poll limit", 429);
            }
            respond(runtime.invoke(tenants.at(auth), op, target, body,
                                   req.get_header_value("Idempotency-Key")),
                    200);
        } catch (const Error &e) {
            respond({{"error", e.what()}}, e.status);
        } catch (const J::exception &) {
            respond({{"error", "invalid JSON or field"}}, 422);
        } catch (const std::exception &) {
            respond({{"error", "unavailable"}}, 503);
        }
    }
    void routes(httplib::Server &app, httplib::Server &ops) {
        for (auto *s : {&app, &ops}) {
            s->set_payload_max_length(max_body);
            s->set_read_timeout(5, 0);
            s->set_write_timeout(5, 0);
            s->set_keep_alive_timeout(2);
        }
        app.new_task_queue = []() { return new httplib::ThreadPool(16, 512); };
        ops.new_task_queue = []() { return new httplib::ThreadPool(2, 8); };
        auto route = [this](string op, bool ctl = false) {
            return [this, op, ctl](const Request &q, Response &r) { handle(q, r, op, ctl); };
        };
        if (is_v2) {
            string key = "([a-zA-Z0-9_.-]{1,128})";
            auto agents = "/v2/agents/" + key, skills = "/v2/skills/" + key,
                 group = "/v2/activation/groups/" + key, request = "/v2/requests/" + key;
            app.Post("/v2/agents:batch", route("agents"));
            app.Put(agents, route("agent"));
            app.Get(agents, route("get_agent"));
            app.Put(agents + "/skills/" + key, route("bind"));
            app.Delete(agents + "/skills/" + key, route("unbind"));
            app.Post("/v2/skills", route("publish"));
            app.Post("/v2/skills:validate", route("validate_skill"));
            app.Get(skills, route("skill"));
            app.Post(skills + "/versions", route("publish"));
            app.Post(skills + "/versions/" + key + ":deprecate", route("deprecate"));
            app.Delete(skills + "/versions/" + key, route("delete_skill"));
            app.Post("/v2/activation/groups", route("act_create_group"));
            app.Get(group, route("act_group"));
            app.Put(group, route("act_update_group"));
            app.Put(group + "/members/" + key, route("act_member"));
            app.Delete(group + "/members/" + key, route("act_remove_member"));
            app.Post("/v2/activation/advance", route("act_advance"));
            app.Post("/v2/activation/sample", route("act_sample"));
            app.Post("/v2/activation/signals", route("act_signal"));
            app.Post("/v2/activation/drain", route("act_drain_events"));
            app.Post("/v2/infer", route("infer"));
            app.Post("/v2/infer:batch", route("batch"));
            app.Post("/v2/inference/estimate", route("estimate"));
            app.Post(agents + "/invoke", route("invoke"));
            app.Get(request, route("status"));
            app.Post(request + ":cancel", route("cancel"));
            app.Get("/v2/models", route("models"));
        } else {
            string agent = "/v1/agents/([a-zA-Z0-9_.-]{1,128})", task = "/v1/tasks/([1-9][0-9]{0,18})";
            app.Put(agent, route("agent"));
            app.Post(agent + "/events", route("event"));
            app.Post("/v1/events:batch", route("batch"));
            app.Post("/v1/tasks:batch", route("tasks"));
            app.Post("/v1/tasks", route("task"));
            app.Get(task, route("get"));
            app.Post(task + ":cancel", route("cancel"));
            app.Post("/v1/work:poll", route("poll"));
            app.Put(task + "/context", route("context"));
            app.Put("/v1/results/([1-9][0-9]{0,18})/ack", route("ack"));
        }
        app.Get("/livez", [](const Request &, Response &r) { r.set_content("alive\n", "text/plain"); });
        app.Get("/readyz", route("ready"));
        app.Get("/metrics", [this](const Request &, Response &r) {
            r.set_content(runtime.metrics(), "text/plain");
        });
        ops.Post("/admin/([a-z]+)", route("admin", true));
    }
};
} // namespace
int main(int argc, char **argv) {
    try {
        if (argc != 2)
            throw std::runtime_error("usage: runtimed CONFIG");
        auto cfg = config(argv[1]);
        Service service(cfg);
        Gateway gateway(service, argv[1], cfg);
        httplib::Server app, ops;
        gateway.routes(app, ops);
        auto [host, port] = address(cfg["interface"]["listen"]);
        auto [local, admin] = address(cfg["interface"]["admin"]);
        require(app.bind_to_port(host, port) && ops.bind_to_port(local, admin), "bind failed");
        std::signal(SIGINT, halt);
        std::signal(SIGTERM, halt);
#ifndef _WIN32
        std::signal(SIGPIPE, SIG_IGN);
#endif
        probe(cfg);
        service.start();
        std::jthread a([&] {
            app.listen_after_bind();
            stopping = true;
        });
        std::jthread b([&] {
            ops.listen_after_bind();
            stopping = true;
        });
        while (!stopping)
            std::this_thread::sleep_for(100ms);
        try {
            auto end = std::chrono::steady_clock::now() + 3s;
            while (service.manage("drain")["inflight"] > 0 && std::chrono::steady_clock::now() < end)
                std::this_thread::sleep_for(50ms);
        } catch (...) {
        }
        app.stop();
        ops.stop();
    } catch (const J::exception &) {
        std::cerr << "invalid JSON configuration or credentials\n";
        return 1;
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
