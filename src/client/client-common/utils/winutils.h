#pragma once

#include <Windows.h>
#include "ws_branding.h"

#include <QMap>
#include <QString>
#include <QStringList>

namespace WinUtils
{
    const std::wstring wmActivateGui = WS_APP_IDENTIFIER_W L"AppActivate";

    bool isWindows10orGreater();
    bool isOSCompatible();
    bool isDohSupported();
    bool isNotificationEnabled();
    void openSettingsPage(const wchar_t *page);
    QString getSystemDir();
    QString getWinVersionString();
    void getOSVersionAndBuild(QString &osVersion, QString &build);
    QMap<QString,QString> enumerateInstalledProgramIconLocations();
    QStringList enumerateRunningProgramLocations(bool allowDuplicate = false);
    bool isOnLocalVolume(const QString &path);
    QStringList enumerateSubkeyNames(HKEY rootKey, const QString &keyPath);
    QStringList enumerateProcesses(const QString &processName);

    QString executeBlockingCmd(QString cmd, const QString &params, int timeoutMs = -1);

    bool isAppAlreadyRunning();

    // Registry Adapters
    bool regGetCurrentUserRegistryDword(QString keyPath, QString propertyName, int &dwordValue);

    unsigned long Win32GetErrorString(unsigned long errorCode, wchar_t *buffer, unsigned long bufferSize);

    // Retrieve the version information item specified by itemName (e.g. "FileVersion") from the executable.
    QString getVersionInfoItem(QString exeName, QString itemName);

    GUID stringToGuid(const char *str);

    HWND appMainWindowHandle();

    DWORD getOSBuildNumber();

    // Finds the PID owning the established IPv4 loopback TCP connection identified by
    // (localPort, remotePort) in host byte order. Used to verify that the OpenVPN management socket we
    // connected to is owned by the genuine, helper-spawned OpenVPN process. Returns false if no
    // established connection matches; if a matching entry exists in another state, its MIB_TCP_STATE
    // is stored in outOtherState (kTcpTableReadFailed if the table could not be read, 0 otherwise).
    // Requires no special privileges (reads the system TCP table).
    constexpr DWORD kTcpTableReadFailed = 0xFFFFFFFF;
    bool getTcpConnectionOwnerPid(quint16 localPort, quint16 remotePort, DWORD &outPid, DWORD *outOtherState = nullptr);
}
