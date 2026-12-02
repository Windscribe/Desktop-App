#include "uninstall.h"

#include <CommCtrl.h>
#include <filesystem>
#include <shlwapi.h>
#include <Shobjidl.h>
#include <spdlog/spdlog.h>

#include "delete_user_data.h"
#include "registry.h"
#include "remove_directory.h"
#include "resource.h"
#include "../utils/applicationinfo.h"
#include "../utils/interactive_user.h"
#include "../utils/path.h"
#include "../utils/utils.h"

#include "global_consts.h"
#include "servicecontrolmanager.h"
#include "ws_branding.h"
#include "wsscopeguard.h"


// TaskDialogIndirect, used by the confirmation dialog, exists only in Common Controls v6, which
// a process gets only when its manifest declares the dependency.  comctl32 is a static import,
// so the loader maps it before the TLS callback in wsprocessmitigations.h applies the
// MicrosoftSignedOnly and image-load policies; it and the DLLs it loads later are all
// Microsoft-signed.
#pragma comment(linker, "\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

using namespace std;

wstring Uninstaller::UninstExeFile;
bool Uninstaller::isSilent_ = false;
bool Uninstaller::deleteAllData_ = false;

static bool deleteFile(const wstring &fileName)
{
    return ::DeleteFile(fileName.c_str());
}

Uninstaller::Uninstaller()
{
}

Uninstaller::~Uninstaller()
{
}

void Uninstaller::setUninstExeFile(const wstring& exe_file, bool bFirstPhase)
{
    UninstExeFile = exe_file;
}

void Uninstaller::setSilent(bool isSilent)
{
    isSilent_ = isSilent;
}

void Uninstaller::setDeleteAllData(bool deleteAllData)
{
    deleteAllData_ = deleteAllData;
}

bool Uninstaller::ProcessMsgs()
{
    tagMSG Msg;

    bool Result = false;

    while (PeekMessage(&Msg, nullptr, 0, 0, PM_REMOVE)) {
        if (Msg.message == WM_QUIT) {
            Result = true;
            break;
        }

        TranslateMessage(&Msg);
        DispatchMessage(&Msg);
    }

    return Result;
}

void Uninstaller::DelayDeleteFile(const wstring Filename, const unsigned int MaxTries,
                                  const unsigned int FirstRetryDelayMS,
                                  const unsigned int SubsequentRetryDelayMS)
{
    // Attempts to delete Filename up to MaxTries times, retrying if the file is
    // in use. It sleeps FirstRetryDelayMS msec after the first try, and
    // SubsequentRetryDelayMS msec after subsequent tries.
    for (unsigned int I = 0; I < MaxTries; I++) {
        if (I == 1) {
            Sleep(FirstRetryDelayMS);
        }
        else {
            if (I > 1) {
                Sleep(SubsequentRetryDelayMS);
            }

            DWORD error;
            error = GetLastError();
            if (deleteFile(Filename) || (error == ERROR_FILE_NOT_FOUND) || (error == ERROR_PATH_NOT_FOUND)) {
                break;
            }
        }
    }
}

void Uninstaller::DeleteUninstallDataFiles()
{
    spdlog::info(L"Deleting data file {}", UninstExeFile.c_str());
    DelayDeleteFile(UninstExeFile, 13, 50, 250);
}

