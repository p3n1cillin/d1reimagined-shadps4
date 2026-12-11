// SPDX-FileCopyrightText: Copyright 2026 D1 Reimagined contributors
// SPDX-License-Identifier: GPL-2.0-or-later

// D1 FORK-LOCAL: contained network (D1_NET_CONTAINED), see d1_contained.h.

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>

#include "core/net/d1_contained.h"

namespace Core::Net::D1Contained {

namespace {

std::string_view Trim(std::string_view text) {
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front()))) {
        text.remove_prefix(1);
    }
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back()))) {
        text.remove_suffix(1);
    }
    return text;
}

std::string NormalizeName(std::string_view name) {
    std::string out(name);
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (!out.empty() && out.back() == '.') {
        out.pop_back();
    }
    return out;
}

bool IsLoopbackRange(u32 address) {
    return (address >> 24) == 127;
}

bool ValidRelay(u32 address, bool has_host_ports) {
    return IsLoopbackRange(address) && (address != LoopbackAddress || has_host_ports) &&
           address != 0x7f000000 && address != 0x7fffffff;
}

bool ParseHostPorts(std::string_view text, std::vector<u16>* out) {
    size_t pos = 0;
    while (true) {
        const size_t end = text.find(',', pos);
        const std::string_view part =
            Trim(text.substr(pos, end == std::string_view::npos ? end : end - pos));
        if (part.empty() || part.size() > 5 || out->size() >= MaxHostPorts) {
            return false;
        }
        u32 value = 0;
        for (const char c : part) {
            if (c < '0' || c > '9') {
                return false;
            }
            value = value * 10 + static_cast<u32>(c - '0');
        }
        if (value < 1 || value > 65535) {
            return false;
        }
        out->push_back(static_cast<u16>(value));
        if (end == std::string_view::npos) {
            return true;
        }
        pos = end + 1;
    }
}

bool ValidGuest(u32 address) {
    return address != 0 && !IsLoopbackRange(address) && address < 0xe0000000;
}

bool Copy(const sockaddr* addr, socklen_t len, sockaddr_storage* out, socklen_t* out_len) {
    if (addr == nullptr || len == 0 || len > sizeof(sockaddr_storage)) {
        return false;
    }
    std::memset(out, 0, sizeof(*out));
    std::memcpy(out, addr, len);
    *out_len = len;
    return true;
}

bool Ipv4Address(const sockaddr* addr, socklen_t len, u32* ip, u16* port) {
    if (addr == nullptr || addr->sa_family != AF_INET || len < sizeof(sockaddr_in)) {
        return false;
    }
    const auto* in = reinterpret_cast<const sockaddr_in*>(addr);
    *ip = ntohl(in->sin_addr.s_addr);
    *port = in->sin_port;
    return true;
}

void MakeIpv4(u32 ip, u16 port, sockaddr_storage* out, socklen_t* out_len) {
    std::memset(out, 0, sizeof(*out));
    auto* in = reinterpret_cast<sockaddr_in*>(out);
    in->sin_family = AF_INET;
    in->sin_port = port;
    in->sin_addr.s_addr = htonl(ip);
    *out_len = sizeof(sockaddr_in);
}

struct Shared {
    std::mutex mutex;
    RefusalTracker tracker;
    LogSink sink = nullptr;
    std::vector<std::pair<LogLevel, std::string>> pending;
};

Shared& State() {
    static Shared shared;
    return shared;
}

void Emit(LogLevel level, const std::string& message) {
    Shared& s = State();
    std::scoped_lock lock{s.mutex};
    if (s.sink != nullptr) {
        s.sink(level, message);
    } else if (s.pending.size() < 256) {
        s.pending.emplace_back(level, message);
    }
}

std::optional<std::string> Getenv(const char* name) {
    const char* value = std::getenv(name);
    if (value == nullptr) {
        return std::nullopt;
    }
    return std::string(value);
}

