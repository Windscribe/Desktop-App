#include "settings.h"

#include <QSettings>
#include <spdlog/spdlog.h>
#include <system_error>

#include "../../utils/applicationinfo.h"
#include "../../utils/interactive_user.h"
#include "../../utils/path.h"
#include "wincryptutils.h"
#include "wsscopeguard.h"

Settings::Settings()
{
    setPath(ApplicationInfo::defaultInstallPath());
}

void Settings::setPath(const std::wstring &path)
{
    if (!path.empty()) {
        path_ = Path::removeSeparator(path);
    }
}

std::wstring Settings::getPath() const
{
    return path_;
}

void Settings::setCreateShortcut(bool create_shortcut)
{
    isCreateShortcut_ = create_shortcut;
}

bool Settings::getCreateShortcut() const
{
    return isCreateShortcut_;
}

void Settings::setAutoStart(bool autostart)
{
    isAutoStart_ = autostart;
}

bool Settings::getAutoStart() const
{
    return isAutoStart_;
}

void Settings::setFactoryReset(bool erase)
{
    isFactoryReset_ = erase;
}

bool Settings::getFactoryReset() const
{
    return isFactoryReset_;
}

void Settings::setCredentials(const std::wstring &username, const std::wstring &password)
{
    username_ = username;
    password_ = password;
}

void Settings::readFromRegistry()
{
    QSettings reg(QString::fromStdWString(ApplicationInfo::installerRegistryKey()), QSettings::NativeFormat);

    if (reg.contains("applicationPath")) {
        const auto path = reg.value("applicationPath").toString().toStdWString();

        if (!path.empty() && Path::isOnSystemDrive(path)) {
            // For security purposes, ensure the user did not try to 'tweak' the Registry entry
            // to specify installation on a non-system drive.
            setPath(path);
        }
    }

    if (reg.contains("isCreateShortcut")) {
        setCreateShortcut(reg.value("isCreateShortcut").toBool());
    }
}

void Settings::writeToRegistry() const
{
    QSettings installerReg(QString::fromStdWString(ApplicationInfo::installerRegistryKey()), QSettings::NativeFormat);
    installerReg.setValue("applicationPath", QString::fromStdWString(path_));
    installerReg.setValue("isCreateShortcut", isCreateShortcut_);

    if (username_.empty() || password_.empty()) {
        return;
    }

    wsl::InteractiveUser user;
    const DWORD userError = user.open();
    if (userError != ERROR_SUCCESS) {
        spdlog::warn(L"Skipping auto-login setup: could not identify the interactive user ({})", userError);
        return;
    }
    wsl::ScopedImpersonation impersonation(user.token());
    if (!impersonation.isActive()) {
        spdlog::warn(L"Skipping auto-login setup: could not impersonate the interactive user ({})", impersonation.error());
        return;
    }

    // DPAPI must protect the credentials as the same user who will read and decrypt them.
    std::wstring encodedUsername, encodedPassword;
    try {
        const auto username = wsl::WinCryptUtils::encrypt(username_, wsl::WinCryptUtils::EncodeHex);
        const auto password = wsl::WinCryptUtils::encrypt(password_, wsl::WinCryptUtils::EncodeHex);
        encodedUsername.assign(username.begin(), username.end());
        encodedPassword.assign(password.begin(), password.end());
    } catch (const std::system_error &error) {
        spdlog::warn("Could not encrypt auto-login credentials ({})", error.code().value());
        return;
    }

    HKEY userHive = nullptr;
    LSTATUS status = ::RegOpenCurrentUser(KEY_READ | KEY_WRITE, &userHive);
    if (status != ERROR_SUCCESS) {
        spdlog::warn(L"Could not open the interactive user's registry hive for auto-login ({})", status);
        return;
    }
    const auto closeHive = wsl::wsScopeGuard([userHive] { ::RegCloseKey(userHive); });

    HKEY appKey = nullptr;
    status = ::RegCreateKeyExW(userHive, ApplicationInfo::appRegistryKey(), 0, nullptr, REG_OPTION_NON_VOLATILE,
                               KEY_SET_VALUE, nullptr, &appKey, nullptr);
    if (status != ERROR_SUCCESS) {
        spdlog::warn(L"Could not open the interactive user's Windscribe settings for auto-login ({})", status);
        return;
    }
    const auto closeAppKey = wsl::wsScopeGuard([appKey] { ::RegCloseKey(appKey); });
    const auto writeString = [appKey](const wchar_t *name, const std::wstring &value) {
        return ::RegSetValueExW(appKey, name, 0, REG_SZ, reinterpret_cast<const BYTE *>(value.c_str()),
                                static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t)));
    };

    status = writeString(L"username", encodedUsername);
    if (status == ERROR_SUCCESS) {
        status = writeString(L"password", encodedPassword);
        if (status != ERROR_SUCCESS) {
            // Avoid leaving part of the new credential pair mixed with old credentials.
            ::RegDeleteValueW(appKey, L"username");
            ::RegDeleteValueW(appKey, L"password");
        }
    }
    if (status == ERROR_SUCCESS) {
        status = ::RegDeleteValueW(appKey, L"authHash");
        if (status == ERROR_FILE_NOT_FOUND) {
            status = ERROR_SUCCESS;
        }
    }
    if (status != ERROR_SUCCESS) {
        spdlog::warn(L"Could not update the interactive user's auto-login settings ({})", status);
    }
}
