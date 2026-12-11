#include "simulation/clock/clock_domain.hpp"
#include "simulation/memory_domain.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <memory>
#include <optional>
#include <vector>

namespace clk = colab::simulation::clock;
namespace sim = colab::simulation;
namespace soc = colab::soc;
namespace dimm = colab::dimm;
namespace interconnect = colab::interconnect;

namespace {
void check(bool condition, const char* message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        std::exit(1);
    }
}

constexpr clk::Time us(std::uint64_t value) { return value * 1'000'000; }

interconnect::fabric::Operation data_operation(interconnect::fabric::Operation operation) {
    switch (operation) {
    case interconnect::fabric::Operation::LoadReserved: return interconnect::fabric::Operation::Read;
    case interconnect::fabric::Operation::StoreConditional: return interconnect::fabric::Operation::Write;
    default: return operation;
    }
}

struct Harness {
    explicit Harness(sim::MemoryDomain::Mode mode, unsigned banks = 2,
                     std::optional<soc::controller::InterleavedDramScheduler::Config> interleaved_config = {})
        : fabric("fabric", us(5)), memory_clock("memory", us(8)),
          geometry(make_geometry(banks)), dimm(geometry), controller(dimm),
          dram(controller, {2, 2, 2}), interleaved(
              mode == sim::MemoryDomain::Mode::Interleaved
                  ? std::make_unique<soc::controller::InterleavedDramMemory>(
                        controller, 0, interleaved_config.value_or(soc::controller::InterleavedDramScheduler::Config{1, 4, true, 0}))
                  : nullptr),
          bridge(controller, dram, interleaved.get(), mode, fabric, memory_clock, 16, 2) {}

    static dimm::DIMMGeometry make_geometry(unsigned banks) {
        dimm::DIMMGeometry geometry;
        geometry.ranks = 4;
        geometry.rank.dram_chips = 4;
        geometry.rank.dram_chip.banks = banks;
        geometry.rank.dram_chip.bank = {64, 128, 8};
        return geometry;
    }

    void advance_to(clk::Time target, std::function<void(clk::Time)> fabric_edge) {
        while (true) {
            const auto next_memory = memory_clock.next_edge().value();
            const auto next_fabric = fabric.next_edge().value();
            const auto next = std::min(next_memory, next_fabric);
            if (next > target) break;
            if (next_memory <= next_fabric) {
                now = next_memory;
                memory_clock.advance();
                bridge.tick(now);
            } else {
                now = next_fabric;
                fabric.advance();
                fabric_edge(now);
            }
        }
    }

    clk::ClockDomain fabric, memory_clock;
    dimm::DIMMGeometry geometry;
    dimm::DIMM dimm;
    soc::controller::Memory controller;
    soc::controller::DramTiming dram;
    std::unique_ptr<soc::controller::InterleavedDramMemory> interleaved;
    sim::MemoryDomain bridge;
    clk::Time now = 0;
};

struct Drive {
    explicit Drive(sim::MemoryDomain& bridge) : bridge_(bridge) {}

    void announce(clk::Time now, sim::MemoryDomain::Tag tag, sim::MemoryDomain::Master master,
                  interconnect::fabric::Operation operation, std::uint32_t address,
                  std::size_t bytes, const std::vector<std::uint8_t>& data = {}) {
        if (announced_) return;
        bridge_.announce(tag, master, operation, address, bytes, data);
        announced_ = true;
        tag_ = tag;
        address_ = address;
        bytes_ = bytes;
        operation_ = operation;
        announced_at_ = now;
        bridge_.prepare(tag_, data_operation(operation_), address_, bytes_, now);
    }

    void poll(clk::Time now) {
        if (!announced_ || done_) return;
        if (!bridge_.prepare(tag_, data_operation(operation_), address_, bytes_, now)) return;
        done_ = true;
        done_at_ = now;
        if (operation_ == interconnect::fabric::Operation::LoadReserved) {
            data_ = bridge_.take_read(tag_, address_, bytes_, now);
        } else if (operation_ == interconnect::fabric::Operation::StoreConditional) {
            conditional_ = bridge_.atomic_result(tag_, now);
            bridge_.release(tag_, address_);
        } else if (interconnect::fabric::is_read(operation_)) {
            data_ = bridge_.take_read(tag_, address_, bytes_, now);
        } else {
            bridge_.take_write(tag_, address_, now);
        }
        bridge_.release(tag_, address_);
    }

