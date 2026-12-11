#include "simulation/clock/clock_config.hpp"
#include "simulation/clock/clock_tree.hpp"
#include "simulation/clock/domain_channel.hpp"
#include "simulation/domain_dma_bus.hpp"
#include "simulation/pcie_link.hpp"

#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

namespace clk = colab::simulation::clock;
namespace sim = colab::simulation;
namespace interconnect = colab::interconnect;
namespace devices_common = colab::devices::common;

namespace {
void check(bool condition, const char* message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        std::exit(1);
    }
}

class FakeBus : public devices_common::DmaBus {
public:
    devices_common::Tag submit(devices_common::Master, devices_common::BusOperation,
                               std::uint64_t, std::size_t count,
                               devices_common::Bytes = {}) override {
        ++submits;
        last_count = count;
        return ++next_tag;
    }
    bool ready(devices_common::Tag) const override { return complete; }
    devices_common::BusResult take(devices_common::Tag tag) override {
        ++takes;
        return devices_common::BusResult{
            tag, 0, interconnect::fabric::Status::Success, {}, last_count, {}, false};
    }
    bool is_memory(std::uint32_t, std::size_t) const override { return true; }

    int submits = 0, takes = 0;
    bool complete = false;
    std::size_t last_count = 0;

private:
    devices_common::Tag next_tag = 1;
};

struct Counters {
    std::uint64_t cpu = 0, fabric = 0, memory = 0, pcie = 0, nvme = 0, hdd = 0, nic = 0;
    std::vector<std::string> order;
};

clk::ClockTree make_tree(const clk::ClockConfig& config, Counters& c) {
    clk::ClockTree tree;
    tree.add("memory", config.memory_period_ps(), 0, [&] { ++c.memory; c.order.push_back("memory"); });
    tree.add("fabric", config.fabric_period_ps(), 0, [&] { ++c.fabric; c.order.push_back("fabric"); });
    tree.add("pcie", config.pcie_period_ps(), 0, [&] { ++c.pcie; c.order.push_back("pcie"); });
    tree.add("nvme", config.nvme_period_ps(), 0, [&] { ++c.nvme; c.order.push_back("nvme"); });
    tree.add("hdd", config.hdd_period_ps(), 0, [&] { ++c.hdd; c.order.push_back("hdd"); });
    tree.add("nic", config.nic_period_ps(), 0, [&] { ++c.nic; c.order.push_back("nic"); });
    tree.add("cpu", config.cpu_period_ps(), 0, [&] { ++c.cpu; c.order.push_back("cpu"); });
    return tree;
}
} // namespace

