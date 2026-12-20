#include "routing.hpp"
#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <httplib.h>
namespace rt {
using namespace std::chrono_literals;
static J parse_generated(const string &s) {
    return J::parse(s, [](int depth, J::parse_event_t, J &) {
        require(depth < 48, "output depth");
        return true;
    });
}
static Completion predict(const Inference &q, std::stop_token stop) {
    bool v2 = q.context.contains("output");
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
        if (v2) {
            auto value = mock_value(q.context, rng);
            auto used = std::min(q.context.at("max_output").get<int>(), int(value.dump().size()));
            return {"",
                    validate_answer(q.context.at("output"), value),
                    {{"source", "mock"},
                     {"input", q.context.at("routes")
                                   .at(q.context.at("tier").get<string>())
                                   .at("estimated_input_tokens")},
                     {"output", used}}};
        }
        auto &actions = q.context.at("actions");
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
    auto body = v2 ? wire_body(q.context, q.model) : legacy_body(q);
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
        if (v2) {
            auto &out = q.context.at("output");
            auto &message = choice.at("message");
            auto &mode = out.at("mode");
            J answer;
            if (mode == "tool_call") {
                auto &calls = message.at("tool_calls");
                require(calls.size() == 1 && choice.at("finish_reason") == "tool_calls",
                        "tool response");
                auto &fn = calls.at(0).at("function");
                answer = {{"name", fn.at("name")},
                          {"arguments", parse_generated(fn.at("arguments").get<string>())}};
            } else {
                require(choice.at("finish_reason") == "stop", "truncated");
                string content = message.at("content");
                if (mode == "text")
                    answer = content;
                else if (mode == "choice" &&
                         std::ranges::find(out.at("choices"), J(content)) != out.at("choices").end())
                    answer = content;
                else
                    answer = parse_generated(content);
            }
            auto &u = data.at("usage");
            auto input = integer(u.at("prompt_tokens")), output = integer(u.at("completion_tokens"));
            return {"", validate_answer(out, answer), {{"input", input}, {"output", output}}};
        }
        auto &actions = q.context.at("actions");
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
std::vector<Completion> Provider::batch(std::span<const Inference> jobs, std::stop_token stop) {
    std::vector<Completion> result;
    result.reserve(jobs.size());
    for (auto &job : jobs)
        result.push_back(submit(job, stop));
    return result;
}
class Compatible final : public Provider {
  public:
    Completion submit(const Inference &job, std::stop_token stop) override {
        if (stop.stop_requested())
            return {"cancelled", {}, {}};
        try {
            return predict(job, stop);
        } catch (...) {
            return {"provider", {}, {}, true};
        }
    }
    J capabilities(const J &m) const override {
        return m.at("capabilities");
    }
    bool healthy(const J &m) override {
        if (m.at("provider") == "mock" || m.at("provider") == "cloud")
            return true;
        if (!m.contains("capabilities")) {
            J ctx = {{"material", "结构化探针"}, {"actions", J::array({"确认"})}};
            return submit({m, {}, ctx, "probe", 1, 5000, 0}, {}).error.empty();
        }
        // v2 never generates a paid or semantic completion as a side effect of startup.
        string url = m.at("endpoint");
        auto split = url.find('/', url.find("://") + 3);
        httplib::Client client(url.substr(0, split));
        client.set_connection_timeout(2, 0);
        client.set_read_timeout(2, 0);
        client.set_write_timeout(2, 0);
        client.set_max_timeout(std::chrono::seconds(4));
        auto r = client.Head(url.substr(split));
        return r && (r->status < 500 || r->status == 501);
    }
};
Provider &provider(const J &) {
    static Compatible instance;
    return instance;
}
void probe(const J &cfg) {
    for (auto &m : cfg.at("models"))
        require(provider(m).healthy(m), "provider probe", 503);
}
} // namespace rt
