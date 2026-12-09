#include "winutils.test.h"

#include <QtTest>

#include <winsock2.h>
#include <windows.h>
#include <iphlpapi.h>

#include "utils/winutils.h"

namespace {

// A connected IPv4 loopback pair owned by this process.
struct LoopbackPair
{
    SOCKET listener = INVALID_SOCKET;
    SOCKET client = INVALID_SOCKET;
    SOCKET server = INVALID_SOCKET;
    quint16 listenPort = 0;
    quint16 clientPort = 0;

    bool open()
    {
        listener = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (listener == INVALID_SOCKET) {
            return false;
        }
        sockaddr_in addr = {};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        if (::bind(listener, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0 || ::listen(listener, 1) != 0) {
            return false;
        }
        int len = sizeof(addr);
        if (::getsockname(listener, reinterpret_cast<sockaddr *>(&addr), &len) != 0) {
            return false;
        }
        listenPort = ntohs(addr.sin_port);

        client = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (client == INVALID_SOCKET || ::connect(client, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0) {
            return false;
        }
        server = ::accept(listener, nullptr, nullptr);
        if (server == INVALID_SOCKET) {
            return false;
        }
        sockaddr_in local = {};
        len = sizeof(local);
        if (::getsockname(client, reinterpret_cast<sockaddr *>(&local), &len) != 0) {
            return false;
        }
        clientPort = ntohs(local.sin_port);
        return true;
    }

    ~LoopbackPair()
    {
        for (SOCKET s : {server, client, listener}) {
            if (s != INVALID_SOCKET) {
                ::closesocket(s);
            }
        }
    }
};

struct WsaInit
{
    bool ok;
    WsaInit()
    {
        WSADATA data;
        ok = ::WSAStartup(MAKEWORD(2, 2), &data) == 0;
    }
    ~WsaInit()
    {
        if (ok) {
            ::WSACleanup();
        }
    }
};

} // namespace

void TestWinUtils::testTcpConnectionOwnerPidEstablished()
{
    WsaInit wsa;
    QVERIFY(wsa.ok);
    LoopbackPair pair;
    QVERIFY(pair.open());

    // The server-side entry: local port is the listening port, remote port is the client's port.
    // This is the shape the OpenVPN peer check looks up.
    DWORD pid = 0;
    DWORD otherState = 12345;
    QVERIFY(WinUtils::getTcpConnectionOwnerPid(pair.listenPort, pair.clientPort, pid, &otherState));
    QCOMPARE(pid, ::GetCurrentProcessId());
    QCOMPARE(otherState, DWORD(0));
}

void TestWinUtils::testTcpConnectionOwnerPidNoMatch()
{
    WsaInit wsa;
    QVERIFY(wsa.ok);
    LoopbackPair pair;
    QVERIFY(pair.open());

    // A port pair that belongs to no connection.
    DWORD pid = 1;
    DWORD otherState = 12345;
    QVERIFY(!WinUtils::getTcpConnectionOwnerPid(pair.listenPort, static_cast<quint16>(pair.clientPort + 1), pid, &otherState));
    QCOMPARE(pid, DWORD(0));
    QCOMPARE(otherState, DWORD(0));
}

void TestWinUtils::testTcpConnectionOwnerPidNotEstablished()
{
    WsaInit wsa;
    QVERIFY(wsa.ok);
    LoopbackPair pair;
    QVERIFY(pair.open());

    QCOMPARE(::shutdown(pair.client, SD_SEND), 0);
    char byte = 0;
    QCOMPARE(::recv(pair.server, &byte, 1, 0), 0);

    DWORD pid = 1;
    DWORD otherState = 0;
    QVERIFY(!WinUtils::getTcpConnectionOwnerPid(pair.listenPort, pair.clientPort, pid, &otherState));
    QCOMPARE(pid, DWORD(0));
    QCOMPARE(otherState, DWORD(MIB_TCP_STATE_CLOSE_WAIT));
}

QTEST_MAIN(TestWinUtils)
