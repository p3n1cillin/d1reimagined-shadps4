// SPDX-FileCopyrightText: Copyright 2026 D1 Reimagined contributors
// SPDX-License-Identifier: GPL-2.0-or-later

// D1 FORK-LOCAL: the contained network (D1_NET_CONTAINED): address and name rules, the hosts file,
// the fail-closed state, the refusal log, and the host socket hooks on loopback.

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "core/net/d1_contained.h"
#include "core/net/guest_net.h"

using namespace Core::Net;
using namespace Core::Net::D1Contained;
using Host::Error;
using namespace std::chrono_literals;

namespace {

constexpr u32 Ip(u32 a, u32 b, u32 c, u32 d) {
    return (a << 24) | (b << 16) | (c << 8) | d;
}

const std::string Hosts = "# a comment\n"
                          "127.0.0.1   signon.example.net  CDN.example.net.\n"
                          "127.0.0.1 upload.example.net # trailing\r\n"
                          "\n"
                          "127.0.0.1 localhost\n"
                          "not-an-ip ignored.example.net\n"
                          "127.0.0.1 signon.example.net\n"
                          "127.0.0.1 last.example.net";

Config Contained(const std::string& relay = "127.77.0.2") {
    return BuildConfig(relay, std::nullopt, true, Hosts);
}

sockaddr_in V4(u32 ip, u16 port) {
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(ip);
    a.sin_port = htons(port);
    return a;
}

const sockaddr* Sa(const sockaddr_in& a) {
    return reinterpret_cast<const sockaddr*>(&a);
}

bool Translate(const Config& c, const sockaddr_in& in, sockaddr_in* out, bool bind = false) {
    sockaddr_storage storage{};
    socklen_t len = 0;
    const bool ok = bind ? TranslateBind(c, Sa(in), sizeof(in), &storage, &len)
                         : TranslateDestination(c, Sa(in), sizeof(in), &storage, &len);
    if (ok) {
        EXPECT_EQ(len, sizeof(sockaddr_in));
        std::memcpy(out, &storage, sizeof(*out));
    }
    return ok;
}

u32 Host32(const sockaddr_in& a) {
    return ntohl(a.sin_addr.s_addr);
}

} // namespace

TEST(D1ContainedRules, ParseIpv4) {
    EXPECT_EQ(ParseIpv4("10.77.0.2"), Ip(10, 77, 0, 2));
    EXPECT_EQ(ParseIpv4("0.0.0.0"), 0u);
    EXPECT_EQ(ParseIpv4("255.255.255.255"), 0xffffffffu);
    for (const char* bad :
         {"", "1.2.3", "1.2.3.4.5", "256.1.1.1", "1.2.3.", ".1.2.3", "1..2.3", "01.2.3.4",
          "1.2.3.4 ", " 1.2.3.4", "a.b.c.d", "1.2.3.-4", "1.2.3.1000", "::1", "127.0.0.1:80"}) {
        EXPECT_FALSE(ParseIpv4(bad)) << bad;
    }
    EXPECT_EQ(FormatIpv4(Ip(127, 77, 0, 2)), "127.77.0.2");
}

TEST(D1ContainedRules, BindAddressIsAThirdLoopbackAddress) {
    EXPECT_EQ(BindAddressFor(Ip(127, 77, 0, 2)), Ip(127, 77, 0, 1));
    EXPECT_EQ(BindAddressFor(Ip(127, 77, 0, 1)), Ip(127, 77, 0, 3));
    EXPECT_EQ(BindAddressFor(Ip(127, 77, 0, 200)), Ip(127, 77, 0, 1));
    // .1 of 127.0.0.x is 127.0.0.1, the emulator's own services, so it is never used.
    EXPECT_EQ(BindAddressFor(Ip(127, 0, 0, 2)), Ip(127, 0, 0, 3));
    EXPECT_EQ(BindAddressFor(Ip(127, 0, 0, 3)), Ip(127, 0, 0, 4));
    for (u32 last = 1; last < 255; ++last) {
        const u32 relay = Ip(127, 77, 0, last);
        const u32 bind = BindAddressFor(relay);
        EXPECT_NE(bind, relay);
        EXPECT_NE(bind, LoopbackAddress);
        EXPECT_EQ(bind >> 8, relay >> 8);
    }
}

TEST(D1ContainedConfig, UnsetIsOff) {
    EXPECT_EQ(BuildConfig(std::nullopt, std::nullopt, false, std::nullopt).mode, Mode::Off);
    EXPECT_EQ(BuildConfig(std::nullopt, "garbage", true, std::nullopt).mode, Mode::Off);
}

TEST(D1ContainedConfig, SetButBlankFailsClosed) {
    for (const char* blank : {"", " ", "   ", "\t", " \t \r\n"}) {
        const Config c = BuildConfig(blank, "192.0.2.10", false, std::nullopt);
        EXPECT_EQ(c.mode, Mode::FailClosed) << "[" << blank << "]";
        EXPECT_FALSE(c.error.empty());
    }
}

TEST(D1ContainedSocketKinds, OnlyTcpAndUdp) {
    EXPECT_TRUE(SocketKindAllowed(AF_INET, SOCK_STREAM, 0));
    EXPECT_TRUE(SocketKindAllowed(AF_INET, SOCK_STREAM, IPPROTO_TCP));
    EXPECT_TRUE(SocketKindAllowed(AF_INET, SOCK_DGRAM, 0));
    EXPECT_TRUE(SocketKindAllowed(AF_INET, SOCK_DGRAM, IPPROTO_UDP));
    EXPECT_FALSE(SocketKindAllowed(AF_INET, SOCK_RAW, 0));
    EXPECT_FALSE(SocketKindAllowed(AF_INET, SOCK_RAW, IPPROTO_ICMP));
    EXPECT_FALSE(SocketKindAllowed(AF_INET, SOCK_RAW, IPPROTO_RAW));
    EXPECT_FALSE(SocketKindAllowed(AF_INET, SOCK_DGRAM, IPPROTO_ICMP));
    EXPECT_FALSE(SocketKindAllowed(AF_INET, SOCK_STREAM, IPPROTO_UDP));
    EXPECT_FALSE(SocketKindAllowed(AF_INET, SOCK_DGRAM, IPPROTO_TCP));
    EXPECT_FALSE(SocketKindAllowed(AF_INET6, SOCK_RAW, IPPROTO_ICMPV6));
    EXPECT_FALSE(SocketKindAllowed(AF_UNSPEC, SOCK_STREAM, 0));
}

TEST(D1ContainedSocketKinds, HostRefusesRawWhenContainedAndFailClosed) {
    ASSERT_TRUE(Host::Initialize());
    for (const char* env : {"127.77.0.2", "garbage"}) {
        const Config c = BuildConfig(env, std::nullopt, false, std::nullopt);
        OverrideForTesting(&c);
        Error e = Error::Ok;
        EXPECT_EQ(Host::CreateSocket(AF_INET, SOCK_RAW, IPPROTO_ICMP, &e), Host::InvalidSocket);
        EXPECT_EQ(e, Error::ProtoNoSupport);
        EXPECT_EQ(Host::CreateSocket(AF_INET, SOCK_DGRAM, IPPROTO_ICMP, &e), Host::InvalidSocket);
        EXPECT_EQ(e, Error::ProtoNoSupport);
        const auto udp = Host::CreateSocket(AF_INET, SOCK_DGRAM, IPPROTO_UDP, &e);
        EXPECT_NE(udp, Host::InvalidSocket);
        Host::CloseSocket(udp);
        EXPECT_EQ(SocketCreate(AF_INET, SOCK_RAW, 0).error, Error::ProtoNoSupport);
        OverrideForTesting(nullptr);
    }
}

