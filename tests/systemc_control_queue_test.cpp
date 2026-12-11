#include "../simulation/systemc/platform.hpp"
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace sim = colab::simulation;
namespace sc = sim::systemc;
namespace common = colab::devices::common;
namespace fabric = colab::interconnect::fabric;

using Time = sim::clock::Time;
constexpr Time CpuPeriod = 100'000; // 100 ns.
constexpr Time us(Time value) { return value * 1'000'000; }

static void check(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

static sim::clock::ClockConfig clock_config(bool slow_fabric, Time slow_period) {
    auto clocks = sim::clock::ClockConfig::independent();
    clocks.cpu_period_override_ps = CpuPeriod;
    if (slow_fabric) clocks.fabric_period_override_ps = slow_period;
    else clocks.memory_period_override_ps = slow_period;
    return clocks;
}

template<class Predicate>
static void until(sc::Platform& machine, Predicate done) {
    for (unsigned i = 0; i < 40'000 && !done(); ++i) {
        machine.step();
        check(machine.fault().empty(), "unexpected guest fault");
    }
    check(done(), "control ordering test exceeded its cycle limit");
}

static void stress_control_queue(bool slow_fabric) {
    std::vector<std::uint32_t> program(8, 0x00000013);
    program[0] = 0x00000073; // ECALL.
    program[1] = 0xffdff06f; // J 0x8000.
    // Handler at 0x8020 increments mepc by 4 and executes MRET.
    program.insert(program.end(), {0x341022f3, 0x00428293, 0x34129073, 0x30200073});
    sc::Platform machine("board", {0x8000, program, {}},
        sc_core::sc_time(50, sc_core::SC_US), {},
        colab::soc::core::FaultHandling::MachineTrap, clock_config(slow_fabric, us(2000)));
    machine.power_on();
    machine.cpu().interrupts().write(0x305, 0x8020);
    const auto start = sc::sc_now_ps();

    for (unsigned i = 0; i < 300 && machine.cpu().interrupts().returns() < 520; ++i) {
        machine.run(10'000);
        if (!machine.fault().empty()) throw std::runtime_error(machine.fault());
    }
    const auto& irq = machine.cpu().interrupts();
    check(irq.returns() >= 520, "slow fabric or DRAM stopped the ECALL/MRET loop before 520 returns");
    check(irq.exceptions() >= irq.returns(), "ECALL/MRET accounting lost traps");
    check(sc::sc_now_ps() == start + machine.cycles.read() * CpuPeriod + 1,
          "control queue stress run stopped at the wrong time");
    std::cout << "PASS control queue " << (slow_fabric ? "fabric" : "memory")
              << ": traps=" << irq.exceptions() << " MRET=" << irq.returns()
              << " time=" << sc::sc_now_ps() << " ps\n";
}

static void check_clear_order(bool slow_fabric) {
    constexpr std::uint32_t entry = 0x8000, address = 0x7000;
    constexpr auto slow_period = us(100);
    const auto clocks = clock_config(slow_fabric, slow_period);
    // The guest polls x5 before ECALL and x6 before MRET. All four instructions
    // share a cache line, so the host can release each trap step independently.
    sc::Platform machine("board", {entry, {0x00028063, 0x00000073, 0x00030063, 0x30200073}, {{address, 7}}},
        sc_core::sc_time(50, sc_core::SC_US), {}, colab::soc::core::FaultHandling::MachineTrap, clocks);
    machine.power_on();
    auto& cpu = machine.cpu();
    cpu.interrupts().write(0x305, entry + 8);
    until(machine, [&] { return cpu.completed_instructions() >= 2; });

    const auto anchor = (sc::sc_now_ps() / slow_period + 1) * slow_period;
    const auto advance_through = [&](Time edge) {
        const auto now = sc::sc_now_ps();
        if (now <= edge) machine.run((edge - now) / CpuPeriod + 1);
        check(machine.fault().empty() && sc::sc_now_ps() == edge + 1,
              "control ordering test stopped at the wrong time");
    };
    advance_through(anchor + us(20));
    auto& debug = machine.debug_port();
    const auto lr = debug.submit(0, common::BusOperation::LoadReserved, address, 4);

    // Put ECALL and MRET in adjacent receiver windows. The LR commits on
    // the same DRAM edge as the ECALL clear, before the MRET clear is visible.
    const auto ecall_window = anchor + (slow_fabric ? us(220) : us(20));
    advance_through(ecall_window);
    cpu.set_register(5, 1);
    until(machine, [&] { return cpu.interrupts().exceptions() == 1; });
    check(sc::sc_now_ps() < ecall_window + us(80), "ECALL missed its receiver window");
    cpu.set_register(5, 0);
    cpu.interrupts().write(0x341, entry);

    const auto mret_window = ecall_window + slow_period;
    advance_through(mret_window);
    cpu.set_register(6, 1);
    until(machine, [&] { return cpu.interrupts().returns() == 1; });
    check(sc::sc_now_ps() < mret_window + us(80), "MRET missed its receiver window");

    const auto dram_period = clocks.memory_period_ps();
    const auto second_dram_edge = [dram_period](Time sent) { return (sent / dram_period + 2) * dram_period; };
    const auto lr_edge = slow_fabric ? second_dram_edge(anchor + us(400)) : anchor + us(200);
    const auto clear_edge = slow_fabric ? second_dram_edge(anchor + us(500)) : anchor + us(300);
    const auto& reservations = machine.memory().reservations();
    advance_through(lr_edge - CpuPeriod);
    check(!reservations.armed(0), "LR armed a reservation too early");
    advance_through(lr_edge);
    check(reservations.armed(0), "LR must establish a reservation after the ECALL clear on the same edge");
    advance_through(clear_edge - CpuPeriod);
    check(reservations.armed(0), "MRET cleared the reservation before its receiver edge");
    advance_through(clear_edge);
    check(!reservations.armed(0), "MRET clear was lost across the intervening LR");

    until(machine, [&] { return debug.ready(lr); });
    const auto read = debug.take(lr);
    check(read.status == fabric::Status::Success && common::load32(read.data) == 7, "debug LR failed");
    const auto tag = debug.submit(0, common::BusOperation::StoreConditional, address, 4, common::word_bytes(9));
    until(machine, [&] { return debug.ready(tag); });
    const auto write = debug.take(tag);
    check(write.status == fabric::Status::Success && write.conditional_store == false && write.transferred_bytes == 0 &&
          common::load32(machine.memory().inspect(address, 4)) == 7,
          "SC after the MRET clear must fail without writing RAM");
    check(cpu.interrupts().exceptions() == 1 && cpu.interrupts().returns() == 1, "unexpected extra clear in test");
    std::cout << "PASS control order " << (slow_fabric ? "fabric" : "memory")
              << ": LR at " << lr_edge << " ps, MRET clear at " << clear_edge << " ps\n";
}

int sc_main(int argc, char** argv) {
    try {
        const std::string target = argc > 1 ? argv[1] : "fabric";
        if (target != "fabric" && target != "memory") throw std::invalid_argument("target must be fabric or memory");
        if (argc > 2 && std::string(argv[2]) == "order") check_clear_order(target == "fabric");
        else stress_control_queue(target == "fabric");
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL control queue: " << error.what() << '\n';
        return 1;
    }
}