Config LoadFromEnvironment() {
    const auto contained = Getenv("D1_NET_CONTAINED");
    const auto guest_ip = Getenv("D1_GUEST_IP");
    const auto hosts_path = Getenv("D1_NET_HOSTS");
    std::optional<std::string> hosts_text;
    if (contained && hosts_path) {
        std::error_code size_error;
        const auto size =
            std::filesystem::file_size(std::filesystem::path(*hosts_path), size_error);
        if (!size_error && size <= MaxHostsFileBytes) {
            std::ifstream file(std::filesystem::path(*hosts_path), std::ios::binary);
            if (file) {
                std::string text(std::istreambuf_iterator<char>(file), {});
                if (!file.bad()) {
                    hosts_text = std::move(text);
                }
            }
        }
    }
    const auto low_port_offset = Getenv("D1_NET_LOW_PORT_OFFSET");
    const auto host_ports = Getenv("D1_NET_HOST_PORTS");
    Config config = BuildConfig(contained, guest_ip, hosts_path.has_value(), hosts_text,
                                low_port_offset, host_ports);
    if (config.mode == Mode::Contained) {
        Emit(LogLevel::Info, StartupMessage(config));
        if (config.low_port_offset != 0) {
            Emit(LogLevel::Info, "D1 contained network: ports below 1024 to the relay +" +
                                     std::to_string(config.low_port_offset));
        }
        if (config.ignored_hosts_lines != 0) {
            Emit(LogLevel::Warning,
                 "D1 contained network: " + std::to_string(config.ignored_hosts_lines) +
                     " lines ignored in D1_NET_HOSTS");
        }
    } else if (config.mode == Mode::FailClosed) {
        Emit(LogLevel::Error,
             "D1 contained network: " + config.error + "; refusing all network traffic");
    }
    return config;
}

std::atomic<const Config*> g_override{nullptr};

} // namespace

std::optional<u32> ParseIpv4(std::string_view text) {
    u32 result = 0;
    int parts = 0;
    size_t pos = 0;
    while (true) {
        const size_t end = text.find('.', pos);
        const std::string_view part =
            text.substr(pos, end == std::string_view::npos ? end : end - pos);
        if (part.empty() || part.size() > 3 || (part.size() > 1 && part.front() == '0')) {
            return std::nullopt;
        }
        u32 value = 0;
        for (const char c : part) {
            if (c < '0' || c > '9') {
                return std::nullopt;
            }
            value = value * 10 + static_cast<u32>(c - '0');
        }
        if (value > 255 || ++parts > 4) {
            return std::nullopt;
        }
        result = (result << 8) | value;
        if (end == std::string_view::npos) {
            break;
        }
        pos = end + 1;
    }
    return parts == 4 ? std::optional<u32>(result) : std::nullopt;
}

std::string FormatIpv4(u32 address) {
    return std::to_string(address >> 24) + '.' + std::to_string((address >> 16) & 255) + '.' +
           std::to_string((address >> 8) & 255) + '.' + std::to_string(address & 255);
}

std::vector<std::string> ParseHostsFile(std::string_view text, size_t* ignored) {
    std::vector<std::string> names;
    std::unordered_set<std::string> seen;
    size_t ignored_lines = 0;
    if (text.substr(0, 3) == "\xEF\xBB\xBF") {
        text.remove_prefix(3);
    }
    const auto usable_name = [](const std::string& name) {
        return !name.empty() && name.size() <= 253 &&
               std::all_of(name.begin(), name.end(), [](unsigned char c) {
                   return std::isalnum(c) || c == '.' || c == '-' || c == '_';
               });
    };
    size_t pos = 0;
    while (pos <= text.size()) {
        size_t end = text.find('\n', pos);
        if (end == std::string_view::npos) {
            end = text.size();
        }
        std::string_view line = text.substr(pos, end - pos);
        pos = end + 1;
        if (const size_t hash = line.find('#'); hash != std::string_view::npos) {
            line = line.substr(0, hash);
        }
        bool first = true;
        bool bad = false;
        size_t line_names = 0;
        while (true) {
            line = Trim(line);
            if (line.empty()) {
                if (!first && line_names == 0) {
                    bad = true; // an address and no name
                }
                break;
            }
            size_t token_end = 0;
            while (token_end < line.size() &&
                   !std::isspace(static_cast<unsigned char>(line[token_end]))) {
                ++token_end;
            }
            const std::string_view token = line.substr(0, token_end);
            line.remove_prefix(token_end);
            if (first) {
                first = false;
                if (!ParseIpv4(token)) {
                    bad = true;
                    break;
                }
                continue;
            }
            std::string name = NormalizeName(token);
            if (!usable_name(name)) {
                bad = true;
                continue;
            }
            ++line_names;
            if (name != "localhost" && seen.insert(name).second) {
                names.push_back(std::move(name));
            }
        }
        if (bad) {
            ++ignored_lines;
        }
    }
    if (ignored != nullptr) {
        *ignored = ignored_lines;
    }
    return names;
}

