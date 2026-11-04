/**
 * @file monotonic_clock.hpp
 * @brief Checked local monotonic timestamps, independent of Time's selectable clock.
 */
#pragma once

#include <corerat/platform/platform.hpp>

#include <cerrno>
#include <cstdint>
#include <ctime>
#include <limits>
#include <utility>

#if defined(CORERAT_PLATFORM_EVL)
#include <evl/clock.h>
#include <evl/thread.h>
#endif

namespace corerat {

enum class ClockDomain { LinuxMonotonic, EvlMonotonic };
enum class ClockError { None, Native, NotAttached, InvalidValue, Overflow };

/** @brief Checked clock result. On any failure timestamp_ns is zero and unusable. */
struct MonotonicReadResult {
    ClockError error{ClockError::None};
    int native_error{0};
    uint64_t timestamp_ns{0};
    ClockDomain domain{
#if defined(CORERAT_PLATFORM_EVL)
        ClockDomain::EvlMonotonic
#else
        ClockDomain::LinuxMonotonic
#endif
    };

    explicit operator bool() const noexcept { return error == ClockError::None; }
};

/**
 * @brief Read CLOCK_MONOTONIC (STD) or EVL_CLOCK_MONOTONIC (EVL), without fallback.
 * @return Nanoseconds in [0, UINT64_MAX], limited also by the native time_t range.
 * Zero is valid on success; always check the result, not timestamp_ns != 0.
 *
 * @note native_error is positive errno: native read error, EPERM for NotAttached,
 * EINVAL for malformed timespec, EOVERFLOW for an unrepresentable timestamp.
 * Domain identifies a local clock, not a shared epoch or synchronization accuracy.
 * No allocation, logging, locking, initialization, stage switch or retry is added.
 *
 * @note EVL requires successful attachment of the calling thread, in either
 * stage. Attachment initializes libevl and primes its built-in clock vDSO path;
 * this guard avoids libevl r56's pre-initialization POSIX fallback. Attach
 * in-band before the real-time loop; this function never attaches or initializes.
 * Normal initialized libevl/vDSO operation is required, not Valgrind's fallback
 * mode. Resolve dynamic symbols and prefault memory before OOB use.
 */
[[nodiscard]] inline MonotonicReadResult read_monotonic() noexcept {
    timespec stamp{};
#if defined(CORERAT_PLATFORM_EVL)
    if (evl_get_self() < 0) return {.error = ClockError::NotAttached, .native_error = EPERM};
    const int error = evl_read_clock(EVL_CLOCK_MONOTONIC, &stamp);
    if (error != 0) return {.error = ClockError::Native, .native_error = -error};
#else
    if (::clock_gettime(CLOCK_MONOTONIC, &stamp) != 0) {
        return {.error = ClockError::Native, .native_error = errno};
    }
#endif
    if (stamp.tv_sec < 0 || stamp.tv_nsec < 0 || stamp.tv_nsec >= 1'000'000'000) {
        return {.error = ClockError::InvalidValue, .native_error = EINVAL};
    }
    constexpr uint64_t scale = 1'000'000'000;
    constexpr auto maximum = std::numeric_limits<uint64_t>::max();
    const auto nanos = static_cast<uint64_t>(stamp.tv_nsec);
    if (!std::in_range<uint64_t>(stamp.tv_sec)
        || static_cast<uint64_t>(stamp.tv_sec) > (maximum - nanos) / scale) {
        return {.error = ClockError::Overflow, .native_error = EOVERFLOW};
    }
    return {.timestamp_ns = static_cast<uint64_t>(stamp.tv_sec) * scale + nanos};
}

} // namespace corerat
