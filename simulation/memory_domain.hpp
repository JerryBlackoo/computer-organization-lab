#pragma once

#include "clock/clock_domain.hpp"
#include "clock/domain_channel.hpp"
#include "../interconnect/fabric.hpp"
#include "../soc/controller/memory/dram_timing.hpp"
#include "../soc/controller/memory/interleaved_dram_memory.hpp"
#include "../soc/controller/memory/memory.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace colab::simulation {

// Cross-domain RAM backend for the Split fabric.
//
// Fabric domain: announce() once per job, then prepare() per beat until the
// buffered reply is visible. DRAM domain: tick() drains requests, advances the
// optional DRAM command scheduler, performs the functional read/write and the
// LR/SC check+write on the same memory edge, then queues the reply. No memory
// access happens in the fabric callback.
class MemoryDomain {
public:
    using Tag = interconnect::fabric::Tag;
    using Master = interconnect::fabric::Master;
    using Operation = interconnect::fabric::Operation;
    using Bytes = interconnect::fabric::Bytes;
    using Address = soc::controller::Memory::Address;
    using Time = clock::Time;

    enum class Mode { Functional, LegacySingleIssue, Interleaved };

    struct Statistics {
        std::uint64_t requests = 0, completed = 0, errors = 0, waits = 0;
    };

    MemoryDomain(soc::controller::Memory& memory, soc::controller::DramTiming& dram,
                 soc::controller::InterleavedDramMemory* interleaved, Mode mode,
                 const clock::ClockDomain& fabric_clock, const clock::ClockDomain& memory_clock,
                 std::size_t depth = 16, unsigned synchronizer_stages = 2,
                 bool active_edge_sync = false)
        : memory_(memory), dram_(dram), interleaved_(interleaved), mode_(mode),
          requests_(depth, {&memory_clock}, synchronizer_stages, active_edge_sync),
          responses_(depth, {&fabric_clock}, synchronizer_stages, active_edge_sync),
          controls_(std::max(1024u, synchronizer_stages), {&memory_clock}, synchronizer_stages, active_edge_sync) {
        if (mode_ == Mode::Interleaved && !interleaved_)
            throw std::invalid_argument("interleaved memory mode needs a scheduler");
        if (mode_ != Mode::Interleaved && interleaved_)
            throw std::invalid_argument("interleaved scheduler requires interleaved mode");
    }

    void announce(Tag tag, Master master, Operation operation, Address address,
                  std::size_t bytes, const Bytes& data) {
        if (staged_.count(tag)) throw std::logic_error("memory tag announced twice");
        const bool write = interconnect::fabric::is_write(operation);
        if (write && data.size() != bytes) throw std::invalid_argument("write payload size mismatch");
        if (!write && !data.empty()) throw std::invalid_argument("read payload must be empty");
        if (!bytes || std::uint64_t(address) + bytes > (std::uint64_t{1} << 32))
            throw std::out_of_range("invalid memory job range");
        staged_.emplace(tag, Staged{master, operation, address, bytes, data});
    }

    bool prepare(Tag tag, Operation operation, Address address, std::size_t bytes, Time now) {
        drain_responses(now);
        const auto staged = staged_.find(tag);
        if (staged == staged_.end()) throw std::logic_error("memory beat without announce");
        const auto& job = staged->second;
        if (dram_operation(job.operation) != operation || bytes > job.bytes || address < job.address ||
            std::uint64_t(address) - job.address + bytes > job.bytes)
            throw std::invalid_argument("memory beat geometry differs from its announce");

        const auto ready = ready_.find(tag);
        if (ready != ready_.end() && ready->second.address == address) {
            current_tag_ = tag;
            return true;
        }
        const auto submitted = submitted_.find(tag);
        if (submitted != submitted_.end()) {
            if (submitted->second != address)
                throw std::logic_error("new memory beat before release of the old beat");
            return false;
        }

        Bytes data;
        if (interconnect::fabric::is_write(operation)) {
            const auto offset = static_cast<std::size_t>(address - job.address);
            data.assign(job.data.begin() + static_cast<std::ptrdiff_t>(offset),
                        job.data.begin() + static_cast<std::ptrdiff_t>(offset + bytes));
        }
        if (requests_.size() >= requests_.capacity()) {
            ++statistics_.waits;
            return false;
        }
        requests_.push(Request{tag, job.master, job.operation, address, bytes, std::move(data)}, now);
        submitted_[tag] = address;
        ++statistics_.requests;
        return false;
    }

    Bytes take_read(Tag tag, Address address, std::size_t bytes, Time now) {
        drain_responses(now);
        const auto found = ready_.find(tag);
        if (found == ready_.end() || found->second.address != address)
            throw std::logic_error("memory read is not ready");
        if (!found->second.success) {
            const auto error = found->second.error;
            ready_.erase(found);
            throw std::runtime_error(error.empty() ? "memory read failed" : error);
        }
        if (found->second.data.size() != bytes) {
            ready_.erase(found);
            throw std::runtime_error("short memory read");
        }
        auto data = std::move(found->second.data);
        ready_.erase(found);
        return data;
    }

