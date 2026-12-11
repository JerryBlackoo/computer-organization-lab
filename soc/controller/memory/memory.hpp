#pragma once

#include "../../../dimm/dimm.hpp"
#include "../reservation/reservation_set.hpp"

#include <algorithm>
#include <functional>
#include <limits>
#include <stdexcept>
#include <utility>
#include <vector>

namespace colab::soc::controller {

// 系统物理字节地址 -> DIMM 窗口片选 -> 局部字/字节 -> Rank/Bank/行/列。
// 这是同步功能接口；PRE/ACT/READ/WRITE 顺序由现有 DIMM 下层模型执行。
class Memory {
public:
    using Address = std::uint32_t;
    using Bytes = std::vector<std::uint8_t>;

    struct Statistics {
        std::uint64_t read_requests = 0, write_requests = 0;
        std::uint64_t bytes_read = 0, bytes_written = 0;
        std::uint64_t word_reads = 0, word_writes = 0;
    };

    struct DecodedAddress {
        std::size_t local_byte_address;
        std::size_t word_address;
        std::size_t byte_in_word;
        dimm::DIMMAddress dram;
    };

    Memory() = default;
    explicit Memory(dimm::DIMM& module, Address base = 0) { map(base, module); }
    Memory(const Memory&) = delete;
    Memory& operator=(const Memory&) = delete;
    Memory(Memory&&) = delete;
    Memory& operator=(Memory&&) = delete;

    void map(Address base, dimm::DIMM& module) {
        if (module.geometry().word_bits() % 8 != 0) {
            throw std::invalid_argument("memory controller requires byte-addressable DIMM width");
        }
        const auto size = module.geometry().capacity_bytes();
        const auto address_space = std::uint64_t{std::numeric_limits<Address>::max()} + 1;
        if (size > address_space - base) throw std::out_of_range("DIMM window exceeds physical address space");
        for (const auto& item : mappings_) {
            if (std::uint64_t{base} < std::uint64_t{item.base} + item.size
                && std::uint64_t{item.base} < std::uint64_t{base} + size) {
                throw std::invalid_argument("overlapping DIMM windows");
            }
            if (item.module == &module) throw std::invalid_argument("DIMM is already mapped");
        }
        mappings_.push_back({base, size, &module});
    }

    DecodedAddress decode(Address address) const {
        const auto& mapping = locate(address, 1);
        const auto local = static_cast<std::size_t>(address - mapping.base);
        const auto bytes = mapping.module->geometry().word_bits() / 8;
        return {local, local / bytes, local % bytes, mapping.module->decode(local / bytes)};
    }

    const dimm::DIMMGeometry& geometry(Address address) const {
        return locate(address, 1).module->geometry();
    }

    // Command-level access for an external timed DRAM controller.
    std::optional<std::size_t> active_row(Address address) const {
        const auto& mapping = locate(address, 1);
        const auto target = decode(address).dram;
        return mapping.module->active_row(target.rank, target.bank);
    }
    void activate(Address address) {
        const auto& mapping = locate(address, 1);
        const auto target = decode(address).dram;
        mapping.module->activate(target.rank, target.bank, target.row);
    }
    void precharge(Address address) {
        const auto& mapping = locate(address, 1);
        const auto target = decode(address).dram;
        mapping.module->precharge(target.rank, target.bank);
    }

    Bytes read(Address address, std::size_t size) {
        if (size == 0) return {};
        const auto& mapping = locate(address, size); // 整段先验界，避免地址被低位截断而别名。
        Bytes data(size);
        const auto local = static_cast<std::size_t>(address - mapping.base);
        const auto width = mapping.module->geometry().word_bits() / 8;
        for (std::size_t done = 0; done < size;) {
            const auto offset = (local + done) % width;
            const auto count = std::min(size - done, width - offset);
            const auto word = mapping.module->read((local + done) / width);
            ++statistics_.word_reads;
            for (std::size_t i = 0; i < count; ++i) {
                data[done + i] = static_cast<std::uint8_t>(word >> ((offset + i) * 8));
            }
            done += count;
        }
        ++statistics_.read_requests;
        statistics_.bytes_read += size;
        return data;
    }

