#pragma once

#include "platform/phase_clock.hpp"
#include "adapters/clocked_models.hpp"
#include "adapters/memory_target.hpp"
#include "adapters/pcie_target.hpp"
#include "bus/tlm_fabric.hpp"
#include "../domain_dma_bus.hpp"
#include "../../soc/soc.hpp"
#include "../../devices/timer/timer.hpp"
#include "../../devices/uart/uart.hpp"
#include "../boot/elf32.hpp"
#include "time_ps.hpp"
#include <algorithm>
#include <stdexcept>
#include <vector>


namespace colab::simulation::systemc {

struct BootImage {
    std::uint32_t entry = 0;
    std::vector<std::uint32_t> text;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> data;
    std::vector<boot::Segment> segments{};
};

// Real model platform: no SoC::tick, no host-side instruction interpretation.
// Modules own their state; transactions travel over the model queue -> TLM ->
// existing timed fabric/IOMMU -> TLM target -> hardware-model path.
class Platform : public sc_core::sc_module {
public:
    static constexpr std::uint32_t TimerBase = soc::address_map::Timer.base;
    static constexpr std::uint32_t UartBase = soc::address_map::Uart.base;
    static constexpr std::uint32_t ClintBase = soc::address_map::Clint.base;
    sc_core::sc_signal<std::uint64_t> cycles{"cycles"}, retired{"retired"}, irq_entries{"irq_entries"};
    sc_core::sc_signal<std::uint64_t> fabric_cycles{"fabric_cycles"}, memory_cycles{"memory_cycles"},
        pcie_cycles{"pcie_cycles"}, nvme_cycles{"nvme_cycles"}, hdd_cycles{"hdd_cycles"},
        nic_cycles{"nic_cycles"}, board_cycles{"board_cycles"};
    sc_core::sc_signal<std::uint32_t> pc{"pc"}, bus_master{"bus_master"}, bus_phase{"bus_phase"}, timer_count{"timer_count"};
    sc_core::sc_signal<bool> irq_pending{"irq_pending"}, bus_request{"bus_request"}, bus_ack{"bus_ack"}, timer_pending{"timer_pending"};
    sc_core::sc_signal<bool> cpu_irq{"cpu_irq"}, cpu_timer_irq{"cpu_timer_irq"}, cpu_software_irq{"cpu_software_irq"};
    sc_core::sc_signal<bool> uart_rx_ready{"uart_rx_ready"}, uart_tx_ready{"uart_tx_ready"};
    sc_core::sc_signal<std::uint64_t> nvme_commands{"nvme_commands"}, hdd_dma_bytes{"hdd_dma_bytes"};
    sc_core::sc_signal<std::uint64_t> exception_entries{"exception_entries"};
    sc_core::sc_signal<std::uint32_t> mcause{"mcause"}, mepc{"mepc"}, mtval{"mtval"};
    sc_core::sc_signal<std::uint32_t> scause{"scause"}, sepc{"sepc"}, stval{"stval"};
    sc_core::sc_signal<bool> synchronous_trap{"synchronous_trap"};
    sc_core::sc_signal<std::uint32_t> satp{"satp"};
    sc_core::sc_signal<std::uint64_t> page_walks{"page_walks"}, page_table_reads{"page_table_reads"}, page_faults{"page_faults"};
    sc_core::sc_signal<std::uint32_t> privilege{"privilege"};
    sc_core::sc_signal<bool> cpu_waiting{"cpu_waiting"}, mtip{"mtip"}, msip{"msip"};
    sc_core::sc_signal<std::uint64_t> mtime{"mtime"}, mtimecmp{"mtimecmp"}, wfi_wait_cycles{"wfi_wait_cycles"};
    sc_core::sc_signal<bool> mdu_busy{"mdu_busy"}, mdu_done{"mdu_done"}, mdu_alu_used{"mdu_alu_used"}, walk_busy{"walk_busy"};
    sc_core::sc_signal<bool> walk_pending{"walk_pending"}, walk_discarded{"walk_discarded"};
    sc_core::sc_signal<std::uint32_t> walk_level{"walk_level"};
    sc_core::sc_signal<std::uint64_t> walk_pte_address{"walk_pte_address"};
    sc_core::sc_signal<std::uint32_t> mdu_iteration{"mdu_iteration"}, mdu_q{"mdu_q"}, mdu_alu_a{"mdu_alu_a"},
        mdu_alu_b{"mdu_alu_b"}, mdu_alu_result{"mdu_alu_result"}, mdu_alu_control{"mdu_alu_control"};
    sc_core::sc_signal<std::uint64_t> mdu_partial{"mdu_partial"};
    sc_core::sc_signal<std::uint32_t> dram_phase{"dram_phase"}, dram_command{"dram_command"}, dram_address{"dram_address"};
    using HddController = devices::hdd::IOController<devices::HDD>;
#if SC_VERSION_MAJOR < 3
    SC_HAS_PROCESS(Platform);
#endif
    Platform(sc_core::sc_module_name name, BootImage image,
             sc_core::sc_time period = sc_core::sc_time(50, sc_core::SC_US), SoCConfig config = {},
             soc::core::FaultHandling faults = soc::core::FaultHandling::MachineTrap,
             clock::ClockConfig clocking = {})
        : sc_core::sc_module(name), image_(std::move(image)), period_(period),
          config_(clock_config(std::move(config), period, clocking)),
          clock_config_(std::move(clocking)),
          clock_("clock", period_, period_),
          phases_("clock_control", clock_config_),
          snoop_channel_(clock_config_.independent_domains()
              ? std::make_unique<clock::DomainChannel<Snoop>>(
                    std::max<std::size_t>(clock_config_.channel_depth, 32),
                    std::vector<const clock::ClockDomain*>{&phases_.domain(PhaseClock::Domain::Cpu)},
                    clock_config_.synchronizer_stages, true)
              : nullptr),
          dimm_(config_.memory), memory_(dimm_), dram_timing_(memory_, config_.dram_timing),
          interleaved_dram_(config_.selected_dram_mode() == DramScheduleMode::InterleavedPipeline
              ? std::make_unique<soc::controller::InterleavedDramMemory>(memory_, 0, config_.interleaved_dram) : nullptr),
          memory_domain_(clock_config_.independent_domains()
              ? std::make_unique<colab::simulation::MemoryDomain>(
                    memory_, dram_timing_, interleaved_dram_.get(), memory_mode(config_),
                    phases_.domain(PhaseClock::Domain::Fabric), phases_.domain(PhaseClock::Domain::Memory),
                    clock_config_.channel_depth, clock_config_.synchronizer_stages, true)
              : nullptr),
          instruction_link_("instruction_tlm", config_.memory.capacity_bytes()),
          data_link_("data_tlm", config_.memory.capacity_bytes(), [this](auto master) { fabric_.clear_reservation(master); }),
          hdd_link_("hdd_dma_tlm", config_.memory.capacity_bytes()),
          nvme_link_("nvme_dma_tlm", config_.memory.capacity_bytes()),
          nic_link_("nic_dma_tlm", config_.memory.capacity_bytes()),
          host_link_("debug_tlm", config_.memory.capacity_bytes()),
          cpu_instruction_bus_(clock_config_.independent_domains()
              ? std::make_unique<colab::simulation::DomainDmaBus>(
                    instruction_link_, 0,
                    std::vector<const clock::ClockDomain*>{&phases_.domain(PhaseClock::Domain::Fabric)},
                    std::vector<const clock::ClockDomain*>{&phases_.domain(PhaseClock::Domain::Cpu)},
                    clock_config_.channel_depth, clock_config_.synchronizer_stages)
              : nullptr),
          cpu_data_bus_(clock_config_.independent_domains()
              ? std::make_unique<colab::simulation::DomainDmaBus>(
                    data_link_, 0,
                    std::vector<const clock::ClockDomain*>{&phases_.domain(PhaseClock::Domain::Fabric)},
                    std::vector<const clock::ClockDomain*>{&phases_.domain(PhaseClock::Domain::Cpu)},
                    clock_config_.channel_depth, clock_config_.synchronizer_stages)
              : nullptr),
          hdd_bus_(clock_config_.independent_domains()
              ? std::make_unique<colab::simulation::DomainDmaBus>(
                    hdd_link_, SoC::HddMaster,
                    std::vector<const clock::ClockDomain*>{&phases_.domain(PhaseClock::Domain::Pcie),
                                                           &phases_.domain(PhaseClock::Domain::Fabric)},
                    std::vector<const clock::ClockDomain*>{&phases_.domain(PhaseClock::Domain::Pcie),
                                                           &phases_.domain(PhaseClock::Domain::Hdd)},
                    clock_config_.channel_depth, clock_config_.synchronizer_stages,
                    &phases_.domain(PhaseClock::Domain::Pcie))
              : nullptr),
          nvme_bus_(clock_config_.independent_domains()
              ? std::make_unique<colab::simulation::DomainDmaBus>(
                    nvme_link_, SoC::NvmeMaster,
                    std::vector<const clock::ClockDomain*>{&phases_.domain(PhaseClock::Domain::Pcie),
                                                           &phases_.domain(PhaseClock::Domain::Fabric)},
                    std::vector<const clock::ClockDomain*>{&phases_.domain(PhaseClock::Domain::Pcie),
                                                           &phases_.domain(PhaseClock::Domain::Nvme)},
                    clock_config_.channel_depth, clock_config_.synchronizer_stages,
                    &phases_.domain(PhaseClock::Domain::Pcie))
              : nullptr),
          nic_bus_(clock_config_.independent_domains()
              ? std::make_unique<colab::simulation::DomainDmaBus>(
                    nic_link_, SoC::NicMaster,
                    std::vector<const clock::ClockDomain*>{&phases_.domain(PhaseClock::Domain::Pcie),
                                                           &phases_.domain(PhaseClock::Domain::Fabric)},
                    std::vector<const clock::ClockDomain*>{&phases_.domain(PhaseClock::Domain::Pcie),
                                                           &phases_.domain(PhaseClock::Domain::Nic)},
                    clock_config_.channel_depth, clock_config_.synchronizer_stages,
                    &phases_.domain(PhaseClock::Domain::Pcie))
              : nullptr),
          instructions_("instruction_cache", phases_.cache_event(), cpu_instruction_bus(),
                        soc::cache::CpuPort::default_config(), true, config_.instruction_cache_hit_cycles),
          data_("data_cache", phases_.cache_event(), cpu_data_bus(), config_.data_cache, config_.enable_data_cache,
                config_.data_cache_hit_cycles),
          disk_(config_.disk),
          hdd_("hdd", phases_.hdd_event(), [this] {
              return std::make_unique<HddController>(disk_, hdd_bus(), SoC::HddMaster, sources_, 1);
          }, [this] {
              if (hdd_bus_) hdd_bus_->service_receiver(now_ps());
              if (hdd_mmio_) hdd_mmio_->tick(now_ps());
          }),
          nvme_("nvme", phases_.nvme_event(), [this] {
              return std::make_unique<devices::nvme::Controller>(nand_, nvme_bus(), SoC::NvmeMaster, sources_, 2);
          }, [this] {
              if (nvme_bus_) nvme_bus_->service_receiver(now_ps());
              if (nvme_mmio_) nvme_mmio_->tick(now_ps());
          }),
          nic_("nic", phases_.nic_event(), [this] {
              return std::make_unique<devices::NIC>(nic_bus(), SoC::NicMaster, sources_, 3);
          }, [this] {
              if (nic_bus_) nic_bus_->service_receiver(now_ps());
              if (nic_mmio_) nic_mmio_->tick(now_ps());
          }),
          timer_("timer", phases_.board_event(), [this] {
              return std::make_unique<devices::Timer>(sources_, 4);
          }, [this] { if (timer_mmio_) timer_mmio_->tick(now_ps()); }),
          uart_("uart", phases_.board_event(), [this] {
              return std::make_unique<devices::Uart>(sources_, 5);
          }, [this] { if (uart_mmio_) uart_mmio_->tick(now_ps()); }),
          clint_("clint", phases_.board_event(), [this] { if (clint_mmio_) clint_mmio_->tick(now_ps()); }),
          hdd_mmio_(clock_config_.independent_domains()
              ? std::make_unique<colab::simulation::MmioDomain>(
                    hdd_, soc::address_map::Hdd.base, soc::address_map::Hdd.size,
                    phases_.domain(PhaseClock::Domain::Fabric), phases_.domain(PhaseClock::Domain::Hdd),
                    &phases_.domain(PhaseClock::Domain::Pcie),
                    clock_config_.channel_depth, clock_config_.synchronizer_stages, true)
              : nullptr),
          nvme_mmio_(clock_config_.independent_domains()
              ? std::make_unique<colab::simulation::MmioDomain>(
                    nvme_, soc::address_map::Nvme.base, soc::address_map::Nvme.size,
                    phases_.domain(PhaseClock::Domain::Fabric), phases_.domain(PhaseClock::Domain::Nvme),
                    &phases_.domain(PhaseClock::Domain::Pcie),
                    clock_config_.channel_depth, clock_config_.synchronizer_stages, true)
              : nullptr),
          nic_mmio_(clock_config_.independent_domains()
              ? std::make_unique<colab::simulation::MmioDomain>(
                    nic_, soc::address_map::Nic.base, soc::address_map::Nic.size,
                    phases_.domain(PhaseClock::Domain::Fabric), phases_.domain(PhaseClock::Domain::Nic),
                    &phases_.domain(PhaseClock::Domain::Pcie),
                    clock_config_.channel_depth, clock_config_.synchronizer_stages, true)
              : nullptr),
          timer_mmio_(clock_config_.independent_domains()
              ? std::make_unique<colab::simulation::MmioDomain>(
                    timer_, TimerBase, soc::address_map::Timer.size,
                    phases_.domain(PhaseClock::Domain::Fabric), phases_.domain(PhaseClock::Domain::Board),
                    nullptr, clock_config_.channel_depth, clock_config_.synchronizer_stages, true)
              : nullptr),
          uart_mmio_(clock_config_.independent_domains()
              ? std::make_unique<colab::simulation::MmioDomain>(
                    uart_, UartBase, soc::address_map::Uart.size,
                    phases_.domain(PhaseClock::Domain::Fabric), phases_.domain(PhaseClock::Domain::Board),
                    nullptr, clock_config_.channel_depth, clock_config_.synchronizer_stages, true)
              : nullptr),
          clint_mmio_(clock_config_.independent_domains()
              ? std::make_unique<colab::simulation::MmioDomain>(
                    clint_, ClintBase, soc::address_map::Clint.size,
                    phases_.domain(PhaseClock::Domain::Fabric), phases_.domain(PhaseClock::Domain::Board),
                    nullptr, clock_config_.channel_depth, clock_config_.synchronizer_stages, true)
              : nullptr),
          interrupts_("interrupt_controller", phases_.interrupt_event(), sources_),
          cpu_("cpu", phases_.cpu_event(), instructions_, data_, image_.entry, faults, config_.tlb),
          ram_target_("dram", memory_, sc_core::SC_ZERO_TIME),
          hdd_target_("hdd_registers", hdd_, soc::address_map::Hdd.base, soc::address_map::Hdd.size),
          nvme_target_("nvme_registers", nvme_, soc::address_map::Nvme.base, soc::address_map::Nvme.size),
          nic_target_("nic_registers", nic_, soc::address_map::Nic.base, soc::address_map::Nic.size),
          irq_target_("irq_registers", interrupts_.hardware, soc::address_map::Irq.base),
          timer_target_("timer_registers", timer_, TimerBase),
          uart_target_("uart_registers", uart_, UartBase),
          clint_target_("clint_registers", clint_, ClintBase),
          fabric_("interconnect", phases_.fabric_event(), iommu_, config_.fabric,
                  clock_config_.independent_domains() ? nullptr :
                      (config_.selected_dram_mode() == DramScheduleMode::LegacySingleIssue ? &dram_timing_ : nullptr),
                  clock_config_.independent_domains() ? nullptr : interleaved_dram_.get(),
                  memory_domain_.get(),
                  clock_config_.independent_domains() ? &phases_.memory_event() : nullptr) {
        phases_.clk(clock_);
        if (memory_domain_) {
            // A RAM write may only commit once the CPU-domain snoop queue can
            // accept its notification. Denied writes stay in flight and are
            // retried on a later memory edge, so RAM, cache and the reply agree.
            memory_domain_->set_write_reservation([this] {
                return snoop_channel_ && snoop_channel_->has_space();
            });
        }
        if (clock_config_.independent_domains()) {
            sources_.configure(&phases_.domain(PhaseClock::Domain::Fabric));
            external_irq_sync_.configure(&phases_.domain(PhaseClock::Domain::Cpu));
            timer_irq_sync_.configure(&phases_.domain(PhaseClock::Domain::Cpu));
            software_irq_sync_.configure(&phases_.domain(PhaseClock::Domain::Cpu));
            phases_.fabric_hook = [this] {
                if (cpu_instruction_bus_) cpu_instruction_bus_->service_fabric(now_ps());
                if (cpu_data_bus_) cpu_data_bus_->service_fabric(now_ps());
                if (hdd_bus_) hdd_bus_->service_fabric(now_ps());
                if (nvme_bus_) nvme_bus_->service_fabric(now_ps());
                if (nic_bus_) nic_bus_->service_fabric(now_ps());
            };
            phases_.cpu_hook = [this] {
                if (cpu_instruction_bus_) cpu_instruction_bus_->service_receiver(now_ps());
                if (cpu_data_bus_) cpu_data_bus_->service_receiver(now_ps());
                if (snoop_channel_) {
                    while (auto snoop = snoop_channel_->pop_visible(now_ps())) {
                        instructions_.snoop_write(snoop->address, snoop->bytes);
                        data_.snoop_write(snoop->address, snoop->bytes);
                    }
                }
                external_irq_sync_.apply();
                timer_irq_sync_.apply();
                software_irq_sync_.apply();
                cpu_irq.write(external_irq_sync_.value());
                cpu_timer_irq.write(timer_irq_sync_.value());
                cpu_software_irq.write(software_irq_sync_.value());
            };
            phases_.pcie_hook = [this] {
                if (hdd_mmio_) hdd_mmio_->pcie_tick(now_ps());
                if (nvme_mmio_) nvme_mmio_->pcie_tick(now_ps());
                if (nic_mmio_) nic_mmio_->pcie_tick(now_ps());
                if (hdd_bus_) hdd_bus_->pcie_tick(now_ps());
                if (nvme_bus_) nvme_bus_->pcie_tick(now_ps());
                if (nic_bus_) nic_bus_->pcie_tick(now_ps());
            };
            cpu_.irq(cpu_irq);
            cpu_.timer_irq(cpu_timer_irq);
            cpu_.software_irq(cpu_software_irq);
        } else {
            cpu_.irq(interrupts_.pending);
            cpu_.timer_irq(clint_.timer_irq);
            cpu_.software_irq(clint_.software_irq);
        }
        for (auto* port : ports()) port->socket.bind(fabric_.upstream);
        using WindowKind = TlmFabric::WindowKind;
        fabric_.downstream.bind(ram_target_.socket);
        fabric_.map(0, config_.memory.capacity_bytes(), 2, WindowKind::Ram,
                    config_.selected_dram_mode() == DramScheduleMode::Off ? 0 : config_.memory.word_bits() / 8,
                    &memory_.reservations());
        const auto map_device = [this](auto& target, soc::address_map::Window window, WindowKind kind,
                                       colab::simulation::MmioDomain* mmio = nullptr) {
            fabric_.downstream.bind(target.socket);
            fabric_.map(window.base, window.size, 1, kind, 0, nullptr, mmio);
        };
        map_device(hdd_target_, soc::address_map::Hdd, WindowKind::Pcie, hdd_mmio_.get());
        map_device(nvme_target_, soc::address_map::Nvme, WindowKind::Pcie, nvme_mmio_.get());
        map_device(nic_target_, soc::address_map::Nic, WindowKind::Pcie, nic_mmio_.get());
        map_device(irq_target_, soc::address_map::Irq, WindowKind::Mmio);
        map_device(timer_target_, soc::address_map::Timer, WindowKind::Mmio, timer_mmio_.get());
        map_device(uart_target_, soc::address_map::Uart, WindowKind::Mmio, uart_mmio_.get());
        map_device(clint_target_, soc::address_map::Clint, WindowKind::Mmio, clint_mmio_.get());
        memory_.set_write_guard([this, limit = model_time_limit()](auto, auto) {
            // Host writes bypass the memory-domain queue. Check that the
            // snoop can be timestamped and accepted before RAM commits.
            if (!clock_config_.independent_domains() || snoop_suppressed_) return true;
            if (sc_core::sc_time_stamp() > limit)
                throw std::overflow_error("RAM write exceeds the simulation time range");
            return snoop_channel_ && snoop_channel_->has_space();
        });
        memory_.set_write_observer([this](auto address, const auto& bytes) {
            if (clock_config_.independent_domains()) {
                // Cold boot loads the image with empty caches; only the reset
                // release can invalidate them afterwards, so the loader must
                // not flood the bounded snoop queue.
                if (snoop_suppressed_) return;
                if (!snoop_channel_ || !snoop_channel_->push(Snoop{address, bytes}, now_ps()))
                    throw std::length_error("cache snoop queue full");
            } else {
                instructions_.snoop_write(address, bytes);
                data_.snoop_write(address, bytes);
            }
        });
        validate_image();
        SC_METHOD(snapshot);
        sensitive << phases_.observe << refresh_;
        dont_initialize();
        SC_METHOD(publish_memory);
        sensitive << phases_.memory_publish << phases_.observe << refresh_;
        dont_initialize();
        SC_METHOD(publish_fabric);
        sensitive << phases_.fabric_publish << phases_.observe << refresh_;
        dont_initialize();
        SC_METHOD(publish_pcie);
        sensitive << phases_.pcie_publish << phases_.observe << refresh_;
        dont_initialize();
        SC_METHOD(publish_nvme);
        sensitive << phases_.nvme_publish << phases_.observe << refresh_;
        dont_initialize();
        SC_METHOD(publish_hdd);
        sensitive << phases_.hdd_publish << phases_.observe << refresh_;
        dont_initialize();
        SC_METHOD(publish_nic);
        sensitive << phases_.nic_publish << phases_.observe << refresh_;
        dont_initialize();
        SC_METHOD(publish_board);
        sensitive << phases_.board_publish << phases_.observe << refresh_;
        dont_initialize();
    }

