#pragma once

#include "../../clock/clock_config.hpp"
#include "../../clock/clock_domain.hpp"
#include "../time_ps.hpp"
#include <systemc>
#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <numeric>
#include <stdexcept>
#include <string>

namespace colab::simulation::systemc {

class PlatformClock : public sc_core::sc_clock {
public:
    PlatformClock(const char* name, const sc_core::sc_time& period, const sc_core::sc_time& start,
                  const sc_core::sc_time& limit = sc_core::sc_max_time())
        : sc_core::sc_clock(name, period, 0.5, start, true), limit_(limit) {}

protected:
    void update() override {
        sc_core::sc_clock::update();
        const auto now = sc_core::sc_time_stamp();
        const bool high = read();
        const auto& delay = high ? m_negedge_time : m_posedge_time;
        // sc_clock queues its next transition before updating the signal.
        // Cancel an out-of-range notification before the kernel dispatches it.
        if (now > limit_ || delay > limit_ - now)
            (high ? m_next_negedge_event : m_next_posedge_event).cancel();
    }

private:
    const sc_core::sc_time limit_;
};

// Clock distributor for the platform.
//
// Legacy mode keeps the original single rising edge and five delta phases.
// Multi-domain mode creates one sc_clock per domain. Every domain posedge
// notifies the scheduler; coincident edges are executed in the fixed
// memory -> fabric -> PCIe -> devices -> board -> CPU order. Domain edges that
// occur while paused/reset only advance next_edge() and do not count as
// cross-domain synchronizer edges.
class PhaseClock : public sc_core::sc_module {
public:
    enum class Domain : std::size_t { Cpu = 0, Fabric, Memory, Pcie, Nvme, Hdd, Nic, Board };
    static constexpr std::size_t DomainCount = 8;
    static std::size_t index(Domain domain) { return static_cast<std::size_t>(domain); }

    sc_core::sc_in<bool> clk{"clk"};
    sc_core::sc_signal<bool> power_good{"power_good"}, reset_asserted{"reset_asserted"};

    // Legacy phases.
    sc_core::sc_event bus, components, interrupts, cpu, observe;
    // Multi-domain phases.
    sc_core::sc_event fabric_components, cpu_components, memory, pcie, nvme, hdd, nic, board;
    // Published after the corresponding domain has committed its state.
    sc_core::sc_event memory_publish, fabric_publish, pcie_publish, nvme_publish,
        hdd_publish, nic_publish, board_publish;

    std::uint64_t cycles = 0, remaining = 0, remaining_cpu = 0;

    // Set by the Platform. They run in the domain's thread before its phases.
    std::function<void()> fabric_hook, cpu_hook, pcie_hook;

#if SC_VERSION_MAJOR < 3
    SC_HAS_PROCESS(PhaseClock);
#endif
    explicit PhaseClock(sc_core::sc_module_name name, clock::ClockConfig config = {})
        : sc_core::sc_module(name), config_(std::move(config)),
          multi_(config_.independent_domains()) {
        if (multi_) setup_multi();
        SC_THREAD(run);
    }

    bool multi_domain() const { return multi_; }
    const clock::ClockConfig& config() const { return config_; }

    const sc_core::sc_event& fabric_event() const { return multi_ ? fabric_components : bus; }
    const sc_core::sc_event& cache_event() const { return multi_ ? cpu_components : components; }
    const sc_core::sc_event& cpu_event() const { return cpu; }
    const sc_core::sc_event& interrupt_event() const { return interrupts; }
    const sc_core::sc_event& memory_event() const { return multi_ ? memory : bus; }
    const sc_core::sc_event& nvme_event() const { return multi_ ? nvme : components; }
    const sc_core::sc_event& hdd_event() const { return multi_ ? hdd : components; }
    const sc_core::sc_event& nic_event() const { return multi_ ? nic : components; }
    const sc_core::sc_event& board_event() const { return multi_ ? board : components; }

    const clock::ClockDomain& domain(Domain domain) const {
        require_multi();
        return *clock_domains_[index(domain)];
    }
    sc_core::sc_clock& domain_clock(Domain domain) const {
        require_multi();
        return *clocks_[index(domain)];
    }
    // Only used for the reset-hold length; there is no reference sc_clock.
    std::uint64_t reference_period_ps() const {
        require_multi();
        return reference_period_ps_;
    }
    std::uint64_t domain_cycles(Domain domain) const {
        return domain_cycles_[index(domain)];
    }

    void reset_counters() {
        cycles = 0;
        remaining = 0;
        remaining_cpu = 0;
        domain_cycles_.fill(0);
        pending_.fill(false);
    }

private:
    class DomainEdge : public sc_core::sc_module {
    public:
#if SC_VERSION_MAJOR < 3
        SC_HAS_PROCESS(DomainEdge);
#endif
        DomainEdge(sc_core::sc_module_name name, sc_core::sc_clock& clock,
                   std::function<void()> callback)
            : sc_core::sc_module(name), clock_(clock), callback_(std::move(callback)) {
            SC_METHOD(on_edge);
            sensitive << clock_.posedge_event();
            dont_initialize();
        }
    private:
        void on_edge() { callback_(); }
        sc_core::sc_clock& clock_;
        std::function<void()> callback_;
    };

    static void phase(sc_core::sc_event& event) {
        event.notify(sc_core::SC_ZERO_TIME);
        sc_core::wait(sc_core::SC_ZERO_TIME);
        sc_core::wait(sc_core::SC_ZERO_TIME);
    }


    void require_multi() const {
        if (!multi_) throw std::logic_error("clock domains are only available in multi-domain mode");
    }

    std::string child_name(const std::string& label) const {
        std::string result(name());
        for (auto& character : result) if (character == '.') character = '_';
        return result + "_" + label;
    }