TEST(D1ContainedConfig, ValidValues) {
    const Config c = BuildConfig(" 127.77.0.2 ", std::nullopt, false, std::nullopt);
    EXPECT_EQ(c.mode, Mode::Contained);
    EXPECT_EQ(c.relay, Ip(127, 77, 0, 2));
    EXPECT_EQ(c.guest, Ip(10, 77, 0, 2));
    EXPECT_EQ(c.bind, Ip(127, 77, 0, 1));
    EXPECT_TRUE(c.names.empty());
    const Config custom = BuildConfig("127.9.9.9", "198.51.100.5", false, std::nullopt);
    EXPECT_EQ(custom.mode, Mode::Contained);
    EXPECT_EQ(custom.guest, Ip(198, 51, 100, 5));
}

TEST(D1ContainedConfig, InvalidRelayFailsClosed) {
    for (const char* bad : {"garbage", "127.0.0.1", "192.0.2.1", "0.0.0.0", "127.0.0.0",
                            "127.255.255.255", "128.0.0.2", "127.77.0", "::1", "127.77.0.2x"}) {
        const Config c = BuildConfig(bad, std::nullopt, false, std::nullopt);
        EXPECT_EQ(c.mode, Mode::FailClosed) << bad;
        EXPECT_FALSE(c.error.empty()) << bad;
    }
}

TEST(D1ContainedConfig, InvalidGuestAddressFailsClosed) {
    for (const char* bad :
         {"garbage", "127.0.0.5", "0.0.0.0", "224.0.0.1", "255.255.255.255", "10.77.0"}) {
        EXPECT_EQ(BuildConfig("127.77.0.2", bad, false, std::nullopt).mode, Mode::FailClosed)
            << bad;
    }
}

TEST(D1ContainedConfig, UnreadableHostsFailsClosed) {
    const Config c = BuildConfig("127.77.0.2", std::nullopt, true, std::nullopt);
    EXPECT_EQ(c.mode, Mode::FailClosed);
    EXPECT_NE(c.error.find("D1_NET_HOSTS"), std::string::npos);
    // An empty readable file is not an error: no names, everything refused.
    EXPECT_EQ(BuildConfig("127.77.0.2", std::nullopt, true, std::string{}).mode, Mode::Contained);
}

TEST(D1ContainedHosts, ParserFollowsTheSetupFileFormat) {
    const auto names = ParseHostsFile(Hosts);
    const std::vector<std::string> expected = {"signon.example.net", "cdn.example.net",
                                               "upload.example.net", "last.example.net"};
    EXPECT_EQ(names, expected);
    size_t ignored = 99;
    ParseHostsFile(Hosts, &ignored);
    EXPECT_EQ(ignored, 1u); // "not-an-ip ignored.example.net"
    EXPECT_TRUE(ParseHostsFile("").empty());
    EXPECT_TRUE(ParseHostsFile("# only a comment\n\n   \n").empty());
}

TEST(D1ContainedHosts, BomAndUnusableLines) {
    size_t ignored = 0;
    const auto names = ParseHostsFile("\xEF\xBB\xBF"
                                      "127.0.0.1 first.example.net\n"
                                      "999.0.0.1 bad-address.example.net\n"
                                      "127.0.0.1\n"
                                      "127.0.0.1 bad@name.example.net good.example.net\n"
                                      "127.0.0.1 fine.example.net\n",
                                      &ignored);
    const std::vector<std::string> expected = {"first.example.net", "good.example.net",
                                               "fine.example.net"};
    EXPECT_EQ(names, expected);
    EXPECT_EQ(ignored, 3u);
    const Config c = BuildConfig("127.77.0.2", std::nullopt, true, "127.0.0.1 a.example.net\nx\n");
    EXPECT_EQ(c.ignored_hosts_lines, 1u);
}

TEST(D1ContainedHosts, StartupLine) {
    EXPECT_EQ(StartupMessage(Contained()), "D1 contained network: 10.77.0.2 -> 127.77.0.2, 4 "
                                           "names, everything else refused");
    std::string many;
    for (int i = 0; i < 55; ++i) {
        many += "127.0.0.1 host" + std::to_string(i) + ".example.net\n";
    }
    EXPECT_EQ(StartupMessage(BuildConfig("127.77.0.2", std::nullopt, true, many)),
              "D1 contained network: 10.77.0.2 -> 127.77.0.2, 55 names, everything else refused");
}

TEST(D1ContainedNames, Resolution) {
    const Config c = Contained();
    EXPECT_EQ(ResolveName(c, "signon.example.net").kind, NameKind::Guest);
    EXPECT_EQ(ResolveName(c, "SignOn.Example.NET.").kind, NameKind::Guest);
    EXPECT_EQ(ResolveName(c, "signon.example.net").address, Ip(10, 77, 0, 2));
    EXPECT_EQ(ResolveName(c, "localhost").kind, NameKind::Localhost);
    EXPECT_EQ(ResolveName(c, "LOCALHOST.").kind, NameKind::Localhost);
    const auto literal = ResolveName(c, "203.0.113.34");
    EXPECT_EQ(literal.kind, NameKind::Literal);
    EXPECT_EQ(literal.address, Ip(203, 0, 113, 34));
    for (const char* other : {"www.example.com", "signon.example.net.evil.com", "localhost.evil",
                              "", "example.net", "xsignon.example.net"}) {
        EXPECT_EQ(ResolveName(c, other).kind, NameKind::Refused) << other;
    }
}

TEST(D1ContainedNames, FailClosedAndOff) {
    const Config closed = BuildConfig("nope", std::nullopt, false, std::nullopt);
    EXPECT_EQ(ResolveName(closed, "localhost").kind, NameKind::Refused);
    EXPECT_EQ(ResolveName(closed, "1.2.3.4").kind, NameKind::Refused);
    EXPECT_EQ(ResolveName(Config{}, "anything.example.com").kind, NameKind::Localhost);
}

TEST(D1ContainedDestination, GuestAddressGoesToTheRelay) {
    const Config c = Contained();
    sockaddr_in out{};
    ASSERT_TRUE(Translate(c, V4(Ip(10, 77, 0, 2), 3075), &out));
    EXPECT_EQ(Host32(out), Ip(127, 77, 0, 2));
    EXPECT_EQ(ntohs(out.sin_port), 3075);
    EXPECT_EQ(out.sin_family, AF_INET);
}

