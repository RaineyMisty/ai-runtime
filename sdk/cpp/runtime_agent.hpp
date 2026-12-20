#pragma once
#include <httplib.h>
#include <json.hpp>
#include <thread>
namespace runtime_agent {
class Client {
    httplib::Client http;
    using Json = nlohmann::json;

  public:
    Client(const std::string &base, const std::string &token) : http(base) {
        http.set_bearer_token_auth(token);
        http.set_connection_timeout(3, 0);
        http.set_read_timeout(65, 0);
        http.set_write_timeout(5, 0);
        http.set_max_timeout(std::chrono::seconds(70));
    }
    Json request(std::string method, std::string path, Json body = Json::object(), std::string key = {},
                 bool async = false) {
        httplib::Headers headers;
        if (async)
            headers.emplace("Prefer", "respond-async");
        if (!key.empty())
            headers.emplace("Idempotency-Key", key);
        for (int i = 0;; i++) {
            auto r = method == "DELETE" ? http.Delete(path, headers)
                     : method == "GET"  ? http.Get(path, headers)
                     : method == "PUT"  ? http.Put(path, headers, body.dump(), "application/json")
                                        : http.Post(path, headers, body.dump(), "application/json");
            if (r && r->status / 100 == 2)
                return Json::parse(r->body);
            if ((r && r->status != 429 && r->status != 503) || i == 3)
                throw std::runtime_error(r ? r->body : "network error");
            std::this_thread::sleep_for(std::chrono::milliseconds(100 << i));
        }
    }
    Json agent(const std::string &id, Json spec) {
        return request("PUT", "/v2/agents/" + id, spec);
    }
    Json agents(Json items) {
        return request("POST", "/v2/agents:batch", {{"items", items}});
    }
    Json get_agent(const std::string &id) {
        return request("GET", "/v2/agents/" + id);
    }
    Json publish(Json skill) {
        return request("POST", "/v2/skills", skill);
    }
    Json validate(Json skill) {
        return request("POST", "/v2/skills:validate", skill);
    }
    Json skill(const std::string &id) {
        return request("GET", "/v2/skills/" + id);
    }
    Json bind(const std::string &id, const std::string &name, std::string version) {
        return request("PUT", "/v2/agents/" + id + "/skills/" + name, {{"version", version}});
    }
    Json unbind(const std::string &id, const std::string &name) {
        return request("DELETE", "/v2/agents/" + id + "/skills/" + name);
    }
    Json deprecate(const std::string &name, const std::string &version) {
        return request("POST", "/v2/skills/" + name + "/versions/" + version + ":deprecate");
    }
    Json delete_skill(const std::string &name, const std::string &version) {
        return request("DELETE", "/v2/skills/" + name + "/versions/" + version);
    }
    Json create_group(Json spec) {
        return request("POST", "/v2/activation/groups", spec);
    }
    Json update_group(const std::string &id, Json spec) {
        return request("PUT", "/v2/activation/groups/" + id, spec);
    }
    Json group(const std::string &id) {
        return request("GET", "/v2/activation/groups/" + id);
    }
    Json member(const std::string &group, const std::string &agent, Json spec) {
        return request("PUT", "/v2/activation/groups/" + group + "/members/" + agent, spec);
    }
    Json remove_member(const std::string &group, const std::string &agent) {
        return request("DELETE", "/v2/activation/groups/" + group + "/members/" + agent);
    }
    Json advance(std::string group, std::int64_t ticks, std::string key, std::int64_t cursor = 0,
                 int limit = 128) {
        return request(
            "POST", "/v2/activation/advance",
            {{"group_id", group}, {"delta_ticks", ticks}, {"cursor", cursor}, {"page_size", limit}},
            key);
    }
    Json sample(std::string id, std::string key) {
        return request("POST", "/v2/activation/sample", {{"group_id", id}}, key);
    }
    Json signal(std::string group, std::string agent, double value, std::string key) {
        return request("POST", "/v2/activation/signals",
                       {{"group_id", group}, {"agent_id", agent}, {"value", value}}, key);
    }
    Json drain(std::string id, std::string key) {
        return request("POST", "/v2/activation/drain", {{"group_id", id}}, key);
    }
    Json models() {
        return request("GET", "/v2/models");
    }
    Json estimate(Json req) {
        return request("POST", "/v2/inference/estimate", req);
    }
    Json infer(Json req, std::string key, bool async = false) {
        return request("POST", "/v2/infer", req, key, async);
    }
    Json invoke(const std::string &agent, Json req, std::string key, bool async = false) {
        return request("POST", "/v2/agents/" + agent + "/invoke", req, key, async);
    }
    Json batch(Json items, bool async = false) {
        return request("POST", "/v2/infer:batch", {{"items", items}}, "", async);
    }
    Json get(const std::string &key) {
        return request("GET", "/v2/requests/" + key);
    }
    Json cancel(const std::string &key) {
        return request("POST", "/v2/requests/" + key + ":cancel");
    }
    // Compatibility surface for a v1 deployment.
    Json task(std::string key, Json context) {
        return request("POST", "/v1/tasks", {{"context", context}}, key);
    }
    Json poll(std::int64_t cursor = 0, int wait = 1000) {
        return request("POST", "/v1/work:poll", {{"cursor", cursor}, {"wait_ms", wait}});
    }
    Json ack(const std::string &id, Json receipt) {
        return request("PUT", "/v1/results/" + id + "/ack", receipt);
    }
};
} // namespace runtime_agent
