#pragma once

#include <corerat/platform/duration.hpp>
#include <corerat/platform/platform.hpp>
#include <corerat/platform/monotonic_clock.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <string_view>
#include <utility>

#include <arpa/inet.h>
#include <net/if.h>
#include <sys/socket.h>
#include <unistd.h>

#if defined(CORERAT_PLATFORM_EVL)
#include <corerat/platform/evl/udp_impl.hpp>
#else
#include <corerat/platform/std/udp_impl.hpp>
#endif

namespace corerat {

/** @brief Numeric IPv4 address (network byte order octets) and host-order port. */
struct UdpEndpoint {
    std::array<uint8_t, 4> address{};
    uint16_t port{0};
    bool operator==(const UdpEndpoint&) const = default;

    // Numeric IPv4 only; parsing belongs to in-band configuration, never DNS.
    static std::optional<UdpEndpoint> parse(std::string_view text, uint16_t port) noexcept {
        if (text.empty() || text.size() >= INET_ADDRSTRLEN || text.find('\0') != text.npos) return {};
        std::array<char, INET_ADDRSTRLEN> terminated{};
        std::copy(text.begin(), text.end(), terminated.begin());
        in_addr ip{};
        if (::inet_pton(AF_INET, terminated.data(), &ip) != 1) return {};
        UdpEndpoint result{.port = port};
        std::memcpy(result.address.data(), &ip.s_addr, result.address.size());
        return result;
    }
};

enum class UdpError {
    None, NotOpen, AlreadyOpen, InvalidArgument, PeerNotPrepared, PeerLimit,
    WouldBlock, Timeout, Interrupted, Truncated, MessageTooLarge,
    NotAttached, WrongStage, BackendUnavailable, DriverNotOob, System,
    RouteUnavailable,
    RouteOffloaded, // Datagram may be in flight via the kernel's in-band stack; do not blindly retry.
    EmptyDatagramUnsupported,
};

using UdpClockDomain = ClockDomain;
enum class UdpTimestampSource { UserspaceAfterReceive };

/** @brief Status plus payload metadata. Receive metadata is valid only on successful receive. */
struct UdpResult {
    UdpError error{UdpError::None};
    int native_error{0};
    std::size_t bytes{0};
    UdpEndpoint peer{};
    uint64_t received_at_ns{0};
    UdpClockDomain clock_domain{
#if defined(CORERAT_PLATFORM_EVL)
        UdpClockDomain::EvlMonotonic
#else
        UdpClockDomain::LinuxMonotonic
#endif
    };
    UdpTimestampSource timestamp_source{UdpTimestampSource::UserspaceAfterReceive};
    explicit operator bool() const noexcept { return error == UdpError::None; }
};

struct UdpConfig {
    UdpEndpoint local{};
    std::size_t max_datagram_bytes{1200};
    // Required on EVL; optional on STD. Setup never enables/reconfigures a port.
    std::string_view interface_name{};
    bool require_oob_driver{true};
};

struct UdpCapabilities {
    bool oob_socket{false};
    bool oob_driver{false};
    bool hardware_timestamps{false};
    bool empty_datagrams{false}; // Transmit support; either backend can receive an empty packet.
};

/**
 * @brief Bounded UDP/IPv4 transport selected by CORERAT_PLATFORM, independent of IPC routing.
 * @note Lifecycle, configuration, moves and destruction require in-band context.
 * One I/O owner; no concurrent I/O, close or reconfiguration. EVL I/O requires
 * attachment and never substitutes POSIX calls for failed OOB calls.
 */
class UdpSocket {
public:
    static constexpr std::size_t max_peers = 8;
    static constexpr std::size_t max_udp_payload = 65507;

    UdpSocket() = default;
    ~UdpSocket() { if (fd_ >= 0) ::close(fd_); }
    UdpSocket(const UdpSocket&) = delete;
    UdpSocket& operator=(const UdpSocket&) = delete;
    UdpSocket(UdpSocket&& other) noexcept { take(other); }
    UdpSocket& operator=(UdpSocket&& other) noexcept {
        if (this != &other) {
            if (fd_ >= 0) ::close(fd_);
            take(other);
        }
        return *this;
    }