TEST(D1ContainedLowPort, ConfigParsing) {
    const auto build = [](const std::optional<std::string>& offset) {
        return BuildConfig("127.77.0.2", std::nullopt, false, std::nullopt, offset);
    };
    EXPECT_EQ(build(std::nullopt).low_port_offset, 0u);
    EXPECT_EQ(build("").low_port_offset, 0u);
    EXPECT_EQ(build(" 20000 ").low_port_offset, 20000u);
    EXPECT_EQ(build("1").low_port_offset, 1u);
    EXPECT_EQ(build("64511").low_port_offset, 64511u);
    for (const char* bad : {"0", "64512", "65535", "70000", "-1", "abc", "20k", "2 0", "099999"}) {
        const Config c = build(bad);
        EXPECT_EQ(c.mode, Mode::FailClosed) << bad;
        EXPECT_EQ(c.error, std::string("D1_NET_LOW_PORT_OFFSET=") + bad +
                               " is not a port offset (1..64511)");
    }
    // Off stays off: the knob only matters when D1_NET_CONTAINED is set.
    EXPECT_EQ(BuildConfig(std::nullopt, std::nullopt, false, std::nullopt, "abc").mode, Mode::Off);
}

TEST(D1ContainedLowPort, DestinationPortsBelow1024MoveByTheOffset) {
    const Config c =
        BuildConfig("127.77.0.2", std::nullopt, false, std::nullopt, std::string("20000"));
    ASSERT_EQ(c.mode, Mode::Contained);
    sockaddr_in out{};
    for (const auto [guest_port, host_port] :
         {std::pair<u16, u16>{80, 20080}, {443, 20443}, {0, 20000}, {1023, 21023}}) {
        ASSERT_TRUE(Translate(c, V4(Ip(10, 77, 0, 2), guest_port), &out));
        EXPECT_EQ(Host32(out), Ip(127, 77, 0, 2));
        EXPECT_EQ(ntohs(out.sin_port), host_port);
    }
    for (const u16 port : {1024, 3075, 31313}) {
        ASSERT_TRUE(Translate(c, V4(Ip(10, 77, 0, 2), port), &out));
        EXPECT_EQ(ntohs(out.sin_port), port);
    }
    ASSERT_TRUE(Translate(c, V4(LoopbackAddress, 80), &out));
    EXPECT_EQ(ntohs(out.sin_port), 80);
    ASSERT_TRUE(Translate(c, V4(0, 80), &out, true));
    EXPECT_EQ(ntohs(out.sin_port), 80);
    // Without the knob nothing moves.
    ASSERT_TRUE(Translate(Contained(), V4(Ip(10, 77, 0, 2), 80), &out));
    EXPECT_EQ(ntohs(out.sin_port), 80);
}

TEST(D1ContainedLowPort, RelayPortsShowAsTheGuestPort) {
    const Config c =
        BuildConfig("127.77.0.2", std::nullopt, false, std::nullopt, std::string("20000"));
    for (const auto [host_port, guest_port] : {std::pair<u16, u16>{20080, 80},
                                               {20443, 443},
                                               {20000, 0},
                                               {21023, 1023},
                                               {21024, 21024},
                                               {19999, 19999}}) {
        sockaddr_in a = V4(Ip(127, 77, 0, 2), host_port);
        TranslateToGuest(c, reinterpret_cast<sockaddr*>(&a), sizeof(a), false);
        EXPECT_EQ(Host32(a), Ip(10, 77, 0, 2));
        EXPECT_EQ(ntohs(a.sin_port), guest_port);
    }
    sockaddr_in bind_side = V4(Ip(127, 77, 0, 1), 20080); // the guest's own port is not shifted
    TranslateToGuest(c, reinterpret_cast<sockaddr*>(&bind_side), sizeof(bind_side), false);
    EXPECT_EQ(ntohs(bind_side.sin_port), 20080);
}

TEST(D1ContainedLowPort, EmulatorClientUrlsMoveToTheRelayPorts) {
    const Config c = BuildConfig("127.77.0.2", std::nullopt, true, Hosts, std::string("20000"));
    OverrideForTesting(&c);
    EXPECT_EQ(ContainedBaseUrl("https://signon.example.net"), "https://signon.example.net:20443");
    EXPECT_EQ(ContainedBaseUrl("http://signon.example.net"), "http://signon.example.net:20080");
    EXPECT_EQ(ContainedBaseUrl("http://signon.example.net:80"), "http://signon.example.net:20080");
    EXPECT_EQ(ContainedBaseUrl("http://signon.example.net:8"), "http://signon.example.net:20008");
    EXPECT_EQ(ContainedBaseUrl("https://10.77.0.2"), "https://10.77.0.2:20443");
    EXPECT_EQ(ContainedBaseUrl("http://10.77.0.2/manifest.bin?x=1"),
              "http://10.77.0.2:20080/manifest.bin?x=1");
    // Unchanged: a port of 1024 or more, a host that does not go to the relay, loopback, IPv6.
    for (const char* same :
         {"https://signon.example.net:8443", "http://signon.example.net:1024",
          "https://www.example.com", "http://127.0.0.1:80", "http://localhost", "http://[::1]:80",
          "http://[::1]", "signon.example.net", "ftp://signon.example.net"}) {
        EXPECT_EQ(ContainedBaseUrl(same), same) << same;
    }
    EXPECT_EQ(ContainedHostHeader("https://signon.example.net"), "signon.example.net");
    EXPECT_EQ(ContainedHostHeader("http://signon.example.net:8"), "signon.example.net:8");
    EXPECT_EQ(ContainedHostHeader("http://10.77.0.2"), "10.77.0.2");
    EXPECT_FALSE(ContainedHostHeader("https://signon.example.net:8443"));
    EXPECT_FALSE(ContainedHostHeader("https://www.example.com"));
    EXPECT_FALSE(ContainedHostHeader("http://127.0.0.1"));
    OverrideForTesting(nullptr);

    const Config no_offset = BuildConfig("127.77.0.2", std::nullopt, true, Hosts);
    OverrideForTesting(&no_offset);
    EXPECT_EQ(ContainedBaseUrl("https://signon.example.net"), "https://signon.example.net");
    EXPECT_FALSE(ContainedHostHeader("https://signon.example.net"));
    OverrideForTesting(nullptr);

    const Config off;
    OverrideForTesting(&off);
    EXPECT_EQ(ContainedBaseUrl("https://signon.example.net"), "https://signon.example.net");
    EXPECT_FALSE(ContainedHostHeader("https://signon.example.net"));
    OverrideForTesting(nullptr);
}

Config WithPorts(const std::string& relay, const std::string& ports,
                 const std::optional<std::string>& offset = std::nullopt) {
    return BuildConfig(relay, std::nullopt, true, Hosts, offset, ports);
}

TEST(D1ContainedHostPorts, LoopbackRelayNeedsThePortList) {
    const Config c = BuildConfig("127.0.0.1", std::nullopt, true, Hosts);
    EXPECT_EQ(c.mode, Mode::FailClosed);
    EXPECT_EQ(c.error, "D1_NET_CONTAINED=127.0.0.1 needs D1_NET_HOST_PORTS (the only host ports "
                       "the guest may reach)");
}