u32 BindAddressFor(u32 relay) {
    for (const u32 last : {1u, 3u, 4u}) {
        const u32 candidate = (relay & 0xffffff00u) | last;
        if (candidate != relay && candidate != LoopbackAddress) {
            return candidate;
        }
    }
    return 0; // unreachable: three candidates, two exclusions
}

Config BuildConfig(const std::optional<std::string>& contained,
                   const std::optional<std::string>& guest_ip, bool hosts_set,
                   const std::optional<std::string>& hosts_text,
                   const std::optional<std::string>& low_port_offset,
                   const std::optional<std::string>& host_ports) {
    Config config;
    if (!contained) {
        return config; // not set at all: off. Set but blank is an error.
    }
    config.mode = Mode::FailClosed;
    const auto relay = ParseIpv4(Trim(*contained));
    if (relay && *relay == LoopbackAddress && !host_ports) {
        config.error = "D1_NET_CONTAINED=127.0.0.1 needs D1_NET_HOST_PORTS (the only host ports "
                       "the guest may reach)";
        return config;
    }
    std::vector<u16> ports;
    if (host_ports && !ParseHostPorts(*host_ports, &ports)) {
        config.error = "D1_NET_HOST_PORTS=" + *host_ports +
                       " is not a list of 1 to 16 ports (1..65535) separated by commas";
        return config;
    }
    if (!relay || !ValidRelay(*relay, host_ports.has_value())) {
        config.error = "D1_NET_CONTAINED=" + *contained +
                       " is not an IPv4 address in 127.0.0.0/8 (127.0.0.1 only with "
                       "D1_NET_HOST_PORTS)";
        return config;
    }
    const std::string guest_text =
        guest_ip && !Trim(*guest_ip).empty() ? std::string(Trim(*guest_ip)) : DefaultGuestAddress;
    const auto guest = ParseIpv4(guest_text);
    if (!guest || !ValidGuest(*guest)) {
        config.error = "D1_GUEST_IP=" + guest_text + " is not a usable guest address";
        return config;
    }
    if (hosts_set && !hosts_text) {
        config.error = "D1_NET_HOSTS is set but cannot be read";
        return config;
    }
    if (low_port_offset && !Trim(*low_port_offset).empty()) {
        const std::string_view text = Trim(*low_port_offset);
        u32 offset = 0;
        bool valid = text.size() <= 5;
        for (const char c : text) {
            if (c < '0' || c > '9') {
                valid = false;
                break;
            }
            offset = offset * 10 + static_cast<u32>(c - '0');
        }
        // 1023 + N must still be a port.
        if (!valid || offset < 1 || offset > 64511) {
            config.error =
                "D1_NET_LOW_PORT_OFFSET=" + *low_port_offset + " is not a port offset (1..64511)";
            return config;
        }
        config.low_port_offset = static_cast<u16>(offset);
    }
    config.has_host_ports = host_ports.has_value();
    config.host_ports = std::move(ports);
    config.relay = *relay;
    config.guest = *guest;
    config.bind = *relay == LoopbackAddress ? LoopbackAddress : BindAddressFor(*relay);
    if (hosts_text) {
        for (std::string& name : ParseHostsFile(*hosts_text, &config.ignored_hosts_lines)) {
            config.names.insert(std::move(name));
        }
    }
    config.mode = Mode::Contained;
    return config;
}

std::string StartupMessage(const Config& config) {
    std::string message = "D1 contained network: " + FormatIpv4(config.guest) + " -> " +
                          FormatIpv4(config.relay) + ", " + std::to_string(config.names.size()) +
                          " names, everything else refused";
    if (config.has_host_ports) {
        message += ", host ports only:";
        for (size_t i = 0; i < config.host_ports.size(); ++i) {
            message += (i == 0 ? " " : ",") + std::to_string(config.host_ports[i]);
        }
    }
    return message;
}

bool HostPortAllowed(const Config& config, u16 port) {
    return !config.has_host_ports || std::find(config.host_ports.begin(), config.host_ports.end(),
                                               port) != config.host_ports.end();
}

NameResult ResolveName(const Config& config, std::string_view name) {
    if (config.mode == Mode::Off) {
        return {NameKind::Localhost, 0};
    }
    if (config.mode == Mode::FailClosed) {
        return {NameKind::Refused, 0};
    }
    const std::string normal = NormalizeName(name);
    if (normal == "localhost") {
        return {NameKind::Localhost, LoopbackAddress};
    }
    if (const auto literal = ParseIpv4(normal)) {
        return {NameKind::Literal, *literal};
    }
    if (config.names.contains(normal)) {
        return {NameKind::Guest, config.guest};
    }
    return {NameKind::Refused, 0};
}

