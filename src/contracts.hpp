#pragma once
#include "config.hpp"
namespace rt {
void fields(const J &v, std::initializer_list<string> keys);
i64 integer(const J &v, i64 lo = 0, i64 hi = 1000000000);
string identifier(const J &v);
void validate_schema(const J &schema);
bool matches(const J &schema, const J &value);
void validate_output(const J &output);
void validate_options(const J &request);
J compile_request(const J &request, const J *skill = nullptr);
J mock_value(const J &context, Random &rng);
J validate_answer(const J &out, const J &answer);
J wire_body(const J &context, const J &model);
string digest(const J &value);
} // namespace rt
