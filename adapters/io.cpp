#include "config.hpp"
#include <cmath>
#include <condition_variable>
#include <httplib.h>
namespace rt {
using namespace std::chrono_literals;
static Completion predict(const Inference &q, std::stop_token stop) {
    auto &actions = q.context.at("actions");
    if (q.model.at("provider") == "mock") {
        Random rng{q.seed};
        for (unsigned char c : q.id)
            rng.state = (rng.state ^ c) * 1099511628211ULL;
        rng.state += q.attempt;
        double sigma = std::sqrt(std::log1p(std::pow(q.mock.at("service_cv").get<double>(), 2)));
        auto z = std::sqrt(2 * rng.exponential()) * std::cos(6.28318530718 * rng.uniform());
        auto delay =
            q.mock.at("mean_service_ms").get<double>() * std::exp(sigma * z - sigma * sigma / 2);
        std::condition_variable_any cv;
        std::mutex mutex;
        std::unique_lock lock(mutex);
        cv.wait_for(lock, stop, 1ms * std::min<double>(delay, q.timeout), [] { return false; });
        auto fault = q.mock.value("fault", "none");
        if (delay > q.timeout || stop.stop_requested() || fault == "timeout")
            return {"timeout", {}, {}, true};
        if (fault == "429" || (fault == "once" && q.attempt == 1))
            return {"429", {}, {}};
        if (fault == "invalid")
            return {"invalid", {}, {}};
        return {"", actions.at(rng.next() % actions.size()), {{"source", "mock"}}};
    }
    string url = q.model.at("endpoint");
    auto slash = url.find('/', url.find("://") + 3);
    httplib::Client http(url.substr(0, slash));
    http.set_max_timeout(std::chrono::milliseconds(q.timeout));
    http.set_connection_timeout(std::chrono::milliseconds(std::min(q.timeout, 3000)));
    http.set_read_timeout(std::chrono::milliseconds(q.timeout));
    http.set_write_timeout(3, 0);
    if (q.model.contains("credential_file")) {
        auto key = read_file(q.model.at("credential_file"));
        while (!key.empty() && (key.back() == '\n' || key.back() == '\r'))
            key.pop_back();
        require(!key.empty() && key.find_first_of("\r\n") == string::npos, "credential");
        http.set_bearer_token_auth(key);
    }
    std::stop_callback cancel(stop, [&] { http.stop(); });
    J messages =
        J::array({{{"role", "system"},
                   {"content", "Return one JSON object with key action selected from actions."}},
                  {{"role", "user"}, {"content", q.context.dump()}}});
    J body = {{"model", q.model.at("model")},
              {"messages", messages},
              {"temperature", q.model.at("temperature")},
              {"max_tokens", q.model.at("max_output")}};
    auto r =
        http.Post(url.substr(slash), {{"X-Request-Id", q.id + "-" + std::to_string(q.attempt)}},
                  body.dump(), "application/json", [](std::uint64_t received, std::uint64_t total) {
                      return received <= 1048576 && total <= 1048576;
                  });
    if (!r)
        return {"network", {}, {}, true};
    if (r->status == 429)
        return {"429", {}, {}};
    if (r->status != 200)
        return {"provider", {}, {}, true};
    try {
        auto data = J::parse(r->body);
        auto choice = data.at("choices").at(0);
        auto action = J::parse(choice.at("message").at("content").get<string>()).at("action");
        if (choice.value("finish_reason", "") != "stop" || !action.is_string() ||
            std::ranges::find(actions, action) == actions.end())
            return {"invalid", {}, {}};
        auto usage = data.at("usage");
        require(usage.at("prompt_tokens").is_number_unsigned() &&
                    usage.at("completion_tokens").is_number_unsigned(),
                "usage");
        return {"",
                action,
                {{"input", usage.at("prompt_tokens")}, {"output", usage.at("completion_tokens")}}};
    } catch (...) {
        return {"invalid", {}, {}};
    }
}
Completion infer(const Inference &q, std::stop_token stop) {
    try {
        return predict(q, stop);
    } catch (...) {
        return {"provider", {}, {}, true};
    }
}
void probe(const J &cfg) {
    for (auto &m : cfg.at("models")) {
        if (m.at("provider") == "mock" || m.at("provider") == "cloud")
            continue;
        J ctx = {{"material", "结构化探针"}, {"actions", J::array({"确认"})}};
        require(infer({m, {}, ctx, "probe", 1, 5000, 0}, {}).error.empty(), "provider probe", 503);
    }
}
} // namespace rt