bool Uninstaller::PerformUninstall(const P_DeleteUninstallDataFilesProc DeleteUninstallDataFilesProc, const wstring& path_for_installation)
{
    spdlog::info(L"Starting the uninstallation process.");

    bool isClean = true;

    ::CoInitialize(nullptr);

    const wstring keyName = ApplicationInfo::uninstallerRegistryKey(false);
    LSTATUS ret = Registry::RegDeleteKeyIncludingSubkeys1(HKEY_LOCAL_MACHINE, keyName.c_str());

    // ERROR_FILE_NOT_FOUND means the key was already absent, which is fine.
    if (ret != ERROR_SUCCESS && ret != ERROR_FILE_NOT_FOUND) {
        spdlog::error(L"Uninstaller::PerformUninstall - failed to delete registry entry {} ({})", keyName, ret);
        isClean = false;
    }

    // applicationPath lives here and is readable by a later elevated install.  Leaving it after
    // uninstall lets that install rediscover a folder the user can recreate.  Deleting the key is
    // cleanup; the installer still refuses to run a discovered uninstaller unless it is in the
    // default Program Files location and Windscribe-signed.
    const wstring installerKeyName = ApplicationInfo::installerRegistryKey(false);
    ret = Registry::RegDeleteKeyIncludingSubkeys1(HKEY_CURRENT_USER, installerKeyName.c_str());
    if (ret != ERROR_SUCCESS && ret != ERROR_FILE_NOT_FOUND) {
        spdlog::error(L"Uninstaller::PerformUninstall - failed to delete registry entry {} ({})", installerKeyName, ret);
        isClean = false;
    }

    // Only a folder that is genuinely absent counts as already clean.  A failed stat for any
    // other reason (e.g. ACCESS_DENIED from AV or a lingering handle) must not imply success:
    // the folder is still there, so attempt the removal and reflect its outcome in isClean.
    // Otherwise WinMain would treat the uninstall as clean and delete the ProgramData logs
    // that are the diagnostics for the leftover.
    const DWORD folderAttrs = ::GetFileAttributes(path_for_installation.c_str());
    const DWORD folderStatError = (folderAttrs == INVALID_FILE_ATTRIBUTES) ? ::GetLastError() : ERROR_SUCCESS;
    const bool folderAbsent = (folderAttrs == INVALID_FILE_ATTRIBUTES) &&
        (folderStatError == ERROR_FILE_NOT_FOUND || folderStatError == ERROR_PATH_NOT_FOUND);
    if (!folderAbsent && !RemoveDir::DelTree(path_for_installation, true, true, true, false)) {
        spdlog::error(L"Uninstaller::PerformUninstall - failed to fully remove the installation folder {} (stat error {})",
                      path_for_installation, folderStatError);
        isClean = false;
    }

    spdlog::info(L"Deleting shortcuts.");

    wstring common_desktop = Utils::desktopFolder();
    wstring group = Utils::startMenuProgramsFolder();

    deleteFile(common_desktop + L"\\" + ApplicationInfo::name() + L".lnk");
    RemoveDir::DelTree(group + L"\\" + ApplicationInfo::name(), true, true, true, false);

    if (DeleteUninstallDataFilesProc != nullptr) {
        DeleteUninstallDataFilesProc();
    }

    ::CoUninitialize();

    if (isClean) {
        spdlog::info(L"Uninstallation process succeeded.");
    } else {
        spdlog::warn(L"Uninstallation process finished with errors.");
    }

    return isClean;
}

static wstring prepareInteractiveUserUninstall()
{
    wsl::InteractiveUser user;
    if (user.open() != ERROR_SUCCESS) {
        return {};
    }
    wsl::ScopedImpersonation impersonation(user.token());
    if (!impersonation.isActive()) {
        return {};
    }

    HKEY userHive = nullptr;
    if (::RegOpenCurrentUser(KEY_READ | KEY_WRITE, &userHive) != ERROR_SUCCESS) {
        return {};
    }
    const auto closeHive = wsl::wsScopeGuard([userHive] { ::RegCloseKey(userHive); });

    // Explicit uninstall discards any unused auto-login credentials from this same profile.
    const auto appKey = ApplicationInfo::appRegistryKey();
    Registry::regDeleteProperty(userHive, appKey, L"username");
    Registry::regDeleteProperty(userHive, appKey, L"password");

    wstring userId;
    if (!Registry::RegQueryStringValue(userHive, appKey, L"userId", userId)) {
        return {};
    }
    return userId;
}

