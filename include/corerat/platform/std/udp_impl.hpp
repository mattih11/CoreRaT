#pragma once

#include <corerat/platform/duration.hpp>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <span>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

namespace corerat::detail {

inline constexpr bool udp_is_oob = false;
inline constexpr bool udp_empty_datagrams = true;
inline bool udp_inband() noexcept { return true; }
inline bool udp_attached() noexcept { return true; }
inline int udp_check_port(const char*, bool, bool& driver, int&) noexcept { driver = false; return 0; }
inline int udp_socket() noexcept { return ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0); }
inline int udp_check_payload(int, const char*, std::size_t) noexcept { return 0; }
inline int udp_prepare(int fd, const sockaddr_in& peer) noexcept {
    sockaddr_in local{};
    socklen_t local_size = sizeof(local);
    if (::getsockname(fd, reinterpret_cast<sockaddr*>(&local), &local_size) < 0) return errno;
    if (local_size != sizeof(local) || local.sin_family != AF_INET) return EAFNOSUPPORT;
    char device[IFNAMSIZ]{};
    socklen_t device_size = sizeof(device);
    if (::getsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, device, &device_size) < 0) return errno;

    // Connecting a temporary socket checks the route without sending a packet
    // or restricting the real socket's receive admission to a single peer.
    const int probe = udp_socket();
    if (probe < 0) return errno;
    int error = 0;
    local.sin_port = 0;
    if (device_size != 0
        && ::setsockopt(probe, SOL_SOCKET, SO_BINDTODEVICE, device, device_size) < 0) error = errno;
    if (error == 0 && ::bind(probe, reinterpret_cast<const sockaddr*>(&local), sizeof(local)) < 0) error = errno;
    if (error == 0 && ::connect(probe, reinterpret_cast<const sockaddr*>(&peer), sizeof(peer)) < 0) error = errno;
    if (::close(probe) < 0 && error == 0) error = errno;
    return error;
}
inline int udp_now(uint64_t& timestamp) noexcept {
    timespec now{};
    if (::clock_gettime(CLOCK_MONOTONIC, &now) < 0) return errno;
    timestamp = static_cast<uint64_t>(now.tv_sec) * 1'000'000'000ULL + static_cast<uint64_t>(now.tv_nsec);
    return 0;
}
inline ssize_t udp_send(int fd, std::span<const std::byte> bytes, const sockaddr_in& peer) noexcept {
    return ::sendto(fd, bytes.data(), bytes.size(), MSG_DONTWAIT | MSG_NOSIGNAL,
        reinterpret_cast<const sockaddr*>(&peer), sizeof(peer));
}
inline ssize_t udp_receive(int fd, std::span<std::byte> bytes, sockaddr_in& peer,
                           int& flags, Duration timeout) noexcept {
    if (timeout.is_positive()) {
        pollfd poller{.fd = fd, .events = POLLIN, .revents = 0};
        const auto relative = timeout.to_timespec();
        const auto ready = ::ppoll(&poller, 1, &relative, nullptr);
        if (ready < 0) return -1;
        if (ready == 0) { errno = ETIMEDOUT; return -1; }
        if ((poller.revents & POLLNVAL) != 0) { errno = EBADF; return -1; }
    }
    iovec iov{.iov_base = bytes.data(), .iov_len = bytes.size()};
    msghdr message{};
    message.msg_name = &peer;
    message.msg_namelen = sizeof(peer);
    message.msg_iov = &iov;
    message.msg_iovlen = 1;
    const auto count = ::recvmsg(fd, &message, MSG_DONTWAIT);
    flags = message.msg_flags;
    return count;
}

} // namespace corerat::detail