    void setup_multi() {
        std::uint64_t gcd = 0;
        const auto resolution = resolution_ps();
        const auto time_limit = model_time_limit();
        const auto add = [&](Domain domain, const char* label, std::uint64_t period,
                             std::uint64_t phase) {
            if (period % resolution || phase % resolution)
                throw std::invalid_argument(
                    "clock period/phase is not representable at the SystemC time resolution");
            gcd = gcd ? std::gcd(gcd, period) : period;
            if (phase) gcd = std::gcd(gcd, phase);
            const auto start = phase ? phase : period;
            const auto clock_name = child_name(std::string(label) + "_clock");
            clocks_[index(domain)] = std::make_unique<PlatformClock>(
                clock_name.c_str(), time_from_ps(period), time_from_ps(start), time_limit);
            clock_domains_[index(domain)] = std::make_unique<clock::ClockDomain>(label, period, phase);
            const auto edge_name = child_name(std::string("edge_") + label);
            edge_modules_[index(domain)] = std::make_unique<DomainEdge>(
                edge_name.c_str(), *clocks_[index(domain)], [this, domain] {
                    pending_[index(domain)] = true;
                    wake_.notify(sc_core::SC_ZERO_TIME);
                });
        };
        add(Domain::Memory, "memory", config_.memory_period_ps(), config_.memory_phase_ps);
        add(Domain::Fabric, "fabric", config_.fabric_period_ps(), config_.fabric_phase_ps);
        add(Domain::Pcie, "pcie", config_.pcie_period_ps(), config_.pcie_phase_ps);
        add(Domain::Nvme, "nvme", config_.nvme_period_ps(), config_.nvme_phase_ps);
        add(Domain::Hdd, "hdd", config_.hdd_period_ps(), config_.hdd_phase_ps);
        add(Domain::Nic, "nic", config_.nic_period_ps(), config_.nic_phase_ps);
        add(Domain::Board, "board", config_.board_period_ps(), config_.board_phase_ps);
        add(Domain::Cpu, "cpu", config_.cpu_period_ps(), config_.cpu_phase_ps);
        if (!gcd) throw std::invalid_argument("multi-domain clock has no common reference period");
        reference_period_ps_ = gcd;
    }

    void run() {
        if (multi_) multi_run();
        else legacy_run();
    }

    void legacy_run() {
        while (true) {
            sc_core::wait(clk.posedge_event());
            if (!power_good.read() || reset_asserted.read() || !remaining) continue;
            phase(bus);
            phase(components);
            phase(interrupts);
            phase(cpu);
            ++cycles;
            --remaining;
            phase(observe);
        }
    }

    void multi_run() {
        while (true) {
            sc_core::wait(wake_);
            sc_core::wait(sc_core::SC_ZERO_TIME);
            sc_core::wait(sc_core::SC_ZERO_TIME);
            const bool active = power_good.read() && !reset_asserted.read() && remaining_cpu;
            std::array<bool, DomainCount> due{};
            for (const auto domain : {Domain::Memory, Domain::Fabric, Domain::Pcie,
                                      Domain::Nvme, Domain::Hdd, Domain::Nic,
                                      Domain::Board, Domain::Cpu}) {
                const auto position = index(domain);
                if (!pending_[position]) continue;
                pending_[position] = false;
                clock_domains_[position]->advance(active);
                due[position] = true;
            }
            if (!active) continue;
            for (const auto domain : {Domain::Memory, Domain::Fabric, Domain::Pcie,
                                      Domain::Nvme, Domain::Hdd, Domain::Nic,
                                      Domain::Board, Domain::Cpu}) {
                if (due[index(domain)]) execute(domain);
            }
        }
    }

    void execute(Domain domain) {
        switch (domain) {
        case Domain::Memory:
            phase(memory);
            ++domain_cycles_[index(domain)];
            phase(memory_publish);
            break;
        case Domain::Fabric:
            if (fabric_hook) fabric_hook();
            phase(fabric_components);
            phase(interrupts);
            ++domain_cycles_[index(domain)];
            phase(fabric_publish);
            break;
        case Domain::Pcie:
            if (pcie_hook) pcie_hook();
            phase(pcie);
            ++domain_cycles_[index(domain)];
            phase(pcie_publish);
            break;
        case Domain::Nvme:
            phase(nvme);
            ++domain_cycles_[index(domain)];
            phase(nvme_publish);
            break;
        case Domain::Hdd:
            phase(hdd);
            ++domain_cycles_[index(domain)];
            phase(hdd_publish);
            break;
        case Domain::Nic:
            phase(nic);
            ++domain_cycles_[index(domain)];
            phase(nic_publish);
            break;
        case Domain::Board:
            phase(board);
            ++domain_cycles_[index(domain)];
            phase(board_publish);
            break;
        case Domain::Cpu:
            if (cpu_hook) cpu_hook();
            phase(cpu_components);
            phase(cpu);
            ++cycles;
            ++domain_cycles_[index(domain)];
            if (remaining_cpu) --remaining_cpu;
            phase(observe);
            break;
        }
    }

    clock::ClockConfig config_;
    bool multi_;
    std::array<std::unique_ptr<sc_core::sc_clock>, DomainCount> clocks_;
    std::array<std::unique_ptr<clock::ClockDomain>, DomainCount> clock_domains_;
    std::array<std::unique_ptr<DomainEdge>, DomainCount> edge_modules_;
    std::array<bool, DomainCount> pending_{};
    std::array<std::uint64_t, DomainCount> domain_cycles_{};
    std::uint64_t reference_period_ps_ = 0;
    sc_core::sc_event wake_;
};

} // namespace colab::simulation::systemc
