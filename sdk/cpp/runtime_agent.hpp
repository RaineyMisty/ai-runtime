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
        http.set_read_timeout(15, 0);
    }
    Json request(std::string method, std::string path, Json body = Json::object(),
                 std::string key = {}) {
        httplib::Headers headers;
        if (!key.empty())
            headers.emplace("Idempotency-Key", key);
        for (int i = 0;; i++) {
            auto r = method == "GET"   ? http.Get(path, headers)
                     : method == "PUT" ? http.Put(path, headers, body.dump(), "application/json")
                                       : http.Post(path, headers, body.dump(), "application/json");
            if (r && r->status / 100 == 2)
                return Json::parse(r->body);
            if ((r && r->status != 429 && r->status != 503) || i == 3)
                throw std::runtime_error(r ? r->body : "network error");
            std::this_thread::sleep_for(std::chrono::milliseconds(100 << i));
        }
    }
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
