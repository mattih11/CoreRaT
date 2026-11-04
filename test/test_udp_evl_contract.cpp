#include <corerat/platform/udp.hpp>

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <limits>

// Link-wrapped ABI contract tests, not an EVL kernel/network runtime test.
namespace {
int failures = 0, send_calls = 0, receive_calls = 0;
int port_error = 0, query_error = 0, solicit_error = 0, send_error = 0, receive_error = 0, clock_error = 0;
int mtu = 1500, socket_type = 0, send_flags = 0, receive_flags = 0, result_flags = 0;
int socket_error = 0, option_error = 0;
bool inband = true, attached = true, driver = true;
timespec deadline{}, clock_value{.tv_sec = 12, .tv_nsec = 999'000'000};
int clock_reads = 0;
const corerat::UdpEndpoint peer{.address = {10, 77, 0, 2}, .port = 5001};

void check(bool valid, const char* message) {
    if (!valid) { std::fprintf(stderr, "FAIL: %s\n", message); ++failures; }
}
}

extern "C" {
int __wrap_evl_init() { return 0; }
bool __wrap_evl_is_inband() { return inband; }
int __wrap_evl_get_self() { return attached ? 10 : -1; }
int __wrap_evl_net_open_port(const char*) { return port_error ? -port_error : 88; }
int __wrap_evl_net_query_port(int, evl_net_devstat* status) {
    *status = {};
    status->oob_capable = driver;
    return -query_error;
}
int __wrap_evl_net_solicit(int, const sockaddr*, int flags) {
    check(flags == 0, "preparation neither makes neighbours permanent nor allows gateways");
    return -solicit_error;
}
int __wrap_evl_read_clock(int clock, timespec* now) {
    check(clock == EVL_CLOCK_MONOTONIC, "EVL local monotonic clock");
    ++clock_reads;
    *now = clock_value;
    return -clock_error;
}
int __wrap_socket(int domain, int type, int protocol) {
    check(domain == AF_INET && protocol == 0, "IPv4 UDP socket");
    socket_type = type;
    if (socket_error) { errno = socket_error; return -1; }
    return 42;
}
int __wrap_close(int) { return 0; }
int __wrap_setsockopt(int, int level, int option, const void* value, socklen_t size) {
    if (option_error) { errno = option_error; return -1; }
    if (level == SOL_SOCKET && option == SO_BINDTODEVICE) {
        check(size == 5 && std::strcmp(static_cast<const char*>(value), "eth0") == 0, "device binding");
    } else {
        check(level == IPPROTO_IP && option == IP_MTU_DISCOVER
            && *static_cast<const int*>(value) == IP_PMTUDISC_DO, "checked PMTU option");
    }
    return 0;
}
int __wrap_ioctl(int, unsigned long request, ...) {
    va_list arguments;
    va_start(arguments, request);
    auto* value = va_arg(arguments, ifreq*);
    va_end(arguments);
    check(request == SIOCGIFMTU && std::strcmp(value->ifr_name, "eth0") == 0, "read-only MTU query");
    value->ifr_mtu = mtu;
    return 0;
}
int __wrap_bind(int, const sockaddr*, socklen_t) { return 0; }
int __wrap_getsockname(int, sockaddr* address, socklen_t* length) {
    auto* value = reinterpret_cast<sockaddr_in*>(address);
    *value = {};
    value->sin_family = AF_INET;
    value->sin_port = htons(5000);
    *length = sizeof(*value);
    return 0;
}
ssize_t __wrap_oob_sendmsg(int, const oob_msghdr* message, const timespec* timeout, int flags) {
    ++send_calls;
    send_flags = flags;
    check(timeout == nullptr && message->msg_iovlen == 1, "nonblocking single-vector send");
    if (send_error) { errno = send_error; return -1; }
    return static_cast<ssize_t>(message->msg_iov[0].iov_len);
}
ssize_t __wrap_oob_recvmsg(int, oob_msghdr* message, const timespec* timeout, int flags) {
    ++receive_calls;
    check(timeout != nullptr, "receive always supplies a finite or nonblocking timeout");
    deadline = *timeout;
    receive_flags = flags;
    if (receive_error) { errno = receive_error; return -1; }
    auto* source = static_cast<sockaddr_in*>(message->msg_name);
    *source = {};
    source->sin_family = AF_INET;
    source->sin_port = htons(peer.port);
    std::memcpy(&source->sin_addr.s_addr, peer.address.data(), peer.address.size());
    message->msg_flags = result_flags;
    return 1;
}
}