bool Uninstaller::RunSecondPhase()
{
    spdlog::info(L"Original Uninstall EXE: {}", UninstExeFile);
    spdlog::info(L"Delete all user settings and data: {}", deleteAllData_);

    if (!InitializeUninstall()) {
        spdlog::info(L"return after InitializeUninstall()");
        PostQuitMessage(0);
        return false;
    }

    const auto taskkillExe = Path::append(Utils::getSystemDir(), L"taskkill.exe");

    // An interactive uninstall has already made the user exit the app (InitializeUninstall).  A
    // silent full removal has no one to ask, and a running app would keep its log files open and
    // write its settings back to the registry when it exits.
    if (isSilent_ && deleteAllData_) {
        spdlog::info(L"kill the app");
        Utils::instExec(taskkillExe, L"/f /im " + ApplicationInfo::appExeName(), INFINITE, SW_HIDE);
    }

    UninstallHelper();

    wstring path_for_installation = Path::extractDir(UninstExeFile);

    spdlog::info(L"Running uninstall second phase with path: {}", path_for_installation);

    // A silent uninstall is normally the installer upgrading the app, which keeps the firewall
    // state across the upgrade.  With /DELETEALLDATA it is a full removal.
    if (!isSilent_ || deleteAllData_) {
        spdlog::info(L"turn off firewall: {}", path_for_installation);
        Utils::instExec(Path::append(path_for_installation, L"WindscribeService.exe"), L"-firewall_off", INFINITE, SW_HIDE);
    }

    spdlog::info(L"uninstall WireGuard service");
    UninstallWireGuardService();

    spdlog::info(L"kill openvpn process");
    Utils::instExec(taskkillExe, L"/f /im windscribeopenvpn.exe", INFINITE, SW_HIDE);

    spdlog::info(L"kill wstunnel process");
    Utils::instExec(taskkillExe, L"/f /im windscribewstunnel.exe", INFINITE, SW_HIDE);

    spdlog::info(L"kill ctrld process");
    Utils::instExec(taskkillExe, L"/f /im windscribectrld.exe", INFINITE, SW_HIDE);

    spdlog::info(L"uninstall split tunnel driver");
    UninstallSplitTunnelDriver();

    spdlog::info(L"uninstall OpenVPN DCO driver");
    UninstallOpenVPNDCODriver(path_for_installation);

    spdlog::info(L"uninstall tap-windows6 driver");
    UninstallTapWindows6Driver(path_for_installation);

    spdlog::info(L"perform uninstall");
    const bool uninstalledCleanly = PerformUninstall(&DeleteUninstallDataFiles, path_for_installation);

    // Silent upgrades use the uninstaller internally. Suppress the survey without touching the
    // user's settings so upgrades can keep the ID for a later uninstall.
    const wstring userId = (!isSilent_ || deleteAllData_) ? prepareInteractiveUserUninstall() : wstring();

    // Validate userId to block a value containing a double-quote or whitespace from breaking out of the quoted
    // argument and injecting additional tokens that explorer would treat as further items to launch.
    const bool userIdIsValid = !userId.empty() &&
        userId.find_first_not_of(L"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789") == wstring::npos;
    if (userIdIsValid) {
        wstring urlStr = L"https://windscribe.com/uninstall/desktop?user=" + userId;

        // Hand the URL to the shell out-of-process via explorer.exe rather than using ShellExecute,
        // so no shell32 verb/protocol-handler extension is loaded into this process -- that is what
        // keeps the uninstaller compatible with the Microsoft-signed-only load policy.  explorer
        // opens the user's default browser in its own (de-elevated) process.
        wchar_t windowsDir[MAX_PATH];
        const UINT len = ::GetWindowsDirectory(windowsDir, MAX_PATH);
        if (len > 0 && len < MAX_PATH) {
            const wstring explorerPath = Path::append(windowsDir, L"explorer.exe");
            Utils::instExec(explorerPath, L"\"" + urlStr + L"\"", 0, SW_SHOWNORMAL);
        } else {
            spdlog::warn(L"Failed to locate Windows directory to open the uninstall page ({})", ::GetLastError());
        }
    }

    spdlog::info(L"Removing directory {}", path_for_installation);
    ::RemoveDirectory(path_for_installation.c_str());

    // remove any leftover files in Program Files, since we write some configs/logs here regardless of installation path
    wstring wsPath = Path::append(Utils::programFilesFolder(), WS_WIN_CONFIG_SUBDIR_W);
    if (!Path::equivalent(wsPath, path_for_installation)) {
        spdlog::info(L"Removing directory in Program Files");
        RemoveDir::DelTree(wsPath.c_str(), true, true, true, false);
    }

    // Runs after the survey page above has read userId from the settings.  If the uninstall left
    // leftovers, keep the user's data: the client logs help diagnose why.
    if (deleteAllData_) {
        if (uninstalledCleanly) {
            DeleteUserData::run(path_for_installation);
        } else {
            spdlog::warn(L"The uninstall did not complete cleanly; keeping the user's settings and data");
        }
    }

    if (!isSilent_) {
        messageBox(IDS_UNINSTALL_SUCCESS, MB_ICONINFORMATION | MB_OK | MB_SETFOREGROUND);
    }

    PostQuitMessage(0);
    return uninstalledCleanly;
}