    bool done() const { return done_; }
    clk::Time announced_at() const { return announced_at_; }
    clk::Time done_at() const { return done_at_; }
    const std::vector<std::uint8_t>& data() const { return data_; }
    std::optional<bool> conditional() const { return conditional_; }

private:
    sim::MemoryDomain& bridge_;
    bool announced_ = false, done_ = false;
    sim::MemoryDomain::Tag tag_ = 0;
    std::uint32_t address_ = 0;
    std::size_t bytes_ = 0;
    interconnect::fabric::Operation operation_ = interconnect::fabric::Operation::Read;
    clk::Time announced_at_ = 0, done_at_ = 0;
    std::vector<std::uint8_t> data_;
    std::optional<bool> conditional_;
};

void functional_path() {
    Harness h(sim::MemoryDomain::Mode::Functional);
    h.controller.write(0x100, {1, 2, 3, 4});

    Drive drive(h.bridge);
    bool announced = false;
    h.advance_to(us(120), [&](clk::Time now) {
        if (!announced && now == us(10)) {
            drive.announce(now, 1, 0, interconnect::fabric::Operation::Read, 0x100, 4);
            announced = true;
        }
        drive.poll(now);
    });
    check(drive.done(), "functional read did not complete");
    check(drive.announced_at() == us(10), "read was not announced at 10 us");
    check(drive.done_at() == us(30), "functional read must return on the second fabric edge after DRAM execution");
    check(drive.data() == std::vector<std::uint8_t>({1, 2, 3, 4}), "functional read data changed");

    // Write then read back through the same bridge.
    Drive write(h.bridge);
    bool write_announced = false;
    h.advance_to(us(200), [&](clk::Time now) {
        if (!write_announced && now == us(125)) {
            write.announce(now, 2, 0, interconnect::fabric::Operation::Write, 0x104, 4, {5, 6, 7, 8});
            write_announced = true;
        }
        write.poll(now);
    });
    check(write.done() && h.controller.read(0x104, 4) == std::vector<std::uint8_t>({5, 6, 7, 8}),
          "functional write did not commit in the memory domain");
}

void atomic_path() {
    Harness h(sim::MemoryDomain::Mode::Functional);
    h.controller.write(0x200, {0x11, 0x22, 0x33, 0x44});

    Drive load_reserved(h.bridge);
    bool lr_announced = false;
    h.advance_to(us(100), [&](clk::Time now) {
        if (!lr_announced && now == us(10)) {
            load_reserved.announce(now, 10, 0, interconnect::fabric::Operation::LoadReserved, 0x200, 4);
            lr_announced = true;
        }
        load_reserved.poll(now);
    });
    check(load_reserved.done() && load_reserved.data() == std::vector<std::uint8_t>({0x11, 0x22, 0x33, 0x44}),
          "LR did not return the memory word");
    check(h.controller.reservations().armed(0), "LR did not arm the memory-domain reservation");

    Drive store_conditional(h.bridge);
    bool sc_announced = false;
    h.advance_to(us(160), [&](clk::Time now) {
        if (!sc_announced && now == us(110)) {
            store_conditional.announce(now, 11, 0, interconnect::fabric::Operation::StoreConditional,
                0x200, 4, {0xAA, 0xBB, 0xCC, 0xDD});
            sc_announced = true;
        }
        store_conditional.poll(now);
    });
    check(store_conditional.done() && store_conditional.conditional() == true,
          "SC with an armed reservation failed");
    check(h.controller.read(0x200, 4) == std::vector<std::uint8_t>({0xAA, 0xBB, 0xCC, 0xDD}),
          "successful SC did not commit");

    // A second SC without a reservation must fail and leave the word unchanged.
    Drive failed(h.bridge);
    bool failed_announced = false;
    h.advance_to(us(230), [&](clk::Time now) {
        if (!failed_announced && now == us(170)) {
            failed.announce(now, 12, 0, interconnect::fabric::Operation::StoreConditional,
                0x200, 4, {0x01, 0x02, 0x03, 0x04});
            failed_announced = true;
        }
        failed.poll(now);
    });
    check(failed.done() && failed.conditional() == false, "unarmed SC must fail");
    check(h.controller.read(0x200, 4) == std::vector<std::uint8_t>({0xAA, 0xBB, 0xCC, 0xDD}),
          "failed SC changed memory");
}

