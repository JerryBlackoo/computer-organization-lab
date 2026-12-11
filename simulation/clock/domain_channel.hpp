#pragma once

#include "clock_domain.hpp"

#include <algorithm>
#include <cstddef>
#include <deque>
#include <optional>
#include <stdexcept>
#include <utility>
#include <vector>

namespace colab::simulation::clock {

// Bounded queued crossing. By default an item pushed at sender time T becomes
// visible after `synchronizer_stages` edges of every domain in `path`, in order;
// absolute edge times are used. With active_edge_sync=true only edges that ran
// a callback count, so pausing or holding reset cannot consume the delay.
// A path {pcie, nvme} applies the same rule per segment.
template<class T>
class DomainChannel {
public:
    DomainChannel(std::size_t capacity, std::vector<const ClockDomain*> path,
                  unsigned synchronizer_stages = 2, bool active_edge_sync = false)
        : capacity_(capacity), path_(std::move(path)), stages_(synchronizer_stages),
          active_edge_sync_(active_edge_sync) {
        if (!capacity_) throw std::invalid_argument("channel capacity must be positive");
        if (path_.empty()) throw std::invalid_argument("channel needs at least one receiver domain");
        if (!stages_) throw std::invalid_argument("synchronizer stages must be positive");
    }

    // Returns false when the bounded queue is full. The caller retains the
    // request and retries. An unrepresentable delivery raises overflow_error.
    bool push(T value, Time sender_time) {
        if (!has_space()) return false;
        items_.push_back(make_item(std::move(value), sender_time));
        return true;
    }

    // For idempotent messages, matching values that become visible on the
    // same receiver edge share a slot, even when the queue is full.
    bool push_coalesced(T value, Time sender_time) {
        auto item = make_item(std::move(value), sender_time);
        const auto same_delivery = [&item](const Item& queued) {
            return queued.value == item.value && queued.visible_at == item.visible_at &&
                   queued.active_targets == item.active_targets;
        };
        if (std::any_of(items_.begin(), items_.end(), same_delivery)) return true;
        if (!has_space()) return false;
        items_.push_back(std::move(item));
        return true;
    }

    bool front_visible(Time now) const {
        if (items_.empty()) return false;
        const auto& item = items_.front();
        if (active_edge_sync_) {
            for (std::size_t i = 0; i < path_.size(); ++i)
                if (path_[i]->active_edges() < item.active_targets[i]) return false;
            return true;
        }
        return item.visible_at <= now;
    }

    const T& front() const {
        if (items_.empty()) throw std::out_of_range("empty domain channel");
        return items_.front().value;
    }

    T pop_front() {
        if (items_.empty()) throw std::out_of_range("empty domain channel");
        T value = std::move(items_.front().value);
        items_.pop_front();
        return value;
    }

    std::optional<T> pop_visible(Time now) {
        if (!front_visible(now)) return std::nullopt;
        return pop_front();
    }

    Time visible_at() const {
        if (items_.empty()) throw std::out_of_range("empty domain channel");
        if (active_edge_sync_) throw std::logic_error("active-edge channel has no absolute visible time");
        return items_.front().visible_at;
    }

    std::size_t size() const { return items_.size(); }
    std::size_t capacity() const { return capacity_; }
    bool has_space() const { return items_.size() < capacity_; }
    bool empty() const { return items_.empty(); }
    void clear() { items_.clear(); }

private:
    struct Item {
        T value;
        Time visible_at;
        std::vector<std::uint64_t> active_targets;
    };

    Item make_item(T&& value, Time sender_time) const {
        if (active_edge_sync_) {
            std::vector<std::uint64_t> targets;
            targets.reserve(path_.size());
            for (const auto* domain : path_) targets.push_back(domain->active_edges() + stages_);
            return {std::move(value), 0, std::move(targets)};
        }
        Time visible = sender_time;
        for (const auto* domain : path_) {
            for (unsigned i = 0; i < stages_; ++i) {
                const auto edge = domain->next_edge_after(visible);
                if (!edge) throw std::overflow_error("cross-domain delivery exceeds the clock time range");
                visible = *edge;
            }
        }
        return {std::move(value), visible, {}};
    }

    std::size_t capacity_;
    std::vector<const ClockDomain*> path_;
    unsigned stages_;
    bool active_edge_sync_;
    std::deque<Item> items_;
};

} // namespace colab::simulation::clock
