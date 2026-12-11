#include "../simulation/systemc/platform.hpp"
#include <cstdint>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>

namespace sim = colab::simulation;
namespace sc = sim::systemc;
namespace common = colab::devices::common;

static void check(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

template<class Action>
static void check_time_rejection(sc::Platform& machine, Action action) {
    const auto before_time = sc_core::sc_time_stamp();
    const auto before_cycles = machine.cycles.read();
    const auto before_power = machine.powered();
    bool rejected = false;
    try {
        action();
    } catch (const std::overflow_error&) {
        rejected = true;
    }
    check(rejected, "operation outside the deadline must raise overflow_error");
    check(sc_core::sc_time_stamp() == before_time, "rejected operation advanced simulated time");
    check(machine.cycles.read() == before_cycles, "rejected operation changed CPU edge count");
    check(machine.powered() == before_power, "rejected operation changed the power state");
}

static void check_rejected(sc::Platform& machine, std::uint64_t count) {
    check_time_rejection(machine, [&] { machine.run(count); });
}

static void check_picosecond_range() {
    sc::Platform machine("board", {0x8000, {0x0000006f}, {}},
        sc_core::sc_time(50, sc_core::SC_US), {},
        colab::soc::core::FaultHandling::MachineTrap, sim::clock::ClockConfig::independent());
    machine.power_on();
    machine.pause();

    const auto before_time = sc_core::sc_time_stamp();
    check_rejected(machine, std::uint64_t{1} << 57);

    // A host-only advance must not pick up a stale budget after the throw.
    sc_core::sc_start(5, sc_core::SC_US);
    check(machine.cycles.read() == 0, "rejected run left a CPU budget behind");
    check(sc_core::sc_time_stamp() == before_time + sc_core::sc_time(5, sc_core::SC_US),
          "host-only advance did not move exactly 5 us");
    const auto host_time = sc::sc_now_ps();

    machine.run(1);
    check(machine.cycles.read() == 1, "run(1) after a rejected run did not execute exactly one CPU edge");
    const auto step_time = sc::sc_now_ps();
    check(step_time == sc_core::sc_time_stamp().value(), "sc_now_ps drifted after run(1)");
    check(step_time == 6'000'001, "run(1) after a rejected run stopped at the wrong time");
    std::cout << "PASS run range: host=" << host_time << " ps step=" << step_time
              << " ps cycles=" << machine.cycles.read() << '\n';
}

static sim::clock::ClockConfig sparse_clocks(std::uint64_t period, std::uint64_t phase) {
    auto clocks = sim::clock::ClockConfig::independent();
    clocks.cpu_period_override_ps = clocks.fabric_period_override_ps = clocks.memory_period_override_ps =
        clocks.pcie_period_override_ps = clocks.nvme_period_override_ps = clocks.hdd_period_override_ps =
        clocks.nic_period_override_ps = clocks.board_period_override_ps = period;
    clocks.cpu_phase_ps = clocks.fabric_phase_ps = clocks.memory_phase_ps = clocks.pcie_phase_ps =
        clocks.nvme_phase_ps = clocks.hdd_phase_ps = clocks.nic_phase_ps = clocks.board_phase_ps = phase;
    return clocks;
}

constexpr std::uint64_t SparsePeriodPs = 6'000'000'000'000'000; // 6000 s.

static void check_femtosecond_range() {
    sc_core::sc_set_time_resolution(1, sc_core::SC_FS);
    const auto latest_edge_ps = sc_core::sc_max_time().value() / 1000;
    const auto period = SparsePeriodPs;
    const auto clocks = sparse_clocks(period, latest_edge_ps - 3 * period);
    sc::Platform machine("board", {0x8000, {0x0000006f}, {}},
        sc::time_from_ps(latest_edge_ps), {}, colab::soc::core::FaultHandling::MachineTrap, clocks);
    machine.power_on();
    machine.disk().power_off();

    // The fourth CPU edge fits, with 615 fs left. Its 1 ps probe does not.
    check_rejected(machine, 4);
    // The fifth CPU edge itself is outside the SystemC range.
    check_rejected(machine, 5);
    machine.run(3);
    const auto stop = sc_core::sc_time_stamp();
    check(machine.cycles.read() == 3 && stop == sc::time_from_ps(latest_edge_ps - period + 1),
          "valid run near the time limit did not execute three CPU edges and stop at the expected time");
    check_rejected(machine, 1);
    const auto host_advance = sc::time_from_ps(1);
    sc_core::sc_start(host_advance);
    check(machine.cycles.read() == 3 && sc_core::sc_time_stamp() == stop + host_advance,
          "a rejection near the time limit left a CPU budget behind");
    std::cout << "PASS run range at 1 fs: stop=" << stop.value() << " fs\n";
}

static void check_clock_limit(bool femtosecond) {
    sc_core::sc_set_time_resolution(1, femtosecond ? sc_core::SC_FS : sc_core::SC_NS);
    const std::uint64_t limit_ps = femtosecond ? sc_core::sc_max_time().value() / 1000
        : std::numeric_limits<std::uint64_t>::max() / 1000 * 1000;
    const auto period = SparsePeriodPs * (femtosecond ? 1 : 1000);
    const auto last_cpu_edge = limit_ps - 10'000;
    auto clocks = sparse_clocks(period, last_cpu_edge - 3 * period);
    // The last board rise cannot schedule a fall. The last NVMe fall cannot schedule a rise.
    clocks.board_phase_ps -= 1000;
    clocks.nvme_phase_ps += period / 2 - 2000;
    sc::Platform machine("board", {0x8000, {0x0000006f}, {}}, sc::time_from_ps(limit_ps), {},
        colab::soc::core::FaultHandling::MachineTrap, clocks);
    machine.power_on();
    machine.disk().power_off();

    machine.run(4);
    check(sc::sc_now_ps() == last_cpu_edge + sc::resolution_ps(), "valid run stopped at the wrong time");
    check(machine.cycles.read() == 4 && machine.board_cycles.read() == 4 && machine.clint().time() == 4 &&
          machine.nvme_cycles.read() == 3, "a clock transition wrapped near the time limit");
    check_rejected(machine, 1);

    // At 1 fs a passive host advance also dispatches the legacy clock's first edge near the limit.
    const auto end = femtosecond ? sc_core::sc_max_time() : sc::time_from_ps(limit_ps);
    sc_core::sc_start(end - sc_core::sc_time_stamp());
    check(sc_core::sc_time_stamp() == end && machine.cycles.read() == 4 &&
          machine.board_cycles.read() == 4 && machine.nvme_cycles.read() == 3,
          "host advance across the remaining clock transitions disturbed the machine");
    std::cout << "PASS clock limit: cpu=" << machine.cycles.read() << " board=" << machine.board_cycles.read()
              << " nvme=" << machine.nvme_cycles.read() << " end=" << end.value() << " ticks\n";
}

class KernelPause : public sc_core::sc_module {
public:
    sc_core::sc_event request;
    sc_core::sc_in<std::uint64_t> cpu_cycles{"cpu_cycles"};
    bool on_commit = false;
    unsigned calls = 0;

#if SC_VERSION_MAJOR < 3
    SC_HAS_PROCESS(KernelPause);
#endif
    explicit KernelPause(sc_core::sc_module_name name) : sc_core::sc_module(name) {
        SC_METHOD(pause);
        sensitive << request << cpu_cycles;
        dont_initialize();
    }

private:
    void pause() {
        if (!request.triggered() && !on_commit) return;
        on_commit = false;
        ++calls;
        sc_core::sc_pause();
    }
};

static void check_reset_range(bool femtosecond) {
    sc_core::sc_set_time_resolution(1, femtosecond ? sc_core::SC_FS : sc_core::SC_NS);
    constexpr std::uint32_t address = 0x7000, marker = 42, initial_register = 0x1234;
    const std::uint64_t scale = femtosecond ? 1 : 1000;
    const auto period = SparsePeriodPs * scale;
    const auto request_time = 17'000'000'000'000'000ull * scale;
    sc::Platform machine("board", {0x8000, {0x0000006f}, {}}, sc::time_from_ps(period), {},
        colab::soc::core::FaultHandling::MachineTrap, sparse_clocks(period, 0));
    machine.power_on();
    machine.disk().power_off();
    machine.step();
    machine.cpu().set_register(5, initial_register);
    machine.memory().write(address, common::word_bytes(marker));
    sc_core::sc_start(sc::time_from_ps(request_time) - sc_core::sc_time_stamp());
    check(sc::sc_now_ps() == request_time && machine.cycles.read() == 1 && machine.board_cycles.read() == 1,
          "host advance activated a paused domain");

    const auto ram_word = [&] { return common::load32(machine.memory().inspect(address, 4)); };
    check_time_rejection(machine, [&] { machine.reset(); });
    check(machine.cpu().registers().read(5) == initial_register && machine.board_cycles.read() == 1 &&
          ram_word() == marker, "rejected reset changed the CPU, board or RAM");
    machine.step();
    const auto stop = 3 * period + sc::resolution_ps();
    check(sc::sc_now_ps() == stop && machine.cycles.read() == 2 && machine.board_cycles.read() == 2,
          "rejected reset prevented the next valid step");

    machine.power_off();
    check_time_rejection(machine, [&] { machine.power_on(); });
    check(!machine.powered() && ram_word() == marker, "rejected cold boot altered the power state or RAM");
    if (!femtosecond) {
        // Native SystemC time at 1 ns can advance beyond the picosecond model.
        const auto beyond = sc_core::sc_time::from_value(std::numeric_limits<std::uint64_t>::max() / 1000 + 1);
        sc_core::sc_start(beyond - sc_core::sc_time_stamp());
        machine.memory().reservations().reserve(0, address);
        check_time_rejection(machine, [&] { machine.memory().write(address, common::word_bytes(marker + 1)); });
        check(ram_word() == marker && machine.memory().reservations().armed(0),
              "rejected host write changed RAM or cleared the reservation");
    }
    std::cout << "PASS reset range at " << (femtosecond ? "1 fs" : "1 ns") << ": stop=" << stop << " ps\n";
}

static void check_kernel_pause() {
    sc::Platform machine("board", {0x8000, {0x0000006f}, {}},
        sc_core::sc_time(50, sc_core::SC_US), {},
        colab::soc::core::FaultHandling::MachineTrap, sim::clock::ClockConfig::independent());
    KernelPause probe("pause_probe");
    probe.cpu_cycles(machine.cycles);
    machine.power_on();

    // Pause at the current time before the first CPU edge is runnable.
    probe.request.notify(sc_core::SC_ZERO_TIME);
    machine.step();
    check(probe.calls == 1 && machine.cycles.read() == 1 && sc::sc_now_ps() == 2'000'001,
          "a delta-only pause interrupted the first step");

    // Bring the next CPU edge to the current time without executing it.
    sc_core::sc_start(sc::time_from_ps(4'000'000) - sc_core::sc_time_stamp());
    check(machine.cycles.read() == 1 && sc::sc_now_ps() == 4'000'000,
          "host advance consumed a CPU edge");
    probe.request.notify(sc_core::SC_ZERO_TIME);
    machine.step();
    check(probe.calls == 2 && machine.cycles.read() == 2 && sc::sc_now_ps() == 4'000'001,
          "a delta-only pause interrupted the pending CPU edge");

    // Pausing after publishing the final CPU edge still allows the boundary probe to finish.
    probe.on_commit = true;
    machine.step();
    check(probe.calls == 3 && machine.cycles.read() == 3 && sc::sc_now_ps() == 6'000'001,
          "step returned early after a pause at its final edge");
    std::cout << "PASS kernel pauses: cpu=" << machine.cycles.read() << " stop=" << sc::sc_now_ps() << " ps\n";
}

static void check_reset_hold(bool multi) {
    auto clocks = sim::clock::ClockConfig{};
    if (multi) {
        clocks = sim::clock::ClockConfig::independent();
        clocks.cpu_phase_ps = 1'000'000;
    }
    constexpr std::uint32_t address = 0x7000, marker = 42;
    const std::uint64_t hold = multi ? 1'000'000 : 100'000'000;
    const auto midway = sc::time_from_ps(hold / 2);
    sc::Platform machine("board", {0x8000, {0x0000006f}, {}},
        sc_core::sc_time(50, sc_core::SC_US), {}, colab::soc::core::FaultHandling::MachineTrap, clocks);
    KernelPause probe("pause_probe");
    probe.cpu_cycles(machine.cycles);

    probe.request.notify(midway);
    machine.power_on();
    check(probe.calls == 1 && sc::sc_now_ps() == hold && machine.cycles.read() == 0,
          "the kernel pause shortened the cold reset hold");
    machine.step();
    const auto first_stop = multi ? 3'000'001ull : 200'000'000ull;
    check(machine.cycles.read() == 1 && sc::sc_now_ps() == first_stop, "incorrect first step after cold reset");

    machine.memory().write(address, common::word_bytes(marker));
    probe.request.notify(midway);
    machine.reset();
    check(probe.calls == 2 && sc::sc_now_ps() == first_stop + hold && machine.cycles.read() == 0,
          "the kernel pause shortened the warm reset hold");
    check(common::load32(machine.memory().inspect(address, 4)) == marker, "warm reset lost RAM contents");
    machine.step();
    const auto warm_stop = multi ? 5'000'001ull : 400'000'000ull;
    check(machine.cycles.read() == 1 && sc::sc_now_ps() == warm_stop, "incorrect first step after warm reset");
    std::cout << "PASS reset holds: " << hold << " ps, final step at " << warm_stop << " ps\n";
}

int sc_main(int argc, char** argv) {
    try {
        const std::string mode = argc > 1 ? argv[1] : "ps";
        if (mode == "fs") check_femtosecond_range();
        else if (mode == "clock-fs" || mode == "clock-ns") check_clock_limit(mode == "clock-fs");
        else if (mode == "pause") check_kernel_pause();
        else if (mode == "reset-fs" || mode == "reset-ns") check_reset_range(mode == "reset-fs");
        else if (mode == "reset-pause" || mode == "legacy-reset-pause") check_reset_hold(mode == "reset-pause");
        else check_picosecond_range();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL run range: " << error.what() << '\n';
        return 1;
    }
}
