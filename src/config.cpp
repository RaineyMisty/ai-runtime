#include "config.hpp"
#include "schema.hpp"
#include <algorithm>
#include <fstream>
#include <regex>
namespace rt {
string read_file(const string &path) {
    std::ifstream in(path, std::ios::binary);
    require(bool(in), "file unavailable");
    return string(std::istreambuf_iterator<char>(in), {});
}
// Interpret only the keywords used in the shipped, embedded configuration schema.
static void validate(const J &v, const J &s, const string &path, const J &root) {
    if (s.contains("enum")) {
        require(std::ranges::find(s.at("enum"), v) != s.at("enum").end(), path);
        return;
    }
    if (s.contains("$ref")) {
        validate(v, root.at("$defs").at("model"), path, root);
        return;
    }
    auto type = s.at("type");
    if (type == "object") {
        require(v.is_object(), path);
        if (!s.contains("properties"))
            return;
        for (auto &k : s.at("required"))
            require(v.contains(k.get<string>()), path + "." + k.get<string>());
        for (auto &[k, x] : v.items()) {
            require(s.at("properties").contains(k), path + "." + k);
            validate(x, s.at("properties").at(k), path + "." + k, root);
        }
    } else if (type == "array") {
        require(v.is_array() && v.size() >= s.at("minItems") && v.size() <= s.at("maxItems"), path);
        for (auto &x : v)
            validate(x, s.at("items"), path + "[]", root);
    } else if (type == "string")
        require(v.is_string() && !v.get_ref<const string &>().empty() &&
                    v.get_ref<const string &>().size() <= 512 &&
                    v.get_ref<const string &>().find_first_of("\r\n\0", 0, 3) == string::npos,
                path);
    else if (type == "boolean")
        require(v.is_boolean(), path);
    else
        require((type == "number" ? v.is_number() : v.is_number_integer()) &&
                    v.get<double>() >= s.at("minimum").get<double>() &&
                    v.get<double>() <= s.at("maximum").get<double>(),
                path);
}
std::pair<string, int> address(string v) {
    std::smatch m;
    require(std::regex_match(v, m, std::regex("([a-zA-Z0-9.-]+):([0-9]{1,5})")), "listen");
    int port = std::stoi(m[2]);
    require(port > 0 && port <= 65535, "port");
    return {m[1], port};
}
Shares shares(const J &cfg) {
    auto &s = cfg.at("scheduler");
    int a = s.at("reserved_pct").at("interactive"), b = s.at("reserved_pct").at("emergency");
    int left = 100 - a - b;
    require(left > 0, "reserved_pct");
    Shares w{100 * a, 100 * b};
    int sum = 0;
    for (int i = 2; i < pools; i++) {
        int p = s.at("background_weights").at(modern(cfg) ? classes[i] : names[i]);
        sum += p;
        w[i] = left * p;
    }
    require(sum == 100, "background_weights");
    return w;
}
Density density(const J &c) {
    auto m = c.at("activation").at("mode");
    return m == "independent_rate" ? Density::independent
           : m == "fixed_density"  ? Density::fixed
                                   : Density::shuffle;
}
Controller controller(const J &cfg) {
    auto &c = cfg.at("scheduler").at("controller");
    return {c.at("target_pct"),  c.at("high_pct"),     c.at("low_pct"),    c.at("cut_pct"),
            c.at("recover_pct"), c.at("high_windows"), c.at("low_windows")};
}
std::array<Capability, 3> capabilities(const J &cfg) {
    std::array<Capability, 3> caps;
    for (int t = 0; t < 3; t++) {
        auto &m = cfg.at("models").at(level(t));
        const bool cloud = m.at("provider") == "cloud";
        caps[t] = {m.at("max_input"), m.at("max_output"),
                   !cloud || cfg.at("billing").at("allow_paid").get<bool>(), cloud};
    }
    return caps;
}
J config(const string &path) {
    auto cfg = J::parse(read_file(path));
    static const J v1 = J::parse(legacy_schema), v2 = J::parse(config_schema);
    auto &schema = modern(cfg) ? v2 : v1;
    validate(cfg, schema, "config", schema);
    if (modern(cfg)) {
        std::set<std::pair<string, string>> definitions;
        for (auto &skill : cfg.at("skills")) {
            validate_skill(skill);
            require(definitions.emplace(skill.at("id").get<string>(), skill.at("version").get<string>())
                        .second,
                    "duplicate skill");
        }
        if (cfg["storage"]["driver"] == "memory")
            cfg["storage"]["path"] = ":memory:";
        if (cfg.contains("simulation"))
            require(cfg.contains("profiles"), "simulation profiles");
    }
    shares(cfg);
    auto ctrl = controller(cfg);
    auto &c = cfg["scheduler"]["controller"];
    require(ctrl.low < ctrl.target && ctrl.target < ctrl.high &&
                c["window_real_seconds"] >= c["sample_real_seconds"],
            "controller");
    auto &net = cfg["interface"];
    address(net["listen"]);
    require(address(net["admin"]).first == "127.0.0.1" && net["listen"] != net["admin"], "admin");
    std::set<string> profiles;
    if (cfg.contains("profiles"))
        for (auto &p : cfg["profiles"])
            require(profiles.insert(p["name"]).second, "duplicate profile");
    int sum = 0, slots = 0;
    for (int t = 0; t < 3; t++) {
        auto &m = cfg["models"][level(t)];
        if (!modern(cfg) || cfg.contains("simulation"))
            sum += cfg[modern(cfg) ? "simulation" : "routing"]["agent_target_per_mille"][level(t)]
                       .get<int>();
        if (modern(cfg)) {
            require(m["max_input"] <= m["context_window"] && m["max_output"] <= m["context_window"],
                    "model capacity");
            auto &tok = m["tokenizer"];
            if (tok["type"] == "model")
                require(tok.contains("vocabulary_file"), "model tokenizer file");
            if (tok["type"] == "external") {
                string url = tok.at("endpoint");
                std::smatch match;
                require(std::regex_match(
                            url, match,
                            std::regex("(https?)://([a-zA-Z0-9.-]+)(:[0-9]{1,5})?(/[a-zA-Z0-9_./-]+)")),
                        "tokenizer endpoint");
                auto &hosts = cfg["billing"]["cloud_allowed_hosts"];
                require(cfg["mode"] == "live" && m["provider"] != "cloud" &&
                            std::find(hosts.begin(), hosts.end(), match[2].str()) != hosts.end(),
                        "tokenizer must be trusted local service");
#ifndef CPPHTTPLIB_OPENSSL_SUPPORT
                require(match[1] == "http", "TLS unavailable");
#endif
            }
        }
        slots += m["slots"].get<int>();
        if (m["provider"] == "mock") {
            require(!m.contains("endpoint") && !m.contains("credential_file"), "mock endpoint");
            continue;
        }
        require(cfg["mode"] == "live" && m.contains("endpoint"), "live provider");
        string endpoint = m["endpoint"];
        std::smatch match;
        require(std::regex_match(
                    endpoint, match,
                    std::regex("(https?)://([a-zA-Z0-9.-]+)(:[0-9]{1,5})?(/[a-zA-Z0-9_./-]+)")),
                "endpoint");
        auto &hosts = cfg["billing"]["cloud_allowed_hosts"];
        require(std::find(hosts.begin(), hosts.end(), match[2].str()) != hosts.end(),
                "unapproved host");
        if (m["provider"] == "cloud") {
            require(match[1] == "https" && m.contains("credential_file") &&
                        m.value("flat_micro_usd", 0) > 0,
                    "cloud policy");
        } else
            require(!m.contains("credential_file") && !m.value("flat_micro_usd", 0), "local provider");
#ifndef CPPHTTPLIB_OPENSSL_SUPPORT
        require(match[1] == "http", "TLS unavailable");
#endif
    }
    require((sum == 1000 || (modern(cfg) && !cfg.contains("simulation"))) && slots <= 128,
            "routing or slots");
    return cfg;
}
} // namespace rt
