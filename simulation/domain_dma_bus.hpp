#pragma once

#include "clock/clock_domain.hpp"
#include "clock/domain_channel.hpp"
#include "pcie_link.hpp"
#include "../devices/common/dma_bus.hpp"
#include "../interconnect/fabric.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <utility>
#include <vector>

namespace colab::simulation {

// Clock-domain wrapper around the existing asynchronous TLM port. A CPU or
// device submits in its own domain; the fabric hook forwards visible requests
// to the downstream port, and the receiver hook makes completed results
// visible only after the configured number of active receiver edges.
class DomainDmaBus : public devices::common::DmaBus {
public:
    using Tag = devices::common::Tag;
    using Master = devices::common::Master;
    using Operation = devices::common::BusOperation;
    using Result = devices::common::BusResult;
    using Bytes = devices::common::Bytes;
    using Time = clock::Time;

    DomainDmaBus(devices::common::DmaBus& downstream, Master master,
                 std::vector<const clock::ClockDomain*> request_path,
                 std::vector<const clock::ClockDomain*> response_path,
                 std::size_t depth = 16, unsigned synchronizer_stages = 2,
                 const clock::ClockDomain* pcie = nullptr)
        : downstream_(downstream), master_(master),
          requests_(depth, request_path, synchronizer_stages, true),
          responses_(depth, response_path, synchronizer_stages, true),
          controls_(std::max(1024u, synchronizer_stages), request_path, synchronizer_stages, true),
          pcie_link_(pcie ? std::make_unique<PcieLink<Result, Request>>(
              *request_path.back(), *pcie, *response_path.back(), depth, synchronizer_stages) : nullptr) {}

    Tag submit(Master master, Operation operation, std::uint64_t address,
               std::size_t count, Bytes data = {}) override {
        using interconnect::fabric::is_read;
        using interconnect::fabric::is_write;
        if (master != master_)
            throw std::invalid_argument("domain DMA bus master mismatch");
        const bool read = is_read(operation);
        if ((!read && !is_write(operation)) || !count || count > 1024 ||
            (read ? !data.empty() : data.size() != count))
            throw std::invalid_argument("invalid domain DMA transaction");
        if (next_tag_ == std::numeric_limits<Tag>::max())
            throw std::overflow_error("domain DMA tags exhausted");
        const auto tag = next_tag_++;
        auto request = Request{tag, master, operation, address, count, std::move(data)};
        if (pcie_link_) {
            if (!pcie_link_->post_from_device(std::move(request), receiver_now_))
                throw std::length_error("domain DMA request queue full");
        } else {
            if (requests_.size() >= requests_.capacity())
                throw std::length_error("domain DMA request queue full");
            requests_.push(std::move(request), receiver_now_);
        }
        return tag;
    }

    bool ready(Tag tag) const override { return ready_.count(tag) != 0; }
    Result take(Tag tag) override {
        const auto found = ready_.find(tag);
        if (found == ready_.end()) throw std::out_of_range("domain DMA response not ready");
        auto result = std::move(found->second);
        ready_.erase(found);
        return result;
    }
    bool is_memory(std::uint32_t address, std::size_t size) const override {
        return downstream_.is_memory(address, size);
    }
    void clear_reservation(Master master) override {
        if (!controls_.push_coalesced(master, receiver_now_))
            throw std::length_error("domain DMA control queue full");
    }

    // Called in the fabric domain before the fabric phases.
    void service_fabric(Time now) {
        for (auto it = inflight_.begin(); it != inflight_.end();) {
            if (!downstream_.ready(it->second)) { ++it; continue; }
            auto result = downstream_.take(it->second);
            result.tag = it->first;
            deliver(std::move(result), now);
            it = inflight_.erase(it);
        }
        if (pcie_link_) {
            while (auto request = pcie_link_->take_for_fabric(now)) pending_.push_back(*request);
        } else {
            while (auto request = requests_.pop_visible(now)) pending_.push_back(*request);
        }
        while (!pending_.empty()) {
            auto& request = pending_.front();
            try {
                const auto downstream_tag = downstream_.submit(request.master, request.operation,
                    request.address, request.count, request.data);
                inflight_.emplace(request.tag, downstream_tag);
                pending_.pop_front();
            } catch (const std::length_error&) {
                break;
            } catch (const std::exception& error) {
                Result result{};
                result.tag = request.tag;
                result.master = request.master;
                result.status = interconnect::fabric::Status::BackendError;
                result.error = error.what();
                deliver(std::move(result), now);
                pending_.pop_front();
            }
        }
        while (const auto master = controls_.pop_visible(now)) downstream_.clear_reservation(*master);
        deliver_outbox(now);
    }

    // Called in the CPU/device domain before the cache or device consumes it.
    void service_receiver(Time now) {
        receiver_now_ = now;
        if (pcie_link_) {
            while (auto result = pcie_link_->take_for_device(now)) ready_.emplace(result->tag, *result);
        } else {
            while (auto result = responses_.pop_visible(now)) ready_.emplace(result->tag, *result);
        }
    }

    void pcie_tick(Time now) {
        if (pcie_link_) pcie_link_->tick(now);
    }

    void reset() {
        requests_.clear();
        responses_.clear();
        controls_.clear();
        if (pcie_link_) pcie_link_->reset();
        pending_.clear();
        inflight_.clear();
        ready_.clear();
        outbox_.clear();
        next_tag_ = 1;
        receiver_now_ = 0;
    }


private:
    struct Request {
        Tag tag;
        Master master;
        Operation operation;
        std::uint64_t address;
        std::size_t count;
        Bytes data;
    };

    void deliver(Result result, Time now) {
        if (pcie_link_) {
            if (!pcie_link_->post_from_fabric(std::move(result), now))
                outbox_.push_back(std::move(result));
            return;
        }
        if (responses_.size() < responses_.capacity()) responses_.push(std::move(result), now);
        else outbox_.push_back(std::move(result));
    }
    void deliver_outbox(Time now) {
        while (!outbox_.empty()) {
            if (pcie_link_) {
                if (!pcie_link_->post_from_fabric(std::move(outbox_.front()), now)) return;
            } else {
                if (responses_.size() >= responses_.capacity()) return;
                responses_.push(std::move(outbox_.front()), now);
            }
            outbox_.pop_front();
        }
    }

    devices::common::DmaBus& downstream_;
    Master master_;
    clock::DomainChannel<Request> requests_;
    clock::DomainChannel<Result> responses_;
    clock::DomainChannel<Master> controls_;
    std::unique_ptr<PcieLink<Result, Request>> pcie_link_;
    std::deque<Request> pending_;
    std::map<Tag, Tag> inflight_;
    std::map<Tag, Result> ready_;
    std::deque<Result> outbox_;
    Tag next_tag_ = 1;
    Time receiver_now_ = 0;
};

} // namespace colab::simulation
