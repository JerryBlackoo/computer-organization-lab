#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <stdexcept>

namespace colab::simulation::clock {

// f_domain = f_reference * numerator / denominator.
struct ClockRatio {
    std::uint64_t numerator = 1;
    std::uint64_t denominator = 1;
};

// The numbers below are the teaching profile used by the 32-bit SoC:
// 100 kHz reference, CPU 500 kHz, Fabric 200 kHz, memory 125 kHz,
// PCIe 100 kHz, NVMe 76.923 kHz, HDD 20 kHz and NIC 58.824 kHz.
// They are scaled teaching values, not the frequencies of a real laptop.
struct ClockConfig {
    enum class Mode { LegacySingleClock, IndependentDomains };

    Mode mode = Mode::LegacySingleClock;
    std::uint64_t reference_ps = 10'000'000; // 100 kHz, 10 us.
    ClockRatio cpu{5, 1};                    // 2 us.
    ClockRatio fabric{2, 1};                 // 5 us.
    ClockRatio memory{5, 4};                 // 8 us.
    ClockRatio pcie{1, 1};                   // 10 us.
    ClockRatio nvme{10, 13};                 // 13 us.
    ClockRatio hdd{1, 5};                    // 50 us.
    ClockRatio nic{10, 17};                  // 17 us.
    ClockRatio board{1, 5};                  // 50 us for CLINT/Timer/UART.
    std::uint64_t cpu_phase_ps = 0, fabric_phase_ps = 0, memory_phase_ps = 0,
                  pcie_phase_ps = 0, nvme_phase_ps = 0, hdd_phase_ps = 0,
                  nic_phase_ps = 0, board_phase_ps = 0;
    // Direct period overrides. Zero selects the ratio-derived period.
    std::uint64_t cpu_period_override_ps = 0, fabric_period_override_ps = 0,
                  memory_period_override_ps = 0, pcie_period_override_ps = 0,
                  nvme_period_override_ps = 0, hdd_period_override_ps = 0,
                  nic_period_override_ps = 0, board_period_override_ps = 0;
    unsigned synchronizer_stages = 2;        // Receiver edges before visibility.
    std::size_t channel_depth = 16;

    static ClockConfig independent() {
        ClockConfig config;
        config.mode = Mode::IndependentDomains;
        return config;
    }

    std::uint64_t period_ps(const ClockRatio& ratio) const {
        if (!ratio.numerator || !ratio.denominator)
            throw std::invalid_argument("clock ratio must be positive");
        if (reference_ps > std::numeric_limits<std::uint64_t>::max() / ratio.denominator)
            throw std::overflow_error("clock period overflow");
        const auto scaled = reference_ps * ratio.denominator;
        const auto period = scaled / ratio.numerator;
        if (period * ratio.numerator != scaled)
            throw std::invalid_argument("clock ratio is not an integral number of picoseconds");
        if (!period) throw std::invalid_argument("clock period must be positive");
        return period;
    }

    std::uint64_t cpu_period_ps() const {
        return cpu_period_override_ps ? cpu_period_override_ps : period_ps(cpu);
    }
    std::uint64_t fabric_period_ps() const {
        return fabric_period_override_ps ? fabric_period_override_ps : period_ps(fabric);
    }
    std::uint64_t memory_period_ps() const {
        return memory_period_override_ps ? memory_period_override_ps : period_ps(memory);
    }
    std::uint64_t pcie_period_ps() const {
        return pcie_period_override_ps ? pcie_period_override_ps : period_ps(pcie);
    }
    std::uint64_t nvme_period_ps() const {
        return nvme_period_override_ps ? nvme_period_override_ps : period_ps(nvme);
    }
    std::uint64_t hdd_period_ps() const {
        return hdd_period_override_ps ? hdd_period_override_ps : period_ps(hdd);
    }
    std::uint64_t nic_period_ps() const {
        return nic_period_override_ps ? nic_period_override_ps : period_ps(nic);
    }
    std::uint64_t board_period_ps() const {
        return board_period_override_ps ? board_period_override_ps : period_ps(board);
    }

    bool independent_domains() const { return mode == Mode::IndependentDomains; }
};

} // namespace colab::simulation::clock