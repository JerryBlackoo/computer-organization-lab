#pragma once

#include <systemc>
#include <algorithm>
#include <cstdint>
#include <limits>
#include <stdexcept>

namespace colab::simulation::systemc {

// Convert between the host's sc_time resolution and the platform's integer
// picosecond timeline. `sc_time::value()` counts resolution units, so scaling
// it by an integer factor keeps long runs free of floating-point drift.
//
// The resolution itself is probed once at startup; it is normally a power of
// ten, and resolutions below one picosecond are represented in femtoseconds.
inline std::uint64_t resolution_fs() {
    static const std::uint64_t fs = [] {
        const auto seconds = sc_core::sc_get_time_resolution().to_seconds();
        const auto rounded = static_cast<std::uint64_t>(seconds * 1.0e15 + 0.5);
        return rounded ? rounded : 1;
    }();
    return fs;
}

inline std::uint64_t time_ps(const sc_core::sc_time& time) {
    const auto fs = resolution_fs();
    const auto value = time.value();
    if (fs >= 1000) {
        // Reduce before multiplying: the 1 ps resolution factor is one, so
        // even a timestamp near the end of the uint64 ps range is safe.
        const auto factor = fs / 1000;
        if (value > std::numeric_limits<std::uint64_t>::max() / factor)
            throw std::overflow_error("SystemC time exceeds the picosecond timeline");
        return value * factor;
    }
    return value / (1000 / fs);
}

inline std::uint64_t sc_now_ps() {
    return time_ps(sc_core::sc_time_stamp());
}

inline sc_core::sc_time time_from_ps(std::uint64_t ps) {
    const auto fs = resolution_fs();
    if (fs >= 1000) {
        const auto unit_ps = fs / 1000;
        if (ps > std::numeric_limits<std::uint64_t>::max() - unit_ps / 2)
            throw std::overflow_error("picosecond timeline exceeds the SystemC time range");
        return sc_core::sc_time::from_value((ps + unit_ps / 2) / unit_ps);
    }
    const auto factor = 1000 / fs;
    if (ps > std::numeric_limits<std::uint64_t>::max() / factor)
        throw std::overflow_error("picosecond timeline exceeds the SystemC time range");
    return sc_core::sc_time::from_value(ps * factor);
}

inline std::uint64_t resolution_ps() {
    const auto fs = resolution_fs();
    return fs >= 1000 ? fs / 1000 : 1;
}

inline sc_core::sc_time model_time_limit() {
    const auto model_ticks = std::numeric_limits<std::uint64_t>::max() / resolution_ps();
    return sc_core::sc_time::from_value(std::min<std::uint64_t>(model_ticks, sc_core::sc_max_time().value()));
}

inline sc_core::sc_time checked_deadline(sc_core::sc_time start, sc_core::sc_time interval,
                                        std::uint64_t count = 1) {
    const auto limit = model_time_limit().value();
    if (start.value() > limit || (count && interval.value() > (limit - start.value()) / count))
        throw std::overflow_error("platform deadline exceeds the simulation time range");
    return sc_core::sc_time::from_value(start.value() + interval.value() * count);
}

} // namespace colab::simulation::systemc