TEST(D1ContainedHostPorts, LoopbackRelayWithPortsIsContained) {
    const Config c = WithPorts("127.0.0.1", "20080,20443");
    ASSERT_EQ(c.mode, Mode::Contained);
    EXPECT_EQ(c.relay, LoopbackAddress);
    EXPECT_EQ(c.bind, LoopbackAddress);
    sockaddr_in out{};
    for (const u16 port : {20080, 20443}) {
        ASSERT_TRUE(Translate(c, V4(Ip(10, 77, 0, 2), port), &out));
        EXPECT_EQ(Host32(out), LoopbackAddress);
        EXPECT_EQ(ntohs(out.sin_port), port);
    }
    EXPECT_FALSE(Translate(c, V4(Ip(10, 77, 0, 2), 20081), &out));
    EXPECT_FALSE(Translate(c, V4(Ip(10, 77, 0, 2), 80), &out));
    EXPECT_TRUE(Translate(c, V4(LoopbackAddress, 20443), &out));
    EXPECT_FALSE(Translate(c, V4(LoopbackAddress, 5432), &out));
    EXPECT_FALSE(Translate(c, V4(Ip(8, 8, 8, 8), 20080), &out));
    EXPECT_NE(StartupMessage(c).find("host ports only: 20080,20443"), std::string::npos);
}

TEST(D1ContainedHostPorts, LoopbackRelayGuestBindsStayOffRelayPorts) {
    const Config c = WithPorts("127.0.0.1", "20080,20443,3075");
    sockaddr_in out{};
    ASSERT_TRUE(Translate(c, V4(0, 0), &out, true));
    EXPECT_EQ(Host32(out), LoopbackAddress);
    EXPECT_EQ(ntohs(out.sin_port), 0);
    ASSERT_TRUE(Translate(c, V4(Ip(10, 77, 0, 2), 5000), &out, true));
    EXPECT_EQ(Host32(out), LoopbackAddress);
    EXPECT_EQ(ntohs(out.sin_port), 5000);
    ASSERT_TRUE(Translate(c, V4(LoopbackAddress, 5000), &out, true));
    EXPECT_EQ(Host32(out), LoopbackAddress);
    for (const u32 ip : {0u, Ip(10, 77, 0, 2), LoopbackAddress}) {
        for (const u16 port : {3075, 31313, 20080}) {
            EXPECT_FALSE(Translate(c, V4(ip, port), &out, true)) << port;
        }
    }
}

TEST(D1ContainedHostPorts, EmptyListFailsClosed) {
    EXPECT_EQ(WithPorts("127.0.0.1", "").mode, Mode::FailClosed);
    EXPECT_EQ(WithPorts("127.0.0.1", "  ").mode, Mode::FailClosed);
}

TEST(D1ContainedHostPorts, InvalidListsFailClosed) {
    const std::string seventeen = "1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17";
    for (const std::string& bad :
         {std::string(""), std::string("0"), std::string("70000"), std::string("a"),
          std::string("20080,"), std::string(",20080"), std::string("20080,,20443"),
          std::string("-1"), std::string("20 080"), seventeen}) {
        EXPECT_EQ(WithPorts("127.0.0.1", bad).mode, Mode::FailClosed) << bad;
        EXPECT_EQ(WithPorts("127.77.0.2", bad).mode, Mode::FailClosed) << bad;
    }
    EXPECT_EQ(WithPorts("127.0.0.1", "1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16").mode,
              Mode::Contained);
    EXPECT_EQ(WithPorts("127.0.0.1", " 20080 , 65535 ").mode, Mode::Contained);
}

TEST(D1ContainedHostPorts, OtherRelayWithoutListIsUnchanged) {
    const Config c = Contained();
    ASSERT_EQ(c.mode, Mode::Contained);
    EXPECT_FALSE(c.has_host_ports);
    sockaddr_in out{};
    EXPECT_TRUE(Translate(c, V4(Ip(10, 77, 0, 2), 20081), &out));
    EXPECT_TRUE(Translate(c, V4(LoopbackAddress, 5432), &out));
    EXPECT_TRUE(Translate(c, V4(LoopbackAddress, 3074), &out, true));
    EXPECT_EQ(StartupMessage(c).find("host ports"), std::string::npos);
}

TEST(D1ContainedHostPorts, OtherRelayWithListIsRestricted) {
    const Config c = WithPorts("127.77.0.2", "20080,20443");
    ASSERT_EQ(c.mode, Mode::Contained);
    sockaddr_in out{};
    ASSERT_TRUE(Translate(c, V4(Ip(10, 77, 0, 2), 20080), &out));
    EXPECT_EQ(Host32(out), Ip(127, 77, 0, 2));
    EXPECT_FALSE(Translate(c, V4(Ip(10, 77, 0, 2), 20081), &out));
    EXPECT_TRUE(Translate(c, V4(LoopbackAddress, 5432), &out));
}

TEST(D1ContainedHostPorts, TheBootScriptList) {
    // Connect and sendto both go through TranslateDestination, so the list covers TCP and UDP.
    const Config c =
        WithPorts("127.0.0.1", "20080,20443,3075,4110,8080,8788,31315,32556", std::string("20000"));
    ASSERT_EQ(c.mode, Mode::Contained);
    EXPECT_EQ(c.host_ports.size(), 8u);
    sockaddr_in out{};
    for (const u16 port : {20080, 20443, 3075, 4110, 8080, 8788, 31315, 32556}) {
        EXPECT_TRUE(Translate(c, V4(Ip(10, 77, 0, 2), port), &out)) << port;
    }
    for (const u16 port : {4111, 3074, 22, 5432, 20081}) {
        EXPECT_FALSE(Translate(c, V4(Ip(10, 77, 0, 2), port), &out)) << port;
    }
}

TEST(D1ContainedHostPorts, ListAppliesAfterTheLowPortOffset) {
    for (const char* relay : {"127.0.0.1", "127.77.0.2"}) {
        const Config c = WithPorts(relay, "20080,20443", std::string("20000"));
        ASSERT_EQ(c.mode, Mode::Contained) << relay;
        sockaddr_in out{};
        ASSERT_TRUE(Translate(c, V4(Ip(10, 77, 0, 2), 443), &out));
        EXPECT_EQ(ntohs(out.sin_port), 20443);
        ASSERT_TRUE(Translate(c, V4(Ip(10, 77, 0, 2), 80), &out));
        EXPECT_EQ(ntohs(out.sin_port), 20080);
        EXPECT_FALSE(Translate(c, V4(Ip(10, 77, 0, 2), 81), &out));
        EXPECT_FALSE(Translate(c, V4(Ip(10, 77, 0, 2), 443 + 1), &out));
    }
}

TEST(D1ContainedDestination, LoopbackIsUnchanged) {
    sockaddr_in out{};
    ASSERT_TRUE(Translate(Contained(), V4(LoopbackAddress, 8788), &out));
    EXPECT_EQ(Host32(out), LoopbackAddress);
    EXPECT_EQ(ntohs(out.sin_port), 8788);
}

TEST(D1ContainedDestination, EverythingElseIsRefused) {
    const Config c = Contained();
    sockaddr_in out{};
    for (const u32 ip : {Ip(198, 51, 100, 8), Ip(10, 77, 0, 3), Ip(127, 77, 0, 2),
                         Ip(127, 77, 0, 1), Ip(127, 0, 0, 2), Ip(0, 0, 0, 0),
                         Ip(255, 255, 255, 255), Ip(224, 0, 0, 251), Ip(239, 255, 255, 250),
                         Ip(192, 168, 1, 1), Ip(169, 254, 169, 254), Ip(10, 255, 255, 255)}) {
        EXPECT_FALSE(Translate(c, V4(ip, 80), &out)) << FormatIpv4(ip);
    }
}