int main() {
    const auto config = clk::ClockConfig::independent();
    check(config.cpu_period_ps() == 2'000'000, "CPU period must be 2 us");
    check(config.fabric_period_ps() == 5'000'000, "Fabric period must be 5 us");
    check(config.memory_period_ps() == 8'000'000, "Memory period must be 8 us");
    check(config.pcie_period_ps() == 10'000'000, "PCIe period must be 10 us");
    check(config.nvme_period_ps() == 13'000'000, "NVMe period must be 13 us");
    check(config.hdd_period_ps() == 50'000'000, "HDD period must be 50 us");
    check(config.nic_period_ps() == 17'000'000, "NIC period must be 17 us");

    Counters counts;
    auto tree = make_tree(config, counts);
    tree.run_until(100'000'000);
    check(counts.cpu == 50, "CPU must execute 50 edges by 100 us");
    check(counts.fabric == 20, "Fabric must execute 20 edges by 100 us");
    check(counts.memory == 12, "Memory must execute 12 edges by 100 us");
    check(counts.pcie == 10, "PCIe must execute 10 edges by 100 us");
    check(counts.nvme == 7, "NVMe must execute 7 edges by 100 us");
    check(counts.hdd == 2, "HDD must execute 2 edges by 100 us");
    check(counts.nic == 5, "NIC must execute 5 edges by 100 us");
    check(tree.now() == 100'000'000, "clock tree must stop on the CPU edge at 100 us");

    // At 100 us fabric, PCIe, HDD and CPU coincide; fixed priority must hold.
    check(counts.order.size() >= 4, "edge trace is too short");
    const auto n = counts.order.size();
    check(counts.order[n - 4] == "fabric" && counts.order[n - 3] == "pcie" &&
          counts.order[n - 2] == "hdd" && counts.order[n - 1] == "cpu",
          "tie order must be fabric -> pcie -> hdd -> cpu");

    // Reset replays the same trace.
    counts = {};
    tree.reset();
    tree.run_until(100'000'000);
    check(counts.cpu == 50 && counts.fabric == 20 && counts.memory == 12 &&
          counts.pcie == 10 && counts.nvme == 7 && counts.hdd == 2 && counts.nic == 5,
          "reset did not replay the same edge counts");

    // Halving the CPU period doubles only the CPU edge count.
    auto fast = config;
    fast.cpu = {10, 1};
    Counters fast_counts;
    auto fast_tree = make_tree(fast, fast_counts);
    fast_tree.run_until(100'000'000);
    check(fast_counts.cpu == 100, "1 us CPU must execute 100 edges by 100 us");
    check(fast_counts.fabric == 20 && fast_counts.memory == 12 && fast_counts.pcie == 10 &&
          fast_counts.nvme == 7 && fast_counts.hdd == 2 && fast_counts.nic == 5,
          "non-CPU domains changed with the CPU period");

    // Strictly-after rule.
    clk::ClockDomain probe("probe", 10'000'000);
    check(probe.next_edge_after(0) == 10'000'000, "first edge must be at one period");
    check(probe.next_edge_after(9'999'999) == 10'000'000, "edge before period must still be visible");
    check(probe.next_edge_after(10'000'000) == 20'000'000, "coincident edge must not count");
    probe.advance();
    check(probe.edges() == 1 && probe.last_edge() == 10'000'000, "advance bookkeeping");
    check(probe.next_edge_after(25'000'000) == 30'000'000, "strictly-after arithmetic");

    // A real edge can occupy the final timestamp even after other clocks are exhausted.
    constexpr auto time_limit = std::numeric_limits<clk::Time>::max();
    clk::ClockTree last_edges;
    const auto terminal = last_edges.add("terminal", time_limit / 3, 0, [] {});
    clk::DomainChannel<int> at_limit(2, {&last_edges.domain(terminal)});
    check(last_edges.run_to_next_edge() && last_edges.now() == time_limit / 3, "first terminal clock edge");
    check(at_limit.push(7, last_edges.now()) && at_limit.visible_at() == time_limit,
          "the second receiver edge should be exactly at the time limit");
    bool rejected = false;
    try {
        at_limit.push(8, time_limit - 1); // Only one receiver edge remains.
    } catch (const std::overflow_error&) {
        rejected = true;
    }
    check(rejected && at_limit.size() == 1, "an impossible delivery occupied the cross-domain queue");
    last_edges.run_until(time_limit - 1);
    check(!at_limit.front_visible(time_limit - 1), "the final delivery became visible too early");
    check(last_edges.run_to_next_edge() && last_edges.now() == time_limit &&
          last_edges.edges(terminal) == 3, "the real edge at the final timestamp was skipped");
    check(at_limit.pop_visible(time_limit) == 7 && at_limit.empty(), "incorrect delivery at the final edge");
    check(!last_edges.run_to_next_edge(), "the clock repeated its last edge");

    // Single-hop visibility: send at 10 us, Fabric edges are 15 and 20 us.
    clk::ClockDomain fabric("fabric", 5'000'000);
    clk::DomainChannel<int> single(2, {&fabric}, 2);
    check(single.push(7, 10'000'000), "single-hop push failed");
    check(single.visible_at() == 20'000'000, "single-hop must be visible on the second Fabric edge");
    check(!single.front_visible(19'999'999), "single-hop became visible too early");
    check(single.front_visible(20'000'000), "single-hop is not visible on the second edge");
    check(single.pop_visible(20'000'000).value() == 7, "single-hop payload changed");

    // Coincident sender/receiver edge: 10 us is skipped, 20/30 us are used.
    clk::ClockDomain coincident("coincident", 10'000'000);
    clk::DomainChannel<int> same_edge(1, {&coincident}, 2);
    check(same_edge.push(1, 10'000'000), "coincident push failed");
    check(same_edge.visible_at() == 30'000'000, "coincident edge must be skipped");

    // Two segments: Fabric -> PCIe -> NVMe. 10 -> 20/30 (PCIe) -> 39/52 (NVMe).
    clk::ClockDomain pcie("pcie", 10'000'000);
    clk::ClockDomain nvme("nvme", 13'000'000);
    clk::DomainChannel<int> two_hop(1, {&pcie, &nvme}, 2);
    check(two_hop.push(9, 10'000'000), "two-hop push failed");
    check(two_hop.visible_at() == 52'000'000, "two-hop visibility must pass through both domains");

    // Active-edge mode: paused edges must not consume the two-edge delay.
    clk::ClockDomain paused("paused", 8'000'000);
    clk::DomainChannel<int> active(1, {&paused}, 2, true);
    paused.advance();
    check(active.push(1, 10'000'000), "active-edge push failed");
    for (unsigned i = 0; i < 10; ++i) paused.advance(false);
    check(!active.front_visible(80'000'000), "paused edges consumed the active delay");
    paused.advance();
    check(!active.front_visible(88'000'000), "first active edge delivered too early");
    paused.advance();
    check(active.front_visible(96'000'000), "second active edge did not deliver");

    // Coincident edges are all registered before callbacks. The source is
    // inserted first, so an execution-order-dependent scheduler would let the
    // receiver's same-time edge count as the first synchronizer edge.
    clk::ClockTree coincident_tree;
    clk::DomainChannel<int>* coincident_channel = nullptr;
    bool sent = false;
    coincident_tree.add("source", 8'000'000, 0, [&] {
        if (!sent) {
            check(coincident_channel->push(1, 8'000'000), "coincident active push failed");
            sent = true;
        }
    });
    coincident_tree.add("receiver", 8'000'000, 0, [] {});
    clk::DomainChannel<int> coincident_active(
        1, {&coincident_tree.domain(1)}, 2, true);
    coincident_channel = &coincident_active;
    coincident_tree.run_until(8'000'000);
    coincident_tree.run_until(16'000'000);
    check(!coincident_active.front_visible(16'000'000),
          "coincident receiver edge was counted as the first synchronizer edge");
    coincident_tree.run_until(24'000'000);
    check(coincident_active.front_visible(24'000'000),
          "second receiver edge after coincident send did not deliver");

    // Backpressure and FIFO order.
    clk::DomainChannel<int> full(1, {&fabric}, 2);
    check(full.push(1, 10'000'000), "first push failed");
    check(!full.push(2, 10'000'000), "full channel must reject without dropping");
    check(full.pop_visible(20'000'000).value() == 1, "FIFO order changed");
    check(full.push(2, 10'000'000), "channel did not accept after pop");

    clk::DomainChannel<int> ordered(2, {&fabric}, 2);
    check(ordered.push(1, 10'000'000) && ordered.push(2, 10'000'000), "ordered push failed");
    check(ordered.pop_visible(20'000'000).value() == 1 &&
          ordered.pop_visible(20'000'000).value() == 2, "same-time FIFO order changed");

    // CPU -> Fabric request waits for two active Fabric edges; the completion
    // waits for two active CPU edges.
    clk::ClockDomain fabric_bus("fabric_bus", 5'000'000);
    clk::ClockDomain cpu_bus("cpu_bus", 2'000'000);
    FakeBus fake;
    sim::DomainDmaBus dma(fake, 0, {&fabric_bus}, {&cpu_bus}, 4, 2);
    cpu_bus.advance(); cpu_bus.advance();
    const auto dma_tag = dma.submit(0, interconnect::fabric::Operation::Read, 0x100, 4);
    fabric_bus.advance(); dma.service_fabric(5'000'000);
    check(fake.submits == 0, "CPU request reached Fabric before two active edges");
    fabric_bus.advance(); dma.service_fabric(10'000'000);
    check(fake.submits == 1, "CPU request did not reach Fabric on the second active edge");
    fake.complete = true;
    fabric_bus.advance(); dma.service_fabric(15'000'000);
    check(fake.takes == 1, "Fabric completion was not consumed");
    cpu_bus.advance(); dma.service_receiver(6'000'000);
    check(!dma.ready(dma_tag), "CPU response became visible before two active edges");
    cpu_bus.advance(); dma.service_receiver(8'000'000);
    check(dma.ready(dma_tag), "CPU response did not become visible on the second active edge");
    check(dma.take(dma_tag).status == interconnect::fabric::Status::Success,
          "CPU response status changed");

    // A full PCIe segment must reject a post without consuming the retry payload.
    clk::ClockDomain pcie_fabric("pcie_fabric", 5'000'000);
    clk::ClockDomain pcie_domain("pcie_domain", 10'000'000);
    clk::ClockDomain pcie_device("pcie_device", 13'000'000);
    sim::PcieLink<interconnect::fabric::Result, int> pcie_link(
        pcie_fabric, pcie_domain, pcie_device, 1, 2);
    interconnect::fabric::Result first_result{
        1, 0, interconnect::fabric::Status::Success, {1, 2, 3, 4}, 4, {}, false};
    interconnect::fabric::Result second_result{
        2, 0, interconnect::fabric::Status::Success, {5, 6, 7, 8}, 4, {}, false};
    check(pcie_link.post_from_fabric(std::move(first_result), 10'000'000),
          "first PCIe result post failed");
    check(!pcie_link.post_from_fabric(std::move(second_result), 10'000'000),
          "full PCIe segment accepted a second result");
    check(second_result.data == interconnect::fabric::Bytes({5, 6, 7, 8}) &&
          second_result.transferred_bytes == 4,
          "failed PCIe post consumed the retry payload");
    pcie_domain.advance();
    pcie_link.tick(10'000'000);
    pcie_domain.advance();
    pcie_link.tick(20'000'000);
    check(pcie_link.post_from_fabric(std::move(second_result), 20'000'000),
          "PCIe retry post failed after the first result was forwarded");

    std::cout << "PASS multiclock: 100 us counts CPU=50 Fabric=20 Memory=12 PCIe=10 "
                 "NVMe=7 HDD=2 NIC=5; second-edge visibility, backpressure, pause-safe "
                 "active edges, coincident-edge registration, CPU/Fabric two-edge handoff "
                 "and PCIe retry integrity hold\n";
    return 0;
}
