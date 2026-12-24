// Regression tests for Linux split-tunnel firewall behaviour (GitHub issue 408).
// Exclusive IP/app exceptions must be accepted before the LAN/RFC1918 drop rules; inclusive
// split-tunnel ACCEPT must stay last so the kill switch and LAN policy still apply.
// This is not a general FirewallController suite: it covers the split-tunnel slice of nftables
// and the matching exclusive/inclusive route pins.
//
// Families:
//   exclusive-firewall  nft order and per-IP ACCEPT placement
//   inclusive-firewall  late blanket ACCEPT, no per-IP LAN holes
//   exclusive-packet    live UDP across veth for exception grids
//   inclusive-packet    LAN stays dropped even when IPs are listed as included
//   routes              inclusive pins into vpn0, exclusive pins onto lan0
//   transitions         live update, mode switch, disable/re-enable
//
// Boundary grid used below: left-outside, left edge, left+1, middle, right-1, right edge, right-outside.

#include <arpa/inet.h>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <netinet/in.h>
#include <nftables/libnftables.h>
#include <sched.h>
#include <string>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

#include "../firewallcontroller.h"
#include "../nftables/nftablescontroller.h"
#include "../split_tunneling/hostnames_manager/ip_routes.h"
#include "../utils.h"
#include "types/ipaddress.h"

