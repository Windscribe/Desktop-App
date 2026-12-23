#include <arpa/inet.h>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <dirent.h>
#include <fcntl.h>
#include <linux/netlink.h>
#include <netinet/in.h>
#include <nftables/libnftables.h>
#include <sched.h>
#include <string>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../nftables/nftablescontroller.h"

namespace
{

constexpr int kSkipped = 77;
int g_failures = 0;

void check(bool ok, const char *expr, int line)
{
    if (!ok) {
        ++g_failures;
        fprintf(stderr, "FAILED line %d: %s\n", line, expr);
    }
}

#define VERIFY(expr) check(!!(expr), #expr, __LINE__)

std::string enableRules()
{
    return nft::addTable() + nft::ensureChain("input", kInputChainSpec) + nft::ensureChain("output", kOutputChainSpec)
           + nft::rule("output", "oifname \"lo\" accept");
}

std::string disableRules()
{
    return nft::addTable() + nft::deleteChain("input") + nft::deleteChain("output");
}

bool runOnNewContext(const std::string &cmds)
{
    nft_ctx *ctx = nft_ctx_new(NFT_CTX_DEFAULT);
    if (ctx == nullptr) {
        return false;
    }
    nft_ctx_buffer_output(ctx);
    nft_ctx_buffer_error(ctx);
    const bool ok = nft_run_cmd_from_buffer(ctx, cmds.c_str()) == 0;
    nft_ctx_free(ctx);
    return ok;
}

bool canUseNftables()
{
    return runOnNewContext("add table inet nftprobe\ndelete table inet nftprobe\n");
}

int countNetfilterSockets(bool requireCloexec)
{
    int count = 0;
    DIR *dir = opendir("/proc/self/fd");
    if (dir == nullptr) {
        return -1;
    }
    while (const dirent *ent = readdir(dir)) {
        const int fd = atoi(ent->d_name);
        int protocol = 0;
        socklen_t len = sizeof(protocol);
        if (fd <= 2 || fd == dirfd(dir) || getsockopt(fd, SOL_SOCKET, SO_PROTOCOL, &protocol, &len) != 0
            || protocol != NETLINK_NETFILTER) {
            continue;
        }
        int domain = 0;
        len = sizeof(domain);
        if (getsockopt(fd, SOL_SOCKET, SO_DOMAIN, &domain, &len) != 0 || domain != AF_NETLINK) {
            continue;
        }
        ++count;
        VERIFY(!requireCloexec || (fcntl(fd, F_GETFD) & FD_CLOEXEC) != 0);
    }
    closedir(dir);
    return count;
}

int outputChainState()
{
    std::string err;
    const int state = NftablesController::instance().chainExists("output", &err);
    if (state < 0) {
        fprintf(stderr, "chainExists error: %s\n", err.c_str());
    }
    return state;
}

void testOnOffCyclesOnOneContext()
{
    auto &nft = NftablesController::instance();
    for (int i = 0; i < 3; ++i) {
        VERIFY(nft.run(enableRules()));
        VERIFY(outputChainState() == 1);
        VERIFY(nft.run(disableRules()));
        VERIFY(outputChainState() == 0);
    }
}

void testFailureThenSuccess()
{
    auto &nft = NftablesController::instance();
    std::string err;
    VERIFY(!nft.run(nft::addTable() + "delete chain " + kNftTable + " nosuch\n", false, &err, false));
    VERIFY(!err.empty());
    VERIFY(nft.run(enableRules()));
    VERIFY(outputChainState() == 1);
    VERIFY(nft.run(disableRules()));
}

void testNetfilterSocketsAreCloseOnExec()
{
    const int fd = socket(AF_NETLINK, SOCK_RAW, NETLINK_NETFILTER);
    VERIFY(fd >= 0);
    VERIFY(NftablesController::instance().run(enableRules()));
    VERIFY(fd >= 0 && (fcntl(fd, F_GETFD) & FD_CLOEXEC) != 0);
    VERIFY(countNetfilterSockets(true) >= 1);
    if (fd >= 0) {
        close(fd);
    }
}

void testChildDoesNotInheritNetfilterSockets()
{
    const int fd = socket(AF_NETLINK, SOCK_RAW, NETLINK_NETFILTER);
    VERIFY(fd >= 0);
    VERIFY(NftablesController::instance().run(enableRules()));
    const pid_t pid = fork();
    VERIFY(pid >= 0);
    if (pid == 0) {
        execl("/proc/self/exe", "nftablescontroller.test", "--count-netfilter-sockets", static_cast<char *>(nullptr));
        _exit(127);
    }
    int status = 0;
    VERIFY(waitpid(pid, &status, 0) == pid);
    VERIFY(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    if (fd >= 0) {
        close(fd);
    }
}

void testReusedContextAfterExternalChanges()
{
    auto &nft = NftablesController::instance();
    VERIFY(nft.run(enableRules()));
    VERIFY(nft.run(disableRules()));
    VERIFY(outputChainState() == 0);
    VERIFY(runOnNewContext(enableRules()));
    VERIFY(outputChainState() == 1);
    VERIFY(runOnNewContext("delete table " + kNftTable + "\n"));
    VERIFY(outputChainState() == 0);
    VERIFY(nft.run(enableRules()));
    VERIFY(outputChainState() == 1);
    VERIFY(nft.run(disableRules()));
}

void testChainExistsMatchesKernelState()
{
    VERIFY(runOnNewContext("flush ruleset\n"));
    VERIFY(outputChainState() == 0);
    VERIFY(runOnNewContext(nft::addTable()));
    VERIFY(outputChainState() == 0);
    VERIFY(runOnNewContext(nft::ensureChain("input", kInputChainSpec)));
    VERIFY(outputChainState() == 0);
    VERIFY(runOnNewContext("add table ip " WS_PRODUCT_NAME_LOWER "\nadd chain ip " WS_PRODUCT_NAME_LOWER " output\n"));
    VERIFY(outputChainState() == 0);
    VERIFY(runOnNewContext(nft::ensureChain("output", kOutputChainSpec)));
    VERIFY(outputChainState() == 1);
    VERIFY(runOnNewContext("flush ruleset\n"));
    VERIFY(outputChainState() == 0);
}

int sendFromTunnelWithMark(uint32_t mark)
{
    const int fd = socket(AF_INET, SOCK_DGRAM, 0);
    VERIFY(fd >= 0);
    VERIFY(setsockopt(fd, SOL_SOCKET, SO_MARK, &mark, sizeof(mark)) == 0);
    sockaddr_in to = {};
    to.sin_family = AF_INET;
    to.sin_port = htons(9);
    inet_pton(AF_INET, "198.51.100.2", &to.sin_addr);
    const int err = sendto(fd, "x", 1, 0, reinterpret_cast<sockaddr *>(&to), sizeof(to)) == 1 ? 0 : errno;
    close(fd);
    return err;
}

void testOpenVpnPacketsCannotEnterTheirOwnTunnel()
{
    const std::string dev = TunnelInterfaceNames::kOpenVpn;
    if (system(("ip link add " + dev + " type dummy").c_str()) != 0) {
        printf("SKIPPED: cannot create a dummy interface\n");
        return;
    }
    VERIFY(system(("ip addr add 198.51.100.1/24 dev " + dev + " && ip link set " + dev + " up").c_str()) == 0);
    VERIFY(runOnNewContext("flush ruleset\n"));
    VERIFY(sendFromTunnelWithMark(marks::kOpenVpnFwMark) == 0);

    auto &nft = NftablesController::instance();
    VERIFY(nft.run(nft::dropOpenVpnLoop()));
    VERIFY(nft.run(nft::dropOpenVpnLoop()));
    VERIFY(sendFromTunnelWithMark(marks::kOpenVpnFwMark) == EPERM);
    VERIFY(sendFromTunnelWithMark(0) == 0);

    VERIFY(nft.run(enableRules()));
    VERIFY(nft.run(disableRules()));
    VERIFY(sendFromTunnelWithMark(marks::kOpenVpnFwMark) == EPERM);

    VERIFY(nft.run(nft::ensureChain("st_route_out", "type route hook output priority -150;")
                   + nft::rule("st_route_out", "meta mark set 1")));
    VERIFY(sendFromTunnelWithMark(marks::kOpenVpnFwMark) == EPERM);

    VERIFY(system(("ip link del " + dev).c_str()) == 0);
    VERIFY(runOnNewContext("flush ruleset\n"));
}

// Programs started by the test keep their capabilities only when the user is mapped to root.
bool mapUserToRoot(uid_t uid)
{
    FILE *f = fopen("/proc/self/uid_map", "w");
    if (f == nullptr) {
        return false;
    }
    const bool written = fprintf(f, "0 %u 1", uid) > 0;
    return fclose(f) == 0 && written;
}

} // namespace

int main(int argc, char **argv)
{
    if (argc == 2 && std::string(argv[1]) == "--count-netfilter-sockets") {
        return countNetfilterSockets(false) == 0 ? 0 : 1;
    }

    const uid_t uid = geteuid();
    if (unshare(CLONE_NEWUSER | CLONE_NEWNET) != 0 || !mapUserToRoot(uid) || !canUseNftables()) {
        printf("SKIPPED: cannot use nftables in a user and network namespace\n");
        return kSkipped;
    }

    testOnOffCyclesOnOneContext();
    testFailureThenSuccess();
    testNetfilterSocketsAreCloseOnExec();
    testChildDoesNotInheritNetfilterSockets();
    testReusedContextAfterExternalChanges();
    testChainExistsMatchesKernelState();
    testOpenVpnPacketsCannotEnterTheirOwnTunnel();

    if (g_failures == 0) {
        printf("All nftables controller tests passed\n");
    }
    return g_failures ? 1 : 0;
}