bool TranslateDestination(const Config& config, const sockaddr* addr, socklen_t len,
                          sockaddr_storage* out, socklen_t* out_len) {
    if (config.mode == Mode::Off) {
        return Copy(addr, len, out, out_len);
    }
    u32 ip;
    u16 port;
    if (config.mode != Mode::Contained || !Ipv4Address(addr, len, &ip, &port)) {
        return false;
    }
    if (ip == config.guest) {
        // D1 FORK-LOCAL: Linux keeps ports below 1024 for root, so under Wine/Proton the relay
        // cannot bind them; the guest still connects to 80/443 and the relay listens at port+N.
        const u32 host_port = ntohs(port);
        if (config.low_port_offset != 0 && host_port < 1024) {
            port = htons(static_cast<u16>(host_port + config.low_port_offset));
        }
        if (!HostPortAllowed(config, ntohs(port))) {
            return false;
        }
        MakeIpv4(config.relay, port, out, out_len);
        return true;
    }
    if (ip == LoopbackAddress) {
        // D1 FORK-LOCAL: with B = 127.0.0.1 this is the relay too, so the port list applies.
        if (config.relay == LoopbackAddress && !HostPortAllowed(config, ntohs(port))) {
            return false;
        }
        MakeIpv4(ip, port, out, out_len);
        return true;
    }
    return false;
}

bool TranslateBind(const Config& config, const sockaddr* addr, socklen_t len, sockaddr_storage* out,
                   socklen_t* out_len) {
    if (config.mode == Mode::Off) {
        return Copy(addr, len, out, out_len);
    }
    u32 ip;
    u16 port;
    if (config.mode != Mode::Contained || !Ipv4Address(addr, len, &ip, &port)) {
        return false;
    }
    // D1 FORK-LOCAL: with B = 127.0.0.1 (a Mac has no other loopback address) G is 127.0.0.1 too,
    // so a guest listener shares the user's localhost. Its port must not be one the relay listens
    // on; other fixed ports stay allowed because the game's own are not known.
    const bool shared_loopback = config.relay == LoopbackAddress;
    if (shared_loopback && port != 0 &&
        (HostPortAllowed(config, ntohs(port)) || ntohs(port) == RelayShadnetPort) &&
        config.has_host_ports) {
        return false;
    }
    if (ip == 0 || ip == config.guest) {
        MakeIpv4(config.bind, port, out, out_len);
        return true;
    }
    if (ip == LoopbackAddress) {
        MakeIpv4(ip, port, out, out_len);
        return true;
    }
    return false;
}

void TranslateToGuest(const Config& config, sockaddr* addr, socklen_t len, bool bound_any) {
    if (config.mode != Mode::Contained) {
        return;
    }
    u32 ip;
    u16 port;
    if (!Ipv4Address(addr, len, &ip, &port)) {
        return;
    }
    if (ip == config.bind && bound_any && config.bind != config.relay) {
        reinterpret_cast<sockaddr_in*>(addr)->sin_addr.s_addr = htonl(0);
    } else if (ip == config.relay || ip == config.bind) {
        auto* in = reinterpret_cast<sockaddr_in*>(addr);
        in->sin_addr.s_addr = htonl(config.guest);
        // The inverse of the low port move in TranslateDestination, for the relay's address only.
        // N must keep [N, N+1023] clear of the relay's own ports (20000 does).
        const u32 host_port = ntohs(port);
        if (ip == config.relay && config.low_port_offset != 0 &&
            host_port >= config.low_port_offset &&
            host_port <= static_cast<u32>(config.low_port_offset) + 1023) {
            in->sin_port = htons(static_cast<u16>(host_port - config.low_port_offset));
        }
    }
}

