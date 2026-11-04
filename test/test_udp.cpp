#include <corerat/platform/udp.hpp>

#include <array>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <tuple>
#include <type_traits>

#if defined(CORERAT_PLATFORM_STD)
#include <corerat/platform/timestamp.hpp>
#include <csignal>
#include <sys/time.h>
#endif

namespace {
int failures = 0;
void check(bool valid, const char* message) {
    if (!valid) {
        std::fprintf(stderr, "FAIL: %s\n", message);
        ++failures;
    }
}
#if defined(CORERAT_PLATFORM_STD)
volatile std::sig_atomic_t interrupted = 0;
int route_error = 0;
int clock_error = 0;
bool synthetic_clock = false;
timespec clock_value{};
void interrupt(int) { interrupted = 1; }
#endif
}

#if defined(CORERAT_PLATFORM_STD)
extern "C" int __real_connect(int, const sockaddr*, socklen_t);
extern "C" int __real_clock_gettime(clockid_t, timespec*);
extern "C" int __wrap_clock_gettime(clockid_t clock, timespec* stamp) {
    if (clock == CLOCK_MONOTONIC && (synthetic_clock || clock_error != 0)) {
        *stamp = clock_value;
        if (clock_error != 0) { errno = clock_error; return -1; }
        return 0;
    }
    return __real_clock_gettime(clock, stamp);
}
extern "C" int __wrap_connect(int fd, const sockaddr* address, socklen_t length) {
    if (route_error != 0) { errno = route_error; return -1; }
    return __real_connect(fd, address, length);
}
#endif