    /** @brief Open and bind in-band. Port zero requests an ephemeral local port. */
    [[nodiscard]] UdpResult open(const UdpConfig& config) noexcept {
        if (!detail::udp_inband()) return {.error = UdpError::WrongStage};
        if (fd_ >= 0) return {.error = UdpError::AlreadyOpen};
        if (config.max_datagram_bytes == 0 || config.max_datagram_bytes > max_udp_payload
            || config.interface_name.size() >= IFNAMSIZ
            || config.interface_name.find('\0') != config.interface_name.npos) {
            return {.error = UdpError::InvalidArgument};
        }
        std::array<char, IFNAMSIZ> device{};
        std::copy(config.interface_name.begin(), config.interface_name.end(), device.begin());
        int native = 0;
        bool driver = false;
        const auto setup = detail::udp_check_port(device.data(), config.require_oob_driver, driver, native);
        if (setup != 0) return {.error = setup == 1 ? UdpError::DriverNotOob : UdpError::BackendUnavailable,
                                .native_error = native};
        fd_ = detail::udp_socket();
        if (fd_ < 0) return {.error = UdpError::BackendUnavailable, .native_error = errno};
        const auto fail = [&](int error) {
            ::close(fd_);
            fd_ = -1;
            return system_error(error);
        };
        if (!config.interface_name.empty()
            && ::setsockopt(fd_, SOL_SOCKET, SO_BINDTODEVICE, device.data(),
                static_cast<socklen_t>(config.interface_name.size() + 1)) < 0) return fail(errno);
        const int payload_error = detail::udp_check_payload(fd_, device.data(), config.max_datagram_bytes);
        if (payload_error != 0) return fail(payload_error);
        int pmtu = IP_PMTUDISC_DO;
        if (::setsockopt(fd_, IPPROTO_IP, IP_MTU_DISCOVER, &pmtu, sizeof(pmtu)) < 0) return fail(errno);
        const auto address = to_native(config.local);
        if (::bind(fd_, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) < 0) return fail(errno);
        sockaddr_in bound{};
        socklen_t length = sizeof(bound);
        if (::getsockname(fd_, reinterpret_cast<sockaddr*>(&bound), &length) < 0) return fail(errno);
        if (length != sizeof(bound) || bound.sin_family != AF_INET) return fail(EAFNOSUPPORT);
        local_ = from_native(bound);
        limit_ = config.max_datagram_bytes;
        capabilities_ = {.oob_socket = detail::udp_is_oob, .oob_driver = driver,
                         .empty_datagrams = detail::udp_empty_datagrams};
        return {};
    }

    /** @brief Close in-band after stopping the I/O owner. Idempotent. */
    [[nodiscard]] UdpResult close() noexcept {
        if (!detail::udp_inband()) return {.error = UdpError::WrongStage};
        if (fd_ < 0) return {};
        const auto fd = std::exchange(fd_, -1);
        local_ = {};
        peers_ = {};
        peer_count_ = 0;
        capabilities_ = {};
        if (::close(fd) < 0) return {.error = UdpError::System, .native_error = errno};
        return {};
    }

    /**
     * @brief Prepare a unicast destination in-band: STD route lookup or checked EVL solicitation.
     * @note Refresh can take seconds. Failure revokes existing preparation.
     */
    [[nodiscard]] UdpResult prepare_peer(UdpEndpoint peer) noexcept {
        if (!detail::udp_inband()) return {.error = UdpError::WrongStage};
        if (fd_ < 0) return {.error = UdpError::NotOpen};
        if (peer.port == 0 || peer.address[0] == 0 || peer.address[0] >= 224) {
            return {.error = UdpError::InvalidArgument};
        }
        const bool existing = prepared(peer);
        if (!existing && peer_count_ == max_peers) return {.error = UdpError::PeerLimit};
        // A failed refresh must not leave the old authorization usable.
        if (existing) forget_peer(peer);
        const auto address = to_native(peer);
        const int error = detail::udp_prepare(fd_, address);
        if (error != 0) return system_error(error);
        peers_[peer_count_++] = peer;
        return {};
    }

    /**
     * @brief Nonblocking, allocation-free send to a prepared destination.
     * @note RouteUnavailable/RouteOffloaded revoke preparation. RouteOffloaded
     * means the datagram may already be in flight; stop and recover in-band.
     */
    [[nodiscard]] UdpResult send_to(std::span<const std::byte> bytes, UdpEndpoint peer) noexcept {
        if (fd_ < 0) return {.error = UdpError::NotOpen};
        if (!detail::udp_attached()) return {.error = UdpError::NotAttached};
        if (bytes.size() > limit_) return {.error = UdpError::MessageTooLarge};
        if (!prepared(peer)) return {.error = UdpError::PeerNotPrepared};
        if (bytes.empty() && !detail::udp_empty_datagrams) return {.error = UdpError::EmptyDatagramUnsupported};
        const auto address = to_native(peer);
        const auto sent = detail::udp_send(fd_, bytes, address);
        if (sent < 0) {
            const auto result = system_error(errno);
            if (result.error == UdpError::RouteUnavailable || result.error == UdpError::RouteOffloaded) {
                forget_peer(peer);
            }
            return result;
        }
        if (static_cast<std::size_t>(sent) != bytes.size()) return {.error = UdpError::System, .native_error = EIO};
        return {.bytes = static_cast<std::size_t>(sent), .peer = peer};
    }

