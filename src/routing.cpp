#include "routing.hpp"
#include <algorithm>
#include <cmath>
#include <httplib.h>
#include <runtime/tokenizer.hpp>
#include <set>
namespace rt {
class TokenCounter final : public Tokenizer {

    const J &spec;

  public:
    explicit TokenCounter(const J &m) : spec(m.at("tokenizer")) {}
    i64 count(std::string_view text) const override {
        auto &kind = spec.at("type");
        int overhead = spec.at("overhead");
        if (kind == "external") {
            string url = spec.at("endpoint");
            auto split = url.find('/', url.find("://") + 3);
            httplib::Client client(url.substr(0, split));
            client.set_connection_timeout(1, 0);
            client.set_read_timeout(2, 0);
            client.set_write_timeout(2, 0);
            client.set_max_timeout(std::chrono::seconds(3));
            auto result = client.Post(url.substr(split), string(text), "application/json",
                                      [](auto n, auto total) { return n <= 65536 && total <= 65536; });
            require(result && result->status == 200, "tokenizer unavailable", 503);
            auto data = J::parse(result->body);
            return integer(data.at("tokens"), 1, 100000000) + overhead;
        }
        if (kind == "model") {
            // Longest-prefix vocabulary for backends with greedy byte tokenization.
            auto vocab = J::parse(read_file(spec.at("vocabulary_file")));
            require(vocab.is_array() && vocab.size() <= 500000, "vocabulary");
            std::set<string, std::less<>> tokens;
            std::size_t longest = 1;
            for (auto &token : vocab) {
                string s = token;
                require(!s.empty() && s.size() <= 128, "vocabulary entry");
                longest = std::max(longest, s.size());
                tokens.insert(std::move(s));
            }
            i64 count = 0;
            while (!text.empty()) {
                auto len = std::min(text.size(), longest);
                while (len > 1 && !tokens.contains(text.substr(0, len)))
                    --len;
                text.remove_prefix(len);
                ++count;
            }
            return count + overhead;
        }
        if (kind == "approximate") {
            auto chars = std::count_if(text.begin(), text.end(),
                                       [](unsigned char c) { return (c & 192) != 128; });
            return i64(std::ceil(chars * spec.value("tokens_per_char", 1.) *
                                 spec.value("safety_factor", 1.25))) +
                   overhead;
        }
        return i64(text.size()) + overhead;
    }
};
J measure(const J &cfg, J &ctx) {
    auto &compute = ctx.at("compute");
    string pref = compute.value("preferred_tier", "L1"), last = compute.value("maximum_tier", "L3");
    ctx["max_output"] = compute.value("max_output_tokens", 96);
    J candidates = J::object();
    for (int t = 0; t < 3; ++t) {
        string key = level(t);
        if (key < pref || key > last)
            continue;
        auto &m = cfg.at("models").at(key);
        if (m.at("provider") == "cloud" &&
            (!ctx.at("allow_cloud").get<bool>() || !cfg.at("billing").at("allow_paid").get<bool>()))
            continue;
        auto caps = provider(m).capabilities(m);
        bool allowed = caps.at(ctx.at("output").at("mode").get<string>());
        if (compute.contains("required_capabilities"))
            for (auto &cap : compute.at("required_capabilities"))
                allowed = allowed && caps.at(cap.get<string>()).get<bool>();
        auto output = ctx.at("max_output").get<int>();
        if (!allowed || output > m.at("max_output") ||
            m.value("flat_micro_usd", 0) > compute.value("max_cost_micro_usd", INT32_MAX))
            continue;
        auto wire = wire_body(ctx, m).dump();
        i64 input = TokenCounter(m).count(wire);
        if (input > m.at("max_input") || input > compute.value("max_input_tokens", INT32_MAX) ||
            input + output > m.at("context_window") || input + output > m.at("max_batch_tokens"))
            continue;
        candidates[key] = {{"estimated_input_tokens", input},
                           {"reserved_output_tokens", output},
                           {"estimated_cost", m.value("flat_micro_usd", J(nullptr))},
                           {"estimation_method", m.at("tokenizer").at("type")},
                           {"model", m.at("model")}};
    }
    ctx["routes"] = candidates;
    return candidates;
}
J recommend(const J &cfg, const J &ctx, const std::array<bool, 3> &available, i64 remaining,
            i64 budget) {
    J tiers = J::array();
    int chosen = -1;
    std::tuple<bool, bool, bool, int, int> best;
    for (int t = 0; t < 3; t++) {
        auto key = level(t);
        if (!ctx.at("routes").contains(key))
            continue;
        auto &m = cfg.at("models").at(key);
        int cost = m.value("flat_micro_usd", 0);
        if (cost > budget)
            continue;
        tiers.push_back(key);
        bool preferred = key == ctx.at("compute").value("preferred_tier", "L1");
        auto rank =
            std::tuple{!available[t], remaining < m.at("expected_ms").get<int>(), !preferred, cost, t};
        if (chosen < 0 || rank < best) {
            best = rank;
            chosen = t;
        }
    }
    if (chosen < 0)
        return {{"eligible_tiers", tiers},
                {"capacity_available", false},
                {"recommended_tier", nullptr},
                {"estimated_cost", nullptr},
                {"reason", ctx.at("routes").empty() ? "capability_or_capacity" : "budget"}};
    auto result = ctx.at("routes").at(level(chosen));
    result["eligible_tiers"] = tiers;
    result["recommended_tier"] = level(chosen);
    result["capacity_available"] = available[chosen];
    return result;
}
} // namespace rt