bool Uninstaller::InitializeUninstall()
{
    if (isSilent_) {
        return true;
    }

    HWND hwnd = Utils::appMainWindowHandle();

    while (hwnd) {
        int result = messageBox(IDS_CLOSE_APP, MB_ICONINFORMATION | MB_RETRYCANCEL | MB_SETFOREGROUND);
        if (result == IDCANCEL) {
            return false;
        }

        hwnd = Utils::appMainWindowHandle();
    }

    return true;
}

void Uninstaller::UninstallSplitTunnelDriver()
{
    try {
        wsl::ServiceControlManager svcCtrl;
        svcCtrl.openSCM(SC_MANAGER_ALL_ACCESS);

        error_code ec;
        if (!svcCtrl.deleteService(L"WindscribeSplitTunnel", ec)) {
            throw system_error(ec);
        }

        wstring targetFile = Path::append(Utils::getSystemDir(), L"drivers\\windscribesplittunnel.sys");
        if (filesystem::exists(targetFile)) {
            filesystem::remove(targetFile, ec);
            if (ec) {
                throw system_error(ec);
            }
        }
    }
    catch (system_error& ex) {
        spdlog::warn("WARNING: failed to uninstall the split tunnel driver - {}", ex.what());
    }
}

void Uninstaller::UninstallHelper()
{
    const wstring serviceName = ApplicationInfo::serviceName();
    try {
        wsl::ServiceControlManager svcCtrl;
        svcCtrl.openSCM(SC_MANAGER_ALL_ACCESS);

        if (!svcCtrl.isServiceInstalled(serviceName.c_str())) {
            spdlog::info("The Windscribe service is not installed; nothing to remove.");
            return;
        }

        // The error_code overload marks the service for deletion even when it cannot be stopped
        // first, then waits for the SCM to drop it.  A helper that is wedged in its shutdown must
        // not cost us the deletion: leaving the service registered is what makes the next install
        // fail with ERROR_SERVICE_MARKED_FOR_DELETE or ERROR_SERVICE_EXISTS.
        error_code ec;
        if (!svcCtrl.deleteService(serviceName.c_str(), ec)) {
            spdlog::warn("WARNING: failed to delete the Windscribe service - {} ({})", ec.message(), ec.value());
            wsl::ServiceControlManager::logServiceStatusAndConfig(serviceName.c_str(), false,
                                                                  [](const std::string &message) {
                spdlog::warn("UninstallHelper: {}", message);
            });
            return;
        }

        spdlog::info("The Windscribe service was removed.");
    }
    catch (system_error& ex) {
        spdlog::warn("WARNING: failed to delete the Windscribe service - {}", ex.what());
    }
}