    /**
     * @brief Allocation-free receive: zero wait is nonblocking, positive is finite, negative invalid.
     * @note Truncation consumes the packet and reports zero valid bytes; buffer
     * contents on error must not be used. Timestamp is local userspace time,
     * never hardware ingress time or a synchronization accuracy measurement.
     */
    [[nodiscard]] UdpResult receive(std::span<std::byte> buffer, Duration timeout = {}) noexcept {
        if (fd_ < 0) return {.error = UdpError::NotOpen};
        if (!detail::udp_attached()) return {.error = UdpError::NotAttached};
        if (buffer.empty() || timeout.is_negative()) return {.error = UdpError::InvalidArgument};
        sockaddr_in peer{};
        int flags = 0;
        const auto count = detail::udp_receive(fd_, buffer.first(std::min(buffer.size(), limit_)), peer, flags, timeout);
        if (count < 0) return system_error(errno);
        if ((flags & MSG_TRUNC) != 0 || static_cast<std::size_t>(count) > std::min(buffer.size(), limit_)) {
            return {.error = UdpError::Truncated};
        }
        if (peer.sin_family != AF_INET) return {.error = UdpError::System, .native_error = EAFNOSUPPORT};
        const auto timestamp = read_monotonic();
        if (!timestamp) return {.error = UdpError::System, .native_error = timestamp.native_error};
        return {.bytes = static_cast<std::size_t>(count), .peer = from_native(peer),
                .received_at_ns = timestamp.timestamp_ns, .clock_domain = timestamp.domain};
    }

    [[nodiscard]] bool is_open() const noexcept { return fd_ >= 0; }
    [[nodiscard]] UdpEndpoint local_endpoint() const noexcept { return local_; }
    [[nodiscard]] UdpCapabilities capabilities() const noexcept { return capabilities_; }

private:
    static sockaddr_in to_native(UdpEndpoint endpoint) noexcept {
        sockaddr_in native{};
        native.sin_family = AF_INET;
        native.sin_port = htons(endpoint.port);
        std::memcpy(&native.sin_addr.s_addr, endpoint.address.data(), endpoint.address.size());
        return native;
    }
    static UdpEndpoint from_native(const sockaddr_in& native) noexcept {
        UdpEndpoint endpoint{.port = ntohs(native.sin_port)};
        std::memcpy(endpoint.address.data(), &native.sin_addr.s_addr, endpoint.address.size());
        return endpoint;
    }
    bool prepared(UdpEndpoint peer) const noexcept {
        return std::find(peers_.begin(), peers_.begin() + peer_count_, peer) != peers_.begin() + peer_count_;
    }
    void forget_peer(UdpEndpoint peer) noexcept {
        const auto found = std::find(peers_.begin(), peers_.begin() + peer_count_, peer);
        if (found != peers_.begin() + peer_count_) *found = peers_[--peer_count_];
    }
    static UdpResult system_error(int error) noexcept {
        auto kind = UdpError::System;
        if (error == EAGAIN || error == EWOULDBLOCK) kind = UdpError::WouldBlock;
        else if (error == ETIMEDOUT) kind = UdpError::Timeout;
        else if (error == EINTR) kind = UdpError::Interrupted;
        else if (error == EMSGSIZE) kind = UdpError::MessageTooLarge;
        else if (error == ENETDOWN || error == ENETUNREACH || error == EHOSTUNREACH
                 || error == EMULTIHOP || error == EADDRNOTAVAIL) kind = UdpError::RouteUnavailable;
        else if (error == EINPROGRESS) kind = UdpError::RouteOffloaded;
        return {.error = kind, .native_error = error};
    }
    void take(UdpSocket& other) noexcept {
        fd_ = std::exchange(other.fd_, -1);
        local_ = std::exchange(other.local_, {});
        peers_ = other.peers_;
        peer_count_ = std::exchange(other.peer_count_, 0);
        limit_ = other.limit_;
        capabilities_ = std::exchange(other.capabilities_, {});
    }
    int fd_{-1};
    UdpEndpoint local_{};
    std::array<UdpEndpoint, max_peers> peers_{};
    std::size_t peer_count_{0}, limit_{1200};
    UdpCapabilities capabilities_{};
};

} // namespace corerat
