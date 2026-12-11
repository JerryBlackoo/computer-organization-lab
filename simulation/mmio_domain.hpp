#pragma once

#include "clock/clock_domain.hpp"
#include "clock/domain_channel.hpp"
#include "pcie_link.hpp"
#include "../devices/common/mmio_device.hpp"
#include "../interconnect/fabric.hpp"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace colab::simulation {

// Cross-domain MMIO register port. The fabric domain announces/polls; the
// device domain applies the register access on its own edge, before the
// device state machine runs. PCIe devices pass through the PCIe domain, so a
// BAR access needs two PCIe edges and then two device edges before visibility,
// and the return path needs two PCIe edges and two fabric edges.
class MmioDomain {
public:
    using Tag = interconnect::fabric::Tag;
    using Operation = interconnect::fabric::Operation;
    using Bytes = interconnect::fabric::Bytes;
    using Address = std::uint32_t;
    using Time = clock::Time;

    struct Statistics {
        std::uint64_t reads = 0, writes = 0, errors = 0, waits = 0;
    };

    MmioDomain(devices::common::MmioDevice& device, Address base, std::uint64_t size,
               const clock::ClockDomain& fabric, const clock::ClockDomain& device_clock,
               const clock::ClockDomain* pcie = nullptr,
               std::size_t depth = 16, unsigned synchronizer_stages = 2,
               bool active_edge_sync = false)
        : device_(device), base_(base), size_(size),
          requests_(depth, path(pcie, device_clock), synchronizer_stages, active_edge_sync),
          responses_(depth, path(pcie, fabric), synchronizer_stages, active_edge_sync),
          pcie_link_(pcie ? std::make_unique<PcieLink<Request, Reply>>(
              fabric, *pcie, device_clock, depth, synchronizer_stages) : nullptr) {
        if (!size_) throw std::invalid_argument("MMIO window must be non-empty");
        if (std::uint64_t(base_) + size_ > (std::uint64_t{1} << 32))
            throw std::out_of_range("MMIO window exceeds the 32-bit address space");
    }

    void announce(Tag tag, Operation operation, Address address, std::size_t bytes,
                  const Bytes& data) {
        if (staged_.count(tag)) throw std::logic_error("MMIO tag announced twice");
        const bool write = interconnect::fabric::is_write(operation);
        if (!interconnect::fabric::is_read(operation) && !write)
            throw std::invalid_argument("unknown MMIO operation");
        if (bytes != 4 || address % 4 || address < base_ ||
            std::uint64_t(address) - base_ + bytes > size_)
            throw std::invalid_argument("MMIO requires one aligned 32-bit register");
        if (write ? data.size() != 4 : !data.empty())
            throw std::invalid_argument("MMIO payload does not match its direction");
        staged_.emplace(tag, Staged{write, static_cast<std::uint32_t>(address - base_),
                                    write ? devices::common::load32(data) : 0});
    }

    bool prepare(Tag tag, Operation operation, Address address, std::size_t bytes, Time now) {
        drain_responses_(now);
        const auto staged = staged_.find(tag);
        if (staged == staged_.end()) throw std::logic_error("MMIO beat without announce");
        const bool write = interconnect::fabric::is_write(operation);
        if (staged->second.write != write || staged->second.offset != address - base_ || bytes != 4)
            throw std::invalid_argument("MMIO beat differs from its announce");

        const auto ready = ready_.find(tag);
        if (ready != ready_.end()) {
            current_tag_ = tag;
            return true;
        }
        if (submitted_.count(tag)) return false;
        auto request = Request{tag, staged->second.write, staged->second.offset,
                                     staged->second.value};
        if (pcie_link_) {
            if (!pcie_link_->post_from_fabric(std::move(request), now)) {
                ++statistics_.waits;
                return false;
            }
        } else {
            if (requests_.size() >= requests_.capacity()) {
                ++statistics_.waits;
                return false;
            }
            requests_.push(request, now);
        }
        submitted_.insert(tag);
        if (write) ++statistics_.writes; else ++statistics_.reads;
        return false;
    }

    Bytes take_read(Tag tag, Address address, std::size_t bytes, Time now) {
        (void)address;
        drain_responses_(now);
        const auto found = ready_.find(tag);
        if (found == ready_.end()) throw std::logic_error("MMIO read is not ready");
        if (!found->second.success) {
            const auto error = found->second.error;
            ready_.erase(found);
            throw std::runtime_error(error.empty() ? "MMIO read failed" : error);
        }
        if (bytes != 4) {
            ready_.erase(found);
            throw std::runtime_error("short MMIO read");
        }
        const auto value = found->second.value;
        ready_.erase(found);
        return devices::common::word_bytes(value);
    }

    void take_write(Tag tag, Address address, Time now) {
        (void)address;
        drain_responses_(now);
        const auto found = ready_.find(tag);
        if (found == ready_.end()) throw std::logic_error("MMIO write is not ready");
        if (!found->second.success) {
            const auto error = found->second.error;
            ready_.erase(found);
            throw std::runtime_error(error.empty() ? "MMIO write failed" : error);
        }
        ready_.erase(found);
    }