void write_backpressure() {
    Harness h(sim::MemoryDomain::Mode::Functional);
    h.controller.write(0x500, {0, 0, 0, 0});
    std::size_t grants = 0;
    h.bridge.set_write_reservation([&grants] { return grants > 0; });

    Drive drive(h.bridge);
    bool announced = false;
    h.advance_to(us(60), [&](clk::Time now) {
        if (!announced && now == us(10)) {
            drive.announce(now, 40, 0, interconnect::fabric::Operation::Write, 0x500, 4, {1, 2, 3, 4});
            announced = true;
        }
        drive.poll(now);
    });
    check(!drive.done(), "RAM write must wait for notification capacity");
    check(h.controller.read(0x500, 4) == std::vector<std::uint8_t>({0, 0, 0, 0}),
          "deferred RAM write changed memory before notification capacity existed");

    grants = 1;
    h.advance_to(us(140), [&](clk::Time now) { drive.poll(now); });
    check(drive.done(), "RAM write did not commit after notification capacity appeared");
    check(h.controller.read(0x500, 4) == std::vector<std::uint8_t>({1, 2, 3, 4}),
          "committed RAM write data changed");
    check(h.controller.statistics().write_requests == 2,
          "deferred RAM write must commit exactly once");
}

void timed_dram_path() {
    Harness h(sim::MemoryDomain::Mode::LegacySingleIssue);
    h.controller.write(0x300, {9, 8, 7, 6});
    h.controller.precharge(0x300); // Force the timed read to issue ACT instead of hitting an open row.

    Drive drive(h.bridge);
    bool announced = false;
    h.advance_to(us(200), [&](clk::Time now) {
        if (!announced && now == us(10)) {
            drive.announce(now, 20, 0, interconnect::fabric::Operation::Read, 0x300, 4);
            announced = true;
        }
        drive.poll(now);
    });
    check(drive.done(), "timed DRAM read did not complete");
    if (drive.done_at() != us(65)) {
        std::cerr << "timed DRAM done at " << drive.done_at() << " ps, ACT="
                  << h.dram.statistics().activations << " READ=" << h.dram.statistics().reads << '\n';
    }
    check(drive.done_at() == us(65), "timed DRAM read latency must include ACT/tRCD/tCAS and two fabric edges");
    check(drive.data() == std::vector<std::uint8_t>({9, 8, 7, 6}), "timed DRAM read data changed");
    check(h.dram.statistics().activations > 0 && h.dram.statistics().reads > 0,
          "timed DRAM did not issue commands");
}

void interleaved_path() {
    Harness h(sim::MemoryDomain::Mode::Interleaved, 4, soc::controller::InterleavedDramScheduler::Config{1, 4, true, 0});
    h.controller.write(0x400, {0xDE, 0xAD, 0xBE, 0xEF});
    h.controller.precharge(0x400); // Exercise the interleaved ACT path rather than a row hit.

    Drive drive(h.bridge);
    bool announced = false;
    h.advance_to(us(300), [&](clk::Time now) {
        if (!announced && now == us(10)) {
            drive.announce(now, 30, 0, interconnect::fabric::Operation::Read, 0x400, 4);
            announced = true;
        }
        drive.poll(now);
    });
    check(drive.done(), "interleaved DRAM read did not complete");
    check(drive.data() == std::vector<std::uint8_t>({0xDE, 0xAD, 0xBE, 0xEF}), "interleaved DRAM data changed");
    check(h.interleaved && h.interleaved->scheduler().statistics().activations > 0,
          "interleaved scheduler did not run");
}

} // namespace

int main() {
    functional_path();
    atomic_path();
    write_backpressure();
    timed_dram_path();
    interleaved_path();
    std::cout << "PASS memory domain: functional read/write, LR/SC, write backpressure, timed DRAM and interleaved paths\n";
    return 0;
}