    // Non-invasive debug snapshot; unlike read(), this never issues a DRAM
    // command, alters the active row, or increments the access statistics.
    Bytes inspect(Address address, std::size_t size) const {
        if (size == 0) return {};
        const auto& mapping = locate(address, size);
        Bytes data(size);
        const auto local = static_cast<std::size_t>(address - mapping.base);
        const auto width = mapping.module->geometry().word_bits() / 8;
        for (std::size_t done = 0; done < size;) {
            const auto offset = (local + done) % width;
            const auto count = std::min(size - done, width - offset);
            const auto word = mapping.module->inspect((local + done) / width);
            for (std::size_t i = 0; i < count; ++i)
                data[done + i] = static_cast<std::uint8_t>(word >> ((offset + i) * 8));
            done += count;
        }
        return data;
    }

    void write(Address address, const Bytes& data) {
        if (data.empty()) return;
        // The guard runs before any DIMM word, reservation or statistics change,
        // so a rejected host write leaves RAM and LR/SC state untouched.
        if (write_guard_ && !write_guard_(address, data.size()))
            throw std::length_error("memory write rejected: notification capacity unavailable");
        const auto& mapping = locate(address, data.size());
        const auto local = static_cast<std::size_t>(address - mapping.base);
        const auto width = mapping.module->geometry().word_bits() / 8;
        for (std::size_t done = 0; done < data.size();) {
            const auto offset = (local + done) % width;
            const auto count = std::min(data.size() - done, width - offset);
            const auto word_address = (local + done) / width;
            dimm::Word word = 0;
            if (offset != 0 || count != width) { // 只有部分字写入才需要读改写。
                word = mapping.module->read(word_address);
                ++statistics_.word_reads;
            }
            for (std::size_t i = 0; i < count; ++i) {
                const auto shift = (offset + i) * 8;
                word = (word & ~(dimm::Word{0xFF} << shift)) | (dimm::Word{data[done + i]} << shift);
            }
            mapping.module->write(word_address, word);
            ++statistics_.word_writes;
            done += count;
        }
        ++statistics_.write_requests;
        statistics_.bytes_written += data.size();
        reservations_.observe_write(address, data.size());
        if (write_observer_) write_observer_(address, data);
    }

    // 外层接写穿 Cache 的总线写监听；通知发生在物理数据提交后，包含 DMA 与宿主写入。
    void set_write_observer(std::function<void(Address, const Bytes&)> observer) {
        write_observer_ = std::move(observer);
    }

    // Pre-flight check for writes that must reserve downstream notification
    // capacity before storage commits. Returning false rejects the whole write.
    void set_write_guard(std::function<bool(Address, std::size_t)> guard) {
        write_guard_ = std::move(guard);
    }

    std::function<Bytes(Address, std::size_t)> reader() {
        return [this](Address address, std::size_t size) { return read(address, size); };
    }
    std::function<void(Address, const Bytes&)> writer() {
        return [this](Address address, const Bytes& data) { write(address, data); };
    }
    const Statistics& statistics() const { return statistics_; }
    ReservationSet& reservations() { return reservations_; }
    const ReservationSet& reservations() const { return reservations_; }

private:
    struct Mapping { Address base; std::size_t size; dimm::DIMM* module; };

    const Mapping& locate(Address address, std::size_t size) const {
        for (const auto& item : mappings_) {
            if (address < item.base) continue;
            const auto local = std::uint64_t{address} - item.base;
            if (local < item.size && size <= item.size - local) return item;
        }
        throw std::out_of_range("physical transfer is outside a mapped DIMM window");
    }

    std::vector<Mapping> mappings_;
    Statistics statistics_;
    ReservationSet reservations_;
    std::function<void(Address, const Bytes&)> write_observer_;
    std::function<bool(Address, std::size_t)> write_guard_;
};

} // namespace colab::soc::controller
