#pragma once

#include "clock/clock_domain.hpp"
#include "clock/domain_channel.hpp"

#include <cstddef>
#include <optional>
#include <utility>
#include <vector>

namespace colab::simulation {

// Store-and-forward PCIe crossing. Two independent directions share one PCIe
// domain:
//   fabric_to_device: fabric -> [fabric_to_pcie] -> [pcie_to_device] -> device
//   device_to_fabric: device -> [device_to_pcie] -> [pcie_to_fabric] -> fabric
// Each PCIe edge drains the visible source queue and forwards it to the next
// segment. The final hop still requires two active destination-domain edges.
template<class FabricToDevice, class DeviceToFabric>
class PcieLink {
public:
    using Time = clock::Time;

    PcieLink(const clock::ClockDomain& fabric, const clock::ClockDomain& pcie,
             const clock::ClockDomain& device, std::size_t depth = 16,
             unsigned synchronizer_stages = 2)
        : fabric_to_pcie_(depth, {&pcie}, synchronizer_stages, true),
          pcie_to_device_(depth, {&device}, synchronizer_stages, true),
          device_to_pcie_(depth, {&pcie}, synchronizer_stages, true),
          pcie_to_fabric_(depth, {&fabric}, synchronizer_stages, true) {}

    // The caller's message is moved only after the source queue has confirmed
// capacity. A failed post leaves the retry payload intact.
    bool post_from_fabric(FabricToDevice&& message, Time now) {
        if (!fabric_to_pcie_.has_space()) return false;
        return fabric_to_pcie_.push(std::move(message), now);
    }
    bool post_from_device(DeviceToFabric&& message, Time now) {
        if (!device_to_pcie_.has_space()) return false;
        return device_to_pcie_.push(std::move(message), now);
    }
    std::optional<FabricToDevice> take_for_device(Time now) {
        return pcie_to_device_.pop_visible(now);
    }
    std::optional<DeviceToFabric> take_for_fabric(Time now) {
        return pcie_to_fabric_.pop_visible(now);
    }

    // Called on the PCIe edge after its active counter has advanced.
    void tick(Time now) {
        while (fabric_to_pcie_.front_visible(now)) {
            if (pcie_to_device_.size() >= pcie_to_device_.capacity()) break;
            pcie_to_device_.push(fabric_to_pcie_.pop_front(), now);
        }
        while (device_to_pcie_.front_visible(now)) {
            if (pcie_to_fabric_.size() >= pcie_to_fabric_.capacity()) break;
            pcie_to_fabric_.push(device_to_pcie_.pop_front(), now);
        }
    }

    void reset() {
        fabric_to_pcie_.clear();
        pcie_to_device_.clear();
        device_to_pcie_.clear();
        pcie_to_fabric_.clear();
    }

private:
    clock::DomainChannel<FabricToDevice> fabric_to_pcie_, pcie_to_device_;
    clock::DomainChannel<DeviceToFabric> device_to_pcie_, pcie_to_fabric_;
};

} // namespace colab::simulation