int main() {
    using namespace corerat;
    UdpSocket socket;
    std::array<std::byte, 16> packet{};
    const UdpConfig config{.interface_name = "eth0"};
    inband = false;
    check(socket.open(config).error == UdpError::WrongStage, "OOB lifecycle rejected");
    inband = true;
    port_error = ENODEV;
    check(socket.open(config).error == UdpError::BackendUnavailable, "inactive port rejected");
    port_error = 0;
    query_error = EIO;
    check(socket.open(config).native_error == EIO, "port query failure surfaced");
    query_error = 0;
    driver = false;
    check(socket.open(config).error == UdpError::DriverNotOob, "driver capability required");
    check(static_cast<bool>(socket.open({.interface_name = "eth0", .require_oob_driver = false}))
        && socket.capabilities().oob_socket && !socket.capabilities().oob_driver,
        "explicit driver relaxation still uses an OOB socket");
    check(static_cast<bool>(socket.close()), "close diagnostic socket");
    driver = true;
    socket_error = EPROTONOSUPPORT;
    check(socket.open(config).error == UdpError::BackendUnavailable && !socket.is_open(),
        "OOB socket creation failure has no fallback");
    socket_error = 0;
    option_error = ENOPROTOOPT;
    check(socket.open(config).native_error == ENOPROTOOPT && !socket.is_open(), "socket option failure surfaced");
    option_error = 0;
    mtu = 1000;
    check(socket.open(config).error == UdpError::MessageTooLarge && !socket.is_open(), "MTU policy checked");
    mtu = 1500;
    check(socket.open({.max_datagram_bytes = 1473, .interface_name = "eth0"}).error == UdpError::MessageTooLarge,
        "MTU minus IPv4/UDP headers plus one rejected");
    check(static_cast<bool>(socket.open({.max_datagram_bytes = 1472, .interface_name = "eth0"})),
        "exact MTU minus IPv4/UDP header limit accepted");
    check(static_cast<bool>(socket.close()), "close boundary socket");
    check(static_cast<bool>(socket.open(config)), "active r56 port does not require nonempty pool");
    check((socket_type & SOCK_OOB) != 0 && (socket_type & SOCK_CLOEXEC) != 0, "no POSIX socket fallback");
    check(socket.capabilities().oob_socket && socket.capabilities().oob_driver
        && !socket.capabilities().hardware_timestamps && !socket.capabilities().empty_datagrams,
        "pinned backend capabilities");
    check(static_cast<bool>(socket.prepare_peer(peer)), "checked preparation");
    attached = false;
    const auto clock_before = clock_reads;
    const auto unattached_clock = read_monotonic();
    check(unattached_clock.error == ClockError::NotAttached && unattached_clock.native_error == EPERM
        && unattached_clock.timestamp_ns == 0 && clock_reads == clock_before,
        "unattached clock cannot reach pre-initialization libevl fallback");
    check(socket.send_to(packet, peer).error == UdpError::NotAttached
        && socket.receive(packet).error == UdpError::NotAttached && send_calls == 0 && receive_calls == 0,
        "unattached thread cannot enter OOB I/O");
    attached = true;
    check(static_cast<bool>(read_monotonic()), "attached clock works in-band");
    inband = false;
    check(static_cast<bool>(read_monotonic()), "attached clock works out-of-band without a stage switch");
    inband = true;
    check(socket.send_to({}, peer).error == UdpError::EmptyDatagramUnsupported && send_calls == 0,
        "r56 empty send must not claim delivery");
    check(static_cast<bool>(socket.send_to(packet, peer)), "OOB send");
    check(send_flags == (MSG_DONTWAIT | MSG_DONTROUTE), "send cannot wait or follow a gateway");
    for (const auto& [error, expected] : {
             std::pair{EAGAIN, UdpError::WouldBlock}, std::pair{EINTR, UdpError::Interrupted},
             std::pair{EMSGSIZE, UdpError::MessageTooLarge}}) {
        send_error = error;
        const auto result = socket.send_to(packet, peer);
        check(result.error == expected && result.native_error == error, "send errors preserve category and errno");
    }
    send_error = EINPROGRESS;
    check(socket.send_to(packet, peer).error == UdpError::RouteOffloaded, "in-flight offload is explicit");
    check(socket.send_to(packet, peer).error == UdpError::PeerNotPrepared, "offload invalidates preparation");
    check(static_cast<bool>(socket.prepare_peer(peer)), "recover in-band");
    solicit_error = ENETUNREACH;
    check(socket.prepare_peer(peer).error == UdpError::RouteUnavailable, "refresh failure surfaced");
    check(socket.send_to(packet, peer).error == UdpError::PeerNotPrepared, "failed refresh revokes old peer");
    solicit_error = 0;
    check(static_cast<bool>(socket.prepare_peer(peer)), "refresh restored");
    send_error = EMULTIHOP;
    check(socket.send_to(packet, peer).error == UdpError::RouteUnavailable, "gateway route invalidated");
    send_error = 0;
    const auto received = socket.receive(packet, Milliseconds(2));
    check(received && received.peer == peer && received.bytes == 1
        && received.clock_domain == UdpClockDomain::EvlMonotonic
        && received.timestamp_source == UdpTimestampSource::UserspaceAfterReceive
        && received.received_at_ns == 12'999'000'000ULL, "receive provenance");
    check(deadline.tv_sec == 13 && deadline.tv_nsec == 1'000'000 && receive_flags == 0,
        "relative wait converted to absolute EVL deadline with nanosecond carry");
    check(static_cast<bool>(socket.receive(packet)), "nonblocking receive");
    check(receive_flags == MSG_DONTWAIT && deadline.tv_sec == 0 && deadline.tv_nsec == 0,
        "zero duration cannot become an infinite wait");
    const int calls = receive_calls;
    check(socket.receive(packet, Duration{std::numeric_limits<int64_t>::max()}).native_error == EOVERFLOW
        && receive_calls == calls, "deadline overflow never becomes an infinite wait");
    clock_error = EIO;
    check(socket.receive(packet, Milliseconds(1)).native_error == EIO && receive_calls == calls,
        "clock failure prevents wait");
    clock_error = 0;
    const auto original_clock = clock_value;
    clock_value = {.tv_sec = -1, .tv_nsec = 0};
    check(socket.receive(packet, Milliseconds(1)).native_error == EINVAL && receive_calls == calls,
        "invalid shared clock prevents deadline wait");
    constexpr auto signed_max = std::numeric_limits<int64_t>::max();
    clock_value = {.tv_sec = signed_max / 1'000'000'000, .tv_nsec = signed_max % 1'000'000'000};
    check(socket.receive(packet, Nanoseconds(1)).native_error == EOVERFLOW && receive_calls == calls,
        "signed EVL deadline limit remains narrower than checked uint64 clock");
    --clock_value.tv_nsec;
    check(static_cast<bool>(socket.receive(packet, Nanoseconds(1)))
        && deadline.tv_sec == signed_max / 1'000'000'000
        && deadline.tv_nsec == signed_max % 1'000'000'000, "exact signed EVL deadline boundary accepted");
    constexpr auto unsigned_max = std::numeric_limits<uint64_t>::max();
    clock_value = {.tv_sec = static_cast<time_t>(unsigned_max / 1'000'000'000),
                   .tv_nsec = static_cast<long>(unsigned_max % 1'000'000'000)};
    const auto full_range = socket.receive(packet);
    check(full_range && full_range.received_at_ns == unsigned_max && receive_flags == MSG_DONTWAIT,
        "nonblocking receive permits full checked clock range");
    const auto reads_before_overflow = receive_calls;
    check(socket.receive(packet, Nanoseconds(1)).native_error == EOVERFLOW
        && receive_calls == reads_before_overflow, "unsigned-valid clock cannot overflow signed deadline ABI");
    clock_value = original_clock;
    for (const int error : {EIO, EINVAL, EOVERFLOW}) {
        clock_error = error == EIO ? error : 0;
        if (error == EINVAL) clock_value.tv_nsec = -1;
        if (error == EOVERFLOW) clock_value.tv_sec = std::numeric_limits<time_t>::max();
        const auto result = socket.receive(packet);
        check(result.error == UdpError::System && result.native_error == error
            && result.bytes == 0 && result.received_at_ns == 0,
            "post-receive shared clock failure returns no UDP timestamp or bytes");
        clock_value = original_clock;
    }
    clock_error = 0;
    clock_value = {};
    const auto zero = socket.receive(packet);
    check(zero && zero.received_at_ns == 0 && zero.clock_domain == ClockDomain::EvlMonotonic,
        "zero receive timestamp is a valid shared-clock success");
    check(static_cast<bool>(socket.receive(packet, Nanoseconds(1)))
        && deadline.tv_sec == 0 && deadline.tv_nsec == 1, "zero clock plus positive wait is not infinite");
    clock_value = original_clock;
    receive_error = ETIMEDOUT;
    check(socket.receive(packet, Milliseconds(2)).error == UdpError::Timeout, "EVL timeout");
    receive_error = EAGAIN;
    check(socket.receive(packet).error == UdpError::WouldBlock, "EVL would-block");
    receive_error = EINTR;
    check(socket.receive(packet).error == UdpError::Interrupted, "EVL interruption");
    receive_error = 0;
    result_flags = MSG_TRUNC;
    const auto truncated = socket.receive(packet);
    check(truncated.error == UdpError::Truncated && truncated.bytes == 0, "MSG_TRUNC consumes invalid packet");
    inband = false;
    check(socket.close().error == UdpError::WrongStage, "OOB close rejected");
    inband = true;
    check(static_cast<bool>(socket.close()), "close in-band");
    std::puts("EVL ABI contract checks only; no OOB runtime pass");
    return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
