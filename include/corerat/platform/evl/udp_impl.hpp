#pragma once

#include <corerat/platform/duration.hpp>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <span>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>
#include <evl/clock.h>
#include <evl/evl.h>
#include <evl/net/net.h>
#include <evl/thread.h>

namespace corerat::detail {

inline constexpr bool udp_is_oob = true;
inline constexpr bool udp_empty_datagrams = false;
inline bool udp_inband() noexcept { return evl_is_inband(); }
inline bool udp_attached() noexcept { return evl_get_self() >= 0; }
inline int udp_check_port(const char* device, bool require_driver, bool& driver, int& error) noexcept {
    if (*device == '\0') { error = EINVAL; return -1; }
    const int initialized = evl_init();
    if (initialized < 0) { error = -initialized; return -1; }
    const int port = evl_net_open_port(device);
    if (port < 0) { error = -port; return -1; }
    evl_net_devstat status{};
    const int queried = evl_net_query_port(port, &status);
    const int closed = ::close(port);
    if (queried < 0) { error = -queried; return -1; }
    if (closed < 0) { error = errno; return -1; }
    // r56 open_port only opens members of the active OOB port list. Its
    // devstat has no oob_port bit; packet-pool occupancy is not port state.
    driver = status.oob_capable;
    if (require_driver && !driver) { error = EOPNOTSUPP; return 1; }
    return 0;
}
inline int udp_socket() noexcept { return ::socket(AF_INET, SOCK_DGRAM | SOCK_OOB | SOCK_CLOEXEC, 0); }
inline int udp_check_payload(int fd, const char* device, std::size_t limit) noexcept {
    ifreq request{};
    std::memcpy(request.ifr_name, device, std::strlen(device) + 1);
    if (::ioctl(fd, SIOCGIFMTU, &request) < 0) return errno;
    // The pinned EVL stack can fragment even with IP_PMTUDISC_DO.
    if (request.ifr_mtu <= 28 || limit > static_cast<std::size_t>(request.ifr_mtu - 28)) return EMSGSIZE;
    return 0;
}
inline int udp_prepare(int fd, const sockaddr_in& peer) noexcept {
    const int result = evl_net_solicit(fd, reinterpret_cast<const sockaddr*>(&peer), 0);
    return result < 0 ? -result : 0;
}
inline int udp_now(uint64_t& timestamp) noexcept {
    timespec now{};
    const int error = evl_read_clock(EVL_CLOCK_MONOTONIC, &now);
    if (error < 0) return -error;
    timestamp = static_cast<uint64_t>(now.tv_sec) * 1'000'000'000ULL + static_cast<uint64_t>(now.tv_nsec);
    return 0;
}
inline ssize_t udp_send(int fd, std::span<const std::byte> bytes, const sockaddr_in& peer) noexcept {
    iovec iov{.iov_base = const_cast<std::byte*>(bytes.data()), .iov_len = bytes.size()};
    oob_msghdr message{};
    message.msg_name = const_cast<sockaddr_in*>(&peer);
    message.msg_namelen = sizeof(peer);
    message.msg_iov = &iov;
    message.msg_iovlen = 1;
    return oob_sendmsg(fd, &message, nullptr, MSG_DONTWAIT | MSG_DONTROUTE);
}
inline ssize_t udp_receive(int fd, std::span<std::byte> bytes, sockaddr_in& peer,
                           int& flags, Duration timeout) noexcept {
    iovec iov{.iov_base = bytes.data(), .iov_len = bytes.size()};
    oob_msghdr message{};
    message.msg_name = &peer;
    message.msg_namelen = sizeof(peer);
    message.msg_iov = &iov;
    message.msg_iovlen = 1;
    timespec deadline{};
    if (timeout.is_positive()) {
        uint64_t now = 0;
        const int error = udp_now(now);
        if (error != 0) { errno = error; return -1; }
        const auto maximum = static_cast<uint64_t>(std::numeric_limits<int64_t>::max());
        const auto wait = static_cast<uint64_t>(timeout.count_ns());
        if (now > maximum - wait) { errno = EOVERFLOW; return -1; }
        const auto end = now + wait;
        deadline.tv_sec = static_cast<time_t>(end / 1'000'000'000ULL);
        deadline.tv_nsec = static_cast<long>(end % 1'000'000'000ULL);
    }
    // A nonzero EVL socket timeout is absolute on EVL_CLOCK_MONOTONIC.
    // Zero timespec without MSG_DONTWAIT would mean an infinite wait.
    const auto count = oob_recvmsg(fd, &message, &deadline, timeout.is_zero() ? MSG_DONTWAIT : 0);
    flags = message.msg_flags;
    return count;
}

} // namespace corerat::detail