std::optional<std::string> UrlHost(std::string_view url) {
    if (const size_t scheme = url.find("://"); scheme != std::string_view::npos) {
        url.remove_prefix(scheme + 3);
    }
    url = url.substr(0, url.find_first_of("/?#"));
    const auto digits = [](std::string_view s) {
        return !s.empty() && s.size() <= 5 &&
               std::all_of(s.begin(), s.end(), [](char c) { return c >= '0' && c <= '9'; });
    };
    if (!url.empty() && url.front() == '[') {
        // Only the loopback form: [::1] with an optional port.
        const size_t close = url.find(']');
        if (close == std::string_view::npos || url.substr(1, close - 1) != "::1") {
            return std::nullopt;
        }
        const std::string_view rest = url.substr(close + 1);
        if (!rest.empty() && (rest.front() != ':' || !digits(rest.substr(1)))) {
            return std::nullopt;
        }
        return std::string("::1");
    }
    if (const size_t colon = url.find(':'); colon != std::string_view::npos) {
        if (!digits(url.substr(colon + 1))) {
            return std::nullopt;
        }
        url = url.substr(0, colon);
    }
    // Anything else (userinfo, backslash, percent, blanks, control characters) is a URL the
    // client could read differently from this check.
    const auto allowed = [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
               c == '.' || c == '-';
    };
    if (url.empty() || !std::all_of(url.begin(), url.end(), allowed)) {
        return std::nullopt;
    }
    return std::string(url);
}

bool SocketKindAllowed(int family, int type, int protocol) {
    if (family != AF_INET && family != AF_INET6) {
        return false;
    }
    if (type == SOCK_STREAM) {
        return protocol == 0 || protocol == IPPROTO_TCP;
    }
    if (type == SOCK_DGRAM) {
        return protocol == 0 || protocol == IPPROTO_UDP;
    }
    return false;
}

std::optional<std::string> EmulatorConnectAddress(const Config& config, std::string_view host) {
    if (config.mode != Mode::Contained) {
        return std::nullopt;
    }
    if (host.size() >= 2 && host.front() == '[' && host.back() == ']') {
        host = host.substr(1, host.size() - 2);
    }
    const std::string normal = NormalizeName(host);
    if (normal == "localhost") {
        return FormatIpv4(LoopbackAddress);
    }
    if (normal == "::1") {
        return normal;
    }
    if (const auto literal = ParseIpv4(normal)) {
        if (IsLoopbackRange(*literal)) {
            return FormatIpv4(*literal);
        }
        if (*literal == config.guest) {
            return FormatIpv4(config.relay);
        }
        return std::nullopt;
    }
    if (config.names.contains(normal)) {
        return FormatIpv4(config.relay);
    }
    return std::nullopt;
}

namespace {

// The pieces of scheme://host[:port][path] that ContainedBaseUrl needs.
struct UrlParts {
    std::string_view scheme;
    std::string_view host_text; // as written, brackets included
    std::string_view path;      // from the first of "/?#", or empty
    std::optional<u32> port;    // explicit port
    u32 effective_port = 0;
};

std::optional<UrlParts> SplitBaseUrl(std::string_view url) {
    const size_t scheme_end = url.find("://");
    if (scheme_end == std::string_view::npos) {
        return std::nullopt;
    }
    UrlParts parts;
    parts.scheme = url.substr(0, scheme_end);
    if (parts.scheme != "http" && parts.scheme != "https") {
        return std::nullopt;
    }
    url.remove_prefix(scheme_end + 3);
    const size_t authority_end = url.find_first_of("/?#");
    std::string_view authority = url.substr(0, authority_end);
    parts.path =
        authority_end == std::string_view::npos ? std::string_view{} : url.substr(authority_end);
    size_t colon = std::string_view::npos;
    if (!authority.empty() && authority.front() == '[') {
        const size_t close = authority.find(']');
        if (close == std::string_view::npos) {
            return std::nullopt;
        }
        if (close + 1 < authority.size()) {
            colon = close + 1;
        }
    } else {
        colon = authority.find(':');
    }
    parts.host_text = authority.substr(0, colon);
    if (colon != std::string_view::npos) {
        const std::string_view digits = authority.substr(colon + 1);
        if (authority[colon] != ':' || digits.empty() || digits.size() > 5) {
            return std::nullopt;
        }
        u32 value = 0;
        for (const char c : digits) {
            if (c < '0' || c > '9') {
                return std::nullopt;
            }
            value = value * 10 + static_cast<u32>(c - '0');
        }
        if (value > 65535) {
            return std::nullopt;
        }
        parts.port = value;
    }
    parts.effective_port = parts.port ? *parts.port : (parts.scheme == "https" ? 443 : 80);
    return parts;
}

// Set when the URL names the relay and its port would be moved by the low port offset.
std::optional<UrlParts> MovedUrl(const Config& config, std::string_view base_url) {
    if (config.mode != Mode::Contained || config.low_port_offset == 0) {
        return std::nullopt;
    }
    const auto parts = SplitBaseUrl(base_url);
    if (!parts || parts->effective_port >= 1024 ||
        UrlHost(base_url) != std::string(parts->host_text)) {
        return std::nullopt;
    }
    const auto address = EmulatorConnectAddress(config, parts->host_text);
    if (!address || *address != FormatIpv4(config.relay)) {
        return std::nullopt;
    }
    return parts;
}

} // namespace

