#pragma once
#include <cstdint>
#include <memory>
#include <string_view>
namespace runtime {
class Tokenizer {
  public:
    virtual ~Tokenizer() = default;
    // Receives the complete serialized chat request including schemas and tools.
    virtual std::int64_t count(std::string_view request) const = 0;
};
} // namespace runtime
