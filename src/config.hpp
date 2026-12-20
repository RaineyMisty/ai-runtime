#pragma once
#include <json.hpp>
#include <runtime/core.hpp>
#include <set>
#include <stdexcept>
#include <stop_token>
#include <string>
namespace rt {
using J = nlohmann::json;
using namespace runtime;
using std::string;
using i64 = std::int64_t;
struct Error : std::runtime_error {
    int status;
    Error(int s, string what) : std::runtime_error(what), status(s) {}
};
inline void require(bool ok, string what, int code = 422) {
    if (!ok)
        throw Error(code, what);
}
inline const std::array<string, 6> names{"interactive", "emergency", "base",
                                         "office",      "situation", "self"};
inline string level(int t) {
    return "L" + std::to_string(t + 1);
}
inline const std::array<string, 6> classes{"interactive", "emergency", "standard",
                                           "bulk",        "deferred",  "idle"};
inline bool modern(const J &cfg) {
    return cfg.at("schema_version") == 2;
}
void validate_skill(const J &);
string read_file(const string &path);
J config(const string &path);
Shares shares(const J &cfg);
Density density(const J &cfg);
Controller controller(const J &cfg);
std::pair<string, int> address(string value);
std::array<Capability, 3> capabilities(const J &cfg);
inline i64 utc() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}
struct Inference {
    J model, mock, context;
    string id;
    int attempt, timeout;
    std::uint64_t seed;
};
struct Completion {
    string error;
    J action, usage;
    bool uncertain = false;
};
void probe(const J &cfg);
} // namespace rt