std::string ContainedBaseUrl(std::string_view base_url) {
    const Config& config = Active();
    const auto parts = MovedUrl(config, base_url);
    if (!parts) {
        return std::string(base_url);
    }
    // D1 FORK-LOCAL: the emulator's own clients take the same low port move as guest sockets.
    return std::string(parts->scheme) + "://" + std::string(parts->host_text) + ':' +
           std::to_string(parts->effective_port + config.low_port_offset) +
           std::string(parts->path);
}

std::optional<std::string> ContainedHostHeader(std::string_view base_url) {
    const auto parts = MovedUrl(Active(), base_url);
    if (!parts) {
        return std::nullopt;
    }
    // What the client would send for the original URL: the port only when not the default.
    std::string authority(parts->host_text);
    if (parts->port && *parts->port != (parts->scheme == "https" ? 443u : 80u)) {
        authority += ':' + std::to_string(*parts->port);
    }
    return authority;
}

std::string Describe(const sockaddr* addr, socklen_t len) {
    u32 ip;
    u16 port;
    if (Ipv4Address(addr, len, &ip, &port)) {
        return FormatIpv4(ip) + ':' + std::to_string(ntohs(port));
    }
    if (addr != nullptr && addr->sa_family == AF_INET6 && len >= sizeof(sockaddr_in6)) {
        const auto* in6 = reinterpret_cast<const sockaddr_in6*>(addr);
        const auto* bytes = reinterpret_cast<const u8*>(&in6->sin6_addr);
        std::string text = "[";
        for (int i = 0; i < 8; ++i) {
            constexpr char Digits[] = "0123456789abcdef";
            const unsigned group = (static_cast<unsigned>(bytes[2 * i]) << 8) | bytes[2 * i + 1];
            if (i != 0) {
                text += ':';
            }
            text += Digits[(group >> 12) & 15];
            text += Digits[(group >> 8) & 15];
            text += Digits[(group >> 4) & 15];
            text += Digits[group & 15];
        }
        return text + "]:" + std::to_string(ntohs(in6->sin6_port));
    }
    return "address family " + std::to_string(addr != nullptr ? addr->sa_family : -1);
}

RefusalAction RefusalTracker::Note(const std::string& key) {
    if (seen_.contains(key)) {
        return RefusalAction::Silent;
    }
    if (seen_.size() < MaxRefusalsLogged) {
        seen_.insert(key);
        return RefusalAction::Log;
    }
    if (!overflow_noted_) {
        overflow_noted_ = true;
        return RefusalAction::LogOverflowNotice;
    }
    return RefusalAction::Silent;
}

void SetLogSink(LogSink sink) {
    Shared& s = State();
    std::scoped_lock lock{s.mutex};
    s.sink = sink;
    if (sink != nullptr) {
        for (const auto& [level, message] : s.pending) {
            sink(level, message);
        }
        s.pending.clear();
    }
}

const Config& Active() {
    if (const Config* forced = g_override.load(std::memory_order_acquire)) {
        return *forced;
    }
    static const Config config = LoadFromEnvironment();
    return config;
}

void OverrideForTesting(const Config* config) {
    {
        Shared& s = State();
        std::scoped_lock lock{s.mutex};
        s.tracker = RefusalTracker{};
        s.pending.clear();
    }
    g_override.store(config, std::memory_order_release);
}

void NoteRefused(const std::string& key) {
    if (!Enabled()) {
        return;
    }
    // The key can come from the guest or a URL: no control characters, bounded length.
    std::string clean = key.substr(0, MaxRefusalKeyChars);
    for (char& c : clean) {
        if (static_cast<unsigned char>(c) < 0x20 || c == 0x7f) {
            c = '?';
        }
    }
    if (key.size() > MaxRefusalKeyChars) {
        clean += "...";
    }
    RefusalAction action;
    {
        Shared& s = State();
        std::scoped_lock lock{s.mutex};
        action = s.tracker.Note(clean);
    }
    if (action == RefusalAction::Log) {
        Emit(LogLevel::Warning, "D1 contained network: refused " + clean);
    } else if (action == RefusalAction::LogOverflowNotice) {
        Emit(LogLevel::Warning, "D1 contained network: more refused destinations not shown");
    }
}

} // namespace Core::Net::D1Contained