TEST(D1ContainedDestination, NonIpv4Refused) {
    const Config c = Contained();
    sockaddr_storage out{};
    socklen_t out_len = 0;
    sockaddr_in6 v6{};
    v6.sin6_family = AF_INET6;
    v6.sin6_addr = in6addr_loopback;
    v6.sin6_port = htons(80);
    EXPECT_FALSE(
        TranslateDestination(c, reinterpret_cast<sockaddr*>(&v6), sizeof(v6), &out, &out_len));
    EXPECT_FALSE(TranslateBind(c, reinterpret_cast<sockaddr*>(&v6), sizeof(v6), &out, &out_len));
    sockaddr other{};
    other.sa_family = AF_UNSPEC;
    EXPECT_FALSE(TranslateDestination(c, &other, sizeof(other), &out, &out_len));
    const sockaddr_in v4 = V4(Ip(10, 77, 0, 2), 80);
    EXPECT_FALSE(TranslateDestination(c, Sa(v4), 8, &out, &out_len)); // too short
    EXPECT_FALSE(TranslateDestination(c, nullptr, 0, &out, &out_len));
}

TEST(D1ContainedDestination, FailClosedRefusesEverything) {
    const Config closed = BuildConfig("127.0.0.1", std::nullopt, false, std::nullopt);
    ASSERT_EQ(closed.mode, Mode::FailClosed);
    sockaddr_in out{};
    EXPECT_FALSE(Translate(closed, V4(LoopbackAddress, 80), &out));
    EXPECT_FALSE(Translate(closed, V4(Ip(10, 77, 0, 2), 80), &out));
    EXPECT_FALSE(Translate(closed, V4(0, 0), &out, true));
    EXPECT_FALSE(Translate(closed, V4(LoopbackAddress, 0), &out, true));
    EXPECT_FALSE(EmulatorConnectAddress(closed, "127.0.0.1"));
}

TEST(D1ContainedDestination, OffIsPassthrough) {
    const Config off;
    sockaddr_in out{};
    ASSERT_TRUE(Translate(off, V4(Ip(198, 51, 100, 8), 53), &out));
    EXPECT_EQ(Host32(out), Ip(198, 51, 100, 8));
    sockaddr_in6 v6{};
    v6.sin6_family = AF_INET6;
    sockaddr_storage storage{};
    socklen_t len = 0;
    ASSERT_TRUE(
        TranslateDestination(off, reinterpret_cast<sockaddr*>(&v6), sizeof(v6), &storage, &len));
    EXPECT_EQ(len, sizeof(v6));
    EXPECT_EQ(storage.ss_family, AF_INET6);
    ASSERT_TRUE(TranslateBind(off, reinterpret_cast<sockaddr*>(&v6), sizeof(v6), &storage, &len));
    sockaddr_in src = V4(Ip(127, 77, 0, 2), 1);
    TranslateToGuest(off, reinterpret_cast<sockaddr*>(&src), sizeof(src), false);
    EXPECT_EQ(Host32(src), Ip(127, 77, 0, 2));
}

TEST(D1ContainedBind, AnyAndGuestAddressGoToTheThirdAddress) {
    const Config c = Contained();
    sockaddr_in out{};
    ASSERT_TRUE(Translate(c, V4(0, 3075), &out, true));
    EXPECT_EQ(Host32(out), Ip(127, 77, 0, 1));
    EXPECT_EQ(ntohs(out.sin_port), 3075);
    ASSERT_TRUE(Translate(c, V4(Ip(10, 77, 0, 2), 0), &out, true));
    EXPECT_EQ(Host32(out), Ip(127, 77, 0, 1));
    ASSERT_TRUE(Translate(c, V4(LoopbackAddress, 31313), &out, true));
    EXPECT_EQ(Host32(out), LoopbackAddress);
    for (const u32 ip : {Ip(192, 168, 1, 5), Ip(127, 77, 0, 2), Ip(127, 77, 0, 1), Ip(10, 77, 0, 3),
                         Ip(255, 255, 255, 255), Ip(224, 0, 0, 1)}) {
        EXPECT_FALSE(Translate(c, V4(ip, 1), &out, true)) << FormatIpv4(ip);
    }
}

TEST(D1ContainedBind, GuestBindNeverTouchesTheRelayAddress) {
    for (u32 last : {1u, 2u, 3u, 77u}) {
        const Config c = Contained("127.77.0." + std::to_string(last));
        sockaddr_in out{};
        ASSERT_TRUE(Translate(c, V4(0, 3075), &out, true));
        EXPECT_NE(Host32(out), c.relay);
        EXPECT_NE(Host32(out), LoopbackAddress);
    }
}

TEST(D1ContainedSource, RelayAndBindAddressShowAsTheGuestAddress) {
    const Config c = Contained();
    for (const u32 ip : {Ip(127, 77, 0, 2), Ip(127, 77, 0, 1)}) {
        sockaddr_in a = V4(ip, 3075);
        TranslateToGuest(c, reinterpret_cast<sockaddr*>(&a), sizeof(a), false);
        EXPECT_EQ(Host32(a), Ip(10, 77, 0, 2));
        EXPECT_EQ(ntohs(a.sin_port), 3075);
    }
    sockaddr_in loopback = V4(LoopbackAddress, 1);
    TranslateToGuest(c, reinterpret_cast<sockaddr*>(&loopback), sizeof(loopback), false);
    EXPECT_EQ(Host32(loopback), LoopbackAddress);
    sockaddr_in other = V4(Ip(198, 51, 100, 8), 1);
    TranslateToGuest(c, reinterpret_cast<sockaddr*>(&other), sizeof(other), false);
    EXPECT_EQ(Host32(other), Ip(198, 51, 100, 8));
}

TEST(D1ContainedSource, BoundAnyShowsAsAny) {
    const Config c = Contained();
    sockaddr_in a = V4(Ip(127, 77, 0, 1), 3075);
    TranslateToGuest(c, reinterpret_cast<sockaddr*>(&a), sizeof(a), true);
    EXPECT_EQ(Host32(a), 0u);
    EXPECT_EQ(ntohs(a.sin_port), 3075);
    sockaddr_in6 v6{};
    v6.sin6_family = AF_INET6;
    TranslateToGuest(c, reinterpret_cast<sockaddr*>(&v6), sizeof(v6), false); // untouched
    EXPECT_EQ(v6.sin6_family, AF_INET6);
}

TEST(D1ContainedSource, BoundAnyShowsAsAnyWithTheLoopbackRelay) {
    const Config c = WithPorts("127.0.0.1", "20080,20443");
    sockaddr_in a = V4(LoopbackAddress, 3075);
    TranslateToGuest(c, reinterpret_cast<sockaddr*>(&a), sizeof(a), true);
    EXPECT_EQ(Host32(a), 0u);
    EXPECT_EQ(ntohs(a.sin_port), 3075);
    sockaddr_in b = V4(LoopbackAddress, 3075);
    TranslateToGuest(c, reinterpret_cast<sockaddr*>(&b), sizeof(b), false);
    EXPECT_EQ(Host32(b), Ip(10, 77, 0, 2));
}

