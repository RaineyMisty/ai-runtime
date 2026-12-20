#pragma once
#include <runtime/core.hpp>
namespace runtime {
using Ticks = std::chrono::duration<std::int64_t>;
class ClockDriver {
  public:
    virtual ~ClockDriver() = default;
    virtual Ticks read() const = 0;
};
class ExternalClock : public ClockDriver {
    Ticks value{};

  public:
    explicit ExternalClock(Ticks initial = {}) : value(initial) {}
    Ticks read() const override {
        return value;
    }
    void advance(Ticks delta);
};
class SimulationClock final : public ExternalClock {
  public:
    using ExternalClock::ExternalClock;
    void reset(Ticks checkpoint) {
        *this = SimulationClock(checkpoint);
    }
};
class RealtimeClock final : public ClockDriver {
    MonoTime origin = std::chrono::steady_clock::now();
    double scale;

  public:
    explicit RealtimeClock(double speed);
    Ticks read() const override;
};
} // namespace runtime
