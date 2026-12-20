#pragma once
#include "contracts.hpp"
#include <span>
namespace rt {
J legacy_body(const Inference &);
J measure(const J &cfg, J &ctx);
J recommend(const J &cfg, const J &ctx, const std::array<bool, 3> &available, i64 remaining,
            i64 budget);
struct Provider {
    virtual ~Provider() = default;
    virtual Completion submit(const Inference &, std::stop_token) = 0;
    virtual J capabilities(const J &model) const = 0;
    virtual bool healthy(const J &model) = 0;
    virtual std::vector<Completion> batch(std::span<const Inference> jobs, std::stop_token token);
};
Provider &provider(const J &model);
} // namespace rt
