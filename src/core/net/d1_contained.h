// SPDX-FileCopyrightText: Copyright 2026 D1 Reimagined contributors
// SPDX-License-Identifier: GPL-2.0-or-later

// D1 FORK-LOCAL: contained network (D1_NET_CONTAINED).
//
// Destiny rejects 127.0.0.1 as its own address, so the guest is shown V (D1_GUEST_IP, default
// 10.77.0.2) while the host side uses a loopback address B (D1_NET_CONTAINED). Every other
// destination is refused. B may be 127.0.0.1 only with D1_NET_HOST_PORTS, the host ports the guest
// may reach; guest connects, sends and binds on 127.0.0.1 outside that list are refused. The
// address and name rules here are pure: no socket calls.

#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "common/types.h"

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <netinet/in.h>
#include <sys/socket.h>
#endif

namespace Core::Net::D1Contained {

enum class Mode {
    Off, // D1_NET_CONTAINED not set at all: nothing changes
    Contained,
    FailClosed, // set but invalid: everything is refused
};

struct Config {
    Mode mode = Mode::Off;
    u32 relay = 0; // B, host byte order
    u32 guest = 0; // V
    u32 bind = 0;  // G: where guest binds go on the host
    std::unordered_set<std::string> names;
    std::string error;              // why FailClosed
    size_t ignored_hosts_lines = 0; // D1_NET_HOSTS lines that could not be used
    u16 low_port_offset = 0;        // D1_NET_LOW_PORT_OFFSET: guest ports below 1024 go to port+N
    bool has_host_ports = false;    // D1_NET_HOST_PORTS was given (and valid)
    std::vector<u16> host_ports;    // the only host ports (after the offset) the guest may reach
};

inline constexpr u32 LoopbackAddress = 0x7f000001;
inline constexpr size_t MaxHostPorts = 16;
inline constexpr u16 RelayShadnetPort = 31313; // the relay's role-1 listener, never a guest bind
inline constexpr const char* DefaultGuestAddress = "10.77.0.2";

std::optional<u32> ParseIpv4(std::string_view text);
std::string FormatIpv4(u32 address);

// "IP name [name...]" lines, # comments, an optional UTF-8 BOM. Names are lower case, without a
// trailing dot, once each. A line whose address or a name cannot be used counts in *ignored.
std::vector<std::string> ParseHostsFile(std::string_view text, size_t* ignored = nullptr);

inline constexpr size_t MaxHostsFileBytes = 1 << 20;

// Only TCP streams and UDP datagrams may be created; raw sockets and ICMP never.
bool SocketKindAllowed(int family, int type, int protocol);

// The third loopback address for guest binds: B's last octet changed to .1, or to .3 or .4 when
// that would be 127.0.0.1 or B itself.
u32 BindAddressFor(u32 relay);

// hosts_set: D1_NET_HOSTS was given; hosts_text is nullopt when it could not be read.
Config BuildConfig(const std::optional<std::string>& contained,
                   const std::optional<std::string>& guest_ip, bool hosts_set,
                   const std::optional<std::string>& hosts_text,
                   const std::optional<std::string>& low_port_offset = std::nullopt,
                   const std::optional<std::string>& host_ports = std::nullopt);
std::string StartupMessage(const Config& config);
// True when the config has no host port list, or the (host byte order) port is in it.
bool HostPortAllowed(const Config& config, u16 port);

enum class NameKind {
    Localhost, // keep the existing handling (also what mode Off answers)
    Literal,   // an IPv4 literal; the connect rule decides
    Guest,     // a D1_NET_HOSTS name: resolves to V
    Refused,
};
struct NameResult {
    NameKind kind;
    u32 address; // Literal and Guest: host byte order
};
NameResult ResolveName(const Config& config, std::string_view name);

// The guest's sockaddr rewritten for the host. False: refuse. Mode Off copies the address.
bool TranslateDestination(const Config& config, const sockaddr* addr, socklen_t len,
                          sockaddr_storage* out, socklen_t* out_len);
bool TranslateBind(const Config& config, const sockaddr* addr, socklen_t len, sockaddr_storage* out,
                   socklen_t* out_len);
// B and G become V; with bound_any, G becomes 0.0.0.0, what the guest bound. With a low port
// offset, a port in [N, N+1023] on B is shown as the guest port it stands for (minus N).
void TranslateToGuest(const Config& config, sockaddr* addr, socklen_t len, bool bound_any);

// The emulator's own clients: a loopback literal, V (as B) or a D1_NET_HOSTS name (as B).
// Returns the address to connect to, or nullopt to fail as offline.
std::optional<std::string> EmulatorConnectAddress(const Config& config, std::string_view host);
std::optional<std::string> UrlHost(std::string_view url);

// With a low port offset, scheme://host[:port][path] for a host that goes to the relay and whose
// effective port (explicit, else 80/443) is below 1024 gets port+N; anything else is returned as
// given. Build the client from this and pass the ORIGINAL URL to ContainHttpClient.
std::string ContainedBaseUrl(std::string_view base_url);
// The original authority ("name" or "name:port") for the Host header, only when ContainedBaseUrl
// moved the port; nullopt otherwise.
std::optional<std::string> ContainedHostHeader(std::string_view base_url);

std::string Describe(const sockaddr* addr, socklen_t len);

// Distinct refused destinations: each is logged once, up to 64, then one overflow notice.
enum class RefusalAction { Log, LogOverflowNotice, Silent };
class RefusalTracker {
public:
    RefusalAction Note(const std::string& key);

private:
    std::unordered_set<std::string> seen_;
    bool overflow_noted_ = false;
};
inline constexpr size_t MaxRefusalsLogged = 64;
inline constexpr size_t MaxRefusalKeyChars = 200;

enum class LogLevel { Info, Warning, Error };
using LogSink = void (*)(LogLevel level, const std::string& message);
// Messages from before the sink was set are delivered when it is.
void SetLogSink(LogSink sink);

// From the environment, once. Logs the startup line.
const Config& Active();
// Tests only: a fixed configuration in place of the environment (nullptr restores it). Forgets
// the refusals noted so far.
void OverrideForTesting(const Config* config);
inline bool Enabled() {
    return Active().mode != Mode::Off;
}
void NoteRefused(const std::string& key);

// Gives an httplib-style client the loopback address to connect to. False: refuse (offline).
template <class Client>
bool ContainHttpClient(Client& client, std::string_view base_url) {
    const Config& config = Active();
    if (config.mode == Mode::Off) {
        return true;
    }
    const auto host = UrlHost(base_url);
    const auto address = host ? EmulatorConnectAddress(config, *host) : std::nullopt;
    if (!address) {
        NoteRefused("url:" + std::string(host ? *host : base_url));
        return false;
    }
    client.set_hostname_addr_map({{*host, *address}});
    client.set_follow_location(false); // a redirect could name another host
    // The host the client will resolve must be exactly the key of the map.
    if (client.host() != *host) {
        NoteRefused("url:" + std::string(*host) + " (client host differs)");
        return false;
    }
    return true;
}

} // namespace Core::Net::D1Contained