    void cancel(Tag tag, Address address) {
        (void)address;
        cancelled_.insert(tag);
        submitted_.erase(tag);
        for (auto it = pending_.begin(); it != pending_.end();) {
            if (it->tag == tag) it = pending_.erase(it);
            else ++it;
        }
    }

    void forget(Tag tag) {
        staged_.erase(tag);
        ready_.erase(tag);
        submitted_.erase(tag);
        for (auto it = outbox_.begin(); it != outbox_.end();) {
            if (it->tag == tag) it = outbox_.erase(it);
            else ++it;
        }
    }

    // Called once per device-domain edge, before the device state machine.
    void tick(Time now) {
        if (pcie_link_) {
            while (const auto request = pcie_link_->take_for_device(now))
                if (!cancelled_.count(request->tag)) pending_.push_back(*request);
        } else {
            drain_requests_(now);
        }
        deliver_outbox_(now);
        if (!active_ && !pending_.empty()) {
            active_ = pending_.front();
            pending_.pop_front();
            Reply reply;
            reply.tag = active_->tag;
            try {
                if (active_->write) {
                    device_.mmio_write32(active_->offset, active_->value);
                    reply.value = active_->value;
                } else {
                    reply.value = device_.mmio_read32(active_->offset);
                }
                reply.success = true;
            } catch (const std::exception& error) {
                reply.success = false;
                reply.error = error.what();
                ++statistics_.errors;
            }
            deliver_(std::move(reply), now);
            active_.reset();
        }
        deliver_outbox_(now);
    }

    // Called on the PCIe domain edge for the store-and-forward queue.
    void pcie_tick(Time now) {
        if (pcie_link_) pcie_link_->tick(now);
    }

    void reset() {
        staged_.clear();
        ready_.clear();
        submitted_.clear();
        cancelled_.clear();
        pending_.clear();
        active_.reset();
        outbox_.clear();
        current_tag_ = 0;
        requests_.clear();
        responses_.clear();
        if (pcie_link_) pcie_link_->reset();
        statistics_ = {};
    }

    Tag current_tag() const { return current_tag_; }
    const Statistics& statistics() const { return statistics_; }

private:
    struct Staged {
        bool write;
        std::uint32_t offset;
        std::uint32_t value;
    };
    struct Request {
        Tag tag;
        bool write;
        std::uint32_t offset;
        std::uint32_t value;
    };
    struct Reply {
        Tag tag = 0;
        bool success = false;
        std::uint32_t value = 0;
        std::string error;
    };

    static std::vector<const clock::ClockDomain*> path(const clock::ClockDomain* pcie,
                                                       const clock::ClockDomain& final) {
        std::vector<const clock::ClockDomain*> result;
        if (pcie) result.push_back(pcie);
        result.push_back(&final);
        return result;
    }

    void drain_requests_(Time now) {
        while (const auto request = requests_.pop_visible(now))
            if (!cancelled_.count(request->tag)) pending_.push_back(*request);
    }

    void drain_responses_(Time now) {
        if (pcie_link_) {
            while (const auto reply = pcie_link_->take_for_fabric(now))
                if (!cancelled_.count(reply->tag)) ready_.emplace(reply->tag, *reply);
            return;
        }
        while (const auto reply = responses_.pop_visible(now))
            if (!cancelled_.count(reply->tag)) ready_.emplace(reply->tag, *reply);
    }

    void deliver_(Reply reply, Time now) {
        if (pcie_link_) {
            if (!pcie_link_->post_from_device(std::move(reply), now))
                outbox_.push_back(std::move(reply));
            return;
        }
        if (responses_.size() < responses_.capacity()) responses_.push(std::move(reply), now);
        else outbox_.push_back(std::move(reply));
    }

    void deliver_outbox_(Time now) {
        while (!outbox_.empty()) {
            if (cancelled_.count(outbox_.front().tag)) { outbox_.pop_front(); continue; }
            if (pcie_link_) {
                if (!pcie_link_->post_from_device(std::move(outbox_.front()), now)) return;
            } else {
                if (responses_.size() >= responses_.capacity()) return;
                responses_.push(std::move(outbox_.front()), now);
            }
            outbox_.pop_front();
        }
    }

    devices::common::MmioDevice& device_;
    Address base_;
    std::uint64_t size_;
    clock::DomainChannel<Request> requests_;
    clock::DomainChannel<Reply> responses_;
    std::unique_ptr<PcieLink<Request, Reply>> pcie_link_;
    std::deque<Request> pending_;
    std::optional<Request> active_;
    std::deque<Reply> outbox_;
    std::map<Tag, Reply> ready_;
    std::map<Tag, Staged> staged_;
    std::set<Tag> submitted_;
    std::set<Tag> cancelled_;
    Tag current_tag_ = 0;
    Statistics statistics_{};
};

} // namespace colab::simulation