    void take_write(Tag tag, Address address, Time now) {
        drain_responses(now);
        const auto found = ready_.find(tag);
        if (found == ready_.end() || found->second.address != address)
            throw std::logic_error("memory write is not ready");
        if (!found->second.success) {
            const auto error = found->second.error;
            ready_.erase(found);
            throw std::runtime_error(error.empty() ? "memory write failed" : error);
        }
        ready_.erase(found);
    }

    std::optional<bool> atomic_result(Tag tag, Time now) {
        drain_responses(now);
        const auto found = ready_.find(tag);
        if (found == ready_.end()) throw std::logic_error("memory atomic result is not ready");
        if (!found->second.success) {
            const auto error = found->second.error;
            ready_.erase(found);
            throw std::runtime_error(error.empty() ? "memory atomic operation failed" : error);
        }
        return found->second.conditional_store;
    }

    void release(Tag tag, Address address) {
        const auto found = submitted_.find(tag);
        if (found != submitted_.end() && found->second == address) submitted_.erase(found);
    }

    void forget(Tag tag) {
        staged_.erase(tag);
        submitted_.erase(tag);
        ready_.erase(tag);
        for (auto it = outbox_.begin(); it != outbox_.end();) {
            if (it->tag == tag) it = outbox_.erase(it);
            else ++it;
        }
    }

    void cancel(Tag tag, Address address) {
        cancelled_.insert(tag);
        if (active_ && active_->tag == tag) {
            if (mode_ == Mode::LegacySingleIssue) dram_.cancel(tag, address);
            active_.reset();
        }
        if (mode_ == Mode::Interleaved) {
            for (auto it = active_many_.begin(); it != active_many_.end();) {
                if (it->tag == tag) {
                    interleaved_->cancel(tag, address);
                    it = active_many_.erase(it);
                } else ++it;
            }
        }
        for (auto it = pending_.begin(); it != pending_.end();) {
            if (it->tag == tag) it = pending_.erase(it);
            else ++it;
        }
        submitted_.erase(tag);
    }

    // Sideband from the CPU/fabric domain. The reservation set lives here, so
    // the clear crosses the same two-edge boundary as data transactions.
    void clear_reservation(Master master, Time now) {
        if (!controls_.push_coalesced(master, now))
            throw std::length_error("memory control queue full");
    }

    Tag current_tag() const { return current_tag_; }

    // The owner reserves downstream notification capacity before a RAM write
    // commits. Returning false defers the write without changing RAM or the
    // LR/SC reservation; the same request is retried on a later memory edge.
    void set_write_reservation(std::function<bool()> reservation) {
        write_reservation_ = std::move(reservation);
    }

    // Called once per memory-domain edge.
    void tick(Time now) {
        drain_requests(now);
        apply_controls(now);
        deliver_outbox(now);
        if (mode_ == Mode::Functional) tick_functional(now);
        else if (mode_ == Mode::LegacySingleIssue) tick_legacy(now);
        else tick_interleaved(now);
        apply_controls(now);
        deliver_outbox(now);
    }

    void reset() {
        staged_.clear();
        submitted_.clear();
        ready_.clear();
        cancelled_.clear();
        pending_.clear();
        active_.reset();
        active_many_.clear();
        outbox_.clear();
        current_tag_ = 0;
        requests_.clear();
        responses_.clear();
        controls_.clear();
        statistics_ = {};
    }

    const Statistics& statistics() const { return statistics_; }

private:
    // The fabric polls atomic beats as Read/Write; the command scheduler only
    // understands data operations. Keep LoadReserved/StoreConditional in the
    // Request so reservation state is updated only on the memory edge.
    static Operation dram_operation(Operation operation) {
        switch (operation) {
        case Operation::LoadReserved: return Operation::Read;
        case Operation::StoreConditional: return Operation::Write;
        default: return operation;
        }
    }
    struct Staged {
        Master master;
        Operation operation;
        Address address;
        std::size_t bytes;
        Bytes data;
    };
    struct Request {
        Tag tag;
        Master master;
        Operation operation;
        Address address;
        std::size_t bytes;
        Bytes data;
    };
    struct Reply {
        Tag tag = 0;
        Address address = 0;
        bool success = false;
        Bytes data;
        std::optional<bool> conditional_store;
        std::string error;
    };

    void drain_requests(Time now) {
        while (const auto request = requests_.pop_visible(now))
            if (!cancelled_.count(request->tag)) pending_.push_back(*request);
    }

    void drain_responses(Time now) {
        while (const auto reply = responses_.pop_visible(now))
            if (!cancelled_.count(reply->tag)) ready_.emplace(reply->tag, *reply);
    }

    void apply_controls(Time now) {
        while (const auto master = controls_.pop_visible(now)) memory_.reservations().clear(*master);
    }

    void deliver_outbox(Time now) {
        while (!outbox_.empty()) {
            if (cancelled_.count(outbox_.front().tag)) { outbox_.pop_front(); continue; }
            if (responses_.size() >= responses_.capacity()) return;
            responses_.push(std::move(outbox_.front()), now);
            outbox_.pop_front();
        }
    }

