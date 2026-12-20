#include <algorithm>
#include <cmath>
#include <numbers>
#include <runtime/clock.hpp>
#include <runtime/math.hpp>
#include <stdexcept>
namespace runtime {
void ExternalClock::advance(Ticks delta) {
    if (delta.count() < 0 || value > Ticks::max() - delta)
        throw std::invalid_argument("invalid clock advance");
    value += delta;
}
RealtimeClock::RealtimeClock(double speed) : scale(speed) {
    if (!(speed >= 0 && speed <= 1e6))
        throw std::invalid_argument("clock scale");
}
Ticks RealtimeClock::read() const {
    return std::chrono::duration_cast<Ticks>((std::chrono::steady_clock::now() - origin) * scale);
}
namespace math {
static double finite(double v) {
    if (!std::isfinite(v))
        throw std::invalid_argument("nonfinite value");
    return v;
}
double uniform(Random &r, double lo, double hi) {
    if (finite(lo) > finite(hi))
        throw std::invalid_argument("range");
    return std::lerp(lo, hi, r.uniform());
}
bool bernoulli(Random &r, double p) {
    if (!(p >= 0 && p <= 1))
        throw std::invalid_argument("probability");
    return r.uniform() < p;
}
double gaussian(Random &r, double mean, double sigma) {
    if (finite(sigma) < 0)
        throw std::invalid_argument("sigma");
    double z = std::sqrt(2 * r.exponential());
    return finite(mean + sigma * z * std::cos(2 * std::numbers::pi * r.uniform()));
}
double exponential(Random &r, double rate) {
    if (finite(rate) <= 0)
        throw std::invalid_argument("rate");
    return finite(r.exponential() / rate);
}
std::vector<double> poisson_process(Random &r, double rate, double duration, std::size_t limit) {
    if (finite(duration) < 0 || finite(rate) < 0)
        throw std::invalid_argument("process");
    std::vector<double> times;
    if (rate)
        for (double t = exponential(r, rate); t <= duration; t += exponential(r, rate)) {
            if (times.size() == limit)
                throw std::length_error("process limit");
            times.push_back(t);
        }
    return times;
}
std::vector<std::size_t> sample(Random &r, std::span<const double> weights, std::size_t count,
                                bool replace) {
    Fenwick tree(weights.size());
    std::size_t positive = 0;
    for (std::size_t i = 0; i < weights.size(); i++) {
        tree.set(i, weights[i]);
        positive += weights[i] > 0;
    }
    if (count && (!positive || (!replace && positive < count)))
        throw std::invalid_argument("insufficient weight");
    std::vector<std::size_t> result;
    for (std::size_t n = 0; n < count; n++) {
        double total = finite(tree.total());
        auto i = tree.pick(std::min(std::nextafter(total, 0.), r.uniform() * total));
        result.push_back(i);
        if (!replace)
            tree.set(i, 0);
    }
    return result;
}
double decay(double value, double lambda, double elapsed) {
    if (finite(lambda) < 0 || finite(elapsed) < 0)
        throw std::invalid_argument("decay");
    return finite(value) * std::exp(-lambda * elapsed);
}
double accumulate(double value, double increment) {
    return finite(value + increment);
}
bool crosses(double from, double to, double threshold) {
    return finite(from) < finite(threshold) && finite(to) >= threshold;
}
std::uint64_t periodic(std::uint64_t from, std::uint64_t to, std::uint64_t period) {
    if (!period || from > to)
        throw std::invalid_argument("period");
    return to / period - from / period;
}
bool cooled(std::uint64_t last, std::uint64_t now, std::uint64_t cooldown) {
    return now >= last && now - last >= cooldown;
}
double Window::add(std::uint64_t tick, double v) {
    if (!width || (!points.empty() && tick < points.back().first))
        throw std::invalid_argument("window");
    while (!points.empty() && tick - points.front().first >= width) {
        total -= points.front().second;
        points.pop_front();
    }
    if (points.size() >= capacity)
        throw std::length_error("window full");
    total = accumulate(total, v);
    points.emplace_back(tick, v);
    return total;
}
} // namespace math
} // namespace runtime
