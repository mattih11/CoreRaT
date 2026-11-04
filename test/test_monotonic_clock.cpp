#include <corerat/platform/monotonic_clock.hpp>

#if defined(CORERAT_PLATFORM_STD)
#include <corerat/platform/timestamp.hpp>
#endif

#include <cstdio>
#include <cstdlib>
#include <type_traits>

namespace {
int failures = 0, reads = 0, native_error = 0, posix_calls = 0;
timespec value{.tv_sec = 12, .tv_nsec = 345'678'901};
#if defined(CORERAT_PLATFORM_EVL)
bool attached = true;
constexpr auto domain = corerat::ClockDomain::EvlMonotonic;
#else
constexpr auto domain = corerat::ClockDomain::LinuxMonotonic;
#endif

void check(bool valid, const char* message) {
    if (!valid) { std::fprintf(stderr, "FAIL: %s\n", message); ++failures; }
}

void expect(uint64_t timestamp) {
    const auto result = corerat::read_monotonic();
    check(result && result.error == corerat::ClockError::None && result.native_error == 0
        && result.timestamp_ns == timestamp && result.domain == domain, "checked value and domain");
}

void expect_error(corerat::ClockError error, int native) {
    const auto result = corerat::read_monotonic();
    check(!result && result.error == error && result.native_error == native
        && result.timestamp_ns == 0 && result.domain == domain, "explicit error with no usable timestamp");
}
}

extern "C" int __wrap_clock_gettime(clockid_t clock, timespec* stamp) {
    ++posix_calls;
#if defined(CORERAT_PLATFORM_EVL)
    (void)clock;
    (void)stamp;
    check(false, "EVL must never call POSIX clock fallback");
    errno = EIO;
    return -1;
#else
    check(clock == CLOCK_MONOTONIC, "only CLOCK_MONOTONIC is selected");
    ++reads;
    *stamp = value;
    if (native_error) { errno = native_error; return -1; }
    return 0;
#endif
}

#if defined(CORERAT_PLATFORM_EVL)
extern "C" int __wrap_evl_get_self() { return attached ? 10 : -1; }
extern "C" int __wrap_evl_read_clock(int clock, timespec* stamp) {
    check(clock == EVL_CLOCK_MONOTONIC, "only EVL_CLOCK_MONOTONIC is selected");
    ++reads;
    *stamp = value;
    errno = EBUSY; // The EVL result, not stale errno, supplies the normalized error.
    return -native_error;
}
#endif

int main() {
    using namespace corerat;
    static_assert(noexcept(read_monotonic()));
    static_assert(std::is_same_v<decltype(MonotonicReadResult::timestamp_ns), uint64_t>);
    expect(12'345'678'901ULL);
    native_error = EINTR;
    expect_error(ClockError::Native, EINTR);
    native_error = EIO;
    expect_error(ClockError::Native, EIO);
    native_error = 0;
    value = {.tv_sec = -1, .tv_nsec = 0};
    expect_error(ClockError::InvalidValue, EINVAL);
    value = {.tv_sec = 1, .tv_nsec = -1};
    expect_error(ClockError::InvalidValue, EINVAL);
    value = {.tv_sec = 1, .tv_nsec = 1'000'000'000};
    expect_error(ClockError::InvalidValue, EINVAL);
    value.tv_nsec = std::numeric_limits<long>::max();
    expect_error(ClockError::InvalidValue, EINVAL);
    value = {};
    expect(0);
    value.tv_nsec = 1;
    expect(1);
    value = {.tv_sec = 0, .tv_nsec = 999'999'999};
    expect(999'999'999);
    constexpr auto maximum = std::numeric_limits<uint64_t>::max();
    constexpr uint64_t scale = 1'000'000'000;
    if constexpr (std::in_range<time_t>(maximum / scale)) {
        value = {.tv_sec = static_cast<time_t>(maximum / scale),
                 .tv_nsec = static_cast<long>(maximum % scale)};
        expect(maximum);
        ++value.tv_nsec;
        expect_error(ClockError::Overflow, EOVERFLOW);
        ++value.tv_sec;
        value.tv_nsec = 0;
        expect_error(ClockError::Overflow, EOVERFLOW);
    } else {
        value = {.tv_sec = std::numeric_limits<time_t>::max(), .tv_nsec = 999'999'999};
        expect(static_cast<uint64_t>(value.tv_sec) * scale + 999'999'999);
    }
#if defined(CORERAT_PLATFORM_EVL)
    const int count = reads;
    attached = false;
    expect_error(ClockError::NotAttached, EPERM);
    check(reads == count && posix_calls == 0, "unattached read is rejected before native or POSIX call");
    attached = true;
    value = {};
    expect(0);
    std::puts("EVL wrapped clock contract only; no OOB runtime pass");
#else
    value = {.tv_sec = 12, .tv_nsec = 345'678'901};
    for (const auto source : {Time::ClockSource::SYSTEM_CLOCK, Time::ClockSource::STEADY_CLOCK,
             Time::ClockSource::HIGH_RES_CLOCK, Time::ClockSource::REALTIME_CLOCK,
             Time::ClockSource::MONOTONIC_CLOCK}) {
        Time::set_clock_source(source);
        expect(12'345'678'901ULL);
    }
    Time::set_clock_source(Time::ClockSource::STEADY_CLOCK);
    check(posix_calls == reads, "no alternate clock path");
#endif
    return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
