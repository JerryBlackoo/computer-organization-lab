#pragma once

#include "pcie_request.hpp"
#include "../adapters/queued_tlm_port.hpp"
#include "../time_ps.hpp"
#include "../../memory_domain.hpp"
#include "../../mmio_domain.hpp"
#include "../../../soc/controller/memory/dram_timing.hpp"
#include "../../../soc/controller/memory/interleaved_dram_memory.hpp"
#include "../../../soc/controller/pcie/pcie.hpp"
#include <optional>
#include <tlm_utils/multi_passthrough_initiator_socket.h>
#include <tlm_utils/multi_passthrough_target_socket.h>

namespace colab::simulation::systemc {

// Reuse the existing round-robin timed fabric and IOMMU. Every backend endpoint
// is reached over TLM; its delay is already modeled by the fabric's phases.
class TlmFabric : public sc_core::sc_module {
public:
    enum class WindowKind { Ram, Mmio, Pcie };
    tlm_utils::multi_passthrough_target_socket<TlmFabric> upstream{"upstream"};
    tlm_utils::multi_passthrough_initiator_socket<TlmFabric> downstream{"downstream"};
#if SC_VERSION_MAJOR < 3
    SC_HAS_PROCESS(TlmFabric);
#endif
    TlmFabric(sc_core::sc_module_name name, const sc_core::sc_event& clock,
              soc::controller::IOMMU& iommu, interconnect::fabric::Config config = {},
              soc::controller::DramTiming* dram = nullptr,
              soc::controller::InterleavedDramMemory* interleaved = nullptr,
              colab::simulation::MemoryDomain* memory_domain = nullptr,
              const sc_core::sc_event* memory_clock = nullptr)
        : sc_core::sc_module(name), iommu_(iommu), config_(config), hardware_(new Interconnect(iommu, config)),
          dram_(dram), interleaved_(interleaved), memory_domain_(memory_domain) {
        if (dram_ && interleaved_) throw std::invalid_argument("DRAM schedulers are mutually exclusive");
        if (memory_domain_ && (dram_ || interleaved_))
            throw std::invalid_argument("an async memory domain owns DRAM scheduling");
        upstream.register_b_transport(this, &TlmFabric::transport);
        SC_METHOD(on_clock);
        sensitive << clock;
        dont_initialize();
        if (memory_clock) {
            SC_METHOD(on_memory_clock);
            sensitive << *memory_clock;
            dont_initialize();
        }
    }
    void map(std::uint32_t base, std::uint64_t size, unsigned latency, WindowKind kind, std::size_t rank_bytes = 0,
             soc::controller::ReservationSet* reservations = nullptr,
             colab::simulation::MmioDomain* mmio = nullptr) {
        windows_.push_back({base, size, latency, kind, rank_bytes, reservations, mmio});
        attach(windows_.size() - 1);
    }
    void reset() {
        ++generation_;
        for (auto& [tag, pending] : pending_) {
            pending->result = {tag, 0, interconnect::fabric::Status::Timeout, {}, 0, "platform reset", false};
            pending->done.notify(sc_core::SC_ZERO_TIME);
        }
        pending_.clear();
        advanced_.notify(sc_core::SC_ZERO_TIME);
        if (memory_domain_) memory_domain_->reset();
        hardware_.reset(new Interconnect(iommu_, config_));
        for (std::size_t i = 0; i < windows_.size(); ++i) {
            if (windows_[i].reservations) windows_[i].reservations->clear_all();
            attach(i);
        }
    }
    void clear_reservation(devices::common::Master master) { hardware_->clear_reservation(master); }
    const Interconnect& hardware() const { return *hardware_; }
private:
    struct Window {
        std::uint32_t base;
        std::uint64_t size;
        unsigned latency;
        WindowKind kind;
        std::size_t rank_bytes;
        soc::controller::ReservationSet* reservations;
        colab::simulation::MmioDomain* mmio;
    };
    struct Pending { sc_core::sc_event done; devices::common::BusResult result{}; };
    void attach(std::size_t index) {
        const auto window = windows_.at(index);
        if (window.kind == WindowKind::Ram && memory_domain_) {
            interconnect::fabric::Endpoint endpoint{window.base, window.size, window.latency, {}, {}, "async DIMM"};
            endpoint.announce = [this](auto tag, auto master, auto op, auto address, auto bytes, const auto& data) {
                memory_domain_->announce(tag, master, op, address, bytes, data);
            };
            endpoint.prepare = [this](auto tag, auto op, auto address, auto bytes) {
                return memory_domain_->prepare(tag, op, address, bytes, now_ps());
            };
            endpoint.read = [this](auto address, auto count) {
                return memory_domain_->take_read(memory_domain_->current_tag(), address, count, now_ps());
            };
            endpoint.write = [this](auto address, const auto&) {
                memory_domain_->take_write(memory_domain_->current_tag(), address, now_ps());
            };
            endpoint.handles_atomics = true;
            endpoint.atomic_result = [this](auto tag) {
                return memory_domain_->atomic_result(tag, now_ps());
            };
            endpoint.release = [this](auto tag, auto address) { memory_domain_->release(tag, address); };
            endpoint.cancel = [this](auto tag, auto address) { memory_domain_->cancel(tag, address); };
            endpoint.forget = [this](auto tag) { memory_domain_->forget(tag); };
            endpoint.clear_reservation = [this](auto master) {
                memory_domain_->clear_reservation(master, now_ps());
            };
            hardware_->map_memory_endpoint(std::move(endpoint), window.rank_bytes);
            return;
        }
        if (window.mmio) {
            const auto window_index = index;
            interconnect::fabric::Endpoint endpoint{window.base, window.size, window.latency, {}, {}, "async MMIO"};
            endpoint.announce = [this, window_index](auto tag, auto, auto operation, auto address,
                                                      auto bytes, const auto& data) {
                windows_.at(window_index).mmio->announce(tag, operation, address, bytes, data);
            };
            endpoint.prepare = [this, window_index](auto tag, auto operation, auto address, auto bytes) {
                return windows_.at(window_index).mmio->prepare(tag, operation, address, bytes, now_ps());
            };
            endpoint.read = [this, window_index](auto address, auto count) {
                auto* mmio = windows_.at(window_index).mmio;
                return mmio->take_read(mmio->current_tag(), address, count, now_ps());
            };
            endpoint.write = [this, window_index](auto address, const auto&) {
                auto* mmio = windows_.at(window_index).mmio;
                mmio->take_write(mmio->current_tag(), address, now_ps());
            };
            endpoint.cancel = [this, window_index](auto tag, auto address) {
                windows_.at(window_index).mmio->cancel(tag, address);
            };
            endpoint.forget = [this, window_index](auto tag) {
                windows_.at(window_index).mmio->forget(tag);
            };
            hardware_->map_mmio_endpoint(std::move(endpoint));
            return;
        }
        interconnect::fabric::Endpoint endpoint{window.base, window.size, window.latency,
            [this, index](auto address, auto count) { return forward(index, address, devices::common::Bytes(count), false); },
            [this, index](auto address, const auto& data) { forward(index, address, data, true); }, "TLM endpoint"};
        if (window.kind == WindowKind::Ram && (dram_ || interleaved_)) {
            endpoint.prepare = [this](auto tag, auto op, auto address, auto bytes) {
                return interleaved_ ? interleaved_->prepare(tag, op, address, bytes)
                                    : dram_->prepare(tag, op, address, bytes);
            };
            endpoint.release = [this](auto tag, auto address) {
                if (interleaved_) interleaved_->complete(tag, address);
                else dram_->complete(tag, address);
            };
            endpoint.cancel = [this](auto tag, auto address) {
                if (interleaved_) interleaved_->cancel(tag, address);
                else dram_->cancel(tag, address);
            };
        }
        if (window.kind == WindowKind::Ram) {
            endpoint.reservations = window.reservations;
            hardware_->map_memory_endpoint(std::move(endpoint), window.rank_bytes);
        }
        else hardware_->map_mmio_endpoint(std::move(endpoint));
    }
    devices::common::Bytes forward(std::size_t index, std::uint32_t address,
                                   devices::common::Bytes bytes, bool write) {
        tlm::tlm_generic_payload transaction;
        transaction.set_command(write ? tlm::TLM_WRITE_COMMAND : tlm::TLM_READ_COMMAND);
        transaction.set_address(address);
        transaction.set_data_ptr(bytes.data());
        transaction.set_data_length(static_cast<unsigned>(bytes.size()));
        transaction.set_streaming_width(static_cast<unsigned>(bytes.size()));
        std::optional<PcieRequest> packet;
        struct ExtensionScope {
            tlm::tlm_generic_payload& payload;
            ~ExtensionScope() { payload.clear_extension<PcieRequest>(); }
        } extension_scope{transaction};
        if (windows_[index].kind == WindowKind::Pcie) {
            using Root = soc::controller::PcieRootComplex;
            if (write) packet.emplace(Root::memory_write(address, bytes));
            else packet.emplace(Root::memory_read(address, bytes.size()));
            transaction.set_extension(&*packet);
        }
        auto delay = sc_core::SC_ZERO_TIME;
        downstream[static_cast<int>(index)]->b_transport(transaction, delay);
        if (delay != sc_core::SC_ZERO_TIME || transaction.is_response_error())
            throw std::runtime_error("TLM endpoint rejected transaction or added an unclocked delay");
        return bytes;
    }
    void transport(int, tlm::tlm_generic_payload& transaction, sc_core::sc_time& delay) {
        auto* context = transaction.get_extension<BusTransaction>();
        if (!context) { transaction.set_response_status(tlm::TLM_GENERIC_ERROR_RESPONSE); return; }
        transaction.set_dmi_allowed(false);
        if (delay != sc_core::SC_ZERO_TIME) { sc_core::wait(delay); delay = sc_core::SC_ZERO_TIME; }
        const bool write = transaction.get_command() == tlm::TLM_WRITE_COMMAND;
        Pending pending;
        devices::common::Tag tag;
        const auto generation = generation_;
        try {
            if ((!write && transaction.get_command() != tlm::TLM_READ_COMMAND) ||
                (write == interconnect::fabric::is_read(context->operation)) ||
                !transaction.get_data_ptr() || !transaction.get_data_length() || transaction.get_byte_enable_ptr() ||
                transaction.get_streaming_width() < transaction.get_data_length())
                throw std::invalid_argument("unsupported TLM transaction geometry");
            while (true) {
                if (generation != generation_) throw std::runtime_error("platform reset cancelled queued request");
                try {
                    const auto* begin = transaction.get_data_ptr();
                    tag = hardware_->submit(context->master, context->operation,
                        transaction.get_address(), transaction.get_data_length(),
                        write ? devices::common::Bytes(begin, begin + transaction.get_data_length()) : devices::common::Bytes{});
                    break;
                } catch (const std::length_error&) { sc_core::wait(advanced_); }
            }
            pending_.emplace(tag, &pending);
            sc_core::wait(pending.done);
            context->result = std::move(pending.result);
            if (!write) std::copy(context->result.data.begin(), context->result.data.end(), transaction.get_data_ptr());
            transaction.set_response_status(context->result.status == interconnect::fabric::Status::Success
                ? tlm::TLM_OK_RESPONSE : tlm::TLM_GENERIC_ERROR_RESPONSE);
        } catch (const sc_core::sc_unwind_exception&) {
            throw;
        } catch (const std::exception& error) {
            context->result = {0, context->master, interconnect::fabric::Status::BackendError, {}, 0, error.what(), false};
            transaction.set_response_status(tlm::TLM_GENERIC_ERROR_RESPONSE);
        }
    }
    void on_clock() {
        if (dram_) dram_->tick();
        if (interleaved_) interleaved_->tick();
        hardware_->tick();
        for (auto it = pending_.begin(); it != pending_.end();) {
            if (!hardware_->ready(it->first)) { ++it; continue; }
            it->second->result = hardware_->take(it->first);
            it->second->done.notify(sc_core::SC_ZERO_TIME);
            it = pending_.erase(it);
        }
        advanced_.notify(sc_core::SC_ZERO_TIME);
    }
    void on_memory_clock() {
        if (memory_domain_) memory_domain_->tick(now_ps());
    }
    static colab::simulation::clock::Time now_ps() {
        return sc_now_ps();
    }
    soc::controller::IOMMU& iommu_;
    interconnect::fabric::Config config_;
    std::unique_ptr<Interconnect> hardware_;
    soc::controller::DramTiming* dram_;
    soc::controller::InterleavedDramMemory* interleaved_;
    colab::simulation::MemoryDomain* memory_domain_;
    std::vector<Window> windows_;
    std::map<devices::common::Tag, Pending*> pending_;
    sc_core::sc_event advanced_;
    std::uint64_t generation_ = 0;
};

} // namespace colab::simulation::systemc