int main() {
    using namespace corerat;
    check(!UdpEndpoint::parse("localhost", 10), "no DNS");
    check(!UdpEndpoint::parse("127.0.0.256", 10), "invalid IPv4");
    check(!UdpEndpoint::parse(std::string_view{"127.0.0.1\0x", 11}, 10), "embedded NUL");
    const auto loopback = UdpEndpoint::parse("127.0.0.1", 0);
    check(loopback && loopback->address == std::array<uint8_t, 4>{127, 0, 0, 1}, "numeric address");
    UdpSocket sender, receiver;
    std::array<std::byte, 32> data{}, output{};
    data[0] = std::byte{0x42};
    check(sender.send_to(data, {}).error == UdpError::NotOpen, "send closed");
    check(receiver.receive(output).error == UdpError::NotOpen, "receive closed");
    check(sender.prepare_peer({}).error == UdpError::NotOpen, "prepare closed");
    check(sender.open({.max_datagram_bytes = 0}).error == UdpError::InvalidArgument, "zero limit rejected");
    check(sender.open({.max_datagram_bytes = 65508}).error == UdpError::InvalidArgument, "UDP maximum");
    check(sender.open({.interface_name = "interface-name-too-long"}).error == UdpError::InvalidArgument,
        "interface bound");
#if defined(CORERAT_PLATFORM_EVL)
    const auto unavailable = sender.open({});
    check(unavailable.error == UdpError::BackendUnavailable, "EVL requires explicit port; no POSIX fallback");
    check(!sender.is_open(), "failed setup leaves socket closed");
    if (failures) return EXIT_FAILURE;
    std::fprintf(stderr, "EVL OOB network runtime requires configured interfaces and peers; use udp_probe\n");
    return 77;
#else
    check(static_cast<bool>(sender.open({.local = *loopback})), "open sender");
    check(static_cast<bool>(receiver.open({.local = *loopback})), "open receiver");
    check(sender.local_endpoint().port != 0 && receiver.local_endpoint().port != 0, "ephemeral ports");
    check(!sender.capabilities().oob_socket && !sender.capabilities().oob_driver
        && !sender.capabilities().hardware_timestamps && sender.capabilities().empty_datagrams,
        "honest STD capabilities");
    const auto peer = receiver.local_endpoint();
    check(sender.open({}).error == UdpError::AlreadyOpen, "no implicit reopen");
    UdpSocket conflict;
    const auto duplicate = conflict.open({.local = peer});
    check(duplicate.error == UdpError::System && duplicate.native_error == EADDRINUSE
        && !conflict.is_open(), "bind conflict");
    check(sender.send_to(data, peer).error == UdpError::PeerNotPrepared, "explicit peer preparation");
    check(sender.prepare_peer({.address = {224, 0, 0, 1}, .port = 10}).error == UdpError::InvalidArgument,
        "unicast only");
    check(sender.prepare_peer({.address = {127, 0, 0, 1}}).error == UdpError::InvalidArgument, "peer port required");
    check(static_cast<bool>(sender.prepare_peer(peer)), "prepare peer");
    check(static_cast<bool>(sender.prepare_peer(peer)), "prepare idempotent");
    route_error = ENETUNREACH;
    const auto refresh = sender.prepare_peer(peer);
    route_error = 0;
    check(refresh.error == UdpError::RouteUnavailable && refresh.native_error == ENETUNREACH,
        "STD route lookup failure is checked");
    check(sender.send_to(data, peer).error == UdpError::PeerNotPrepared, "failed refresh revokes preparation");
    check(static_cast<bool>(sender.prepare_peer(peer)), "recover STD route preparation");
    check(receiver.receive(output).error == UdpError::WouldBlock, "nonblocking receive");
    check(receiver.receive(output, Duration{-1}).error == UdpError::InvalidArgument, "no infinite wait");
    check(receiver.receive({}).error == UdpError::InvalidArgument, "nonempty receive buffer required");
    auto before = read_monotonic();
    check(static_cast<bool>(before), "timeout start clock");
    check(receiver.receive(output, Milliseconds(20)).error == UdpError::Timeout, "finite receive timeout");
    auto after = read_monotonic();
    check(after && after.timestamp_ns - before.timestamp_ns >= 20'000'000
        && after.timestamp_ns - before.timestamp_ns < 1'000'000'000,
        "timeout waits requested duration, not immediate or unbounded");
    struct sigaction action{}, previous{};
    action.sa_handler = interrupt;
    sigemptyset(&action.sa_mask);
    check(::sigaction(SIGALRM, &action, &previous) == 0, "install interruption handler");
    itimerval timer{};
    timer.it_value.tv_usec = 20000;
    check(::setitimer(ITIMER_REAL, &timer, nullptr) == 0, "arm interruption");
    const auto interrupted_receive = receiver.receive(output, Seconds(2));
    check(interrupted && interrupted_receive.error == UdpError::Interrupted
        && interrupted_receive.native_error == EINTR, "interruption is not retried or a timeout");
    timer.it_value = {};
    check(::setitimer(ITIMER_REAL, &timer, nullptr) == 0, "disarm interruption");
    check(::sigaction(SIGALRM, &previous, nullptr) == 0, "restore signal handler");
    const auto sent = sender.send_to(data, peer);
    check(sent && sent.bytes == data.size(), "full datagram send");
    Time::set_clock_source(Time::ClockSource::REALTIME_CLOCK);
    before = read_monotonic();
    check(static_cast<bool>(before), "timestamp lower bound");
    const auto received = receiver.receive(output, Milliseconds(100));
    after = read_monotonic();
    check(after && received.received_at_ns >= before.timestamp_ns
        && received.received_at_ns <= after.timestamp_ns, "UDP clock independent of Time clock selection");
    Time::set_clock_source(Time::ClockSource::STEADY_CLOCK);
    check(received && received.bytes == data.size() && received.peer == sender.local_endpoint()
        && output == data && received.received_at_ns != 0, "datagram and source roundtrip");
    check(received.clock_domain == UdpClockDomain::LinuxMonotonic
        && received.timestamp_source == UdpTimestampSource::UserspaceAfterReceive, "timestamp provenance");
    static_assert(std::is_same_v<UdpClockDomain, ClockDomain>);
    for (const auto& [stamp, native, expected] : {
             std::tuple{timespec{.tv_sec = 12, .tv_nsec = 34}, 0, uint64_t{12'000'000'034}},
             std::tuple{timespec{}, 0, uint64_t{0}},
             std::tuple{timespec{}, EIO, uint64_t{0}},
             std::tuple{timespec{.tv_sec = -1, .tv_nsec = 0}, EINVAL, uint64_t{0}},
             std::tuple{timespec{.tv_sec = 1, .tv_nsec = 1'000'000'000}, EINVAL, uint64_t{0}}}) {
        check(static_cast<bool>(sender.send_to(data, peer)), "queue timestamp propagation packet");
        synthetic_clock = true;
        clock_value = stamp;
        clock_error = native == EIO ? native : 0;
        const auto result = receiver.receive(output);
        synthetic_clock = false;
        clock_error = 0;
        check(result.error == (native == 0 ? UdpError::None : UdpError::System)
            && result.native_error == native && result.received_at_ns == expected
            && result.bytes == (native == 0 ? data.size() : 0), "shared clock value/error reaches UDP");
        check(receiver.receive(output).error == UdpError::WouldBlock, "timestamp failure consumes packet");
    }
    constexpr auto overflow_seconds = std::numeric_limits<uint64_t>::max() / 1'000'000'000 + 1;
    if constexpr (std::in_range<time_t>(overflow_seconds)) {
        check(static_cast<bool>(sender.send_to(data, peer)), "queue conversion overflow packet");
        synthetic_clock = true;
        clock_value = {.tv_sec = static_cast<time_t>(overflow_seconds), .tv_nsec = 0};
        const auto result = receiver.receive(output);
        synthetic_clock = false;
        check(result.error == UdpError::System && result.native_error == EOVERFLOW
            && result.bytes == 0 && result.received_at_ns == 0, "UDP shared clock conversion overflow");
    }
    check(static_cast<bool>(sender.send_to({}, peer)), "zero-length datagram send");
    const auto empty = receiver.receive(output, Milliseconds(100));
    check(empty && empty.bytes == 0, "zero-length datagram is not EOF");
    check(static_cast<bool>(sender.send_to(data, peer)), "queue for truncation");
    const auto truncated = receiver.receive(std::span{output}.first(1), Milliseconds(100));
    check(truncated.error == UdpError::Truncated && truncated.bytes == 0, "no valid partial packet");
    check(receiver.receive(output).error == UdpError::WouldBlock, "truncated packet consumed");
    check(static_cast<bool>(sender.send_to(data, peer)), "queue before move");
    UdpSocket moved{std::move(receiver)};
    check(!receiver.is_open() && moved.is_open(), "move ownership");
    check(static_cast<bool>(moved.receive(output, Milliseconds(100))), "moved socket usable");
    UdpSocket small;
    check(static_cast<bool>(small.open({.local = *loopback, .max_datagram_bytes = 1})), "small configured limit");
    check(static_cast<bool>(small.prepare_peer(peer)), "small prepare");
    check(small.send_to(data, peer).error == UdpError::MessageTooLarge, "bounded send");
    check(static_cast<bool>(sender.prepare_peer(small.local_endpoint())), "prepare small receiver");
    check(static_cast<bool>(sender.send_to(data, small.local_endpoint())), "send beyond receiver policy");
    check(small.receive(output, Milliseconds(100)).error == UdpError::Truncated, "receiver policy limit");
    for (uint16_t port = 1; port <= UdpSocket::max_peers - 2; ++port) {
        check(static_cast<bool>(sender.prepare_peer({.address = {127, 0, 0, 1}, .port = port})), "bounded peers");
    }
    check(sender.prepare_peer({.address = {127, 0, 0, 1}, .port = 65000}).error == UdpError::PeerLimit,
        "peer capacity explicit");
    check(static_cast<bool>(sender.close()) && static_cast<bool>(sender.close()), "idempotent close");
    check(static_cast<bool>(sender.open({.local = *loopback})), "reopen");
    check(sender.send_to(data, peer).error == UdpError::PeerNotPrepared, "reopen clears peers");
    UdpSocket assigned;
    check(static_cast<bool>(assigned.open({.local = *loopback})), "assignment target");
    assigned = std::move(sender);
    check(!sender.is_open() && assigned.is_open(), "move assignment");
    return failures ? EXIT_FAILURE : EXIT_SUCCESS;
#endif
}