wstring Uninstaller::loadString(const UINT resourceID, const wchar_t *fallback)
{
    const int bufSize = 512;
    wchar_t buffer[bufSize];
    ::ZeroMemory(buffer, bufSize * sizeof(wchar_t));

    if (::LoadString(::GetModuleHandle(NULL), resourceID, buffer, bufSize) == 0) {
        spdlog::error(L"Loading of string resource {} failed ({}).", resourceID, ::GetLastError());
        return fallback;
    }

    return buffer;
}

int Uninstaller::messageBox(const UINT resourceID, const UINT type, HWND ownerWindow)
{
    // TODO: **JDRM** May need to add MB_RTLREADING flag to MessageBox call if the OS is set to a RTL language.

    const wstring title = loadString(IDS_MSGBOX_TITLE, L"Uninstall Windscribe");
    const wstring message = loadString(resourceID, L"Windscribe uninstall encountered a technical failure.");

    return ::MessageBox(ownerWindow, message.c_str(), title.c_str(), type);
}

static HRESULT CALLBACK confirmDialogCallback(HWND hwnd, UINT notification, WPARAM, LPARAM, LONG_PTR)
{
    // The TaskDialog equivalent of the MB_SETFOREGROUND the MessageBox version used.
    if (notification == TDN_CREATED) {
        ::SetForegroundWindow(hwnd);
    }
    return S_OK;
}

bool Uninstaller::confirmUninstall(bool &deleteAllData)
{
    const wstring title = loadString(IDS_MSGBOX_TITLE, L"Uninstall Windscribe");
    const wstring message = loadString(IDS_CONFIRM_UNINSTALL,
        L"Are you sure you want to completely remove Windscribe and all of its components?");
    const wstring deleteAllDataText = loadString(IDS_DELETE_ALL_DATA,
        L"Also delete my settings and data (choose this if you will not reinstall Windscribe)");

    TASKDIALOGCONFIG config = {};
    config.cbSize = sizeof(config);
    config.hInstance = ::GetModuleHandle(NULL);
    config.dwFlags = TDF_USE_HICON_MAIN | TDF_ALLOW_DIALOG_CANCELLATION;
    if (deleteAllData) {
        config.dwFlags |= TDF_VERIFICATION_FLAG_CHECKED;
    }
    config.dwCommonButtons = TDCBF_YES_BUTTON | TDCBF_NO_BUTTON;
    config.pszWindowTitle = title.c_str();
    config.hMainIcon = ::LoadIcon(NULL, IDI_QUESTION);
    config.pszContent = message.c_str();
    config.nDefaultButton = IDYES;
    config.pszVerificationText = deleteAllDataText.c_str();
    config.pfCallback = confirmDialogCallback;

    int button = 0;
    BOOL verificationChecked = FALSE;
    const HRESULT hr = ::TaskDialogIndirect(&config, &button, nullptr, &verificationChecked);
    if (FAILED(hr)) {
        // Fall back to the plain confirmation.  The user cannot change the delete-all-data choice
        // here, so keep whatever the command line requested.
        spdlog::error(L"TaskDialogIndirect failed ({:#x}); falling back to MessageBox", static_cast<unsigned long>(hr));
        return messageBox(IDS_CONFIRM_UNINSTALL, MB_ICONQUESTION | MB_YESNO | MB_SETFOREGROUND) == IDYES;
    }

    // IDNO, or IDCANCEL if the user closed the dialog or pressed Esc.
    if (button != IDYES) {
        spdlog::info(L"The user cancelled the uninstall");
        return false;
    }

    deleteAllData = (verificationChecked != FALSE);
    return true;
}

