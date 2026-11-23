#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <stdexcept>

namespace colab::soc::controller {

// LL/SC 的独占监视器（reservation set），对应教材“保留集”的硬件部分。
//
// 本模型的 Zalrsc 保留规则：
//   1. lr（Load-Reserved）成功读到数据后，才为该 master 登记一条保留；
//      同一 master 只保留一条，后一次 lr 覆盖前一次。
//   2. 任何一次真正提交的写，都作废所有与它字节范围重叠的保留——包括写者自己的。
//      这就是“虚假失败”的来源：粒度是整个 granule，而不是被写的那个字。
//   3. sc（Store-Conditional）必须原子地“检查 + 清除 + 写”：
//      检查与写之间不允许插入任何其他 master 的访问，否则锁是假的。
//
// 默认粒度为 32 B，与默认 Cache 行长一致。同一粒度内的相邻字写入也会使保留失效。
class ReservationSet {
public:
    using Master = std::uint32_t;
    using Address = std::uint32_t;

    explicit ReservationSet(unsigned granule_bytes = 32) {
        if (!granule_bytes || (granule_bytes & (granule_bytes - 1)))
            throw std::invalid_argument("reservation granule must be a power of two");
        granule_bytes_ = granule_bytes;
    }

    unsigned granule_bytes() const { return granule_bytes_; }

    // lr 成功后登记；地址所在 granule 整体受保护。
    void reserve(Master master, Address address) {
        slots_[master] = Slot{granule_base(address), granule_bytes_};
        ++reservations_;
    }

    // 上下文切换、中断返回、显式放弃时清除。
    void clear(Master master) { slots_.erase(master); }
    void clear_all() { slots_.clear(); }

    bool armed(Master master) const { return slots_.count(master) != 0; }

    // 只查询，不改变状态。
    bool valid(Master master, Address address) const {
        const auto found = slots_.find(master);
        if (found == slots_.end()) return false;
        return overlaps(found->second.base, found->second.bytes, address, 1);
    }

    // 每次 SC 都消耗旧保留。调用方必须在同一数据拍内执行获准的写入。
    bool commit(Master master, Address address) {
        const bool permitted = valid(master, address);
        clear(master);
        if (permitted) ++commits_;
        return permitted;
    }

    // 每次真实写入提交后调用，作废所有与写入范围重叠的保留。
    void observe_write(Address address, std::size_t bytes) {
        if (!bytes) return;
        for (auto it = slots_.begin(); it != slots_.end();) {
            if (overlaps(it->second.base, it->second.bytes, address, bytes)) {
                it = slots_.erase(it);
                ++invalidations_;
            } else {
                ++it;
            }
        }
    }

    std::size_t armed_count() const { return slots_.size(); }
    std::uint64_t reservations() const { return reservations_; }
    std::uint64_t invalidations() const { return invalidations_; }
    std::uint64_t commits() const { return commits_; }

private:
    struct Slot {
        Address base;
        unsigned bytes;
    };

    Address granule_base(Address address) const {
        return address & ~Address(granule_bytes_ - 1);
    }
    static bool overlaps(Address a, std::size_t an, Address b, std::size_t bn) {
        return std::uint64_t(a) < std::uint64_t(b) + bn && std::uint64_t(b) < std::uint64_t(a) + an;
    }

    unsigned granule_bytes_ = 32;
    std::map<Master, Slot> slots_;
    std::uint64_t reservations_ = 0, invalidations_ = 0, commits_ = 0;
};

} // namespace colab::soc::controller
