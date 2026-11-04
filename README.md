# CoreRaT

High performance realtime communication framework based on EVL, modern C++ and SeRTIal's compiletime-reflection

[![C++20](https://img.shields.io/badge/C%2B%2B-20-blue.svg)](https://en.cppreference.com/w/cpp/20)
[![License: GPL v2](https://img.shields.io/badge/License-GPL%20v2-blue.svg)](https://www.gnu.org/licenses/old-licenses/gpl-2.0.en.html)

---

## Overview

CoreRaT provides three independently usable layers:

| Layer | Headers | What it does |
|---|---|---|
| **Platform** | `include/corerat/platform/` | `Thread`, `Mutex`, `Timestamp`, `Duration`, `read_monotonic`, `UdpSocket` — backed by standard Linux (default) or Xenomai 4 EVL primitives |
| **Messaging** | `include/corerat/messaging/` | Compile-time `MessageRegistry<>`, `WireMessage<T>`, `WireHeader` (RACK-compatible wire format), `MessageDefinition<>` |
| **IPC** | `include/corerat/ipc/` | `Mailbox<>` with three backends: TiMS TCP, EVL SHM, EVL OOB UDP |
| **Logging** | `include/corerat/logging/` | `RtLogger<>` — OOB-safe ring-buffer logger with `<<` stream API, `TerminalSink`, `TimsSink` |

---

## Architecture

```
CommRaT
  └── CoreRaT
        ├── Platform layer   (std:: or EVL — selected at compile time)
        ├── Messaging layer  (WireMessage / MessageRegistry — header-only)
        └── IPC layer        (Mailbox<> — backend selected at compile + config time)
```

### Platform backends

| `CORERAT_PLATFORM` | Threading | Time | IPC backend |
|---|---|---|---|
| `STD` (default) | `std::thread`, `std::mutex` | `std::chrono` | TiMS TCP sockets |
| `EVL` | `pthread` + `evl_attach_self`, `evl_mutex`, `evl_event` | `evl_read_clock` | EVL OOB ring buffer or OOB UDP |

### Checked platform-monotonic clock

Include [`<corerat/platform/monotonic_clock.hpp>`](include/corerat/platform/monotonic_clock.hpp)
and link `CoreRaT::corerat`. The timing umbrella
[`<corerat/platform/timestamp.hpp>`](include/corerat/platform/timestamp.hpp)
also exposes this additive API:

```cpp
enum class ClockDomain { LinuxMonotonic, EvlMonotonic };
enum class ClockError { None, Native, NotAttached, InvalidValue, Overflow };

struct MonotonicReadResult {
    ClockError error;          // None on success
    int native_error;          // zero on success, positive errno on failure
    uint64_t timestamp_ns;     // valid only on success
    ClockDomain domain;        // local platform clock, including on failure
    explicit operator bool() const noexcept; // error == ClockError::None
};

[[nodiscard]] MonotonicReadResult read_monotonic() noexcept;
```

`read_monotonic()` reads exactly `CLOCK_MONOTONIC` on STD or
`EVL_CLOCK_MONOTONIC` on EVL. It does not initialize, select another clock,
retry, log, allocate, lock, throw, attach a thread or switch execution stage.
It is independent of `Time::set_clock_source()`. Existing `Time::now()`,
sleep and selectable clock behavior are unchanged; those methods are not
substitutes for this checked correlation API.

| Result | `native_error` | `timestamp_ns` |
|---|---|---|
| `None` | 0 | Checked nanoseconds, **including valid zero** |
| `Native` | STD `errno`, or negated libevl negative error | 0, unusable |
| `NotAttached` (EVL) | `EPERM` | 0, unusable; no clock call made |
| `InvalidValue` | `EINVAL` | 0, unusable |
| `Overflow` | `EOVERFLOW` | 0, unusable |

Negative seconds, negative nanoseconds and nanoseconds >= 1,000,000,000 are
rejected before conversion. Seconds and the complete nanosecond sum are checked
before multiplication/addition. The supported result range is **0..UINT64_MAX
nanoseconds**, limited also by the native `time_t` range. On the pinned amd64
SDK it includes `18,446,744,073 s + 709,551,615 ns` exactly (about 584 years);
the next nanosecond is rejected. Zero is not an error sentinel: check the
result's boolean conversion. Timestamp fields on failure must never enter a
clock exchange or arithmetic.

On EVL this API requires successful attachment of the **calling thread**,
in-band or OOB. This is a conservative API prerequisite: libevl 56's built-in
clock read itself can run without attachment after initialization, but it has a
POSIX fallback before initialization. Its attachment path calls `evl_init()`,
which resolves the vDSO and primes the clock read in-band. CoreRaT checks
`evl_get_self()` first instead of initializing lazily in a hot path. Attach
in-band (for example via `corerat::Thread`) before using this function.
Normal initialized libevl/vDSO operation is required; Valgrind's libevl fallback
mode is not supported for OOB qualification. Resolve dynamic symbols and
prefault/lock memory before OOB use. No additional stage restriction or stage
switch is imposed by this clock API. See the official [clock API](
https://v4.xenomai.org/core/user-api/clock/index.html).

`UdpSocket` now uses **this same primitive** for receive timestamps and EVL
absolute receive deadlines. `UdpClockDomain` remains a source-compatible alias
of `ClockDomain`; existing `UdpClockDomain::LinuxMonotonic` /
`UdpClockDomain::EvlMonotonic` code continues to compile. Receive provenance
remains `UdpTimestampSource::UserspaceAfterReceive`. A post-receive clock error
returns `UdpError::System` with the clock's positive native error, zero valid
bytes and no usable timestamp; the datagram has already been consumed. EVL
deadline failures are propagated before waiting, with the existing UDP error
mapping. EVL deadlines additionally must fit the signed 64-bit nanosecond ABI
and native `time_t`, even though a standalone clock read can exceed `INT64_MAX`.
Finite waits, nonblocking zero-duration waits, interruption, truncation,
route-preparation revocation and no-blind-retry semantics are unchanged.

For MusicRaT's temporary clock bridge, replace direct platform reads/conversion
with `corerat::read_monotonic()`, check the result, and use `timestamp_ns` and
`domain` for local exchange timestamps. Require equality with the successful
UDP receive result's `clock_domain`. If preserving the adapter's `UdpResult`
bridge signature, map a clock failure to `UdpError::System` and copy
`native_error`, keeping the output timestamp zero on failure. MusicRaT's
protocol-level nonzero / `INT64_MAX` restrictions remain its own validation,
not CoreRaT clock constraints. No MusicRaT source is changed here.

Clock checkpoint validation (2026-11-04): native affected targets and STD/EVL
SDK targets build with `-Werror`. Deterministic wrapped clock tests cover native
errors, invalid fields, zero, range boundaries, conversion overflow and
attachment rejection; UDP tests cover propagation and signed deadline limits.
Native and SDK-built STD clock/UDP/threading tests pass. Wrapped EVL clock/UDP
contracts pass; EVL `test_udp` remains **skipped (77), not an OOB runtime pass**.
The complete native regression suite passes 11/11; the two-process STD loopback
probe completes 100/100 exchanges on each peer with zero rejected packets.
The SDK is RaTOS **v0.3.4**, GCC 14.2.0, libevl 56, amd64 kernel headers
6.12.69-cip17; archive SHA-256:
`dddb08f5685a47dcbcabd8949eba68323ea621a4a8c09104b3a0650a8c72c48b`.
The digest matches the published release asset and dependencies are not
overwritten. The pinned [qualification status](https://github.com/mattih11/CoreRaT/issues/4)
records checkpoint evidence. Real EVL/EVL, mixed STD/EVL, zero-demotion,
route-cache/link-loss recovery, actual EVL timeout/truncation/saturation/signal
behavior and physical-NIC gates remain unverified. Local clock domains are not
cross-host synchronized clocks; hardware timestamps and synchronization accuracy
are neither implemented nor claimed.

### IPC modes

For applications needing identical UDP packet semantics on STD and EVL, use
[`corerat::UdpSocket`](include/corerat/platform/udp.hpp), linked through
`CoreRaT::corerat`. It is independent of mailbox routing, TiMS, CommRaT and
application serialization. The legacy `MailboxConfig.network` option below is
EVL-only; it does not select UDP on STD.

#### Portable UDP transport

`UdpSocket` uses POSIX UDP on STD and `SOCK_OOB` with `oob_sendmsg()` /
`oob_recvmsg()` on EVL. Both expose the same numeric IPv4 endpoint and bounded
datagram API; neither performs DNS or defines an application wire format.
This initial API is unicast-only with eight explicitly prepared destinations.
It is a new transport prerequisite, not a clock-sync or musical-sync protocol.

- Call `open(UdpConfig)`, `prepare_peer()` and `close()` in-band. Move operations
  and destruction are also in-band. A socket has one I/O owner; join it before
  closing, moving or reconfiguring. Setup never changes existing mailbox routes.
- The default application payload limit is 1200 bytes; callers may select
  1..65507 bytes and must account for their path MTU. Setup checks
  `IP_MTU_DISCOVER=IP_PMTUDISC_DO`. This prohibits fragmentation on STD, but the
  pinned EVL kernel can still fragment: EVL additionally rejects policy limits
  above the named interface's MTU minus 28 IPv4/UDP header bytes at open time.
  This is a setup snapshot, not continuous path-MTU monitoring. A smaller
  cached route MTU or later MTU change still requires explicit recovery.
  `MessageTooLarge` is explicit; increasing the policy limit is not a guarantee
  that a path accepts it.
- Sends are nonblocking; no retry loop or hidden queue is added. Receive with
  zero duration is nonblocking, positive duration is a finite relative wait,
  negative is invalid. `WouldBlock`, `Timeout`, `Interrupted`, truncation and
  system errors are distinct; `native_error` preserves the positive errno.
  Interrupted operations are not automatically restarted by this API. EVL
  positive waits are converted to absolute `EVL_CLOCK_MONOTONIC` deadlines;
  deadline overflow returns `System` with `EOVERFLOW`, never an infinite wait.
  Zero-byte receives are valid, not EOF. STD can send empty datagrams; the
  pinned EVL kernel cannot, so EVL returns `EmptyDatagramUnsupported` without
  entering the send syscall. `capabilities().empty_datagrams` reports transmit
  support. Use nonempty packets for portable protocols. Truncated packets are
  consumed with zero valid payload bytes; do not use receive-buffer contents or
  metadata on any error.
- Receive results carry the sender endpoint and a **userspace-after-receive**
  timestamp in Linux `CLOCK_MONOTONIC` or `EVL_CLOCK_MONOTONIC`, explicitly
  identified. These are local clock domains, not synchronized across hosts.
  The STD clock is independent of mutable `Time::set_clock_source()`.
  Hardware/kernel ingress timestamping is not implemented or claimed.
- Preparation bounds the send destinations, not receive admission. Consumers
  must validate source endpoints, protocol/session identities, packet sizes and
  sequences. UDP provides no authentication, delivery, deduplication or order.
  STD preparation checks a route using a temporary UDP socket with the same
  local IPv4/interface binding. It sends no packet and does not connect or
  filter the actual I/O socket. Route availability is not peer reachability.
- EVL requires an explicitly named, already-enabled network port and checks
  driver capability. `require_oob_driver` defaults to true; setting it false is
  an explicit diagnostic relaxation, not a POSIX socket fallback or permission
  to claim deterministic wire latency. `capabilities()` reports that distinction.
  Setup fails explicitly when the port, backend or required driver is unavailable.
  In the pinned RaTOS **v0.3.4** SDK (libevl 56), `evl_net_open_port()` only
  opens already-active OOB ports. Its `evl_net_devstat` has no `oob_port` bit.
  Port state is not inferred from packet-pool occupancy. Current upstream docs
  describe a newer `evl_net_open_dev()` / `oob_port` ABI; do not substitute that
  ABI or the newer `MSG_PROBE` / `MSG_STEADY` flags into this SDK build.
- EVL peer preparation checks `evl_net_solicit()` before accepting a destination,
  using direct/on-link routing only, with no gateway or permanent-neighbour
  flags. Repeat `prepare_peer()` in-band to refresh existing peer routing after
  stopping the I/O owner. A failed refresh revokes the old prepared peer.
  Sends use `MSG_DONTWAIT | MSG_DONTROUTE`. `RouteUnavailable` revokes
  preparation on link/route errors. On a front-cache miss, the pinned kernel
  can **already have offloaded the datagram in-band**, returning `EINPROGRESS`;
  this becomes `RouteOffloaded` and also revokes preparation. The datagram may
  be in flight: do not blindly retry it. Stop the I/O owner, re-prepare
  in-band, then resume with protocol-level sequence/deduplication handling.
  The pinned ABI cannot atomically prohibit all cache-miss offloads; successful
  preparation is not perpetual route validity. Offloading a packet is distinct
  from demoting the calling thread. Never substitute POSIX send/receive for
  failed OOB calls.
- EVL send/receive require an attached thread; use `corerat::Thread` and check
  attachment before the loop. CoreRaT hot methods allocate no userspace memory,
  take no mutexes, and perform no logging. Callers handle result codes and report diagnostics
  from an in-band owner. Prefault/lock required memory and resolve dynamic
  symbols before real-time operation (for example `LD_BIND_NOW=1`).

The application-facing API is in `<corerat/platform/udp.hpp>`:

```cpp
// All operations below are noexcept and return explicit status.
UdpResult UdpSocket::open(const UdpConfig&);
UdpResult UdpSocket::prepare_peer(UdpEndpoint);
UdpResult UdpSocket::send_to(std::span<const std::byte>, UdpEndpoint);
UdpResult UdpSocket::receive(std::span<std::byte>, Duration timeout = {});
UdpResult UdpSocket::close();
bool UdpSocket::is_open() const;
UdpEndpoint UdpSocket::local_endpoint() const;
UdpCapabilities UdpSocket::capabilities() const;
```

`UdpEndpoint::parse(numeric_ipv4, host_order_port)` returns an optional endpoint.
Port zero is allowed for local ephemeral binding, not for peers.
`UdpResult` contains `error`, positive `native_error` when supplied by the
backend, `bytes`, `peer`, `received_at_ns`, `clock_domain`, and `timestamp_source`;
its boolean conversion means `error == UdpError::None`. Only successful receive
results have valid receive metadata. Capabilities are setup snapshots.

`test_udp` covers native loopback, lifecycle, endpoint validation, bounded peers,
measured finite waits, signal interruption, truncation, moves, limits and clock
provenance independent of `Time` clock selection. On EVL it checks
configuration rejection then returns the explicit CTest skip code 77: it is
**not** an OOB network runtime pass. The EVL-only `test_udp_evl_contract` uses
link-wrapped calls with the actual SDK headers to check deadlines, errno,
truncation, socket options, port rejection, attachment and route recovery
without a kernel/network; its pass is **also not** an OOB runtime pass.
`udp_probe` is a bounded two-peer echo
exercise compiled for either platform:

```text
udp_probe send|echo local-ip local-port peer-ip peer-port interface|- count
```

Run the echo peer first and the send peer afterwards (initial echo wait is
30 seconds; subsequent receives time out after two seconds).
For STD loopback, use `127.0.0.1`, two distinct
ports, and `-` for the interface. For EVL, provision matching IPv4 routes,
EVL-enabled interfaces and ingress diversion/VLAN configuration first; a normal
Linux UDP peer cannot bypass the EVL ingress classification requirements.
EVL requires an OOB-capable NIC driver by default. The probe does not alter NIC,
VLAN or global network configuration. On EVL it requires memory locking, eager
executable symbol binding, successful attachment and OOB entry; it measures the
thread's in-band-switch counter around the exchange and fails on demotions or
ending in-band. It reports counts, errors and local userspace clock provenance,
not latency or synchronization accuracy. Both peers must be in the same
explicitly trusted test network. Do not send probes to arbitrary third-party
endpoints. Do not enable ports, change VLANs or interrupt live graphs without
operator approval.

Before downstream adoption, validate native tests, pinned-SDK cross-build,
EVL-kernel runtime and STD/EVL interoperability. Physical NIC/driver tests are
required for timing claims. See the upstream [networking architecture](
https://v4.xenomai.org/core/net/index.html) and [network API](
https://v4.xenomai.org/core/user-api/net/index.html), plus [OOB I/O semantics](
https://v4.xenomai.org/core/user-api/io/index.html).

Three modes are available through `MailboxConfig` — same `Mailbox<>` API for all:

| Mode | `MailboxConfig` | Transport | Use case |
|---|---|---|---|
| **Local** | default | EVL ring in heap | Single process, multiple threads |
| **Public** | `cross_process = true` | EVL ring in POSIX SHM | Multiple processes, same machine |
| **Network** | `network = true` | EVL OOB UDP (IPv4) | Multiple machines, cross-machine RT |
| *(TIMS)* | *(STD platform)* | TCP sockets via router | Non-RT / compatibility with RACK |

### Mailbox addressing

Mailbox IDs follow the RACK/TiMS convention — the 32-bit address is split into four 8-bit fields:

```
 31      24  23      16  15       8  7        0
┌──────────┬──────────┬──────────┬──────────┐
│ system   │  class   │ instance │  local   │
│   id     │   id     │   id     │   id     │
└──────────┴──────────┴──────────┴──────────┘
```

- **system_id** — identifies the host machine (used for OOB UDP routing)
- **class_id** — the component class (e.g. LadarScanner, Chassis)
- **instance_id** — disambiguates multiple components of the same class
- **local_id** — 0 = command mailbox, others = data/reply mailboxes within a component

### Wire format

`WireHeader` / `WireMessage<T>` is byte-compatible with **RACK**'s `tims_msg_head`.
Existing RACK and CommRaT nodes connect to `corerat-router-tcp` without modification.

---

## Getting Started

### Prerequisites

| Dependency | Notes |
|---|---|
| **CMake ≥ 3.25** | Build system |
| **GCC ≥ 13** or **Clang ≥ 17** | C++20 required |
| **[SeRTial](https://github.com/mattih11/SeRTial)** | Zero-allocation compile-time serialization |
| **libevl** *(EVL platform only)* | Xenomai 4 EVL runtime; provided by the RaTOS SDK |

### Build

```bash
# Standard platform (POSIX sockets, no EVL kernel required)
cmake --preset debug
cmake --build --preset debug --parallel $(nproc)

# Run tests
cd build/debug && ctest --output-on-failure
```

### Build for EVL (Xenomai 4)

Use the RaTOS SDK and `evl-dev.sh` — see [EVL Testing with RaTOS](#evl-testing-with-ratos).

```bash
scripts/evl-dev.sh --cross evl-cross
```

---

## Quick API Reference

### Defining messages

```cpp
#include "corerat/messaging/wire_message.hpp"
#include "corerat/messaging/message_id.hpp"

// Define payloads (must be SeRTial-serializable)
struct PingPayload { uint32_t seq; uint64_t timestamp_ns; };
struct PongPayload { uint32_t seq; uint64_t timestamp_ns; uint64_t latency_ns; };

// Wrap in MessageDefinition: <Payload, Prefix, SubPrefix, LocalID>
using PingDef = MessageDefinition<PingPayload, MessagePrefix::UserDefined,
                                  UserSubPrefix::Data, 1>;
using PongDef = MessageDefinition<PongPayload, MessagePrefix::UserDefined,
                                  UserSubPrefix::Data, 2>;
```

### Creating a mailbox

```cpp
#include "corerat/ipc/mailbox.hpp"

// Mailbox<> is typed by the message definitions it handles
using PingPongMailbox = Mailbox<PingDef, PongDef>;

MailboxConfig cfg;
cfg.mailbox_id = 0x00012000;   // system 0, class 1, instance 2, local 0

PingPongMailbox mbx(cfg);
mbx.start();
```

### Sending and receiving

```cpp
// Send
WireMessage<PingPayload> msg;
msg.payload = { .seq = 42, .timestamp_ns = Time::now() };
mbx.send(msg, DEST_MAILBOX_ID);

// Receive a specific type
WireMessage<PongPayload> reply;
if (mbx.receive(reply, Milliseconds(100))) {
    // reply.payload.latency_ns etc.
}

// Receive any registered type via a visitor lambda
mbx.receive_any_for(Seconds(1), [&](auto&& msg) {
    using T = std::decay_t<decltype(msg)>;
    if constexpr (std::is_same_v<T, WireMessage<PingPayload>>) { ... }
    if constexpr (std::is_same_v<T, WireMessage<PongPayload>>) { ... }
});
```

### Cross-process (same machine, EVL)

```cpp
cfg.cross_process = true;   // uses POSIX SHM ring instead of heap ring
// everything else identical
```

---

## RT Logging

`#include <corerat/logging/logging.hpp>`

CoreRaT provides a zero-allocation, OOB-safe logging service that works on both the STD and EVL platforms.

### Design

```
RT thread (corerat::Thread)          in-band drain thread (std::thread)
────────────────────────────         ──────────────────────────────────
RTLOG_INFO(logger_) << "v=" << v;    (woken by ConditionVariable)
  → RtLogStream assembles message        for each entry in ring:
    in a sertial::fixed_string<N>            sink.write(entry)
  → ~RtLogStream calls commit()                 TerminalSink → printf
      corerat::Mutex lock                        TimsSink    → TCP send
      write to ring slot
      signal ConditionVariable
      unlock
```

**Key properties:**

| Property | Behaviour |
|---|---|
| RT commit path | OOB-safe: `evl_mutex` on EVL, `std::mutex` on STD |
| Ring-full policy | Drop newest entry — RT thread **never blocks** |
| Drain thread | Plain `std::thread` (NOT `corerat::Thread`) so it stays in-band on EVL and may call `printf` / `::send` |
| Heap allocation | Zero in the hot path — `fixed_string<MaxMsgLen>` on the stack |
| Exceptions | None — all `operator<<` overloads and `commit()` are `noexcept` |
| Float formatting | Custom fixed-point (`sertial::rt::append_double`) — no `glibc` float functions |

### Quick start

```cpp
#include <corerat/logging/logging.hpp>

class MySensor {
    corerat::RtLogger<64> logger_{mailbox_id_};
    corerat::TerminalSink terminal_sink_{};

    int moduleInit() {
        logger_.add_sink(&terminal_sink_);
        logger_.start_drain();    // spawns the in-band drain thread
        return 0;
    }

    void moduleCleanup() {
        logger_.stop_drain();     // flushes ring, joins drain thread
    }

    void loop() {
        RTLOG_INFO(logger_)  << "speed=" << speed_ << " hdg=" << heading_;
        RTLOG_ERROR(logger_) << "fault=0x" << corerat::RtHex{fault_code_};
        RTLOG_DEBUG(logger_) << "temp=" << temp_ << " (raw=" << raw_ << ")";
    }
};
```

### Supported `operator<<` types

| Type | Example |
|---|---|
| `const char*` | `<< "label"` |
| `int32_t`, `int64_t` | `<< -42` |
| `uint32_t`, `uint64_t` | `<< 42u` |
| `float`, `double` | `<< 3.14f` (3 decimal places by default) |
| `bool` | `<< true` → `"true"` |
| `RtHex{v}` / `RtHex32{v}` | `<< RtHex{0xDEAD}` → `"0xDEAD"` |
| `sertial::fixed_string<N>` | direct append, no copy |

For custom decimal precision use `sertial::rt::append_double<N, Decimals>()` directly.

### Log levels

Levels map to GDOS/TiMS wire types for RaTGUI compatibility:

| Level | `RTLOG_*` macro | GDOS wire type | Typical use |
|---|---|---|---|
| `Fatal` | `RTLOG_FATAL` | `GDOS_MSG_PRINT` (-124) | System-critical, always shown |
| `Error` | `RTLOG_ERROR` | `GDOS_MSG_ERROR` (-125) | Recoverable error |
| `Warn`  | `RTLOG_WARN`  | `GDOS_MSG_WARNING` (-126) | Unexpected but non-fatal |
| `Info`  | `RTLOG_INFO`  | `GDOS_MSG_DBG_INFO` (-127) | Normal status |
| `Debug` | `RTLOG_DEBUG` | `GDOS_MSG_DBG_DETAIL` (-128) | Developer detail |
| `Trace` | `RTLOG_TRACE` | `GDOS_MSG_DBG_DETAIL` (-128) | Hot-path tracing |

Entries below `logger_.level()` are filtered at the `RtLogStream` constructor — the `operator<<` chain is **never entered**, making filtered-out log lines zero-cost.

Runtime level changes are thread-safe:

```cpp
logger_.set_level(corerat::LogLevel::Warn);  // suppress Info + Debug + Trace
```

### Sinks

| Sink | Header | Description |
|---|---|---|
| `TerminalSink` | `logging/log_sink.hpp` | Coloured `printf` output: `[HH:MM:SS.mmm] [LEVEL] [src=XXXXXXXX] message` |
| `TimsSink` | `logging/log_sink.hpp` | Sends GDOS TiMS frames to `corerat-router-tcp` → RaTGUI |
| Custom | implement `ILogSink` | Override `void write(const RtLogEntry<>&) noexcept` |

`TimsSink` takes a borrowed TCP socket file descriptor:

```cpp
corerat::TimsSink tims_sink_{tcp_fd_, mailbox_id_};
logger_.add_sink(&tims_sink_);
```

Up to 4 sinks per logger. All sinks run in the in-band drain thread; they may block.

### Template parameters

```cpp
corerat::RtLogger<RingSize, MaxMsgLen>
//  RingSize  — ring slot count, must be power-of-2 (default 64)
//  MaxMsgLen — max chars per message, excl. null terminator (default 256)
```

Memory footprint per logger (on stack / as a member): `RingSize × (8 + 4 + 1 + MaxMsgLen + 4)` bytes.  
Default `RtLogger<64, 256>` ≈ **17 KB**.

A tight-loop trace logger that only needs short messages:

```cpp
corerat::RtLogger<128, 64> trace_logger_{mailbox_id_};  // ≈ 10 KB
```

---

## Cross-machine RT (EVL Network Mode)

Mode::Network uses the EVL out-of-band UDP stack for zero-demotion cross-machine
real-time communication — the EVL equivalent of what RACK used RTnet for on Xenomai 3.

### How it works

- Each mailbox binds an OOB UDP socket to `INADDR_ANY` on port `42000 + (mailbox_id & 0x7FFF)`
- Routing is keyed on **system_id** (top byte of mailbox_id): one IP per host, not one per mailbox
- `evl_net_solicit()` primes EVL's ARP/route front-caches at startup so every `oob_sendmsg()` stays on the OOB stage
- No router process on the RT data path

### Host setup (once per machine)

```bash
# Enable OOB port on the network interface
evl net -ei eth0

# Optional: manually solicit a peer (also done automatically at mailbox start)
evl net -Si eth0 10.10.10.11
```

For a **dedicated RT link** (one NIC per machine, direct or via switch): use `eth0` directly.
For a **shared NIC** (RT + non-RT traffic on one interface): use a VLAN device:

```bash
ip link add link eth0 name eth0.42 type vlan id 42
ip addr add 10.10.10.10/24 dev eth0.42
evl net -ei eth0.42
```

### Configuration

```cpp
MailboxConfig cfg;
cfg.mailbox_id       = 0x00012000;  // system_id=0, rest of address...
cfg.local_system_id  = 0;           // this host's system_id (= top byte of mailbox_id)
cfg.network          = true;

// Route table: one entry per remote host
cfg.network_route_count = 1;
cfg.network_routes[0] = {
    .system_id = 1,           // remote host's system_id
    .ip        = "10.10.10.11"
};

// On the remote host (system_id=1, IP 10.10.10.11):
// cfg.mailbox_id      = 0x01034000;
// cfg.local_system_id = 1;
// cfg.network_routes[0] = { .system_id = 0, .ip = "10.10.10.10" };
```

Sending to `0x01034000` from host 0 automatically routes to `10.10.10.11`, port `42000 + (0x3400 & 0x7FFF) = 55296`.

### Real-time guarantees

| NIC driver | OOB send latency | Thread stays OOB? |
|---|---|---|
| OOB-capable (adapted) | Hardware-limited, fully deterministic | Yes |
| Standard (non-adapted) | Depends on in-band kernel latency | Yes — EVL offloads TX but does not demote the caller |

With a PREEMPT_RT kernel and a standard NIC the latency is typically in the low hundreds of microseconds range. With an OOB-capable driver it is hardware-limited (sub-10 µs over a dedicated link).

---

## TCP Router

`corerat-router-tcp` is a drop-in replacement for the RACK `TimsRouterTcp` daemon.

```bash
./build/debug/corerat-router-tcp           # default port 2000
./build/debug/corerat-router-tcp --port 2001 --max-msg-size 65536
```

Nodes connect over TCP, register their mailbox IDs, and the router forwards frames by destination mailbox address. The TCP router is used by the STD (TIMS) platform and the EVL `cross_process = false` path is only local. The EVL Network mode bypasses the router entirely.

---

## Ping-Pong Test

```bash
./build/debug/corerat-router-tcp &
./build/debug/test/pong_node
./build/debug/test/ping_node
```

Or via CTest:

```bash
cd build/debug && ctest -L integration -V
```

---

## CMake Integration

```cmake
find_package(CoreRaT REQUIRED)
target_link_libraries(my_module PUBLIC CoreRaT::corerat_tims)
```

---

## EVL Testing with RaTOS

`scripts/evl-dev.sh` boots an EVL kernel in QEMU, cross-compiles, deploys, and runs the full test suite.

```bash
scripts/evl-dev.sh                          # cross-compile + deploy + run all tests
scripts/evl-dev.sh --cross evl-cross        # cross-compile only (fast CI check)
scripts/evl-dev.sh --cross --shell          # interactive shell on EVL guest
```

Pin the RaTOS release in `.corerat.env`:

```bash
RATOS_RELEASE_TAG=v0.0.7
```

---

## Credits

### RACK — Robotics Application Construction Kit

CoreRaT is **wire-compatible with RACK**, an open-source robotics middleware developed at the
**University of Hannover** (Institute for Systems Engineering - RTS, Professor Bernardo Wagner).

RACK defines the **TiMS** wire protocol — the 16-byte `tims_msg_head` frame that `WireHeader` mirrors exactly, the TCP router protocol that `corerat-router-tcp` implements, and the mailbox addressing scheme that `MessageDefinition<>` preserves.

RACK authors: Joerg Langenberg, Marko Reimer, Jan Kiszka, Oliver Wulf, Sebastian Smolorz and contributors.  
RACK source: <https://github.com/smolorz/RACK> — licensed GPL v2 (or later).

CoreRaT introduces no RACK library dependency; the wire protocol is re-implemented from scratch in C++20.

### SeRTial

Zero-allocation compile-time serialization by [@mattih11](https://github.com/mattih11).  
Source: <https://github.com/mattih11/SeRTial>

### RaTOS

Xenomai 4 / EVL kernel image and SDK used for EVL testing, by [@mattih11](https://github.com/mattih11).  
Source: <https://github.com/mattih11/RaTOS>

---

## License

GPL v3 — see LICENSE for the full text.
The RACK wire protocol constants re-implemented here are also GPL v2.