    void deliver(Reply reply, Time now) {
        if (responses_.size() < responses_.capacity())
            responses_.push(std::move(reply), now);
        else
            outbox_.push_back(std::move(reply));
    }

    bool can_execute(const Request& request) const {
        if (!write_reservation_) return true;
        if (!interconnect::fabric::is_write(request.operation)) return true;
        return write_reservation_();
    }

    Reply execute(const Request& request) {
        Reply reply;
        reply.tag = request.tag;
        reply.address = request.address;
        try {
            if (request.operation == Operation::LoadReserved) {
                reply.data = memory_.read(request.address, request.bytes);
                memory_.reservations().clear(request.master);
                memory_.reservations().reserve(request.master, request.address);
            } else if (request.operation == Operation::StoreConditional) {
                reply.conditional_store = memory_.reservations().commit(request.master, request.address);
                memory_.reservations().clear(request.master);
                if (reply.conditional_store.value()) memory_.write(request.address, request.data);
            } else if (interconnect::fabric::is_read(request.operation)) {
                reply.data = memory_.read(request.address, request.bytes);
            } else {
                memory_.write(request.address, request.data);
            }
            reply.success = true;
            ++statistics_.completed;
        } catch (const std::exception& error) {
            reply.success = false;
            reply.error = error.what();
            ++statistics_.errors;
        }
        return reply;
    }

    void tick_functional(Time now) {
        if (!active_) {
            if (pending_.empty()) return;
            active_ = pending_.front();
            pending_.pop_front();
        }
        if (!can_execute(*active_)) { ++statistics_.waits; return; }
        deliver(execute(*active_), now);
        active_.reset();
    }

    void tick_legacy(Time now) {
        if (!active_ && !pending_.empty()) {
            active_ = pending_.front();
            pending_.pop_front();
            try {
                dram_.prepare(active_->tag, dram_operation(active_->operation), active_->address, active_->bytes);
            } catch (const std::exception& error) {
                Reply reply;
                reply.tag = active_->tag;
                reply.address = active_->address;
                reply.error = error.what();
                ++statistics_.errors;
                deliver(std::move(reply), now);
                active_.reset();
                dram_.tick();
                return;
            }
        }
        dram_.tick();
        if (!active_ || dram_.phase() != soc::controller::DramTiming::Phase::Ready) return;
        if (!can_execute(*active_)) { ++statistics_.waits; return; }
        const auto request = *active_;
        auto reply = execute(request);
        try {
            dram_.complete(request.tag, request.address);
        } catch (const std::exception& error) {
            reply.success = false;
            reply.error = error.what();
            ++statistics_.errors;
        }
        deliver(std::move(reply), now);
        active_.reset();
    }

    void tick_interleaved(Time now) {
        for (auto it = pending_.begin(); it != pending_.end();) {
            try {
                const auto ready = interleaved_->prepare(it->tag, dram_operation(it->operation), it->address, it->bytes);
                active_many_.push_back(*it);
                it = pending_.erase(it);
                if (ready) complete_interleaved(active_many_.size() - 1, now);
            } catch (const std::exception& error) {
                Reply reply;
                reply.tag = it->tag;
                reply.address = it->address;
                reply.error = error.what();
                ++statistics_.errors;
                deliver(std::move(reply), now);
                it = pending_.erase(it);
            }
        }
        interleaved_->tick();
        for (std::size_t i = 0; i < active_many_.size();) {
            const auto& request = active_many_[i];
            if (!interleaved_->prepare(request.tag, dram_operation(request.operation), request.address, request.bytes)) {
                ++i;
                continue;
            }
            if (!can_execute(request)) {
                ++statistics_.waits;
                ++i;
                continue;
            }
            complete_interleaved(i, now);
        }
    }

    void complete_interleaved(std::size_t index, Time now) {
        const auto request = active_many_[index];
        auto reply = execute(request);
        try {
            interleaved_->complete(request.tag, request.address);
        } catch (const std::exception& error) {
            reply.success = false;
            reply.error = error.what();
            ++statistics_.errors;
        }
        deliver(std::move(reply), now);
        active_many_.erase(active_many_.begin() + static_cast<std::ptrdiff_t>(index));
    }

    soc::controller::Memory& memory_;
    soc::controller::DramTiming& dram_;
    soc::controller::InterleavedDramMemory* interleaved_;
    Mode mode_;
    clock::DomainChannel<Request> requests_;
    clock::DomainChannel<Reply> responses_;
    clock::DomainChannel<Master> controls_;
    std::deque<Request> pending_;
    std::deque<Request> active_many_;
    std::optional<Request> active_;
    std::deque<Reply> outbox_;
    std::map<Tag, Reply> ready_;
    std::map<Tag, Address> submitted_;
    std::map<Tag, Staged> staged_;
    std::set<Tag> cancelled_;
    Tag current_tag_ = 0;
    Statistics statistics_{};
    std::function<bool()> write_reservation_;
};

} // namespace colab::simulation