    // Host controls are invoked only while sc_start is suspended, on its thread.
    void power_on() {
        if (powered_) throw std::logic_error("machine already powered on");
        const auto stop = reset_deadline();
        powered_ = true;
        phases_.power_good.write(true); phases_.reset_asserted.write(true);
        reset_models();
        snoop_suppressed_ = true;
        memory_.write(0, devices::common::Bytes(config_.memory.capacity_bytes(), 0));
        for (std::size_t i = 0; i < image_.text.size(); ++i)
            memory_.write(image_.entry + static_cast<std::uint32_t>(i * 4), devices::common::word_bytes(image_.text[i]));
        for (const auto& [address, value] : image_.data) memory_.write(address, devices::common::word_bytes(value));
        for (const auto& segment : image_.segments) memory_.write(segment.address, segment.data);
        snoop_suppressed_ = false;
        release_reset(stop);
    }
    void power_off() {
        phases_.remaining = 0; phases_.remaining_cpu = 0; powered_ = false;
        phases_.power_good.write(false); phases_.reset_asserted.write(true);
        reset_models(); disk_.power_off(); settle();
    }
    void reset() {
        require_power();
        const auto stop = reset_deadline();
        phases_.remaining = 0; phases_.remaining_cpu = 0; phases_.reset_asserted.write(true);
        reset_models(); release_reset(stop); // Preserve RAM, NAND, and magnetic media.
    }
    void pause() { phases_.remaining = 0; phases_.remaining_cpu = 0; }
    void step() { run(1); }
    void run(std::uint64_t count) {
        require_power();
        if (!count) return;
        if (clock_config_.independent_domains()) {
            const auto& cpu_clock = phases_.domain(PhaseClock::Domain::Cpu);
            const auto first = cpu_clock.next_edge();
            if (!first)
                throw std::overflow_error("multi-domain run exceeds the CPU time range");

            // The stop time includes the probe that lets SystemC dispatch the
            // final edge. Validate it in native ticks before arming any budget.
            const auto last_edge = checked_deadline(time_from_ps(*first), time_from_ps(cpu_clock.period()), count - 1);
            const auto stop = checked_deadline(last_edge, time_from_ps(resolution_ps()));

            phases_.remaining_cpu = count;
            try {
                advance_to(stop);
                if (phases_.remaining_cpu)
                    throw std::runtime_error("multi-domain run did not reach its CPU deadline");
            } catch (...) {
                phases_.remaining_cpu = 0;
                throw;
            }
            return;
        }
        phases_.remaining = count;
        try {
            while (phases_.remaining) sc_core::sc_start(period_ * static_cast<double>(phases_.remaining));
        } catch (...) {
            phases_.remaining = 0;
            throw;
        }
        // Timed sc_start already settles every executed edge. Do not consume
        // the next clock edge with a zero-time start after disabling its budget.
    }
    bool powered() const { return powered_; }
    const std::string& fault() const { return cpu_.fault; }
    soc::RV32Core& cpu() { return cpu_.hardware(); }
    soc::controller::Memory& memory() { return memory_; }
    soc::controller::IOMMU& iommu() { return iommu_; }
    devices::nvme::NAND& nand() { return nand_; }
    devices::HDD& disk() { return disk_; }
    devices::nvme::Controller& nvme() { return nvme_.hardware(); }
    devices::NIC& nic() { return nic_.hardware(); }
    devices::Clint& clint() { return clint_.hardware; }
    double timebase_hz() const {
        if (clock_config_.independent_domains())
            return 1e12 / static_cast<double>(clock_config_.board_period_ps());
        return 1.0 / period_.to_seconds();
    }
    HddController& hdd() { return hdd_.hardware(); }
    devices::Timer& timer() { return timer_.hardware(); }
    devices::Uart& uart() { return uart_.hardware(); }
    const soc::cache::CpuPort& instruction_cache() const { return instructions_.hardware(); }
    const soc::cache::CpuPort& data_cache() const { return data_.hardware(); }
    const Interconnect& bus() const { return fabric_.hardware(); }
    const soc::controller::DramTiming& dram_timing() const { return dram_timing_; }
    const soc::controller::InterleavedDramMemory* interleaved_dram() const { return interleaved_dram_.get(); }
    QueuedTlmPort& debug_port() { return host_link_; }
    const colab::simulation::MemoryDomain::Statistics* memory_domain_statistics() const {
        return memory_domain_ ? &memory_domain_->statistics() : nullptr;
    }

