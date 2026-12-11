#include "../simulation/systemc/platform.hpp"
#include <iostream>
#include <stdexcept>

namespace sim = colab::simulation;
namespace sc = sim::systemc;

static void check(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

int sc_main(int, char**) {
    try {
        auto config = sim::clock::ClockConfig::independent();
        constexpr std::uint64_t period = 5'000'000'000'000'000ull; // 5000 s per domain edge.
        config.cpu_period_override_ps = config.fabric_period_override_ps =
            config.memory_period_override_ps = config.pcie_period_override_ps =
            config.nvme_period_override_ps = config.hdd_period_override_ps =
            config.nic_period_override_ps = config.board_period_override_ps = period;
        sc::Platform machine("board", {0x8000, {0x0000006f}, {}},
            sc_core::sc_time::from_value(period), {},
            colab::soc::core::FaultHandling::MachineTrap, config);
        machine.power_on();
        machine.disk().power_off();
        machine.pause();
        sc_core::sc_start(sc_core::sc_time::from_value(3 * period + 1));
        const auto before = sc::sc_now_ps();
        check(before == sc_core::sc_time_stamp().value(),
              "sc_now_ps must stay in sync with sc_time_stamp at multi-hour simulated time");
        machine.step();
        const auto after = sc::sc_now_ps();
        std::cout << "time overflow probe: before=" << before << " after=" << after
                  << " cycles=" << machine.cycles.read() << '\n';
        check(machine.cycles.read() == 1, "step did not advance exactly one CPU edge");
        check(after == sc_core::sc_time_stamp().value(),
              "sc_now_ps drifted from sc_time_stamp after the step");
        check(after == 5 * period + 1, "step stopped at the wrong absolute time");
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL time overflow: " << error.what() << '\n';
        return 1;
    }
}