namespace
{

constexpr int kSkipped = 77;
constexpr int kUdpPortBase = 40817;
int g_udpPort = kUdpPortBase;
constexpr const char *kPeerNs = "fwpeer";
constexpr const char *kHostIf = "lan0";
constexpr const char *kPeerIf = "lan1";
int g_failures = 0;

void check(bool ok, const char *expr, int line)
{
    if (!ok)
    {
        ++g_failures;
        fprintf(stderr, "FAILED line %d: %s\n", line, expr);
    }
}

#define VERIFY(expr) check(!!(expr), #expr, __LINE__)

bool runOnNewContext(const std::string &cmds, std::string *output = nullptr)
{
    nft_ctx *ctx = nft_ctx_new(NFT_CTX_DEFAULT);
    if (ctx == nullptr)
    {
        return false;
    }
    nft_ctx_buffer_output(ctx);
    nft_ctx_buffer_error(ctx);
    const bool ok = nft_run_cmd_from_buffer(ctx, cmds.c_str()) == 0;
    if (!ok)
    {
        const char *err = nft_ctx_get_error_buffer(ctx);
        if (err != nullptr && err[0] != '\0')
        {
            fprintf(stderr, "nft error: %s\n", err);
        }
    }
    else if (output != nullptr)
    {
        const char *buf = nft_ctx_get_output_buffer(ctx);
        *output = buf != nullptr ? buf : "";
    }
    nft_ctx_free(ctx);

    return ok;
}

bool canUseNftables()
{
    return runOnNewContext("add table inet nftprobe\ndelete table inet nftprobe\n");
}

bool runCmd(const std::string &cmd)
{
    const int rc = system(cmd.c_str());
    return rc != -1 && WIFEXITED(rc) && WEXITSTATUS(rc) == 0;
}

std::string listChain(const char *chain)
{
    std::string output;
    const std::string cmd = "list chain " + kNftTable + " " + chain + "\n";
    if (!runOnNewContext(cmd, &output))
    {
        fprintf(stderr, "failed to list chain %s\n", chain);
        return {};
    }

    return output;
}

int indexOf(const std::string &haystack, const std::string &needle)
{
    const auto pos = haystack.find(needle);
    return pos == std::string::npos ? -1 : static_cast<int>(pos);
}

bool contains(const std::string &haystack, const std::string &needle)
{
    return indexOf(haystack, needle) >= 0;
}

bool appearsBefore(const std::string &haystack, const std::string &first, const std::string &second)
{
    const int a = indexOf(haystack, first);
    const int b = indexOf(haystack, second);

    return a >= 0 && b >= 0 && a < b;
}

FirewallConfig lanDropConfig()
{
    FirewallConfig config;
    config.allowLanTraffic = false;
    config.isCustomConfig = false;

    return config;
}

FirewallConfig lanAllowConfig()
{
    FirewallConfig config = lanDropConfig();
    config.allowLanTraffic = true;

    return config;
}

FirewallConfig vpnLanDropConfig()
{
    FirewallConfig config = lanDropConfig();
    config.vpnInterfaceName = "utun408";

    return config;
}

void resetFirewall()
{
    auto &fw = FirewallController::instance();
    fw.disable();
    fw.setSplitTunnelIpExceptions({}, /*applyNow=*/false);
    fw.setSplitTunnelingEnabled(false, false, true, "", "", "");
}

void applyExclusiveSplitTunnel(const std::vector<std::string> &cidrs)
{
    auto &fw = FirewallController::instance();
    std::vector<types::IpAddressRange> ranges;
    ranges.reserve(cidrs.size());
    for (const auto &cidr : cidrs)
    {
        ranges.emplace_back(cidr);
    }
    VERIFY(fw.setSplitTunnelIpExceptions(ranges, /*applyNow=*/false));
    fw.setSplitTunnelingEnabled(true, true, true, "eth0", "10.5.114.135", "fd00::135");
}

void applyExclusiveSplitTunnel(const std::string &cidr)
{
    applyExclusiveSplitTunnel(std::vector<std::string>{cidr});
}

void applyInclusiveSplitTunnel(const std::vector<std::string> &cidrs = {})
{
    auto &fw = FirewallController::instance();
    std::vector<types::IpAddressRange> ranges;
    ranges.reserve(cidrs.size());
    for (const auto &cidr : cidrs)
    {
        ranges.emplace_back(cidr);
    }
    VERIFY(fw.setSplitTunnelIpExceptions(ranges, /*applyNow=*/false));
    fw.setSplitTunnelingEnabled(true, true, false, "eth0", "10.5.114.135", "fd00::135");
}

void applySplitTunnelDisabled()
{
    auto &fw = FirewallController::instance();
    VERIFY(fw.setSplitTunnelIpExceptions({}, /*applyNow=*/false));
    fw.setSplitTunnelingEnabled(true, false, true, "eth0", "10.5.114.135", "fd00::135");
}

void expectExclusiveJumpBeforeAllLanDrops(const std::string &input, const std::string &output)
{
    VERIFY(appearsBefore(input, "jump st_ex_in", "ip saddr 192.168.0.0/16 drop"));
    VERIFY(appearsBefore(input, "jump st_ex_in", "ip saddr 172.16.0.0/12 drop"));
    VERIFY(appearsBefore(input, "jump st_ex_in", "ip saddr 169.254.0.0/16 drop"));
    VERIFY(appearsBefore(input, "jump st_ex_in", "ip saddr 10.0.0.0/8 drop"));
    VERIFY(appearsBefore(input, "jump st_ex_in", "ip saddr 224.0.0.0/4 drop"));
    VERIFY(appearsBefore(input, "jump st_ex_in", "ip6 saddr fc00::/7 drop"));
    VERIFY(appearsBefore(input, "jump st_ex_in", "ip6 saddr ff00::/8 drop"));

    VERIFY(appearsBefore(output, "jump st_ex_out", "ip daddr 192.168.0.0/16 drop"));
    VERIFY(appearsBefore(output, "jump st_ex_out", "ip daddr 172.16.0.0/12 drop"));
    VERIFY(appearsBefore(output, "jump st_ex_out", "ip daddr 169.254.0.0/16 drop"));
    VERIFY(appearsBefore(output, "jump st_ex_out", "ip daddr 10.0.0.0/8 drop"));
    VERIFY(appearsBefore(output, "jump st_ex_out", "ip daddr 224.0.0.0/4 drop"));
    VERIFY(appearsBefore(output, "jump st_ex_out", "ip6 daddr fc00::/7 drop"));
    VERIFY(appearsBefore(output, "jump st_ex_out", "ip6 daddr ff00::/8 drop"));
}

void expectLateInclusiveJump(const std::string &input, const std::string &output)
{
    VERIFY(appearsBefore(input, "ip saddr 192.168.0.0/16 drop", "jump st_in"));
    VERIFY(appearsBefore(input, "ip saddr 10.0.0.0/8 drop", "jump st_in"));
    VERIFY(appearsBefore(input, "ip6 saddr fc00::/7 drop", "jump st_in"));
    VERIFY(appearsBefore(output, "ip daddr 192.168.0.0/16 drop", "jump st_out"));
    VERIFY(appearsBefore(output, "ip daddr 10.0.0.0/8 drop", "jump st_out"));
    VERIFY(appearsBefore(output, "ip6 daddr fc00::/7 drop", "jump st_out"));
}

void expectExclusiveAccept(const std::string &stExIn, const std::string &stExOut, const std::string &addr)
{
    VERIFY(contains(stExIn, addr));
    VERIFY(contains(stExIn, "accept"));
    VERIFY(contains(stExOut, addr));
    VERIFY(contains(stExOut, "accept"));
}

void expectNoAddress(const std::string &chain, const std::string &addr)
{
    VERIFY(!contains(chain, addr));
}

bool addHostAddr(const std::string &cidr, bool ipv6)
{
    const std::string cmd = ipv6
        ? std::string("ip -6 addr add ") + cidr + " dev " + kHostIf + " nodad >/dev/null 2>&1 || ip -6 addr show dev " + kHostIf + " | grep -q " + cidr.substr(0, cidr.find('/'))
        : std::string("ip addr add ") + cidr + " dev " + kHostIf + " >/dev/null 2>&1 || ip -4 addr show dev " + kHostIf + " | grep -q " + cidr.substr(0, cidr.find('/'));
    return runCmd(cmd);
}

bool addPeerAddr(const std::string &cidr, bool ipv6)
{
    const std::string show = ipv6
        ? std::string("ip netns exec ") + kPeerNs + " ip -6 addr show dev " + kPeerIf
        : std::string("ip netns exec ") + kPeerNs + " ip -4 addr show dev " + kPeerIf;
    const std::string add = ipv6
        ? std::string("ip netns exec ") + kPeerNs + " ip -6 addr add " + cidr + " dev " + kPeerIf + " nodad"
        : std::string("ip netns exec ") + kPeerNs + " ip addr add " + cidr + " dev " + kPeerIf;
    return runCmd(add + " >/dev/null 2>&1 || " + show + " | grep -q " + cidr.substr(0, cidr.find('/')));
}

// /32 and /128 destinations need an on-link route: a wider host prefix would otherwise
// treat the range end as broadcast, and a peer /32 would not answer ARP for a wider host prefix.
bool addLanGridDest(const std::string &hostCidr, const std::string &peerCidr, const std::string &dst, bool ipv6)
{
    const std::string route = ipv6
        ? std::string("ip -6 route replace ") + dst + " dev " + kHostIf
        : std::string("ip route replace ") + dst + " dev " + kHostIf;
    return addHostAddr(hostCidr, ipv6) && addPeerAddr(peerCidr, ipv6) && runCmd(route);
}

bool setupLanTopology()
{
    runCmd(std::string("ip netns del ") + kPeerNs + " >/dev/null 2>&1");
    runCmd(std::string("ip link del ") + kHostIf + " >/dev/null 2>&1");

    if (!runCmd("ip link set lo up")
        || !runCmd(std::string("ip netns add ") + kPeerNs)
        || !runCmd(std::string("ip link add ") + kHostIf + " type veth peer name " + kPeerIf)
        || !runCmd(std::string("ip link set ") + kPeerIf + " netns " + kPeerNs)
        || !runCmd(std::string("ip link set ") + kHostIf + " up")
        || !runCmd(std::string("ip netns exec ") + kPeerNs + " ip link set lo up")
        || !runCmd(std::string("ip netns exec ") + kPeerNs + " ip link set " + kPeerIf + " up")
        || !addHostAddr("10.5.114.135/24", false)
        || !addHostAddr("192.168.50.10/24", false)
        || !addHostAddr("172.16.50.10/16", false)
        || !addHostAddr("fd00::135/64", true)
        || !addLanGridDest("10.0.0.2/32", "10.0.0.0/32", "10.0.0.0/32", false)
        || !addLanGridDest("10.0.0.2/32", "10.0.0.1/32", "10.0.0.1/32", false)
        || !addLanGridDest("10.0.0.2/32", "10.1.2.3/32", "10.1.2.3/32", false)
        || !addLanGridDest("10.0.0.2/32", "10.128.0.1/32", "10.128.0.1/32", false)
        || !addLanGridDest("10.0.0.2/32", "10.255.254.255/32", "10.255.254.255/32", false)
        || !addLanGridDest("10.0.0.2/32", "10.255.255.0/32", "10.255.255.0/32", false)
        || !addLanGridDest("10.0.0.2/32", "10.255.255.1/32", "10.255.255.1/32", false)
        || !addLanGridDest("10.0.0.2/32", "10.255.255.128/32", "10.255.255.128/32", false)
        || !addLanGridDest("10.0.0.2/32", "10.255.255.254/32", "10.255.255.254/32", false)
        || !addLanGridDest("10.0.0.2/32", "10.255.255.255/32", "10.255.255.255/32", false)
        || !addLanGridDest("9.255.255.254/32", "9.255.255.255/32", "9.255.255.255/32", false)
        || !addLanGridDest("11.0.0.1/32", "11.0.0.0/32", "11.0.0.0/32", false)
        || !addLanGridDest("172.16.0.2/32", "172.16.0.0/32", "172.16.0.0/32", false)
        || !addLanGridDest("172.16.0.2/32", "172.16.0.1/32", "172.16.0.1/32", false)
        || !addLanGridDest("172.16.0.2/32", "172.20.1.1/32", "172.20.1.1/32", false)
        || !addLanGridDest("172.16.0.2/32", "172.24.0.1/32", "172.24.0.1/32", false)
        || !addLanGridDest("172.16.0.2/32", "172.31.255.254/32", "172.31.255.254/32", false)
        || !addLanGridDest("172.16.0.2/32", "172.31.255.255/32", "172.31.255.255/32", false)
        || !addLanGridDest("172.15.255.254/32", "172.15.255.255/32", "172.15.255.255/32", false)
        || !addLanGridDest("172.32.0.1/32", "172.32.0.0/32", "172.32.0.0/32", false)
        || !addLanGridDest("192.168.0.2/32", "192.168.0.0/32", "192.168.0.0/32", false)
        || !addLanGridDest("192.168.0.2/32", "192.168.0.1/32", "192.168.0.1/32", false)
        || !addLanGridDest("192.168.0.2/32", "192.168.1.1/32", "192.168.1.1/32", false)
        || !addLanGridDest("192.168.0.2/32", "192.168.128.1/32", "192.168.128.1/32", false)
        || !addLanGridDest("192.168.0.2/32", "192.168.255.254/32", "192.168.255.254/32", false)
        || !addLanGridDest("192.168.0.2/32", "192.168.255.255/32", "192.168.255.255/32", false)
        || !addLanGridDest("192.167.255.254/32", "192.167.255.255/32", "192.167.255.255/32", false)
        || !addLanGridDest("192.169.0.1/32", "192.169.0.0/32", "192.169.0.0/32", false)
        || !addLanGridDest("169.254.0.2/32", "169.254.0.0/32", "169.254.0.0/32", false)
        || !addLanGridDest("169.254.0.2/32", "169.254.0.1/32", "169.254.0.1/32", false)
        || !addLanGridDest("169.254.0.2/32", "169.254.1.1/32", "169.254.1.1/32", false)
        || !addLanGridDest("169.254.0.2/32", "169.254.10.20/32", "169.254.10.20/32", false)
        || !addLanGridDest("169.254.0.2/32", "169.254.128.1/32", "169.254.128.1/32", false)
        || !addLanGridDest("169.254.0.2/32", "169.254.255.254/32", "169.254.255.254/32", false)
        || !addLanGridDest("169.254.0.2/32", "169.254.255.255/32", "169.254.255.255/32", false)
        || !addLanGridDest("169.253.255.254/32", "169.253.255.255/32", "169.253.255.255/32", false)
        || !addLanGridDest("169.255.0.1/32", "169.255.0.0/32", "169.255.0.0/32", false)
        || !addLanGridDest("fc00::2/128", "fc00::/128", "fc00::/128", true)
        || !addLanGridDest("fc00::2/128", "fc00::1/128", "fc00::1/128", true)
        || !addLanGridDest("fc00::2/128", "fd12::1/128", "fd12::1/128", true)
        || !addLanGridDest("fc00::2/128", "fd80::1/128", "fd80::1/128", true)
        || !addLanGridDest("fc00::2/128", "fdff:ffff:ffff:ffff:ffff:ffff:ffff:fffe/128", "fdff:ffff:ffff:ffff:ffff:ffff:ffff:fffe/128", true)
        || !addLanGridDest("fc00::2/128", "fdff:ffff:ffff:ffff:ffff:ffff:ffff:ffff/128", "fdff:ffff:ffff:ffff:ffff:ffff:ffff:ffff/128", true)
        || !addLanGridDest("fbff::1/128", "fbff:ffff:ffff:ffff:ffff:ffff:ffff:ffff/128", "fbff:ffff:ffff:ffff:ffff:ffff:ffff:ffff/128", true)
        || !addLanGridDest("fe00::1/128", "fe00::/128", "fe00::/128", true)
        || !addPeerAddr("10.5.114.115/24", false)
        || !addPeerAddr("10.5.114.116/24", false)
        || !addPeerAddr("10.5.114.117/24", false)
        || !addPeerAddr("10.5.114.118/24", false)
        || !addPeerAddr("10.5.114.119/24", false)
        || !addPeerAddr("10.5.114.120/24", false)
        || !addPeerAddr("192.168.50.20/24", false)
        || !addPeerAddr("172.16.50.20/16", false)
        || !addPeerAddr("fd00::113/64", true)
        || !addPeerAddr("fd00::114/64", true)
        || !addPeerAddr("fd00::115/64", true)
        || !addPeerAddr("fd00::116/64", true)
        || !addPeerAddr("fd00::117/64", true)
        || !addPeerAddr("fd00::118/64", true))
    {
        fprintf(stderr, "failed to set up veth LAN topology\n");
        return false;
    }

    return true;
}

void teardownLanTopology()
{
    runCmd(std::string("ip netns del ") + kPeerNs + " >/dev/null 2>&1");
    runCmd(std::string("ip link del ") + kHostIf + " >/dev/null 2>&1");
}

bool udpReachable(const std::string &dst, bool ipv6)
{
    const int port = g_udpPort++;
    const std::string resultPath = "/tmp/fwpeer_rx_" + std::to_string(port);
    const std::string readyPath = "/tmp/fwpeer_ready_" + std::to_string(port);
    unlink(resultPath.c_str());
    unlink(readyPath.c_str());

    const std::string family = ipv6 ? "AF_INET6" : "AF_INET";
    const std::string bindCmd =
        std::string("ip netns exec ") + kPeerNs
        + " python3 -c \"import socket,pathlib; s=socket.socket(socket." + family
        + ", socket.SOCK_DGRAM); s.bind(('"
        + dst + "', " + std::to_string(port)
        + ")); pathlib.Path('" + readyPath + "').write_text('ready'); s.settimeout(1.5);\n"
          "p=pathlib.Path('" + resultPath + "')\n"
          "try:\n"
          "    s.recvfrom(64); p.write_text('ok')\n"
          "except Exception:\n"
          "    p.write_text('timeout')\" >/dev/null 2>&1 &";
    if (!runCmd(bindCmd))
    {
        return false;
    }

    bool ready = false;
    for (int i = 0; i < 30; ++i)
    {
        std::ifstream in(readyPath);
        std::string value;
        if (in >> value && value == "ready")
        {
            ready = true;
            break;
        }
        usleep(50000);
    }
    if (!ready)
    {
        fprintf(stderr, "UDP listener did not become ready for %s\n", dst.c_str());
        return false;
    }

    const int af = ipv6 ? AF_INET6 : AF_INET;
    const int fd = socket(af, SOCK_DGRAM, 0);
    if (fd < 0)
    {
        return false;
    }

    bool sent = false;
    for (int attempt = 0; attempt < 5 && !sent; ++attempt)
    {
        if (ipv6)
        {
            sockaddr_in6 addr{};
            addr.sin6_family = AF_INET6;
            addr.sin6_port = htons(static_cast<uint16_t>(port));
            sent = inet_pton(AF_INET6, dst.c_str(), &addr.sin6_addr) == 1
                && sendto(fd, "408", 3, 0, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 3;
        }
        else
        {
            sockaddr_in addr{};
            addr.sin_family = AF_INET;
            addr.sin_port = htons(static_cast<uint16_t>(port));
            sent = inet_pton(AF_INET, dst.c_str(), &addr.sin_addr) == 1
                && sendto(fd, "408", 3, 0, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 3;
        }
        if (!sent)
        {
            usleep(100000);
        }
    }
    close(fd);
    if (!sent)
    {
        return false;
    }

    for (int i = 0; i < 30; ++i)
    {
        std::ifstream in(resultPath);
        std::string value;
        if (in >> value)
        {
            return value == "ok";
        }
        const int retryFd = socket(af, SOCK_DGRAM, 0);
        if (retryFd >= 0)
        {
            if (ipv6)
            {
                sockaddr_in6 addr{};
                addr.sin6_family = AF_INET6;
                addr.sin6_port = htons(static_cast<uint16_t>(port));
                if (inet_pton(AF_INET6, dst.c_str(), &addr.sin6_addr) == 1)
                {
                    sendto(retryFd, "408", 3, 0, reinterpret_cast<sockaddr *>(&addr), sizeof(addr));
                }
            }
            else
            {
                sockaddr_in addr{};
                addr.sin_family = AF_INET;
                addr.sin_port = htons(static_cast<uint16_t>(port));
                if (inet_pton(AF_INET, dst.c_str(), &addr.sin_addr) == 1)
                {
                    sendto(retryFd, "408", 3, 0, reinterpret_cast<sockaddr *>(&addr), sizeof(addr));
                }
            }
            close(retryFd);
        }
        usleep(100000);
    }

    return false;
}

// exclusive-firewall: one LAN IP is accepted in st_ex_* before RFC1918 drops.
// Neighbours of that /32 stay out of the exception chains.
void testExclusiveIpBeatsLanDrop()
{
    resetFirewall();
    auto &fw = FirewallController::instance();
    applyExclusiveSplitTunnel("10.5.114.117");
    VERIFY(fw.enable(lanDropConfig()));

    const std::string input = listChain("input");
    const std::string output = listChain("output");
    const std::string stExIn = listChain("st_ex_in");
    const std::string stExOut = listChain("st_ex_out");
    const std::string stIn = listChain("st_in");
    const std::string stOut = listChain("st_out");

    expectExclusiveJumpBeforeAllLanDrops(input, output);
    expectLateInclusiveJump(input, output);
    expectExclusiveAccept(stExIn, stExOut, "10.5.114.117");
    expectNoAddress(stIn, "10.5.114.117");
    expectNoAddress(stOut, "10.5.114.117");
    expectNoAddress(stExIn, "10.5.114.116");
    expectNoAddress(stExOut, "10.5.114.118");
    VERIFY(contains(stExIn, "cgroup"));
    VERIFY(contains(stExOut, "cgroup"));
    VERIFY(!contains(stIn, "cgroup"));
    VERIFY(!contains(stOut, "cgroup"));

    VERIFY(fw.disable());
}

// exclusive-firewall: sample addresses inside 192.168/16, 172.16/12, 169.254/16 and 10/8
// all get early ACCEPTs; nearby non-listed addresses do not.
void testExclusiveRfc1918AndLinkLocalBoundaries()
{
    resetFirewall();
    auto &fw = FirewallController::instance();
    applyExclusiveSplitTunnel(std::vector<std::string>{
        "192.168.50.20",
        "172.16.50.20",
        "169.254.10.20",
        "10.5.114.117"
    });
    VERIFY(fw.enable(lanDropConfig()));

    const std::string input = listChain("input");
    const std::string output = listChain("output");
    const std::string stExIn = listChain("st_ex_in");
    const std::string stExOut = listChain("st_ex_out");

    expectExclusiveJumpBeforeAllLanDrops(input, output);
    expectExclusiveAccept(stExIn, stExOut, "192.168.50.20");
    expectExclusiveAccept(stExIn, stExOut, "172.16.50.20");
    expectExclusiveAccept(stExIn, stExOut, "169.254.10.20");
    expectExclusiveAccept(stExIn, stExOut, "10.5.114.117");
    expectNoAddress(stExIn, "192.168.50.21");
    expectNoAddress(stExOut, "172.16.50.21");

    VERIFY(fw.disable());
}

// exclusive-firewall: IPv4 CIDR is installed as one range; addresses outside the mask
// are not written as separate exception rules. Packet grid is in exclusive-packet.
void testExclusiveIpv4CidrBoundaries()
{
    resetFirewall();
    auto &fw = FirewallController::instance();
    applyExclusiveSplitTunnel("10.5.114.116/30");
    VERIFY(fw.enable(lanDropConfig()));

    const std::string stExIn = listChain("st_ex_in");
    const std::string stExOut = listChain("st_ex_out");
    expectExclusiveAccept(stExIn, stExOut, "10.5.114.116/30");
    expectNoAddress(stExIn, "10.5.114.115");
    expectNoAddress(stExOut, "10.5.114.120");

    VERIFY(fw.disable());
}

// exclusive-firewall: one ULA IPv6 address is accepted before fc00::/7 drop.
// Neighbours of that /128 stay out of the exception chains.
void testExclusiveIpv6BeatsLanDrop()
{
    resetFirewall();
    auto &fw = FirewallController::instance();
    applyExclusiveSplitTunnel("fd00::117");
    VERIFY(fw.enable(lanDropConfig()));

    const std::string input = listChain("input");
    const std::string output = listChain("output");
    const std::string stExIn = listChain("st_ex_in");
    const std::string stExOut = listChain("st_ex_out");
    const std::string stIn = listChain("st_in");
    const std::string stOut = listChain("st_out");

    expectExclusiveJumpBeforeAllLanDrops(input, output);
    expectLateInclusiveJump(input, output);
    expectExclusiveAccept(stExIn, stExOut, "fd00::117");
    expectNoAddress(stIn, "fd00::117");
    expectNoAddress(stOut, "fd00::117");
    expectNoAddress(stExIn, "fd00::116");
    expectNoAddress(stExOut, "fd00::118");

    VERIFY(fw.disable());
}

// exclusive-firewall: IPv6 CIDR is installed as one range; addresses outside the mask
// are not written as separate exception rules. Packet grid is in exclusive-packet.
void testExclusiveIpv6CidrBoundaries()
{
    resetFirewall();
    auto &fw = FirewallController::instance();
    applyExclusiveSplitTunnel("fd00::114/126");
    VERIFY(fw.enable(lanDropConfig()));

    const std::string stExIn = listChain("st_ex_in");
    const std::string stExOut = listChain("st_ex_out");
    expectExclusiveAccept(stExIn, stExOut, "fd00::114/126");
    expectNoAddress(stExIn, "fd00::113");
    expectNoAddress(stExOut, "fd00::118");

    VERIFY(fw.disable());
}

// exclusive-firewall: invalid entries are skipped, valid IPv4/IPv6 stay installed.
// Covers garbage, empty string, IPv4 /33 and IPv6 /129 in one mixed list.
void testInvalidAndMixedExceptions()
{
    resetFirewall();
    auto &fw = FirewallController::instance();
    applyExclusiveSplitTunnel(std::vector<std::string>{
        "not-an-ip",
        "",
        "10.5.114.117/33",
        "fd00::117/129",
        "10.5.114.117",
        "fd00::117"
    });
    VERIFY(fw.enable(lanDropConfig()));

    const std::string stExIn = listChain("st_ex_in");
    const std::string stExOut = listChain("st_ex_out");
    expectExclusiveAccept(stExIn, stExOut, "10.5.114.117");
    expectExclusiveAccept(stExIn, stExOut, "fd00::117");
    VERIFY(!contains(stExIn, "not-an-ip"));
    VERIFY(!contains(stExOut, "10.5.114.117/33"));

    VERIFY(fw.disable());
}

// inclusive-firewall: empty include-list still keeps early chains empty and puts
// the blanket ACCEPT after LAN drops, so kill-switch policy stays in force.
void testInclusiveAcceptStaysLast()
{
    resetFirewall();
    auto &fw = FirewallController::instance();
    applyInclusiveSplitTunnel();
    VERIFY(fw.enable(lanDropConfig()));

    const std::string input = listChain("input");
    const std::string output = listChain("output");
    const std::string stExIn = listChain("st_ex_in");
    const std::string stExOut = listChain("st_ex_out");
    const std::string stIn = listChain("st_in");
    const std::string stOut = listChain("st_out");

    expectExclusiveJumpBeforeAllLanDrops(input, output);
    expectLateInclusiveJump(input, output);
    VERIFY(!contains(stExIn, "accept"));
    VERIFY(!contains(stExOut, "accept"));
    VERIFY(contains(stIn, "accept"));
    VERIFY(contains(stOut, "accept"));
    VERIFY(!contains(stIn, "10.5.114.117"));
    VERIFY(!contains(stOut, "fd00::117"));

    VERIFY(fw.disable());
}

// transitions: connected but split tunnel off leaves all four jump targets empty.
// Early and late jumps still exist because the firewall always references them.
void testSplitTunnelDisabledLeavesEmptyExceptionChains()
{
    resetFirewall();
    auto &fw = FirewallController::instance();
    applySplitTunnelDisabled();
    VERIFY(fw.enable(lanDropConfig()));

    const std::string input = listChain("input");
    const std::string stExIn = listChain("st_ex_in");
    const std::string stExOut = listChain("st_ex_out");
    const std::string stIn = listChain("st_in");
    const std::string stOut = listChain("st_out");

    VERIFY(contains(input, "jump st_ex_in"));
    VERIFY(contains(input, "jump st_in"));
    VERIFY(!contains(stExIn, "accept"));
    VERIFY(!contains(stExOut, "accept"));
    VERIFY(!contains(stIn, "accept"));
    VERIFY(!contains(stOut, "accept"));

    VERIFY(fw.disable());
}

// exclusive-firewall: even when LAN is allowed, exclusive jump stays ahead of LAN accepts.
// The late inclusive jump remains after those LAN rules.
void testAllowLanTrafficKeepsExclusiveJumpFirst()
{
    resetFirewall();
    auto &fw = FirewallController::instance();
    applyExclusiveSplitTunnel("10.5.114.117");
    VERIFY(fw.enable(lanAllowConfig()));

    const std::string input = listChain("input");
    const std::string output = listChain("output");
    VERIFY(appearsBefore(input, "jump st_ex_in", "ip saddr 192.168.0.0/16 accept"));
    VERIFY(appearsBefore(input, "jump st_ex_in", "ip saddr 10.0.0.0/8 accept"));
    VERIFY(appearsBefore(output, "jump st_ex_out", "ip daddr 10.0.0.0/8 accept"));
    VERIFY(appearsBefore(input, "ip saddr 10.0.0.0/8 accept", "jump st_in"));
    expectExclusiveAccept(listChain("st_ex_in"), listChain("st_ex_out"), "10.5.114.117");

    VERIFY(fw.disable());
}

// exclusive-firewall: VPN-interface LAN drops also stay after the early exclusive jump.
// Prevents the original 408 order bug from moving onto the tunnel iface path.
void testVpnInterfaceDropsStayAfterEarlyJump()
{
    resetFirewall();
    auto &fw = FirewallController::instance();
    applyExclusiveSplitTunnel("10.5.114.117");
    VERIFY(fw.enable(vpnLanDropConfig()));

    const std::string input = listChain("input");
    const std::string output = listChain("output");
    expectExclusiveJumpBeforeAllLanDrops(input, output);
    VERIFY(appearsBefore(input, "jump st_ex_in", "iifname \"utun408\" ip saddr 192.168.0.0/16 drop"));
    VERIFY(appearsBefore(input, "jump st_ex_in", "iifname \"utun408\" ip saddr 10.0.0.0/8 drop"));
    VERIFY(appearsBefore(output, "jump st_ex_out", "oifname \"utun408\" ip daddr 10.0.0.0/8 drop"));
    expectLateInclusiveJump(input, output);

    VERIFY(fw.disable());
}

// transitions: live exclusive update replaces the old IP and keeps jump order.
// The previous address must disappear from both early chains.
void testLiveExceptionUpdateKeepsOrder()
{
    resetFirewall();
    auto &fw = FirewallController::instance();
    applyExclusiveSplitTunnel("10.5.114.117");
    VERIFY(fw.enable(lanDropConfig()));

    VERIFY(fw.setSplitTunnelIpExceptions({types::IpAddressRange("192.168.50.20")}, /*applyNow=*/true));

    const std::string input = listChain("input");
    const std::string output = listChain("output");
    const std::string stExIn = listChain("st_ex_in");
    const std::string stExOut = listChain("st_ex_out");
    expectExclusiveJumpBeforeAllLanDrops(input, output);
    expectExclusiveAccept(stExIn, stExOut, "192.168.50.20");
    expectNoAddress(stExIn, "10.5.114.117");
    expectNoAddress(stExOut, "10.5.114.117");

    VERIFY(fw.disable());
}

// transitions: exclusive -> inclusive removes per-IP ACCEPTs and installs late ACCEPT.
// Inclusive must not inherit exclusive LAN holes.
void testModeSwitchClearsExclusiveExceptions()
{
    resetFirewall();
    auto &fw = FirewallController::instance();
    applyExclusiveSplitTunnel("10.5.114.117");
    VERIFY(fw.enable(lanDropConfig()));
    VERIFY(contains(listChain("st_ex_in"), "10.5.114.117"));

    applyInclusiveSplitTunnel();
    VERIFY(fw.enable(lanDropConfig()));

    const std::string stExIn = listChain("st_ex_in");
    const std::string stExOut = listChain("st_ex_out");
    const std::string stIn = listChain("st_in");
    const std::string stOut = listChain("st_out");
    expectNoAddress(stExIn, "10.5.114.117");
    expectNoAddress(stExOut, "10.5.114.117");
    VERIFY(!contains(stExIn, "accept"));
    VERIFY(!contains(stExOut, "accept"));
    VERIFY(contains(stIn, "accept"));
    VERIFY(contains(stOut, "accept"));
    expectLateInclusiveJump(listChain("input"), listChain("output"));

    VERIFY(fw.disable());
}

// transitions: disable removes jump targets, second disable is idempotent, re-enable works.
// After re-enable the exclusive exception and early jump order are restored.
void testDisableRemovesSplitTunnelJumpTargets()
{
    resetFirewall();
    auto &fw = FirewallController::instance();
    applyExclusiveSplitTunnel("10.5.114.117");
    VERIFY(fw.enable(lanDropConfig()));
    VERIFY(fw.enabled());
    VERIFY(fw.disable());
    VERIFY(!fw.enabled());
    VERIFY(fw.disable());
    VERIFY(!fw.enabled());

    std::string err;
    VERIFY(NftablesController::instance().chainExists("st_ex_in", &err) == 0);
    VERIFY(NftablesController::instance().chainExists("st_ex_out", &err) == 0);
    VERIFY(NftablesController::instance().chainExists("st_in", &err) == 0);
    VERIFY(NftablesController::instance().chainExists("st_out", &err) == 0);

    applyExclusiveSplitTunnel("192.168.50.20");
    VERIFY(fw.enable(lanDropConfig()));
    expectExclusiveJumpBeforeAllLanDrops(listChain("input"), listChain("output"));
    expectExclusiveAccept(listChain("st_ex_in"), listChain("st_ex_out"), "192.168.50.20");
    VERIFY(fw.disable());
}

std::string routeGet(const std::string &dst)
{
    std::string output;
    const bool ipv6 = dst.find(':') != std::string::npos;
    const int rc = ipv6
        ? Utils::executeCommand("ip", {"-6", "route", "get", dst}, &output, true)
        : Utils::executeCommand("ip", {"route", "get", dst}, &output, true);
    if (rc != 0)
    {
        fprintf(stderr, "ip route get %s failed: %s\n", dst.c_str(), output.c_str());
        return {};
    }
    return output;
}

bool routeUsesDev(const std::string &dst, const std::string &dev)
{
    return contains(routeGet(dst), "dev " + dev);
}

bool setupRouteTopology()
{
    teardownLanTopology();
    runCmd("ip link del vpn0 >/dev/null 2>&1");

    if (!runCmd("ip link set lo up")
        || !runCmd(std::string("ip netns add ") + kPeerNs)
        || !runCmd(std::string("ip link add ") + kHostIf + " type veth peer name " + kPeerIf)
        || !runCmd(std::string("ip link set ") + kPeerIf + " netns " + kPeerNs)
        || !runCmd(std::string("ip addr add 10.5.114.135/24 dev ") + kHostIf)
        || !runCmd(std::string("ip -6 addr add fd00::135/64 dev ") + kHostIf + " nodad")
        || !runCmd(std::string("ip link set ") + kHostIf + " up")
        || !runCmd(std::string("ip netns exec ") + kPeerNs + " ip link set lo up")
        || !runCmd(std::string("ip netns exec ") + kPeerNs + " ip addr add 10.5.114.1/24 dev " + kPeerIf)
        || !runCmd(std::string("ip netns exec ") + kPeerNs + " ip -6 addr add fd00::1/64 dev " + kPeerIf + " nodad")
        || !runCmd(std::string("ip netns exec ") + kPeerNs + " ip link set " + kPeerIf + " up")
        || !runCmd("ip link add vpn0 type dummy")
        || !runCmd("ip addr add 10.255.255.2/32 dev vpn0")
        || !runCmd("ip -6 addr add fd00:255::2/128 dev vpn0 nodad")
        || !runCmd("ip link set vpn0 up")
        || !runCmd("ip route add default via 10.5.114.1 dev lan0")
        || !runCmd("ip -6 route add default via fd00::1 dev lan0"))
    {
        fprintf(stderr, "failed to set up split-tunnel route topology\n");
        return false;
    }

    return true;
}

void teardownRouteTopology()
{
    IpRoutes routes;
    routes.clear();
    runCmd("ip link del vpn0 >/dev/null 2>&1");
    teardownLanTopology();
}

std::vector<types::IpAddressRange> rangesFrom(const std::vector<std::string> &cidrs)
{
    std::vector<types::IpAddressRange> ranges;
    ranges.reserve(cidrs.size());
    for (const auto &cidr : cidrs)
    {
        ranges.emplace_back(cidr);
    }
    return ranges;
}

void pinInclusive(IpRoutes &routes, const std::vector<std::string> &cidrs)
{
    routes.setIps(types::IpAddress("10.255.255.2"),
                  types::IpAddress("fd00:255::2"),
                  types::IpAddress("10.255.255.2"),
                  types::IpAddress("fd00:255::2"),
                  "vpn0",
                  "vpn0",
                  {},
                  rangesFrom(cidrs));
}

void pinExclusive(IpRoutes &routes, const std::vector<std::string> &cidrs)
{
    routes.setIps(types::IpAddress("10.5.114.1"),
                  types::IpAddress("fd00::1"),
                  types::IpAddress("10.5.114.135"),
                  types::IpAddress("fd00::135"),
                  "lan0",
                  "lan0",
                  {"vpn0"},
                  rangesFrom(cidrs));
}

// inclusive-firewall: a non-empty include list of IP/CIDR/IPv6 still opens no st_ex_* holes.
// Inclusion is routing, not a LAN-drop exception.
void testInclusiveIpListDoesNotOpenLanHoles()
{
    resetFirewall();
    auto &fw = FirewallController::instance();
    applyInclusiveSplitTunnel({
        "10.5.114.117",
        "10.5.114.116/30",
        "192.168.50.20",
        "fd00::117",
        "fd00::114/126"
    });
    VERIFY(fw.enable(lanDropConfig()));

    const std::string stExIn = listChain("st_ex_in");
    const std::string stExOut = listChain("st_ex_out");
    const std::string stIn = listChain("st_in");
    const std::string stOut = listChain("st_out");

    expectExclusiveJumpBeforeAllLanDrops(listChain("input"), listChain("output"));
    expectLateInclusiveJump(listChain("input"), listChain("output"));
    VERIFY(!contains(stExIn, "accept"));
    VERIFY(!contains(stExOut, "accept"));
    VERIFY(!contains(stExIn, "10.5.114.117"));
    VERIFY(!contains(stExOut, "10.5.114.116/30"));
    VERIFY(!contains(stIn, "10.5.114.117"));
    VERIFY(!contains(stOut, "fd00::117"));
    VERIFY(contains(stIn, "accept"));
    VERIFY(contains(stOut, "accept"));

    VERIFY(fw.disable());
}

// inclusive-packet: listed LAN IP/CIDR addresses remain unreachable while LAN drop is on.
// Grid covers both IPv4 /30 and IPv6 /126 edges, insides and outside neighbours.
void testInclusivePacketLanStillDropped()
{
    resetFirewall();
    VERIFY(setupLanTopology());

    auto &fw = FirewallController::instance();
    applyInclusiveSplitTunnel({
        "10.5.114.117",
        "10.5.114.116/30",
        "fd00::117",
        "fd00::114/126"
    });
    VERIFY(fw.enable(lanDropConfig()));

    VERIFY(!udpReachable("10.5.114.115", false));
    VERIFY(!udpReachable("10.5.114.116", false));
    VERIFY(!udpReachable("10.5.114.117", false));
    VERIFY(!udpReachable("10.5.114.118", false));
    VERIFY(!udpReachable("10.5.114.119", false));
    VERIFY(!udpReachable("10.5.114.120", false));
    VERIFY(!udpReachable("fd00::113", true));
    VERIFY(!udpReachable("fd00::114", true));
    VERIFY(!udpReachable("fd00::115", true));
    VERIFY(!udpReachable("fd00::116", true));
    VERIFY(!udpReachable("fd00::117", true));
    VERIFY(!udpReachable("fd00::118", true));

    VERIFY(fw.disable());
    teardownLanTopology();
}

// exclusive-firewall + inclusive-firewall: hostname results arrive as /32 and /128.
// Exclusive installs those host routes as ACCEPTs; inclusive still opens no holes.
void testResolvedHostnameAddressesFollowIpRules()
{
    // Hostnames are resolved to /32 and /128 before firewall and route pins.
    resetFirewall();
    auto &fw = FirewallController::instance();
    applyExclusiveSplitTunnel(std::vector<std::string>{"10.5.114.117/32", "fd00::117/128"});
    VERIFY(fw.enable(lanDropConfig()));
    expectExclusiveAccept(listChain("st_ex_in"), listChain("st_ex_out"), "10.5.114.117");
    expectExclusiveAccept(listChain("st_ex_in"), listChain("st_ex_out"), "fd00::117");
    VERIFY(fw.disable());

    applyInclusiveSplitTunnel({"10.5.114.117/32", "fd00::117/128"});
    VERIFY(fw.enable(lanDropConfig()));
    VERIFY(!contains(listChain("st_ex_in"), "10.5.114.117"));
    VERIFY(!contains(listChain("st_ex_out"), "fd00::117"));
    VERIFY(contains(listChain("st_in"), "accept"));
    VERIFY(fw.disable());
}

// routes: inclusive pins selected IP/CIDR/LAN destinations into vpn0.
// Checks the 7-point grid on IPv4 /30 and IPv6 /126, then clear() removes the pins.
void testInclusiveRoutePinsAndCidrBoundaries()
{
    resetFirewall();
    VERIFY(setupRouteTopology());

    IpRoutes routes;
    pinInclusive(routes, {
        "203.0.113.10",
        "198.51.100.116/30",
        "10.5.114.117",
        "2001:db8:1::10",
        "2001:db8:2::114/126"
    });

    VERIFY(routeUsesDev("203.0.113.10", "vpn0"));
    VERIFY(!routeUsesDev("203.0.113.9", "vpn0"));
    VERIFY(!routeUsesDev("203.0.113.11", "vpn0"));

    VERIFY(!routeUsesDev("198.51.100.115", "vpn0"));
    VERIFY(routeUsesDev("198.51.100.116", "vpn0"));
    VERIFY(routeUsesDev("198.51.100.117", "vpn0"));
    VERIFY(routeUsesDev("198.51.100.118", "vpn0"));
    VERIFY(routeUsesDev("198.51.100.119", "vpn0"));
    VERIFY(!routeUsesDev("198.51.100.120", "vpn0"));

    VERIFY(routeUsesDev("2001:db8:1::10", "vpn0"));
    VERIFY(!routeUsesDev("2001:db8:1::9", "vpn0"));
    VERIFY(!routeUsesDev("2001:db8:1::11", "vpn0"));

    VERIFY(!routeUsesDev("2001:db8:2::113", "vpn0"));
    VERIFY(routeUsesDev("2001:db8:2::114", "vpn0"));
    VERIFY(routeUsesDev("2001:db8:2::115", "vpn0"));
    VERIFY(routeUsesDev("2001:db8:2::116", "vpn0"));
    VERIFY(routeUsesDev("2001:db8:2::117", "vpn0"));
    VERIFY(!routeUsesDev("2001:db8:2::118", "vpn0"));

    // Inclusive mode pins every selected destination, including a LAN address.
    VERIFY(routeUsesDev("10.5.114.117", "vpn0"));
    VERIFY(routeUsesDev("10.5.114.116", "lan0"));
    VERIFY(routeUsesDev("10.5.114.118", "lan0"));

    routes.clear();
    VERIFY(!routeUsesDev("203.0.113.10", "vpn0"));
    VERIFY(!routeUsesDev("198.51.100.117", "vpn0"));
    VERIFY(routeUsesDev("10.5.114.117", "lan0"));
    teardownRouteTopology();
}

// routes: exclusive pins selected public destinations back to lan0 via the physical gateway.
// LAN destinations already covered by a connected route stay unpinned; clear() restores vpn0 default.
void testExclusiveRoutePinsAndCidrBoundaries()
{
    resetFirewall();
    VERIFY(setupRouteTopology());
    // Exclusive mode is meaningful when the tunnel owns the default route: selected
    // destinations are then pinned back onto the physical adapter.
    VERIFY(runCmd("ip route replace default dev vpn0"));
    VERIFY(runCmd("ip -6 route replace default dev vpn0"));

    IpRoutes routes;
    pinExclusive(routes, {
        "203.0.113.10",
        "198.51.100.116/30",
        "10.5.114.117",
        "2001:db8:1::10",
        "2001:db8:2::114/126"
    });

    VERIFY(routeUsesDev("203.0.113.10", "lan0"));
    VERIFY(!routeUsesDev("203.0.113.10", "vpn0"));
    VERIFY(contains(routeGet("203.0.113.10"), "via 10.5.114.1"));
    VERIFY(routeUsesDev("203.0.113.9", "vpn0"));
    VERIFY(routeUsesDev("203.0.113.11", "vpn0"));

    VERIFY(routeUsesDev("198.51.100.115", "vpn0"));
    VERIFY(routeUsesDev("198.51.100.116", "lan0"));
    VERIFY(routeUsesDev("198.51.100.117", "lan0"));
    VERIFY(routeUsesDev("198.51.100.118", "lan0"));
    VERIFY(routeUsesDev("198.51.100.119", "lan0"));
    VERIFY(routeUsesDev("198.51.100.120", "vpn0"));
    VERIFY(contains(routeGet("198.51.100.116"), "via 10.5.114.1"));

    VERIFY(routeUsesDev("2001:db8:1::10", "lan0"));
    VERIFY(contains(routeGet("2001:db8:1::10"), "via fd00::1"));
    VERIFY(routeUsesDev("2001:db8:1::9", "vpn0"));
    VERIFY(routeUsesDev("2001:db8:1::11", "vpn0"));

    VERIFY(routeUsesDev("2001:db8:2::113", "vpn0"));
    VERIFY(routeUsesDev("2001:db8:2::114", "lan0"));
    VERIFY(routeUsesDev("2001:db8:2::115", "lan0"));
    VERIFY(routeUsesDev("2001:db8:2::116", "lan0"));
    VERIFY(routeUsesDev("2001:db8:2::117", "lan0"));
    VERIFY(routeUsesDev("2001:db8:2::118", "vpn0"));

    // A destination already on the local LAN is left on the connected route.
    VERIFY(routeUsesDev("10.5.114.117", "lan0"));
    VERIFY(!contains(routeGet("10.5.114.117"), "via 10.5.114.1"));

    routes.clear();
    VERIFY(routeUsesDev("203.0.113.10", "vpn0"));
    VERIFY(routeUsesDev("198.51.100.117", "vpn0"));
    teardownRouteTopology();
}

// exclusive-packet: UDP reaches only excepted LAN addresses; neighbours stay dropped.
// Grids: single IP, IPv4 /30, IPv6 /128, IPv6 /126, then inclusive empty list still drops LAN.
void testPacketBoundariesForExclusiveExceptions()
{
    resetFirewall();
    VERIFY(setupLanTopology());

    auto &fw = FirewallController::instance();
    applyExclusiveSplitTunnel("10.5.114.117");
    VERIFY(fw.enable(lanDropConfig()));

    VERIFY(udpReachable("10.5.114.117", false));
    VERIFY(!udpReachable("10.5.114.116", false));
    VERIFY(!udpReachable("10.5.114.118", false));
    VERIFY(!udpReachable("192.168.50.20", false));
    VERIFY(!udpReachable("172.16.50.20", false));

    VERIFY(fw.disable());

    applyExclusiveSplitTunnel("10.5.114.116/30");
    VERIFY(fw.enable(lanDropConfig()));
    VERIFY(!udpReachable("10.5.114.115", false));
    VERIFY(udpReachable("10.5.114.116", false));
    VERIFY(udpReachable("10.5.114.117", false));
    VERIFY(udpReachable("10.5.114.118", false));
    VERIFY(udpReachable("10.5.114.119", false));
    VERIFY(!udpReachable("10.5.114.120", false));
    VERIFY(fw.disable());

    applyExclusiveSplitTunnel("fd00::117");
    VERIFY(fw.enable(lanDropConfig()));
    VERIFY(udpReachable("fd00::117", true));
    VERIFY(!udpReachable("fd00::116", true));
    VERIFY(!udpReachable("fd00::118", true));
    VERIFY(fw.disable());

    applyExclusiveSplitTunnel("fd00::114/126");
    VERIFY(fw.enable(lanDropConfig()));
    VERIFY(!udpReachable("fd00::113", true));
    VERIFY(udpReachable("fd00::114", true));
    VERIFY(udpReachable("fd00::115", true));
    VERIFY(udpReachable("fd00::116", true));
    VERIFY(udpReachable("fd00::117", true));
    VERIFY(!udpReachable("fd00::118", true));
    VERIFY(fw.disable());

    applyInclusiveSplitTunnel();
    VERIFY(fw.enable(lanDropConfig()));
    VERIFY(!udpReachable("10.5.114.117", false));
    VERIFY(!udpReachable("fd00::117", true));
    VERIFY(fw.disable());

    teardownLanTopology();
}

// exclusive-packet: LAN-range edges beat RFC1918/link-local/ULA drops when excepted.
// Each range uses the 7-point grid; one interior non-excepted address stays dropped.
void testExclusiveLanRangePacketGrid()
{
    resetFirewall();
    VERIFY(setupLanTopology());

    auto &fw = FirewallController::instance();
    applyExclusiveSplitTunnel({
        "10.0.0.0", "10.0.0.1", "10.128.0.1", "10.255.255.254", "10.255.255.255",
        "10.255.255.0", "10.255.255.1", "10.255.255.128",
        "172.16.0.0", "172.16.0.1", "172.24.0.1", "172.31.255.254", "172.31.255.255",
        "192.168.0.0", "192.168.0.1", "192.168.128.1", "192.168.255.254", "192.168.255.255",
        "169.254.0.0", "169.254.0.1", "169.254.128.1", "169.254.255.254", "169.254.255.255",
        "fc00::", "fc00::1", "fd80::1",
        "fdff:ffff:ffff:ffff:ffff:ffff:ffff:fffe",
        "fdff:ffff:ffff:ffff:ffff:ffff:ffff:ffff"
    });
    VERIFY(fw.enable(lanDropConfig()));

    VERIFY(!udpReachable("9.255.255.255", false));
    VERIFY(udpReachable("10.0.0.0", false));
    VERIFY(udpReachable("10.0.0.1", false));
    VERIFY(udpReachable("10.128.0.1", false));
    VERIFY(udpReachable("10.255.255.254", false));
    VERIFY(udpReachable("10.255.255.255", false));
    VERIFY(!udpReachable("11.0.0.0", false));
    VERIFY(!udpReachable("10.1.2.3", false));
    VERIFY(!udpReachable("10.255.254.255", false));
    VERIFY(udpReachable("10.255.255.0", false));
    VERIFY(udpReachable("10.255.255.1", false));
    VERIFY(udpReachable("10.255.255.128", false));

    VERIFY(!udpReachable("172.15.255.255", false));
    VERIFY(udpReachable("172.16.0.0", false));
    VERIFY(udpReachable("172.16.0.1", false));
    VERIFY(udpReachable("172.24.0.1", false));
    VERIFY(udpReachable("172.31.255.254", false));
    VERIFY(udpReachable("172.31.255.255", false));
    VERIFY(!udpReachable("172.32.0.0", false));
    VERIFY(!udpReachable("172.20.1.1", false));

    VERIFY(!udpReachable("192.167.255.255", false));
    VERIFY(udpReachable("192.168.0.0", false));
    VERIFY(udpReachable("192.168.0.1", false));
    VERIFY(udpReachable("192.168.128.1", false));
    VERIFY(udpReachable("192.168.255.254", false));
    VERIFY(udpReachable("192.168.255.255", false));
    VERIFY(!udpReachable("192.169.0.0", false));
    VERIFY(!udpReachable("192.168.1.1", false));

    VERIFY(!udpReachable("169.253.255.255", false));
    VERIFY(udpReachable("169.254.0.0", false));
    VERIFY(udpReachable("169.254.0.1", false));
    VERIFY(udpReachable("169.254.128.1", false));
    VERIFY(udpReachable("169.254.255.254", false));
    VERIFY(udpReachable("169.254.255.255", false));
    VERIFY(!udpReachable("169.255.0.0", false));
    VERIFY(!udpReachable("169.254.1.1", false));

    VERIFY(!udpReachable("fbff:ffff:ffff:ffff:ffff:ffff:ffff:ffff", true));
    VERIFY(udpReachable("fc00::", true));
    VERIFY(udpReachable("fc00::1", true));
    VERIFY(udpReachable("fd80::1", true));
    VERIFY(udpReachable("fdff:ffff:ffff:ffff:ffff:ffff:ffff:fffe", true));
    VERIFY(udpReachable("fdff:ffff:ffff:ffff:ffff:ffff:ffff:ffff", true));
    VERIFY(!udpReachable("fe00::", true));
    VERIFY(!udpReachable("fd12::1", true));

    VERIFY(fw.disable());
    teardownLanTopology();
}

// inclusive-packet: the same LAN-range grid stays dropped even if those edges are listed.
// Inclusive inclusion must not punch holes in 10/8, 172.16/12, 192.168/16, 169.254/16 or fc00::/7.
// Addresses outside those LAN ranges may pass the late inclusive ACCEPT; routing decides the path.
void testInclusiveLanRangePacketGrid()
{
    resetFirewall();
    VERIFY(setupLanTopology());

    auto &fw = FirewallController::instance();
    applyInclusiveSplitTunnel({
        "10.0.0.0", "10.0.0.1", "10.128.0.1", "10.255.255.254", "10.255.255.255",
        "172.16.0.0", "172.31.255.255",
        "192.168.0.0", "192.168.255.255",
        "169.254.0.0", "169.254.255.255",
        "fc00::", "fdff:ffff:ffff:ffff:ffff:ffff:ffff:ffff"
    });
    VERIFY(fw.enable(lanDropConfig()));

    VERIFY(!udpReachable("10.0.0.0", false));
    VERIFY(!udpReachable("10.0.0.1", false));
    VERIFY(!udpReachable("10.128.0.1", false));
    VERIFY(!udpReachable("10.255.255.254", false));
    VERIFY(!udpReachable("10.255.255.255", false));
    VERIFY(!udpReachable("172.16.0.0", false));
    VERIFY(!udpReachable("172.31.255.255", false));
    VERIFY(!udpReachable("192.168.0.0", false));
    VERIFY(!udpReachable("192.168.255.255", false));
    VERIFY(!udpReachable("169.254.0.0", false));
    VERIFY(!udpReachable("169.254.255.255", false));
    VERIFY(!udpReachable("fc00::", true));
    VERIFY(!udpReachable("fdff:ffff:ffff:ffff:ffff:ffff:ffff:ffff", true));

    VERIFY(fw.disable());
    teardownLanTopology();
}

} // namespace

int main()
{
    // Prefer a plain netns: packet tests need to create veth/netns, which a user namespace
    // after unshare(CLONE_NEWUSER) rejects with EPERM. Fall back to user+net for hosts that
    // only allow unprivileged nftables inside a user namespace.
    if (unshare(CLONE_NEWNET) != 0
        && (unshare(CLONE_NEWUSER | CLONE_NEWNET) != 0 || !canUseNftables()))
    {
        printf("SKIPPED: cannot use nftables in a user and network namespace\n");
        return kSkipped;
    }
    if (!canUseNftables())
    {
        printf("SKIPPED: cannot use nftables in a user and network namespace\n");
        return kSkipped;
    }
    runCmd("ip link set lo up");

    testExclusiveIpBeatsLanDrop();
    testExclusiveRfc1918AndLinkLocalBoundaries();
    testExclusiveIpv4CidrBoundaries();
    testExclusiveIpv6BeatsLanDrop();
    testExclusiveIpv6CidrBoundaries();
    testInvalidAndMixedExceptions();
    testInclusiveAcceptStaysLast();
    testInclusiveIpListDoesNotOpenLanHoles();
    testResolvedHostnameAddressesFollowIpRules();
    testSplitTunnelDisabledLeavesEmptyExceptionChains();
    testAllowLanTrafficKeepsExclusiveJumpFirst();
    testVpnInterfaceDropsStayAfterEarlyJump();
    testLiveExceptionUpdateKeepsOrder();
    testModeSwitchClearsExclusiveExceptions();
    testDisableRemovesSplitTunnelJumpTargets();
    testPacketBoundariesForExclusiveExceptions();
    testExclusiveLanRangePacketGrid();
    testInclusivePacketLanStillDropped();
    testInclusiveLanRangePacketGrid();
    testInclusiveRoutePinsAndCidrBoundaries();
    testExclusiveRoutePinsAndCidrBoundaries();

    resetFirewall();
    teardownRouteTopology();
    teardownLanTopology();

    if (g_failures == 0)
    {
        printf("All firewall controller tests passed\n");
    }

    return g_failures ? 1 : 0;
}