TEST(D1ContainedEmulator, OnlyLoopbackAndNamedHostsAreReachable) {
    const Config c = Contained();
    EXPECT_EQ(EmulatorConnectAddress(c, "127.0.0.1"), "127.0.0.1");
    EXPECT_EQ(EmulatorConnectAddress(c, "127.5.5.5"), "127.5.5.5");
    EXPECT_EQ(EmulatorConnectAddress(c, "localhost"), "127.0.0.1");
    EXPECT_EQ(EmulatorConnectAddress(c, "::1"), "::1");
    EXPECT_EQ(EmulatorConnectAddress(c, "[::1]"), "::1");
    EXPECT_EQ(EmulatorConnectAddress(c, "signon.example.net"), "127.77.0.2");
    EXPECT_EQ(EmulatorConnectAddress(c, "Signon.Example.Net."), "127.77.0.2");
    EXPECT_EQ(EmulatorConnectAddress(c, "10.77.0.2"), "127.77.0.2");
    for (const char* refused : {"www.example.com", "198.51.100.8", "10.77.0.3", "::2",
                                "[2001:db8::1]", "srv.shadps4.net", ""}) {
        EXPECT_FALSE(EmulatorConnectAddress(c, refused)) << refused;
    }
    EXPECT_FALSE(EmulatorConnectAddress(Config{}, "127.0.0.1")); // Off: callers do not ask
}

namespace {
struct FakeClient {
    std::map<std::string, std::string> map;
    bool follow = true;
    std::string h;
    std::string host() const {
        return h;
    }
    void set_hostname_addr_map(std::map<std::string, std::string> m) {
        map = std::move(m);
    }
    void set_follow_location(bool f) {
        follow = f;
    }
};
} // namespace

TEST(D1ContainedEmulator, UrlHost) {
    EXPECT_EQ(UrlHost("http://srv.example.net:31315"), "srv.example.net");
    EXPECT_EQ(UrlHost("https://srv.example.net/path?q=1"), "srv.example.net");
    EXPECT_EQ(UrlHost("http://[::1]:8080/x"), "::1");
    EXPECT_EQ(UrlHost("srv.example.net:80"), "srv.example.net");
    EXPECT_EQ(UrlHost("http://127.0.0.1"), "127.0.0.1");
    EXPECT_FALSE(UrlHost("http://"));
    EXPECT_FALSE(UrlHost("http://[::1"));
}

TEST(D1ContainedEmulator, UrlsThatCouldBeReadTwoWaysAreRefused) {
    for (const char* url :
         {"http://user:placeholder@srv.example.net:80/x", "http://a@signon.example.net/",
          "http://x\\@127.0.0.1/", "http://a@localhost/", "http://signon.example.net\\@evil/",
          "http://signon%2eexample.net/", "http://signon.example.net%00/",
          "http://signon.example.net /", "http://sig\tnon.example.net/",
          "http://signon.example.net\r\n/", "http://signon_example.net/", "http://[::2]/",
          "http://[::1]x/", "http://signon.example.net:80x/", "http://signon.example.net:/",
          "http://signon.example.net:1:2/", "http://[fe80::1%25eth0]/", "http://-@x/",
          "http://\xC3\xA9.example.net/"}) {
        EXPECT_FALSE(UrlHost(url)) << url;
    }
}

TEST(D1ContainedEmulator, RefusedUrlsNeverReachTheClientOrTheResolver) {
    const Config c = Contained();
    OverrideForTesting(&c);
    for (const char* url : {"http://a@signon.example.net/", "http://x\\@127.0.0.1/",
                            "http://a@localhost/", "http://signon.example.net%2f@x/"}) {
        FakeClient client;
        client.h = "signon.example.net";
        EXPECT_FALSE(ContainHttpClient(client, url)) << url;
        EXPECT_TRUE(client.map.empty()) << url; // nothing was configured, no connection address
    }
    OverrideForTesting(nullptr);
}

TEST(D1ContainedEmulator, ClientHostMustEqualTheMapKey) {
    const Config c = Contained();
    OverrideForTesting(&c);
    FakeClient differs;
    differs.h = "other.example.net";
    EXPECT_FALSE(ContainHttpClient(differs, "http://signon.example.net/"));
    FakeClient same;
    same.h = "signon.example.net";
    EXPECT_TRUE(ContainHttpClient(same, "http://signon.example.net/"));
    OverrideForTesting(nullptr);
}

TEST(D1ContainedEmulator, HttpClientIsPointedAtTheRelay) {
    const Config c = Contained();
    OverrideForTesting(&c);
    FakeClient named;
    named.h = "signon.example.net";
    EXPECT_TRUE(ContainHttpClient(named, "http://signon.example.net:8080"));
    EXPECT_EQ(named.map.at("signon.example.net"), "127.77.0.2");
    EXPECT_FALSE(named.follow);
    FakeClient loopback;
    loopback.h = "127.0.0.1";
    EXPECT_TRUE(ContainHttpClient(loopback, "http://127.0.0.1:8788"));
    FakeClient outside;
    outside.h = "www.example.com";
    EXPECT_FALSE(ContainHttpClient(outside, "https://www.example.com"));
    EXPECT_TRUE(outside.map.empty());
    OverrideForTesting(nullptr);
}

TEST(D1ContainedLog, DescribeDestinations) {
    const sockaddr_in a = V4(Ip(203, 0, 113, 34), 443);
    EXPECT_EQ(Describe(Sa(a), sizeof(a)), "203.0.113.34:443");
    sockaddr_in6 v6{};
    v6.sin6_family = AF_INET6;
    v6.sin6_addr = in6addr_loopback;
    v6.sin6_port = htons(80);
    EXPECT_EQ(Describe(reinterpret_cast<sockaddr*>(&v6), sizeof(v6)),
              "[0000:0000:0000:0000:0000:0000:0000:0001]:80");
    sockaddr other{};
    other.sa_family = 1;
    EXPECT_EQ(Describe(&other, sizeof(other)), "address family 1");
}

TEST(D1ContainedLog, TrackerLogsEachDestinationOnceUpToTheLimit) {
    RefusalTracker tracker;
    EXPECT_EQ(tracker.Note("192.0.2.11:80"), RefusalAction::Log);
    EXPECT_EQ(tracker.Note("192.0.2.11:80"), RefusalAction::Silent);
    for (size_t i = 1; i < MaxRefusalsLogged; ++i) {
        EXPECT_EQ(tracker.Note("host" + std::to_string(i)), RefusalAction::Log);
    }
    EXPECT_EQ(tracker.Note("one-too-many"), RefusalAction::LogOverflowNotice);
    EXPECT_EQ(tracker.Note("another"), RefusalAction::Silent);
    EXPECT_EQ(tracker.Note("one-too-many"), RefusalAction::Silent);
    EXPECT_EQ(tracker.Note("host1"), RefusalAction::Silent);
    EXPECT_EQ(MaxRefusalsLogged, 64u);
}

namespace {
std::vector<std::pair<LogLevel, std::string>> g_logged;
void Capture(LogLevel level, const std::string& message) {
    g_logged.emplace_back(level, message);
}
} // namespace

