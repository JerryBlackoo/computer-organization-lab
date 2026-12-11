#pragma once

#include <cstdint>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>

namespace colab::simulation::clock {

using Time = std::uint64_t; // Picoseconds.

// One independent clock. The first edge is at `phase` when it is non-zero,
// otherwise at the end of the first period. All arithmetic is integral so a
// fixed program, period and phase always produce the same trace.
class ClockDomain {
public:
    ClockDomain(std::string name, Time period, Time phase = 0)
        : name_(std::move(name)), period_(period), phase_(phase) {
        if (!period_) throw std::invalid_argument("clock period must be positive");
        if (phase_ >= period_) throw std::invalid_argument("clock phase must be shorter than its period");
        next_ = phase_ ? phase_ : period_;
    }

    const std::string& name() const { return name_; }
    Time period() const { return period_; }
    Time phase() const { return phase_; }
    std::optional<Time> next_edge() const { return next_; }
    Time last_edge() const { return last_; }
    std::uint64_t edges() const { return edges_; }
    // Edges that actually ran a domain callback. Paused/reset edges advance
    // next_edge() but do not count toward cross-domain visibility.
    std::uint64_t active_edges() const { return active_edges_; }

    // Strictly after time, or empty if no later edge fits the timeline.
    std::optional<Time> next_edge_after(Time time) const {
        if (!next_ || time < *next_) return next_;
        const auto delay = period_ - (time - *next_) % period_;
        if (delay > std::numeric_limits<Time>::max() - time) return std::nullopt;
        return time + delay;
    }

    void advance(bool active = true) {
        if (!next_) throw std::overflow_error("clock domain has no remaining edges");
        last_ = *next_;
        next_ = next_edge_after(last_);
        ++edges_;
        if (active) ++active_edges_;
    }

    void reset() {
        next_ = phase_ ? phase_ : period_;
        last_ = 0;
        edges_ = 0;
        active_edges_ = 0;
    }

private:
    std::string name_;
    Time period_;
    Time phase_;
    std::optional<Time> next_;
    Time last_ = 0;
    std::uint64_t edges_ = 0;
    std::uint64_t active_edges_ = 0;
};

} // namespace colab::simulation::clock
