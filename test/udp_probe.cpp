#include <corerat/platform/threading.hpp>
#include <corerat/platform/timestamp.hpp>
#include <corerat/platform/udp.hpp>

#include <array>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <string_view>

#if defined(CORERAT_PLATFORM_EVL)
#include <sys/mman.h>
#endif

namespace {
template<typename T>
bool number(std::string_view text, T& value) {
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
    return parsed.ec == std::errc{} && parsed.ptr == text.data() + text.size();
}

void report(const char* operation, corerat::UdpResult result) {
    std::fprintf(stderr, "%s: error=%d native=%d\n", operation,
        static_cast<int>(result.error), result.native_error);
}
}

int main(int argc, char** argv) {
    using namespace corerat;
    if (argc != 8) {
        std::fprintf(stderr, "Usage: udp_probe send|echo local-ip local-port peer-ip peer-port interface|- count\n");
        return EXIT_FAILURE;
    }
    const std::string_view role{argv[1]}, device{argv[6]};
    uint16_t local_port = 0, peer_port = 0;
    uint32_t count = 0;
    if ((role != "send" && role != "echo") || !number(argv[3], local_port)
        || !number(argv[5], peer_port) || !number(argv[7], count)
        || local_port == 0 || peer_port == 0 || count == 0 || count > 10000) {
        std::fprintf(stderr, "Invalid role, port or count (1..10000)\n");
        return EXIT_FAILURE;
    }
    const auto local = UdpEndpoint::parse(argv[2], local_port);
    const auto peer = UdpEndpoint::parse(argv[4], peer_port);
    if (!local || !peer) {
        std::fprintf(stderr, "Numeric IPv4 endpoints required\n");
        return EXIT_FAILURE;
    }
    UdpSocket socket;
    auto result = socket.open({.local = *local, .interface_name = device == "-" ? std::string_view{} : device});
    if (!result) { report("open", result); return EXIT_FAILURE; }
    result = socket.prepare_peer(*peer);
    if (!result) { report("prepare_peer", result); return EXIT_FAILURE; }
    const auto capabilities = socket.capabilities();
    std::printf("OOB socket=%d driver=%d hardware timestamps=%d; userspace receive timestamps only\n",
        capabilities.oob_socket, capabilities.oob_driver, capabilities.hardware_timestamps);
    uint32_t completed = 0, rejected = 0;
    UdpResult last_receive{};
    UdpResult failure{};
#if defined(CORERAT_PLATFORM_EVL)
    if (::mlockall(MCL_CURRENT | MCL_FUTURE) < 0) {
        std::perror("mlockall");
        return EXIT_FAILURE;
    }
    uint32_t demotions = 0;
    bool ended_oob = false, measured = false;
#endif
    Thread worker{ThreadConfig{.name = "udp-probe"}, [&] {
#if defined(CORERAT_PLATFORM_EVL)
        const int self = evl_get_self();
        if (self < 0) { failure.error = UdpError::NotAttached; return; }
        const int switched = evl_switch_oob();
        if (switched < 0) { failure = {.error = UdpError::System, .native_error = -switched}; return; }
        evl_thread_state before{}, after{};
        if (evl_get_state(self, &before) < 0) {
            failure = {.error = UdpError::System, .native_error = errno};
            return;
        }
#endif
        const auto exchange = [&] {
            std::array<std::byte, 16> packet{}, received{};
            packet[0] = std::byte{'C'};
            packet[1] = std::byte{'R'};
            packet[2] = std::byte{'U'};
            packet[3] = std::byte{1};
            auto deadline = Time::now();
            for (uint32_t index = 0; index < count; ++index) {
                if (role == "send") {
                    for (unsigned byte = 0; byte < 4; ++byte) {
                        packet[4 + byte] = static_cast<std::byte>((index >> (24 - byte * 8)) & 0xff);
                    }
                    failure = socket.send_to(packet, *peer);
                    if (!failure) return;
                }
                // Unwanted traffic cannot extend the finite receive deadline.
                const auto received_result = socket.receive(received,
                    role == "echo" && index == 0 ? Seconds(30) : Seconds(2));
                if (!received_result) { failure = received_result; return; }
                last_receive = received_result;
                if (received_result.peer != *peer || received_result.bytes != received.size()
                    || received[0] != packet[0] || received[1] != packet[1]
                    || received[2] != packet[2] || received[3] != packet[3]
                    || (role == "send" && received != packet)) {
                    ++rejected;
                    failure.error = UdpError::InvalidArgument;
                    return;
                }
                if (role == "echo") {
                    failure = socket.send_to(received, *peer);
                    if (!failure) return;
                }
                ++completed;
                if (role == "send" && index + 1 < count) {
                    deadline += 20'000'000ULL;
                    Time::sleep_until(deadline);
                }
            }
        };
        exchange();
#if defined(CORERAT_PLATFORM_EVL)
        ended_oob = !evl_is_inband();
        if (evl_get_state(self, &after) < 0) {
            failure = {.error = UdpError::System, .native_error = errno};
            return;
        }
        demotions = after.isw - before.isw;
        measured = true;
        if (demotions != 0 || !ended_oob) failure.error = UdpError::WrongStage;
#endif
    }};
    if (!worker.joinable()) {
        std::fprintf(stderr, "Cannot start platform network thread\n");
        return EXIT_FAILURE;
    }
    worker.join();
    std::printf("completed=%u rejected=%u requested=%u\n", completed, rejected, count);
    std::printf("last_receive_ns=%llu clock=%s source=userspace-after-receive\n",
        static_cast<unsigned long long>(last_receive.received_at_ns),
        last_receive.clock_domain == UdpClockDomain::EvlMonotonic ? "EVL_CLOCK_MONOTONIC" : "CLOCK_MONOTONIC");
#if defined(CORERAT_PLATFORM_EVL)
    std::printf("OOB measurement=%d demotions=%u ended_oob=%d (exchange only)\n",
        measured, demotions, ended_oob);
    if (!measured && failure) failure.error = UdpError::WrongStage;
#endif
    if (!failure) report("network", failure);
    const auto closed = socket.close();
    if (!closed) report("close", closed);
    return failure && closed && completed == count ? EXIT_SUCCESS : EXIT_FAILURE;
}
