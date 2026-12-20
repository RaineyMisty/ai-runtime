#include "contracts.hpp"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <limits>
#ifdef _WIN32
#include <windows.h>

#include <bcrypt.h>
#else
#include <openssl/evp.h>
#endif
namespace rt {
string digest(const J &v) {
    auto bytes = v.dump();
    unsigned char out[32];
#ifdef _WIN32
    require(BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0, reinterpret_cast<PUCHAR>(bytes.data()),
                       static_cast<ULONG>(bytes.size()), out, 32) == 0,
            "digest unavailable", 503);
#else
    require(EVP_Digest(bytes.data(), bytes.size(), out, nullptr, EVP_sha256(), nullptr) == 1,
            "digest unavailable", 503);
#endif
    string hash;
    constexpr auto hex = "0123456789abcdef";
    for (auto c : out) {
        hash += hex[c >> 4];
        hash += hex[c & 15];
    }
    return hash;
}
void fields(const J &v, std::initializer_list<string> keys) {
    require(v.is_object(), "expected object");
    for (auto &[k, item] : v.items())
        require(std::find(keys.begin(), keys.end(), k) != keys.end(), "unknown field " + k);
}
i64 integer(const J &v, i64 lo, i64 hi) {
    require(v.is_number_integer() &&
                (!v.is_number_unsigned() || v.get<std::uint64_t>() <= std::uint64_t(INT64_MAX)) &&
                v.get<i64>() >= lo && v.get<i64>() <= hi,
            "integer out of range");
    return v.get<i64>();
}
string identifier(const J &v) {
    auto s = v.get<string>();
    require(!s.empty() && s != "." && s != ".." && s.size() <= 128 &&
                std::all_of(s.begin(), s.end(),
                            [](unsigned char c) {
                                return std::isalnum(c) || c == '.' || c == '-' || c == '_';
                            }),
            "identifier");
    return s;
}
static bool typed(const J &type, const J &x) {
    if (type == "object")
        return x.is_object();
    if (type == "array")
        return x.is_array();
    if (type == "integer")
        return x.is_number_integer();
    if (type == "number")
        return x.is_number();
    if (type == "boolean")
        return x.is_boolean();
    if (type == "null")
        return x.is_null();
    return type == "string" && x.is_string();
}
bool matches(const J &s, const J &x) {
    if (!typed(s.at("type"), x))
        return false;
    if (s.contains("enum") && std::ranges::find(s.at("enum"), x) == s.at("enum").end())
        return false;
    if (x.is_object()) {
        if (s.contains("required"))
            for (auto &k : s.at("required"))
                if (!x.contains(k.get<string>()))
                    return false;
        for (auto &[k, v] : x.items()) {
            if (s.contains("properties") && s.at("properties").contains(k)) {
                if (!matches(s.at("properties").at(k), v))
                    return false;
            } else if (!s.value("additionalProperties", true))
                return false;
        }
    }
    if (x.is_array()) {
        if (x.size() < s.value("minItems", 0u) || x.size() > s.value("maxItems", UINT32_MAX))
            return false;
        for (auto &item : x)
            if (!matches(s.at("items"), item))
                return false;
    }
    if (x.is_number() && ((s.contains("minimum") && x < s.at("minimum")) ||
                          (s.contains("maximum") && x > s.at("maximum"))))
        return false;
    if (x.is_string()) {
        auto &str = x.get_ref<const string &>();
        auto n =
            std::count_if(str.begin(), str.end(), [](unsigned char c) { return (c & 192) != 128; });
        if (n < s.value("minLength", 0) || n > s.value("maxLength", INT32_MAX))
            return false;
    }
    return true;
}
static void schema_check(const J &s, int depth) {
    require(depth <= 16, "schema too deep");
    fields(s, {"type", "enum", "properties", "required", "additionalProperties", "items", "minItems",
               "maxItems", "minimum", "maximum", "minLength", "maxLength", "description", "title",
               "$id", "version"});
    auto &t = s.at("type");
    require(t == "number" || t == "integer" || t == "string" || t == "object" || t == "array" ||
                t == "null" || t == "boolean",
            "schema type");
    if (s.contains("properties")) {
        require(t == "object" && s.at("properties").is_object(), "properties");
        for (auto &p : s.at("properties"))
            schema_check(p, depth + 1);
    }
    if (s.contains("required")) {
        require(t == "object" && s.at("required").is_array(), "required");
        std::set<string> seen;
        for (auto &key : s.at("required"))
            require(key.is_string() && s.at("properties").contains(key.get<string>()) &&
                        seen.insert(key.get<string>()).second,
                    "required property");
    }
    if (s.contains("additionalProperties"))
        require(t == "object" && s.at("additionalProperties").is_boolean(), "additionalProperties");
    if (t == "array")
        schema_check(s.at("items"), depth + 1);
    else
        require(!s.contains("items"), "items type");
    for (auto [a, b] : {std::pair{"minLength", "maxLength"}, std::pair{"minItems", "maxItems"}}) {
        if (s.contains(a) || s.contains(b)) {
            bool array = string(a) == "minItems";
            require(t == (array ? "array" : "string"), "schema bounds");
            int limit = array ? 4096 : 65536;
            require(integer(s.value(a, J(0)), 0, limit) <= integer(s.value(b, J(limit)), 0, limit),
                    "schema bounds");
        }
    }
    if (s.contains("minimum") || s.contains("maximum")) {
        require(t == "number" || t == "integer", "numeric bounds");
        for (auto k : {"minimum", "maximum"})
            if (s.contains(k))
                require(s.at(k).is_number() && std::abs(s.at(k).get<double>()) <= 9e15,
                        "numeric bound");
        require(s.value("minimum", -9e15) <= s.value("maximum", 9e15), "numeric interval");
    }
    if (s.contains("enum")) {
        require(s.at("enum").is_array() && !s.at("enum").empty(), "enum");
        for (auto &x : s.at("enum"))
            require(matches(s, x), "enum value");
    }
}
void validate_schema(const J &s) {
    schema_check(s, 0);
}
void validate_output(const J &out) {
    fields(out, {"mode", "choices", "schema", "schema_version", "tools"});
    auto &mode = out.at("mode");
    if (mode == "choice") {
        auto &options = out.at("choices");
        require(options.is_array() && !options.empty() && options.size() <= 256, "choices");
        for (auto &x : options)
            require(x.is_string(), "choice strings");
    } else if (mode == "structured")
        validate_schema(out.at("schema"));
    else if (mode == "tool_call") {
        auto &tools = out.at("tools");
        require(tools.is_array() && !tools.empty() && tools.size() <= 64, "tools");
        std::set<string> names;
        for (auto &tool : tools) {
            fields(tool, {"name", "description", "parameters"});
            require(names.insert(identifier(tool.at("name"))).second, "duplicate tool");
            validate_schema(tool.at("parameters"));
            require(tool.at("parameters").at("type") == "object", "tool parameters");
        }
    } else
        require(mode == "text", "output mode");
    require((mode == "choice") == out.contains("choices") &&
                (mode == "structured") == out.contains("schema") &&
                (mode == "tool_call") == out.contains("tools"),
            "output fields");
    if (out.contains("schema_version"))
        identifier(out.at("schema_version"));
}
static int tier(string value) {
    for (int i = 0; i < 3; i++)
        if (value == level(i))
            return i;
    throw Error(422, "tier");
}
void validate_options(const J &req) {
    auto compute = req.value("compute", J::object()), exec = req.value("execution", J::object()),
         privacy = req.value("privacy", J::object());
    fields(compute, {"preferred_tier", "maximum_tier", "max_input_tokens", "max_output_tokens",
                     "required_capabilities", "max_cost_micro_usd", "pool"});
    fields(exec, {"timeout_ms", "max_attempts", "allow_escalation"});
    fields(privacy, {"allow_cloud"});
    require(tier(compute.value("preferred_tier", "L1")) <= tier(compute.value("maximum_tier", "L3")),
            "tier range");
    for (auto k : {"max_input_tokens", "max_output_tokens"})
        if (compute.contains(k))
            integer(compute.at(k), 1, 10000000);
    if (compute.contains("max_cost_micro_usd"))
        integer(compute.at("max_cost_micro_usd"));
    if (compute.contains("required_capabilities")) {
        require(compute.at("required_capabilities").is_array(), "capabilities");
        for (auto &cap : compute.at("required_capabilities"))
            require(cap == "choice" || cap == "text" || cap == "structured" || cap == "tool_call" ||
                        cap == "native_schema",
                    "capability");
    }
    require(std::ranges::find(classes, compute.value("pool", "standard")) != classes.end(), "pool");
    integer(exec.value("timeout_ms", J(10000)), 1, 3600000);
    integer(exec.value("max_attempts", J(1)), 1, 2);
    require(exec.value("allow_escalation", J(false)).is_boolean() &&
                privacy.value("allow_cloud", J(false)).is_boolean(),
            "policy flag");
}
void validate_skill(const J &s) {
    fields(s, {"id", "version", "input", "instruction", "output", "compute", "execution", "privacy"});
    identifier(s.at("id"));
    identifier(s.at("version"));
    fields(s.at("input"), {"schema"});
    validate_schema(s.at("input").at("schema"));
    auto &ins = s.at("instruction");
    fields(ins, {"system", "template"});
    require(ins.at("template").is_string() && ins.value("system", J("")).is_string(), "instruction");
    auto &text = ins.at("template").get_ref<const string &>();
    auto &schema = s.at("input").at("schema");
    for (auto pos = text.find("{{"); pos != string::npos; pos = text.find("{{", pos)) {
        auto end = text.find("}}", pos + 2);
        require(end != string::npos && end > pos + 2, "invalid placeholder");
        auto key = text.substr(pos + 2, end - pos - 2);
        require(key == "input" ||
                    (schema.at("type") == "object" &&
                     (schema.value("additionalProperties", true) ||
                      (schema.contains("properties") && schema.at("properties").contains(key)))),
                "unknown placeholder");
        pos = end + 2;
    }
    validate_options(s);
    validate_output(s.at("output"));
    require(s.dump().size() <= 65536, "skill size");
}
static string render(const string &text, const J &input) {
    string result;
    for (std::size_t p = 0; p < text.size();) {
        auto start = text.find("{{", p);
        if (start == string::npos) {
            result += text.substr(p);
            break;
        }
        result += text.substr(p, start - p);
        auto end = text.find("}}", start + 2);
        require(end != string::npos, "unclosed placeholder");
        auto key = text.substr(start + 2, end - start - 2);
        auto &v = key == "input" ? input : input.at(key);
        result += v.is_string() ? v.get<string>() : v.dump();
        require(result.size() <= 1048576, "render limit");
        p = end + 2;
    }
    return result;
}
J compile_request(const J &b, const J *skill) {
    auto &input = b.at("input");
    auto &def = skill ? *skill : b;
    J messages = J::array();
    if (skill) {
        fields(b, {"skill", "version", "input", "read_set", "privacy"});
        require(matches(def.at("input").at("schema"), input), "skill input");
        auto &ins = def.at("instruction");
        if (ins.contains("system"))
            messages.push_back({{"role", "system"}, {"content", ins.at("system")}});
        messages.push_back({{"role", "user"}, {"content", render(ins.at("template"), input)}});
    } else {
        fields(b, {"instruction", "input", "output", "compute", "execution", "privacy", "read_set"});
        require(b.at("instruction").is_string(), "instruction");
        messages.push_back({{"role", "system"}, {"content", b.at("instruction")}});
        messages.push_back(
            {{"role", "user"}, {"content", input.is_string() ? input.get<string>() : input.dump()}});
    }
    validate_options(def);
    validate_output(def.at("output"));
    bool cloud = def.value("privacy", J::object()).value("allow_cloud", false);
    if (skill)
        cloud = cloud && b.value("privacy", J::object()).value("allow_cloud", false);
    J ctx = {{"messages", messages},
             {"output", def.at("output")},
             {"compute", def.value("compute", J::object())},
             {"execution", def.value("execution", J::object())},
             {"allow_cloud", cloud}};
    if (b.contains("read_set"))
        ctx["read_set"] = b.at("read_set");
    if (skill)
        ctx["skill_version"] = def.at("version");
    return ctx;
}
static J example(const J &s, int &remaining) {
    require(--remaining >= 0, "mock output limit");
    if (s.contains("enum")) {
        auto &value = s.at("enum").front();
        remaining -= int(value.dump().size());
        require(remaining >= 0, "mock output limit");
        return value;
    }
    auto &t = s.at("type");
    if (t == "object") {
        J v = J::object();
        if (s.contains("required"))
            for (auto &k : s.at("required")) {
                remaining -= int(k.get_ref<const string &>().size());
                v[k.get<string>()] = example(s.at("properties").at(k.get<string>()), remaining);
            }
        return v;
    }
    if (t == "array") {
        J items = J::array();
        int count = s.value("minItems", std::min(1, s.value("maxItems", 1)));
        for (int i = 0; i < count; i++)
            items.push_back(example(s.at("items"), remaining));
        return items;
    }
    if (t == "string") {
        int length = s.value("minLength", std::min(1, s.value("maxLength", 1)));
        remaining -= length;
        require(remaining >= 0, "mock output limit");
        return string(length, 'x');
    }
    if (t == "null")
        return nullptr;
    if (t == "boolean")
        return true;
    double d = std::clamp(0., s.value("minimum", -9e15), s.value("maximum", 9e15));
    if (t == "integer")
        return i64(d < 0 ? std::floor(d) : std::ceil(d));
    return d;
}
J mock_value(const J &ctx, Random &rng) {
    auto &out = ctx.at("output");
    auto &mode = out.at("mode");
    if (mode == "text")
        return ctx.at("messages").back().at("content");
    if (mode == "choice")
        return out.at("choices").at(rng.next() % out.at("choices").size());
    int budget = 16384;
    if (mode == "structured")
        return example(out.at("schema"), budget);
    auto &tool = out.at("tools").front();
    return {{"name", tool.at("name")}, {"arguments", example(tool.at("parameters"), budget)}};
}
J validate_answer(const J &out, const J &answer) {
    auto &mode = out.at("mode");
    if (mode == "text")
        require(answer.is_string(), "text");
    else if (mode == "choice")
        require(std::ranges::find(out.at("choices"), answer) != out.at("choices").end(), "choice");
    else if (mode == "structured")
        require(matches(out.at("schema"), answer), "structured");
    else {
        bool valid = false;
        for (auto &tool : out.at("tools"))
            if (tool.at("name") == answer.at("name"))
                valid = matches(tool.at("parameters"), answer.at("arguments"));
        require(valid, "tool");
    }
    return answer;
}
J wire_body(const J &ctx, const J &model) {
    auto &out = ctx.at("output");
    auto &mode = out.at("mode");
    J body = {{"model", model.at("model")},
              {"messages", ctx.at("messages")},
              {"temperature", model.at("temperature")},
              {"max_tokens", ctx.at("max_output")}};
    if (mode == "tool_call") {
        body["tools"] = J::array();
        for (auto &tool : out.at("tools"))
            body["tools"].push_back({{"type", "function"}, {"function", tool}});
        body["tool_choice"] = "required";
    } else if (mode != "text") {
        J schema =
            mode == "choice" ? J{{"type", "string"}, {"enum", out.at("choices")}} : out.at("schema");
        if (model.at("capabilities").at("native_schema") == true)
            body["response_format"] = {{"type", "json_schema"},
                                       {"json_schema", {{"name", "output"}, {"schema", schema}}}};
        else
            body["messages"].push_back(
                {{"role", "user"}, {"content", "JSON Schema: " + schema.dump()}});
    }
    return body;
}
} // namespace rt
