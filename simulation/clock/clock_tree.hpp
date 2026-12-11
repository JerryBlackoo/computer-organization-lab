#pragma once

#include "clock_domain.hpp"

#include <cstddef>
#include <functional>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace colab::simulation::clock {

// Discrete-event scheduler over independent clock domains. Edges are executed
// in timestamp order; domains with the same timestamp run in insertion order.
// Insert slow/memory domains before the CPU so the CPU samples their effects.
class ClockTree {
public:
    using Callback = std::function<void()>;

    std::size_t add(std::string name, Time period, Time phase, Callback callback) {
        if (running_) throw std::logic_error("cannot add a clock while advancing");
        entries_.push_back({ClockDomain(std::move(name), period, phase), std::move(callback)});
        return entries_.size() - 1;
    }

    std::size_t size() const { return entries_.size(); }
    Time now() const { return now_; }

    const ClockDomain& domain(std::size_t index) const { return entries_.at(index).domain; }
    ClockDomain& domain(std::size_t index) { return entries_.at(index).domain; }
    std::optional<Time> next_edge(std::size_t index) const { return entries_.at(index).domain.next_edge(); }
    std::uint64_t edges(std::size_t index) const { return entries_.at(index).domain.edges(); }

    std::optional<Time> next_edge() const {
        std::optional<Time> result;
        for (const auto& entry : entries_) {
            const auto edge = entry.domain.next_edge();
            if (edge && (!result || *edge < *result)) result = edge;
        }
        return result;
    }

    // Execute every edge with timestamp <= target. `now()` ends at the last
    // executed edge, which is the target when the target domain has an edge.
    void run_until(Time target) {
        advance_until(target, true);
    }

    // Keep domain phases aligned with simulation time while the hardware is
    // paused or reset. Edges are consumed but no callback runs, so releasing
    // reset cannot replay a backlog of stale edges.
    void advance_until(Time target, bool execute_callbacks = false) {
        if (running_) throw std::logic_error("nested clock advance");
        if (target < now_) throw std::invalid_argument("clocks cannot move backwards");
        running_ = true;
        try {
            for (;;) {
                const auto when = next_edge();
                if (!when || *when > target) break;
                now_ = *when;
                // Register every coincident edge before any callback runs. A
                // sender callback then sees the receiver's same-time active
                // edge already counted, so that edge cannot be consumed as the
                // first synchronizer edge.
                std::vector<std::size_t> due;
                for (std::size_t i = 0; i < entries_.size(); ++i)
                    if (entries_[i].domain.next_edge() == when) due.push_back(i);
                for (const auto index : due)
                    entries_[index].domain.advance(execute_callbacks);
                if (execute_callbacks)
                    for (const auto index : due) entries_[index].callback();
            }
        } catch (...) {
            running_ = false;
            throw;
        }
        running_ = false;
    }

    bool run_to_next_edge() {
        const auto when = next_edge();
        if (!when) return false;
        run_until(*when);
        return true;
    }

    void reset() {
        if (running_) throw std::logic_error("cannot reset a running clock tree");
        for (auto& entry : entries_) entry.domain.reset();
        now_ = 0;
    }

private:
    struct Entry {
        ClockDomain domain;
        Callback callback;
    };

    std::vector<Entry> entries_;
    Time now_ = 0;
    bool running_ = false;
};

} // namespace colab::simulation::clock