TEST(D1ContainedLog, WarningsThroughTheSink) {
    const Config c = Contained();
    SetLogSink(&Capture);
    OverrideForTesting(&c);
    g_logged.clear();
    for (int i = 0; i < 70; ++i) {
        NoteRefused("sink-test-" + std::to_string(i) + ":80");
        NoteRefused("sink-test-0:80");
    }
    SetLogSink(nullptr);
    OverrideForTesting(nullptr);
    ASSERT_EQ(g_logged.size(), MaxRefusalsLogged + 1);
    EXPECT_EQ(g_logged.front().first, LogLevel::Warning);
    EXPECT_EQ(g_logged.front().second, "D1 contained network: refused sink-test-0:80");
    EXPECT_EQ(g_logged.back().second, "D1 contained network: more refused destinations not shown");
}

TEST(D1ContainedLog, RefusedKeysAreCleanedAndCapped) {
    const Config c = Contained();
    SetLogSink(&Capture);
    OverrideForTesting(&c);
    g_logged.clear();
    NoteRefused(std::string("name evil\r\n\x1b[31m\x01 end"));
    NoteRefused("url:" + std::string(500, 'a'));
    SetLogSink(nullptr);
    OverrideForTesting(nullptr);
    ASSERT_EQ(g_logged.size(), 2u);
    EXPECT_EQ(g_logged[0].second, "D1 contained network: refused name evil???[31m? end");
    EXPECT_EQ(g_logged[1].second,
              "D1 contained network: refused url:" + std::string(200 - 4, 'a') + "...");
}

TEST(D1ContainedLog, NothingIsLoggedWhenOff) {
    OverrideForTesting(nullptr);
    if (Enabled()) {
        GTEST_SKIP() << "D1_NET_CONTAINED is set in this environment";
    }
    g_logged.clear();
    SetLogSink(&Capture);
    NoteRefused("off-test:80");
    SetLogSink(nullptr);
    EXPECT_TRUE(g_logged.empty());
}

TEST(D1ContainedPassthrough, UnsetEnvironmentChangesNothing) {
    OverrideForTesting(nullptr);
    const char* value = std::getenv("D1_NET_CONTAINED");
    if (value != nullptr && *value != '\0') {
        GTEST_SKIP() << "D1_NET_CONTAINED is set in this environment";
    }
    EXPECT_EQ(Active().mode, Mode::Off);
    EXPECT_FALSE(Enabled());
}

namespace {

// Host sockets on loopback with the contained network switched on, relay side raw.
class D1ContainedSockets : public ::testing::Test {
protected:
    static void SetUpTestSuite() {
        ASSERT_TRUE(Host::Initialize());
    }

    void SetUp() override {
        config_ = Contained();
        OverrideForTesting(&config_);
    }

    void TearDown() override {
        OverrideForTesting(nullptr);
        for (const auto s : raw_) {
            Host::CloseSocket(s);
        }
        for (const s32 id : guest_) {
            SocketClose(id);
        }
    }

    // A socket of the relay, bound on B.
    Host::NativeSocket RelaySocket(int type, sockaddr_in* bound) {
        const auto s = ::socket(AF_INET, type, 0);
        EXPECT_NE(s, Host::InvalidSocket);
        raw_.push_back(s);
        sockaddr_in addr = V4(config_.relay, 0);
        if (::bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
            return Host::InvalidSocket; // this host has no 127.77.0.2
        }
        socklen_t len = sizeof(*bound);
        EXPECT_EQ(::getsockname(s, reinterpret_cast<sockaddr*>(bound), &len), 0);
        return s;
    }

    s32 Guest(int type) {
        const auto r = SocketCreate(AF_INET, type, 0);
        EXPECT_EQ(r.error, Error::Ok);
        guest_.push_back(static_cast<s32>(r.value));
        return static_cast<s32>(r.value);
    }

    static bool Readable(Host::NativeSocket s) {
        Host::WakeHandle wake;
        return Host::WaitOne(s, Host::Readable, wake, Host::Clock::now() + 5s) ==
               Host::WaitResult::Ready;
    }

    Config config_;
    std::vector<Host::NativeSocket> raw_;
    std::vector<s32> guest_;
};

} // namespace

TEST_F(D1ContainedSockets, TcpConnectToTheGuestAddressReachesTheRelay) {
    sockaddr_in relay{};
    const auto listener = RelaySocket(SOCK_STREAM, &relay);
    if (listener == Host::InvalidSocket) {
        GTEST_SKIP() << "127.77.0.2 is not bindable here";
    }
    ASSERT_EQ(::listen(listener, 1), 0);

    const s32 client = Guest(SOCK_STREAM);
    const sockaddr_in to = V4(config_.guest, ntohs(relay.sin_port));
    ASSERT_EQ(SocketConnect(client, Sa(to), sizeof(to)).error, Error::Ok);

    ASSERT_TRUE(Readable(listener));
    sockaddr_in peer{};
    socklen_t peer_len = sizeof(peer);
    const auto accepted = ::accept(listener, reinterpret_cast<sockaddr*>(&peer), &peer_len);
    ASSERT_NE(accepted, Host::InvalidSocket);
    raw_.push_back(accepted);
    // The relay sees the guest on the third loopback address, never on B or the real network.
    EXPECT_EQ(Host32(peer), config_.bind);

    sockaddr_in name{};
    socklen_t len = sizeof(name);
    ASSERT_EQ(SocketGetPeerName(client, reinterpret_cast<sockaddr*>(&name), &len).error, Error::Ok);
    EXPECT_EQ(Host32(name), Ip(10, 77, 0, 2));
    EXPECT_EQ(name.sin_port, relay.sin_port);
    len = sizeof(name);
    ASSERT_EQ(SocketGetName(client, reinterpret_cast<sockaddr*>(&name), &len).error, Error::Ok);
    EXPECT_EQ(Host32(name), Ip(10, 77, 0, 2));
    EXPECT_NE(name.sin_port, 0);

    const char hello[] = "hello";
    ASSERT_EQ(SocketSendTo(client, hello, 5, 0, false, nullptr, 0).value, 5);
    ASSERT_TRUE(Readable(accepted));
    char got[8]{};
    EXPECT_EQ(::recv(accepted, got, sizeof(got), 0), 5);
    EXPECT_EQ(std::string(got, 5), "hello");
}

