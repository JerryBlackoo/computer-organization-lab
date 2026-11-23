#include "../soc/soc.hpp"
#include "../soc/shared/mmu/page_table_port/page_table_port.hpp"
#include "rv32_test_support.hpp"

#include <array>
#include <iostream>

namespace r = rv32_test;
namespace common = colab::devices::common;
namespace fabric = colab::interconnect::fabric;
using namespace colab;

static constexpr std::uint32_t lock_address = 0x100;
static constexpr std::uint32_t parked = 0x00000063; // beq x0, x0, 0

static void require(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

static void local_lrsc(const SoCConfig& config) {
    r::CPU cpu({r::sc_w(3, 1, 2), r::lr_w(4, 1), r::sc_w(5, 6, 2, 1), r::sc_w(7, 1, 2),
        r::lr_w(0, 1), r::beq(0, 0, 8), r::sc_w(9, 1, 8), r::sc_w(0, 1, 2),
        r::lr_w(10, 1), r::sc_w(11, 1, 2, 3), r::sc_w(12, 1, 2), parked},
        config.cpu_mode, 128, {}, config.cpu_execution, config.pipeline);
    cpu.set_register(1, lock_address);
    cpu.set_register(2, 55);
    cpu.set_register(6, lock_address + 32);
    cpu.set_register(8, 99);
    cpu.set_register(9, 29);
    cpu.set_memory(lock_address, 7);
    cpu.run_instructions(6);
    const auto& regs = cpu.registers();
    require(regs.read(3) == 1 && regs.read(4) == 7 && regs.read(5) == 1 && regs.read(7) == 1,
        "SC without a matching reservation or with a consumed reservation did not fail");
    require(cpu.memory().read(lock_address) == 7 && cpu.memory().read(lock_address + 32) == 0 && regs.read(9) == 29,
        "failed or squashed SC had an architectural effect");
    const auto discarded = cpu.step_instruction();
    require(!discarded.register_write && discarded.memory_write && cpu.memory().read(lock_address) == 55,
        "LR/SC with rd=x0 lost its memory effect");
    cpu.step_instruction();
    const auto successful = cpu.step_instruction();
    const auto failed = cpu.step_instruction();
    require(regs.read(10) == 55 && regs.read(11) == 0 && regs.read(12) == 1 &&
        successful.memory_write && !failed.memory_write, "incorrect SC status or retirement trace");
}

static void trap_clears_reservation(const SoCConfig& config) {
    r::CPU cpu({r::lr_w(4, 1), 0x00000073, r::sc_w(3, 1, 2), parked, parked, parked, parked, parked,
        r::sc_w(21, 1, 2), 0x34102a73, r::i(20, 20, 4), 0x341a1073, r::lr_w(22, 1), 0x30200073},
        config.cpu_mode, 128, {}, config.cpu_execution, config.pipeline, soc::core::FaultHandling::MachineTrap);
    cpu.interrupts().write(0x305, 32);
    cpu.set_register(1, lock_address);
    cpu.set_register(2, 55);
    cpu.set_memory(lock_address, 7);
    cpu.run_instructions(8);
    require(cpu.interrupts().exceptions() == 1 && cpu.registers().read(21) == 1 && cpu.registers().read(22) == 7 &&
        cpu.registers().read(3) == 1 && cpu.memory().read(lock_address) == 7,
        "reservation survived trap entry or MRET");
}

static void drain(Interconnect& bus) {
    for (unsigned tick = 0; tick < 1000 && !bus.idle(); ++tick) bus.tick();
    require(bus.idle(), "atomic bus request did not complete");
}

static void bus_reservations(fabric::Timing timing) {
    const auto geometry = SoCConfig{}.memory;
    dimm::DIMM dimm(geometry);
    soc::controller::Memory memory(dimm);
    soc::controller::IOMMU iommu;
    Interconnect bus(iommu, {timing, 2, 8});
    using Op = common::BusOperation;
    constexpr unsigned second_cpu = 4, dma = 1;
    bus.register_cpu_master(second_cpu);
    bus.map_memory(0, geometry.capacity_bytes(), memory);
    const auto lr = [&](unsigned master) { return bus.submit(master, Op::LoadReserved, lock_address, 4); };
    const auto sc = [&](unsigned master, unsigned value) {
        return bus.submit(master, Op::StoreConditional, lock_address, 4, common::word_bytes(value));
    };
    const auto first_read = lr(0), second_read = lr(second_cpu);
    drain(bus);
    require(common::load32(bus.take(first_read).data) == 0 && common::load32(bus.take(second_read).data) == 0,
        "both harts did not observe a free lock");
    memory.write(lock_address + 32, {1}); // Outside both reservations.
    const auto first_sc = sc(0, 11), second_sc = sc(second_cpu, 22);
    drain(bus);
    const auto first = bus.take(first_sc), second = bus.take(second_sc);
    require(first.status == fabric::Status::Success && second.status == fabric::Status::Success &&
        first.conditional_store && second.conditional_store && *first.conditional_store != *second.conditional_store,
        "two SC requests against the same snapshot did not produce a single winner");
    const auto winner = *first.conditional_store ? 11u : 22u;
    require(first.transferred_bytes + second.transferred_bytes == 4 &&
        common::load32(memory.inspect(lock_address, 4)) == winner && !memory.reservations().armed_count(),
        "failed SC wrote RAM or left a live reservation");

    const auto reserved = lr(0);
    drain(bus);
    bus.take(reserved);
    constexpr std::uint64_t dma_alias = 0x100000000ull;
    iommu.map({dma, dma_alias, lock_address + 4, 4, false, true});
    iommu.enable();
    const auto write = bus.submit(dma, Op::Write, dma_alias, 1, {0}); // Same value, adjacent word.
    drain(bus);
    require(bus.take(write).status == fabric::Status::Success, "DMA write failed");
    const auto after_dma = sc(0, 33);
    drain(bus);
    require(bus.take(after_dma).conditional_store == false, "DMA write through IOMMU did not invalidate granule");

    if (timing == fabric::Timing::Split) {
        const auto latest = lr(0);
        drain(bus);
        bus.take(latest);
        const auto pending = sc(0, 44);
        for (unsigned tick = 0; tick < 10 && bus.fabric().last_tick().phase != fabric::Phase::Response; ++tick)
            bus.tick();
        const auto& trace = bus.fabric().last_tick();
        require(trace.tag == pending && trace.phase == fabric::Phase::Response && memory.reservations().armed(0),
            "SC consumed the reservation before the data beat");
        memory.write(lock_address + 8, {1});
        drain(bus);
        require(bus.take(pending).conditional_store == false && common::load32(memory.inspect(lock_address, 4)) == winner,
            "SC failed to recheck after a write between response and data phases");
    }
}

static void dual_hart_spinlock(SoCConfig config) {
    constexpr int iterations = 24, counter = 0x140;
    constexpr std::uint32_t acquire_sc_pc = 28, critical_load_pc = 36, critical_store_pc = 44, done_pc = 64;
    const auto bne = [](unsigned rs, int offset) { return r::beq(rs, 0, offset) | 0x1000u; };
    config.hart_count = 2;
    SoC system({0xf1402573, r::i(1, 0, lock_address), r::i(2, 0, 1), r::i(7, 0, iterations),
        r::i(8, 0, counter, true), r::lr_w(3, 1), bne(3, -4), r::sc_w(4, 1, 2), bne(4, -12),
        r::i(5, 0, counter, true), r::i(5, 5, 1), r::sw(5, 0, counter),
        0x0310000f, r::sw(0, 1, 0), r::i(7, 7, -1), bne(7, -40), parked}, config);
    std::array<std::uint64_t, 2> retired{};
    std::array<unsigned, 2> acquired{};
    std::optional<unsigned> critical_owner;
    for (unsigned tick = 0; tick < 50000; ++tick) {
        system.tick();
        for (unsigned hart = 0; hart < system.hart_count(); ++hart) {
            const auto& last = system.cpu(hart).last_retirement();
            if (!last || last->instruction_number == retired[hart]) continue;
            retired[hart] = last->instruction_number;
            if (last->pc == acquire_sc_pc && last->memory_write) ++acquired[hart];
            if (last->pc == critical_load_pc) {
                require(!critical_owner, "both harts entered the counter's critical section");
                critical_owner = hart;
            }
            if (last->pc == critical_store_pc) {
                require(critical_owner == hart, "hart committed a counter update outside its critical section");
                critical_owner.reset();
            }
        }
        if (system.cpu(0).pc() == done_pc && system.cpu(1).pc() == done_pc) break;
    }
    require(!critical_owner && acquired[0] == iterations && acquired[1] == iterations &&
        system.cpu(0).pc() == done_pc && system.cpu(1).pc() == done_pc &&
        system.cpu(0).registers().read(10) == 0 && system.cpu(1).registers().read(10) == 1 &&
        common::load32(system.memory().inspect(counter, 4)) == 2 * iterations &&
        common::load32(system.memory().inspect(lock_address, 4)) == 0,
        "two-hart spinlock did not preserve every counter update");
}

static void physical_aliases() {
    using namespace soc::core::mmu;
    SoC system({r::lr_w(3, 1), r::sc_w(4, 6, 2), r::sc_w(5, 7, 2), parked});
    auto& cpu = system.cpu();
    cpu.set_register(1, 0x1000); cpu.set_register(6, 0x3000); cpu.set_register(7, 0x4000); cpu.set_register(2, 42);
    PageTablePort table(system.memory().reader(), system.memory().writer());
    PageTableEntry entry{2, true, {true, true, false, true}, true, true, 0};
    table.writer()(0x8008, entry); table.writer()(0x8018, entry);
    entry.permissions.writable = false;
    table.writer()(0x8020, entry);
    cpu.mmu().enable_paging(0x8000, table.reader(), table.writer());
    bool denied = false;
    try { for (unsigned tick = 0; tick < 1000; ++tick) system.tick(); }
    catch (const TranslationFault& fault) { denied = fault.reason() == FaultReason::WriteDenied; }
    require(denied && cpu.completed_instructions() == 2 && cpu.registers().read(4) == 0 &&
        common::load32(system.memory().inspect(0x2000, 4)) == 42,
        "SC used virtual reservation identity or skipped permission checks without a reservation");
}

static void faulting_accesses() {
    for (bool store : {false, true}) for (bool misaligned : {false, true}) {
        SoC system({store ? r::sc_w(3, 1, 2) : r::lr_w(3, 1), parked});
        const auto address = misaligned ? lock_address + 2 : SoC::HddBase;
        const auto expected = store ? (misaligned ? r::Cause::StoreAddressMisaligned : r::Cause::StoreAccessFault) :
            (misaligned ? r::Cause::LoadAddressMisaligned : r::Cause::LoadAccessFault);
        system.cpu().set_register(1, address);
        bool correct_fault = false;
        try { for (unsigned tick = 0; tick < 100; ++tick) system.tick(); }
        catch (const r::Fault& fault) {
            correct_fault = fault.cause() == expected && fault.pc() == 0 && fault.value() == address;
        }
        require(correct_fault && !system.cpu().completed_instructions() && !system.bus().fabric().statistics().completed,
            "faulting LR/SC submitted a device transaction or retired");
    }
}

static void interrupt_during_sc() {
    std::vector<std::uint32_t> program(9, parked);
    program[0] = r::lr_w(3, 1);
    program[1] = r::sc_w(4, 1, 2);
    SoC system(std::move(program));
    auto& cpu = system.cpu();
    cpu.set_register(1, lock_address);
    cpu.set_register(2, 55);
    cpu.set_register(4, 99);
    auto& interrupts = cpu.interrupts();
    using Irq = soc::core::InterruptSystem;
    interrupts.write(0x305, 32);
    interrupts.write(0x304, Irq::MTIE);
    interrupts.write(0x300, Irq::MPP | Irq::MIE);
    const auto sc_in_flight = [&] { return cpu.pipeline().ex_mem().pc == 4 && cpu.pipeline().ex_mem().request; };
    for (unsigned tick = 0; tick < 100 && !sc_in_flight(); ++tick) system.tick();
    require(sc_in_flight() && cpu.registers().read(4) == 99, "SC had no outstanding phase to interrupt");
    interrupts.set_timer(true);
    for (unsigned tick = 0; tick < 100 && !interrupts.entries(); ++tick) system.tick();
    require(interrupts.entries() == 1 && interrupts.read(0x341) == 8 && cpu.pc() == 32 &&
        cpu.completed_instructions() == 2 && cpu.registers().read(4) == 0 &&
        system.memory().statistics().write_requests == 1 && common::load32(system.memory().inspect(lock_address, 4)) == 55,
        "interrupt did not drain and retire the in-flight SC exactly once");
}

int main() {
    std::array<SoCConfig, 5> configs{};
    configs[1].pipeline.forwarding = false;
    for (unsigned n = 2; n < configs.size(); ++n) configs[n].cpu_execution = r::CPU::Execution::MultiCycle;
    configs[3].cpu_mode = r::Mode::Microprogrammed;
    configs[4].cpu_mode = r::Mode::VerticalMicroprogrammed;
    for (auto config : configs) {
        local_lrsc(config);
        trap_clears_reservation(config);
        dual_hart_spinlock(config);
    }
    for (auto timing : {fabric::Timing::Synchronous, fabric::Timing::Asynchronous,
                       fabric::Timing::SemiSynchronous, fabric::Timing::Split}) bus_reservations(timing);
    for (auto mode : {DramScheduleMode::LegacySingleIssue, DramScheduleMode::InterleavedPipeline}) {
        SoCConfig config;
        config.dram_mode = mode;
        config.interleaved_dram.ta = config.memory.rank.dram_chip.banks * config.interleaved_dram.t_bus;
        dual_hart_spinlock(config);
    }
    physical_aliases();
    faulting_accesses();
    interrupt_during_sc();
    std::cout << "PASS RV32 LR/SC: five CPU configurations, two-hart spinlock, four fabric timings, timed DRAM, DMA, aliases and precise traps\n";
}
