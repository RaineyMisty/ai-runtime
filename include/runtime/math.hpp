#pragma once
#include <deque>
#include <runtime/core.hpp>
#include <span>
namespace runtime::math {
double uniform(Random &, double low = 0, double high = 1);
bool bernoulli(Random &, double probability);
double gaussian(Random &, double mean = 0, double sigma = 1);
double exponential(Random &, double rate);
std::vector<double> poisson_process(Random &, double rate, double duration, std::size_t limit);
std::vector<std::size_t> sample(Random &, std::span<const double>, std::size_t count,
                                bool replace = true);
double decay(double value, double lambda, double elapsed);
double accumulate(double value, double increment);
bool crosses(double from, double to, double threshold);
std::uint64_t periodic(std::uint64_t from, std::uint64_t to, std::uint64_t period);
bool cooled(std::uint64_t last, std::uint64_t now, std::uint64_t cooldown);
class Window {
    std::uint64_t width;
    std::size_t capacity;
    double total{};
    std::deque<std::pair<std::uint64_t, double>> points;

  public:
    explicit Window(std::uint64_t ticks, std::size_t limit = 4096) : width(ticks), capacity(limit) {}
    double add(std::uint64_t tick, double value);
};
} // namespace runtime::math