TEST(D1ContainedLoopbackSockets, UnboundUdpSendUsesTheImplicitBindToLoopback) {
    ASSERT_TRUE(Host::Initialize());
    const Config config = WithPorts("127.0.0.1", "20080,20443");
    OverrideForTesting(&config);
    const auto relay = ::socket(AF_INET, SOCK_DGRAM, 0);
    ASSERT_NE(relay, Host::InvalidSocket);
    sockaddr_in addr = V4(LoopbackAddress, 20080);
    if (::bind(relay, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        Host::CloseSocket(relay);
        OverrideForTesting(nullptr);
        GTEST_SKIP() << "127.0.0.1:20080 is in use";
    }
    const auto udp = SocketCreate(AF_INET, SOCK_DGRAM, 0);
    ASSERT_EQ(udp.error, Error::Ok);
    const sockaddr_in to = V4(config.guest, 20080);
    EXPECT_EQ(SocketSendTo(static_cast<s32>(udp.value), "x", 1, 0, false, Sa(to), sizeof(to)).value,
              1);
    Host::WakeHandle wake;
    EXPECT_EQ(Host::WaitOne(relay, Host::Readable, wake, Host::Clock::now() + 5s),
              Host::WaitResult::Ready);
    const sockaddr_in refused = V4(config.guest, 20081);
    EXPECT_EQ(
        SocketSendTo(static_cast<s32>(udp.value), "x", 1, 0, false, Sa(refused), sizeof(refused))
            .error,
        Error::NetUnreach);
    SocketClose(static_cast<s32>(udp.value));
    Host::CloseSocket(relay);
    OverrideForTesting(nullptr);
}

TEST_F(D1ContainedSockets, ConnectToAnythingElseIsRefusedBeforeItIsSent) {
    const s32 client = Guest(SOCK_STREAM);
    for (const u32 ip : {Ip(198, 51, 100, 8), Ip(127, 77, 0, 2), Ip(192, 168, 0, 1)}) {
        const sockaddr_in to = V4(ip, 80);
        EXPECT_EQ(SocketConnect(client, Sa(to), sizeof(to)).error, Error::NetUnreach);
    }
    sockaddr_in6 v6{};
    v6.sin6_family = AF_INET6;
    v6.sin6_addr = in6addr_loopback;
    v6.sin6_port = htons(80);
    EXPECT_EQ(SocketConnect(client, reinterpret_cast<sockaddr*>(&v6), sizeof(v6)).error,
              Error::NetUnreach);

    const s32 udp = Guest(SOCK_DGRAM);
    const char data[] = "x";
    for (const u32 ip : {Ip(198, 51, 100, 8), Ip(224, 0, 0, 251)}) {
        const sockaddr_in to = V4(ip, 53);
        EXPECT_EQ(SocketSendTo(udp, data, 1, 0, false, Sa(to), sizeof(to)).error,
                  Error::NetUnreach);
    }
    // Without SO_BROADCAST the guest layer says EACCES; the host layer refuses it either way.
    const sockaddr_in broadcast = V4(Ip(255, 255, 255, 255), 53);
    EXPECT_EQ(SocketSendTo(udp, data, 1, 0, false, Sa(broadcast), sizeof(broadcast)).error,
              Error::Acces);
    Error e;
    const auto raw = Host::CreateSocket(AF_INET, SOCK_DGRAM, 0, &e);
    ASSERT_NE(raw, Host::InvalidSocket);
    EXPECT_EQ(Host::SendTo(raw, data, 1, 0, Sa(broadcast), sizeof(broadcast)).error,
              Error::NetUnreach);
    Host::CloseSocket(raw);
}

TEST_F(D1ContainedSockets, BindToAnyListensOnTheThirdAddressAndShowsAny) {
    const s32 udp = Guest(SOCK_DGRAM);
    const sockaddr_in any = V4(0, 0);
    const Error bound = SocketBind(udp, Sa(any), sizeof(any)).error;
    if (bound == Error::AddrNotAvail) {
        // macOS has only 127.0.0.1 unless the extra loopback addresses are aliased.
        GTEST_SKIP() << "the third loopback address is not configured here";
    }
    ASSERT_EQ(bound, Error::Ok);
    sockaddr_in name{};
    socklen_t len = sizeof(name);
    ASSERT_EQ(SocketGetName(udp, reinterpret_cast<sockaddr*>(&name), &len).error, Error::Ok);
    EXPECT_EQ(Host32(name), 0u);
    EXPECT_NE(name.sin_port, 0);

    sockaddr_in relay{};
    const auto sender = RelaySocket(SOCK_DGRAM, &relay);
    if (sender == Host::InvalidSocket) {
        GTEST_SKIP() << "127.77.0.2 is not bindable here";
    }
    // The guest's port is on the third loopback address, so the relay's own address is free.
    const sockaddr_in to = V4(config_.bind, ntohs(name.sin_port));
    ASSERT_EQ(::sendto(sender, "ping", 4, 0, Sa(to), sizeof(to)), 4);
    char buf[16];
    sockaddr_in from{};
    socklen_t from_len = sizeof(from);
    const auto got = SocketRecvFrom(udp, buf, sizeof(buf), 0, false,
                                    reinterpret_cast<sockaddr*>(&from), &from_len);
    ASSERT_EQ(got.error, Error::Ok);
    EXPECT_EQ(got.value, 4);
    EXPECT_EQ(Host32(from), Ip(10, 77, 0, 2)); // the relay's address B shown as the guest's V
    EXPECT_EQ(from.sin_port, relay.sin_port);
}

TEST_F(D1ContainedSockets, BindToOtherAddressesIsRefused) {
    const s32 udp = Guest(SOCK_DGRAM);
    for (const u32 ip : {Ip(192, 168, 1, 5), Ip(127, 77, 0, 2), Ip(224, 0, 0, 251)}) {
        const sockaddr_in a = V4(ip, 0);
        EXPECT_EQ(SocketBind(udp, Sa(a), sizeof(a)).error, Error::AddrNotAvail);
    }
}

TEST(D1ContainedFailClosed, GuestCallsAreRefusedAndInternalPairsStillWork) {
    ASSERT_TRUE(Host::Initialize());
    const Config closed = BuildConfig("garbage", std::nullopt, false, std::nullopt);
    ASSERT_EQ(closed.mode, Mode::FailClosed);
    OverrideForTesting(&closed);

    const auto tcp = SocketCreate(AF_INET, SOCK_STREAM, 0);
    ASSERT_EQ(tcp.error, Error::Ok);
    const s32 id = static_cast<s32>(tcp.value);
    const sockaddr_in loopback = V4(LoopbackAddress, 80);
    EXPECT_EQ(SocketConnect(id, Sa(loopback), sizeof(loopback)).error, Error::NetUnreach);
    const sockaddr_in guest = V4(Ip(10, 77, 0, 2), 80);
    EXPECT_EQ(SocketConnect(id, Sa(guest), sizeof(guest)).error, Error::NetUnreach);
    const sockaddr_in any = V4(0, 0);
    EXPECT_EQ(SocketBind(id, Sa(any), sizeof(any)).error, Error::AddrNotAvail);
    EXPECT_EQ(SocketListen(id, 1).error, Error::NetUnreach);
    const auto udp = SocketCreate(AF_INET, SOCK_DGRAM, 0);
    ASSERT_EQ(udp.error, Error::Ok);
    EXPECT_EQ(
        SocketSendTo(static_cast<s32>(udp.value), "x", 1, 0, false, Sa(loopback), sizeof(loopback))
            .error,
        Error::NetUnreach);

    s32 pair[2]{};
    // As the guest's own pairs: Unix, except on Windows, where a pair is a loopback TCP connection.
#ifdef _WIN32
    constexpr int PairFamily = AF_INET;
#else
    constexpr int PairFamily = AF_UNIX;
#endif
    EXPECT_EQ(SocketCreatePair(PairFamily, SOCK_STREAM, 0, pair).error, Error::Ok);
    const char byte = 'x';
    EXPECT_EQ(SocketSendTo(pair[0], &byte, 1, 0, false, nullptr, 0).value, 1);
    Host::WakeHandle wake;
    EXPECT_TRUE(wake.Valid());
    for (const s32 fd : {pair[0], pair[1], id, static_cast<s32>(udp.value)}) {
        SocketClose(fd);
    }
    OverrideForTesting(nullptr);
}