    void trace(sc_core::sc_trace_file* file) const {
        if (!phases_.multi_domain()) sc_core::sc_trace(file, clock_, "clock");
        if (phases_.multi_domain()) {
            sc_core::sc_trace(file, phases_.domain_clock(PhaseClock::Domain::Cpu), "cpu_clock");
            sc_core::sc_trace(file, phases_.domain_clock(PhaseClock::Domain::Fabric), "fabric_clock");
            sc_core::sc_trace(file, phases_.domain_clock(PhaseClock::Domain::Memory), "memory_clock");
            sc_core::sc_trace(file, phases_.domain_clock(PhaseClock::Domain::Pcie), "pcie_clock");
            sc_core::sc_trace(file, phases_.domain_clock(PhaseClock::Domain::Nvme), "nvme_clock");
            sc_core::sc_trace(file, phases_.domain_clock(PhaseClock::Domain::Hdd), "hdd_clock");
            sc_core::sc_trace(file, phases_.domain_clock(PhaseClock::Domain::Nic), "nic_clock");
            sc_core::sc_trace(file, phases_.domain_clock(PhaseClock::Domain::Board), "board_clock");
        }
        sc_core::sc_trace(file, fabric_cycles, "fabric_cycles");
        sc_core::sc_trace(file, memory_cycles, "memory_cycles");
        sc_core::sc_trace(file, pcie_cycles, "pcie_cycles");
        sc_core::sc_trace(file, nvme_cycles, "nvme_cycles");
        sc_core::sc_trace(file, hdd_cycles, "hdd_cycles");
        sc_core::sc_trace(file, nic_cycles, "nic_cycles");
        sc_core::sc_trace(file, board_cycles, "board_cycles");
        sc_core::sc_trace(file, phases_.power_good, "power_good");
        sc_core::sc_trace(file, phases_.reset_asserted, "reset");
        sc_core::sc_trace(file, cycles, "cycles"); sc_core::sc_trace(file, pc, "pc");
        sc_core::sc_trace(file, retired, "retired"); sc_core::sc_trace(file, irq_pending, "irq_pending");
        sc_core::sc_trace(file, cpu_irq, "cpu_irq");
        sc_core::sc_trace(file, cpu_timer_irq, "cpu_timer_irq");
        sc_core::sc_trace(file, cpu_software_irq, "cpu_software_irq");
        sc_core::sc_trace(file, irq_entries, "irq_entries");
        sc_core::sc_trace(file, exception_entries, "exception_entries");
        sc_core::sc_trace(file, synchronous_trap, "synchronous_trap");
        sc_core::sc_trace(file, satp, "satp"); sc_core::sc_trace(file, page_walks, "page_walks");
        sc_core::sc_trace(file, page_table_reads, "page_table_reads"); sc_core::sc_trace(file, page_faults, "page_faults");
        sc_core::sc_trace(file, privilege, "privilege");
        sc_core::sc_trace(file, cpu_waiting, "cpu_waiting"); sc_core::sc_trace(file, wfi_wait_cycles, "wfi_wait_cycles");
        sc_core::sc_trace(file, mtime, "mtime"); sc_core::sc_trace(file, mtimecmp, "mtimecmp");
        sc_core::sc_trace(file, mtip, "mtip"); sc_core::sc_trace(file, msip, "msip");
        sc_core::sc_trace(file, mcause, "mcause"); sc_core::sc_trace(file, mepc, "mepc"); sc_core::sc_trace(file, mtval, "mtval");
        sc_core::sc_trace(file, scause, "scause"); sc_core::sc_trace(file, sepc, "sepc"); sc_core::sc_trace(file, stval, "stval");
        sc_core::sc_trace(file, bus_master, "bus_master"); sc_core::sc_trace(file, bus_phase, "bus_phase");
        sc_core::sc_trace(file, bus_request, "bus_request"); sc_core::sc_trace(file, bus_ack, "bus_ack");
        sc_core::sc_trace(file, nvme_commands, "nvme_commands"); sc_core::sc_trace(file, hdd_dma_bytes, "hdd_dma_bytes");
        sc_core::sc_trace(file, timer_count, "timer_count"); sc_core::sc_trace(file, timer_pending, "timer_pending");
        sc_core::sc_trace(file, uart_rx_ready, "uart_rx_ready"); sc_core::sc_trace(file, uart_tx_ready, "uart_tx_ready");
        sc_core::sc_trace(file, mdu_busy, "mdu_busy"); sc_core::sc_trace(file, mdu_done, "mdu_done");
        sc_core::sc_trace(file, mdu_iteration, "mdu_iteration"); sc_core::sc_trace(file, mdu_partial, "mdu_partial");
        sc_core::sc_trace(file, mdu_q, "mdu_q"); sc_core::sc_trace(file, mdu_alu_used, "mdu_alu_used");
        sc_core::sc_trace(file, mdu_alu_control, "mdu_alu_control"); sc_core::sc_trace(file, mdu_alu_a, "mdu_alu_a");
        sc_core::sc_trace(file, mdu_alu_b, "mdu_alu_b"); sc_core::sc_trace(file, mdu_alu_result, "mdu_alu_result");
        sc_core::sc_trace(file, walk_busy, "walk_busy"); sc_core::sc_trace(file, dram_phase, "dram_phase");
        sc_core::sc_trace(file, walk_pending, "walk_pending"); sc_core::sc_trace(file, walk_discarded, "walk_discarded");
        sc_core::sc_trace(file, walk_level, "walk_level"); sc_core::sc_trace(file, walk_pte_address, "walk_pte_address");
        sc_core::sc_trace(file, dram_command, "dram_command"); sc_core::sc_trace(file, dram_address, "dram_address");
    }
private:
    static SoCConfig clock_config(SoCConfig config, sc_core::sc_time period,
                                  const clock::ClockConfig& clocking) {
        if (period == sc_core::SC_ZERO_TIME) throw std::invalid_argument("positive system clock period required");
        if (config.hart_count != 1) throw std::invalid_argument("SystemC platform has one hart");
        if (clocking.independent_domains()) {
            if (config.fabric.timing != interconnect::fabric::Timing::Split)
                throw std::invalid_argument("multi-domain mode requires the Split fabric");
            config.disk.tick_ms =
                static_cast<devices::hdd::Time>(clocking.hdd_period_ps()) / 1e9L;
        } else {
            config.disk.tick_ms = period.to_seconds() * 1000.0L;
        }
        return config;
    }
    static colab::simulation::MemoryDomain::Mode memory_mode(const SoCConfig& config) {
        switch (config.selected_dram_mode()) {
        case DramScheduleMode::Off: return colab::simulation::MemoryDomain::Mode::Functional;
        case DramScheduleMode::LegacySingleIssue: return colab::simulation::MemoryDomain::Mode::LegacySingleIssue;
        case DramScheduleMode::InterleavedPipeline: return colab::simulation::MemoryDomain::Mode::Interleaved;
        }
        throw std::invalid_argument("unknown DRAM scheduling mode");
    }
    static clock::Time now_ps() {
        return sc_now_ps();
    }
    std::array<QueuedTlmPort*, 6> ports() {
        return {&instruction_link_, &data_link_, &hdd_link_, &nvme_link_, &nic_link_, &host_link_};
    }
    devices::common::DmaBus& cpu_instruction_bus() {
        return cpu_instruction_bus_ ? static_cast<devices::common::DmaBus&>(*cpu_instruction_bus_) : instruction_link_;
    }
    devices::common::DmaBus& cpu_data_bus() {
        return cpu_data_bus_ ? static_cast<devices::common::DmaBus&>(*cpu_data_bus_) : data_link_;
    }
    devices::common::DmaBus& hdd_bus() {
        return hdd_bus_ ? static_cast<devices::common::DmaBus&>(*hdd_bus_) : hdd_link_;
    }
    devices::common::DmaBus& nvme_bus() {
        return nvme_bus_ ? static_cast<devices::common::DmaBus&>(*nvme_bus_) : nvme_link_;
    }
    devices::common::DmaBus& nic_bus() {
        return nic_bus_ ? static_cast<devices::common::DmaBus&>(*nic_bus_) : nic_link_;
    }
    void require_power() const { if (!powered_) throw std::logic_error("Power On before running the machine"); }
    void validate_image() const {
        const auto capacity = config_.memory.capacity_bytes();
        if (!image_.segments.empty()) {
            if (!image_.text.empty() || !image_.data.empty() || image_.entry % 4)
                throw std::invalid_argument("cannot mix ELF segments with legacy boot image");
            bool executable_entry = false;
            for (std::size_t i = 0; i < image_.segments.size(); ++i) {
                const auto& segment = image_.segments[i];
                const auto end = std::uint64_t(segment.address) + segment.memory_size;
                if (!segment.memory_size || segment.data.size() > segment.memory_size || end > capacity)
                    throw std::invalid_argument("invalid boot segment range");
                for (std::size_t j = 0; j < i; ++j) {
                    const auto& prior = image_.segments[j];
                    if (segment.address < std::uint64_t(prior.address) + prior.memory_size && prior.address < end)
                        throw std::invalid_argument("overlapping boot segments");
                }
                if ((segment.flags & 1) && image_.entry >= segment.address &&
                    std::uint64_t(image_.entry) + 4 <= std::uint64_t(segment.address) + segment.data.size())
                    executable_entry = true;
            }
            if (!executable_entry) throw std::invalid_argument("boot entry is outside executable data");
            return;
        }
        if (image_.text.empty() || image_.entry % 4 || image_.entry >= capacity ||
            image_.text.size() > (capacity - image_.entry) / 4)
            throw std::invalid_argument("boot text is outside DIMM");
        const auto text_end = image_.entry + image_.text.size() * 4;
        for (const auto& [address, value] : image_.data) {
            (void)value;
            if (address % 4 || address >= capacity || capacity - address < 4 ||
                (address < text_end && std::uint64_t(address) + 4 > image_.entry))
                throw std::invalid_argument("boot data overlaps text or lies outside DIMM");
        }
    }
    void reset_models() {
        fabric_.reset(); dram_timing_.reset();
        if (interleaved_dram_) interleaved_dram_->reset();
        for (auto* port : ports()) port->reset();
        instructions_.reset(); data_.reset();
        disk_.power_off();
        while (disk_.take_completion()) {}
        hdd_.reset(); nvme_.reset(); nic_.reset(); timer_.reset(); uart_.reset(); clint_.reset(); interrupts_.reset(); cpu_.reset();
        for (auto* bridge : {hdd_mmio_.get(), nvme_mmio_.get(), nic_mmio_.get(),
                             timer_mmio_.get(), uart_mmio_.get(), clint_mmio_.get()})
            if (bridge) bridge->reset();
        for (auto* bus : {cpu_instruction_bus_.get(), cpu_data_bus_.get(), hdd_bus_.get(),
                          nvme_bus_.get(), nic_bus_.get()})
            if (bus) bus->reset();
        if (snoop_channel_) snoop_channel_->clear();
        iommu_ = {};
        memory_.reservations().clear_all();
        external_irq_sync_.reset();
        timer_irq_sync_.reset();
        software_irq_sync_.reset();
        cpu_irq.write(false);
        cpu_timer_irq.write(false);
        cpu_software_irq.write(false);
        phases_.reset_counters();
        refresh_.notify(sc_core::SC_ZERO_TIME);
    }
    sc_core::sc_time reset_deadline() const {
        const auto now = sc_core::sc_time_stamp();
        if (clock_config_.independent_domains())
            return checked_deadline(now, time_from_ps(phases_.reference_period_ps()));
        return checked_deadline(now, period_, 2);
    }
    void release_reset(sc_core::sc_time stop) {
        disk_.power_on();
        settle();
        advance_to(stop);
        phases_.reset_asserted.write(false);
        refresh_.notify(sc_core::SC_ZERO_TIME);
        settle();
    }
    static void advance_to(sc_core::sc_time stop) {
        auto current = sc_core::sc_time_stamp();
        while (current < stop) {
            const auto before_delta = sc_core::sc_delta_count();
            sc_core::sc_start(stop - current);
            const auto advanced = sc_core::sc_time_stamp();
            if (advanced == current && sc_core::sc_delta_count() == before_delta) break;
            current = advanced;
        }
        if (current != stop) throw std::runtime_error("SystemC did not reach its deadline");
    }
    static void settle() {
        sc_core::sc_start(sc_core::SC_ZERO_TIME);
        unsigned deltas = 0;
        while (sc_core::sc_pending_activity_at_current_time()) {
            if (++deltas > 1000) throw std::runtime_error("SystemC did not settle");
            sc_core::sc_start(sc_core::SC_ZERO_TIME);
        }
    }
    void publish_memory() {
        memory_cycles.write(phases_.domain_cycles(PhaseClock::Domain::Memory));
        dram_phase.write(static_cast<std::uint32_t>(dram_timing_.phase()));
        dram_command.write(static_cast<std::uint32_t>(dram_timing_.last_tick().command));
        dram_address.write(dram_timing_.last_tick().address);
    }
    void publish_fabric() {
        fabric_cycles.write(phases_.domain_cycles(PhaseClock::Domain::Fabric));
        irq_pending.write(interrupts_.hardware.requested());
        external_irq_sync_.set(interrupts_.hardware.requested());
        const auto& tick = bus().fabric().last_tick();
        bus_master.write(tick.master.value_or(UINT32_MAX));
        bus_phase.write(static_cast<std::uint32_t>(tick.phase));
        bus_request.write(tick.req); bus_ack.write(tick.ack);
    }
    void publish_pcie() {
        pcie_cycles.write(phases_.domain_cycles(PhaseClock::Domain::Pcie));
    }
    void publish_nvme() {
        nvme_cycles.write(phases_.domain_cycles(PhaseClock::Domain::Nvme));
        nvme_commands.write(nvme().completed_commands());
    }
    void publish_hdd() {
        hdd_cycles.write(phases_.domain_cycles(PhaseClock::Domain::Hdd));
        hdd_dma_bytes.write(hdd().dma().transferred());
    }
    void publish_nic() {
        nic_cycles.write(phases_.domain_cycles(PhaseClock::Domain::Nic));
    }
    void publish_board() {
        board_cycles.write(phases_.domain_cycles(PhaseClock::Domain::Board));
        timer_count.write(timer().mmio_read32(devices::Timer::Count));
        timer_pending.write(timer().mmio_read32(devices::Timer::Pending) != 0);
        const auto status = uart().mmio_read32(devices::Uart::Status);
        uart_rx_ready.write((status & devices::Uart::RxReady) != 0);
        uart_tx_ready.write((status & devices::Uart::TxReady) != 0);
        mtime.write(clint().time()); mtimecmp.write(clint().compare());
        mtip.write(clint().timer_pending()); msip.write(clint().software_pending());
        timer_irq_sync_.set(clint_.timer_irq.read());
        software_irq_sync_.set(clint_.software_irq.read());
    }
    void snapshot() {
        cycles.write(phases_.cycles); pc.write(cpu().pc()); retired.write(cpu().completed_instructions());
        irq_entries.write(cpu().interrupts().entries());
        exception_entries.write(cpu().interrupts().exceptions());
        privilege.write(static_cast<std::uint32_t>(cpu().interrupts().privilege()));
        satp.write(cpu().interrupts().read(0x180));
        page_walks.write(cpu().sv32().statistics().walks); page_table_reads.write(cpu().sv32().statistics().reads);
        page_faults.write(cpu().sv32().statistics().page_faults);
        const auto walk = cpu().sv32().walk_status();
        walk_busy.write(walk.busy); walk_pending.write(walk.pending); walk_discarded.write(walk.discarded);
        walk_level.write(walk.level); walk_pte_address.write(walk.pte_address);
        const auto& md = cpu().state().muldiv;
        mdu_busy.write(md.busy()); mdu_done.write(md.done()); mdu_iteration.write(md.iteration());
        mdu_partial.write(md.partial()); mdu_q.write(md.q());
        const bool md_beat = cpu().last_cycle() && cpu().last_cycle()->muldiv.has_value();
        mdu_alu_used.write(md_beat && md.alu_used());
        mdu_alu_control.write(static_cast<std::uint32_t>(md.alu_control()));
        mdu_alu_a.write(md.alu_a()); mdu_alu_b.write(md.alu_b()); mdu_alu_result.write(md.alu_result());
        cpu_waiting.write(cpu().waiting()); wfi_wait_cycles.write(cpu().wfi_wait_cycles());
        synchronous_trap.write(cpu().last_cycle() && cpu().last_cycle()->trap.has_value());
        mcause.write(cpu().interrupts().read(0x342)); mepc.write(cpu().interrupts().read(0x341));
        mtval.write(cpu().interrupts().read(0x343));
        scause.write(cpu().interrupts().read(0x142)); sepc.write(cpu().interrupts().read(0x141));
        stval.write(cpu().interrupts().read(0x143));
    }
    struct Snoop {
        std::uint32_t address;
        devices::common::Bytes bytes;
    };
    BootImage image_;
    sc_core::sc_time period_;
    SoCConfig config_;
    clock::ClockConfig clock_config_;
    bool powered_ = false;
    PlatformClock clock_;
    PhaseClock phases_;
    std::unique_ptr<clock::DomainChannel<Snoop>> snoop_channel_;
    bool snoop_suppressed_ = false;
    dimm::DIMM dimm_;
    soc::controller::Memory memory_;
    soc::controller::DramTiming dram_timing_;
    std::unique_ptr<soc::controller::InterleavedDramMemory> interleaved_dram_;
    std::unique_ptr<colab::simulation::MemoryDomain> memory_domain_;
    soc::controller::IOMMU iommu_;
    IrqLatch sources_;
    LevelSync external_irq_sync_, timer_irq_sync_, software_irq_sync_;
    QueuedTlmPort instruction_link_, data_link_, hdd_link_, nvme_link_, nic_link_, host_link_;
    std::unique_ptr<colab::simulation::DomainDmaBus> cpu_instruction_bus_, cpu_data_bus_,
        hdd_bus_, nvme_bus_, nic_bus_;
    CacheModule instructions_, data_;
    devices::nvme::NAND nand_;
    devices::HDD disk_;
    DeviceModule<HddController> hdd_;
    DeviceModule<devices::nvme::Controller> nvme_;
    DeviceModule<devices::NIC> nic_;
    DeviceModule<devices::Timer> timer_;
    DeviceModule<devices::Uart> uart_;
    ClintModule clint_;
    std::unique_ptr<colab::simulation::MmioDomain> hdd_mmio_, nvme_mmio_, nic_mmio_,
        timer_mmio_, uart_mmio_, clint_mmio_;
    InterruptModule interrupts_;
    CpuModule cpu_;
    MemoryTarget ram_target_;
    PcieTarget hdd_target_, nvme_target_, nic_target_;
    MmioTarget irq_target_, timer_target_, uart_target_, clint_target_;
    TlmFabric fabric_;
    sc_core::sc_event refresh_;
};

} // namespace colab::simulation::systemc