void Uninstaller::UninstallOpenVPNDCODriver(const wstring& installationPath)
{
    wstring adapterOEMIdentifier;
    const wstring keyName = ApplicationInfo::installerRegistryKey(false);
    Registry::RegQueryStringValue(HKEY_CURRENT_USER, keyName.c_str(), L"ovpnDCODriverOEMIdentifier", adapterOEMIdentifier);
    if (adapterOEMIdentifier.empty()) {
        spdlog::warn(L"WARNING: failed to find 'ovpnDCODriverOEMIdentifier' entry in the installer registry key.");
        return;
    }

    const wstring appName = Path::append(installationPath, L"devcon.exe");
    const wstring commandLine = wstring(L"dp_delete ") + adapterOEMIdentifier;

    auto result = Utils::instExec(appName, commandLine, 30 * 1000, SW_HIDE);

    if (!result.has_value()) {
        spdlog::warn(L"WARNING: The OpenVPN DCO driver uninstall failed to launch.");
    }
    else if (result.value() == WAIT_TIMEOUT) {
        spdlog::warn(L"WARNING: The OpenVPN DCO driver uninstall stage timed out.");
    }
    else if (result.value() != NO_ERROR) {
        spdlog::warn(L"WARNING: The OpenVPN DCO driver uninstall returned a failure code ({}).", result.value());
    }
    else {
        spdlog::info(L"OpenVPN DCO driver ({}) successfully removed from the Windows driver store", adapterOEMIdentifier);
    }
}

void Uninstaller::UninstallTapWindows6Driver(const wstring& installationPath)
{
    wstring adapterOEMIdentifier;
    const wstring keyName = ApplicationInfo::installerRegistryKey(false);
    Registry::RegQueryStringValue(HKEY_CURRENT_USER, keyName.c_str(), L"tapWindows6DriverOEMIdentifier", adapterOEMIdentifier);
    if (adapterOEMIdentifier.empty()) {
        spdlog::warn(L"WARNING: failed to find 'tapWindows6DriverOEMIdentifier' entry in the installer registry key.");
        return;
    }

    const wstring appName = Path::append(installationPath, L"devcon.exe");
    const wstring commandLine = wstring(L"dp_delete ") + adapterOEMIdentifier;

    auto result = Utils::instExec(appName, commandLine, 30 * 1000, SW_HIDE);

    if (!result.has_value()) {
        spdlog::warn(L"WARNING: The tap-windows6 driver uninstall failed to launch.");
    }
    else if (result.value() == WAIT_TIMEOUT) {
        spdlog::warn(L"WARNING: The tap-windows6 driver uninstall stage timed out.");
    }
    else if (result.value() != NO_ERROR) {
        spdlog::warn(L"WARNING: The tap-windows6 driver uninstall returned a failure code ({}).", result.value());
    }
    else {
        spdlog::info(L"tap-windows6 driver ({}) successfully removed from the Windows driver store", adapterOEMIdentifier);
    }
}

void Uninstaller::UninstallWireGuardService()
{
    try {
        wsl::ServiceControlManager svcCtrl;
        svcCtrl.openSCM(SC_MANAGER_ALL_ACCESS);

        if (svcCtrl.isServiceInstalled(kWireGuardServiceIdentifier.c_str())) {
            spdlog::info(L"UninstallWireGuardService - deleting WireGuard service");
            std::error_code ec;
            if (!svcCtrl.deleteService(kWireGuardServiceIdentifier.c_str(), ec)) {
                throw std::system_error(ec);
            }
        }

        return;
    }
    catch (std::system_error& ex) {
        spdlog::error("Failed to delete the WireGuard service - {}", ex.what());
    }

    spdlog::info(L"UninstallWireGuardService - task killing the WireGuard service");
    Utils::instExec(Path::append(Utils::getSystemDir(), L"taskkill.exe"), L"/f /t /im WireguardService.exe", INFINITE, SW_HIDE);
}
