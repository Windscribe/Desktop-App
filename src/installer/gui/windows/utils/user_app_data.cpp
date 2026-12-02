#include "user_app_data.h"

#include <shlobj_core.h>
#include <winternl.h>
#include <spdlog/spdlog.h>

#include <string>
#include <vector>

#include "win32handle.h"
#include "ws_branding.h"

namespace wsl {
namespace {

constexpr unsigned kMaxDataDirectoryDepth = 256;

bool isMissing(DWORD error)
{
    return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND;
}

DWORD openChild(HANDLE directory, const wchar_t *name, ACCESS_MASK access, ULONG options, ULONG attributes,
                Win32Handle &child)
{
    UNICODE_STRING entryName;
    ::RtlInitUnicodeString(&entryName, name);
    OBJECT_ATTRIBUTES objectAttributes;
    InitializeObjectAttributes(&objectAttributes, &entryName, attributes | OBJ_DONT_REPARSE, directory, nullptr);

    // Open just this component without following reparse points. Keep the ancestors open without
    // delete sharing until their children are done so they cannot be moved out of the tree.
    IO_STATUS_BLOCK ioStatus = {};
    const NTSTATUS status = ::NtOpenFile(child.data(), access | SYNCHRONIZE, &objectAttributes, &ioStatus,
                                         FILE_SHARE_READ | FILE_SHARE_WRITE,
                                         FILE_OPEN_REPARSE_POINT | FILE_SYNCHRONOUS_IO_NONALERT | options);
    return status >= 0 ? ERROR_SUCCESS : ::RtlNtStatusToDosError(status);
}

bool removeEntry(HANDLE directory, const wchar_t *name, unsigned depth, bool legacyFile = false);

bool removeChildren(HANDLE directory, unsigned depth)
{
    std::vector<BYTE> buffer(4096);
    bool ok = true;
    while (::GetFileInformationByHandleEx(directory, FileFullDirectoryInfo, buffer.data(),
                                          static_cast<DWORD>(buffer.size()))) {
        auto entry = reinterpret_cast<const FILE_FULL_DIR_INFO *>(buffer.data());
        for (;;) {
            const std::wstring name(entry->FileName, entry->FileNameLength / sizeof(wchar_t));
            if (name != L"." && name != L"..") {
                ok = removeEntry(directory, name.c_str(), depth + 1) && ok;
            }
            if (entry->NextEntryOffset == 0) {
                break;
            }
            entry = reinterpret_cast<const FILE_FULL_DIR_INFO *>(
                reinterpret_cast<const BYTE *>(entry) + entry->NextEntryOffset);
        }
    }
    const DWORD error = ::GetLastError();
    if (error != ERROR_NO_MORE_FILES && error != ERROR_FILE_NOT_FOUND) {
        spdlog::warn(L"Failed to enumerate Windscribe app data ({})", error);
        return false;
    }
    return ok;
}

bool removeEntry(HANDLE directory, const wchar_t *name, unsigned depth, bool legacyFile)
{
    Win32Handle child;
    const DWORD error = openChild(directory, name, DELETE | FILE_READ_ATTRIBUTES | FILE_LIST_DIRECTORY,
                                  legacyFile ? FILE_NON_DIRECTORY_FILE : 0, depth == 0 ? OBJ_CASE_INSENSITIVE : 0, child);
    if (isMissing(error)) {
        return true;
    }
    if (error != ERROR_SUCCESS) {
        spdlog::warn(L"Could not open Windscribe data entry {} for deletion ({})", name, error);
        return false;
    }

    FILE_ATTRIBUTE_TAG_INFO info = {};
    if (!::GetFileInformationByHandleEx(child.getHandle(), FileAttributeTagInfo, &info, sizeof(info))) {
        spdlog::warn(L"Could not inspect Windscribe data entry {} ({})", name, ::GetLastError());
        return false;
    }

    if ((info.FileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) == FILE_ATTRIBUTE_DIRECTORY) {
        // Bound stack use on unexpectedly deep data trees.
        if (depth == kMaxDataDirectoryDepth) {
            spdlog::warn(L"Windscribe data is nested too deeply to delete at {}", name);
            return false;
        }
        if (!removeChildren(child.getHandle(), depth)) {
            return false;
        }
    }

    // Disposition is set on the opened entry, so a reparse point is removed as a link.
    if ((info.FileAttributes & FILE_ATTRIBUTE_READONLY) != 0) {
        // FILE_DISPOSITION_INFORMATION_EX flags from the Windows driver API. This avoids
        // modifying attributes on any other hard links to the same file.
        constexpr DWORD kDispositionDelete = 0x01;
        constexpr DWORD kDispositionIgnoreReadOnly = 0x10;
        DWORD flags = kDispositionDelete | kDispositionIgnoreReadOnly;
        if (::SetFileInformationByHandle(child.getHandle(), FileDispositionInfoEx, &flags, sizeof(flags))) {
            return true;
        }
    } else {
        FILE_DISPOSITION_INFO disposition = { TRUE };
        if (::SetFileInformationByHandle(child.getHandle(), FileDispositionInfo, &disposition, sizeof(disposition))) {
            return true;
        }
    }
    spdlog::warn(L"Could not delete Windscribe data entry {} ({})", name, ::GetLastError());
    return false;
}

} // namespace

bool deleteUserAppFiles(HANDLE token, bool removeEmptyOrganizationDirectory)
{
    PWSTR folder = nullptr;
    const HRESULT result = ::SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_DONT_VERIFY, token, &folder);
    if (FAILED(result)) {
        ::CoTaskMemFree(folder);
        spdlog::warn(L"Could not locate the interactive user's Local AppData ({:#x})", static_cast<unsigned long>(result));
        return false;
    }

    Win32Handle localAppData(::CreateFileW(folder, FILE_READ_ATTRIBUTES | FILE_LIST_DIRECTORY,
                                           FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                           OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
                                           nullptr));
    const DWORD folderError = localAppData.isValid() ? ERROR_SUCCESS : ::GetLastError();
    ::CoTaskMemFree(folder);
    if (folderError != ERROR_SUCCESS) {
        if (isMissing(folderError)) {
            return true;
        }
        spdlog::warn(L"Could not open the interactive user's Local AppData ({})", folderError);
        return false;
    }

    FILE_ATTRIBUTE_TAG_INFO info = {};
    if (!::GetFileInformationByHandleEx(localAppData.getHandle(), FileAttributeTagInfo, &info, sizeof(info))) {
        spdlog::warn(L"Could not inspect the interactive user's Local AppData ({})", ::GetLastError());
        return false;
    }
    if ((info.FileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != FILE_ATTRIBUTE_DIRECTORY) {
        spdlog::warn(L"Local AppData is not an ordinary directory; skipping Windscribe file cleanup");
        return false;
    }

    const bool legacyDeleted = removeEntry(localAppData.getHandle(), WS_EXTRA_CONFIG_NAME_W, 0, true);
    Win32Handle org;
    const DWORD orgError = openChild(localAppData.getHandle(), WS_SETTINGS_ORG_W,
                                    FILE_READ_ATTRIBUTES | FILE_LIST_DIRECTORY, 0,
                                    OBJ_CASE_INSENSITIVE, org);
    if (isMissing(orgError)) {
        return legacyDeleted;
    }
    if (orgError != ERROR_SUCCESS ||
        !::GetFileInformationByHandleEx(org.getHandle(), FileAttributeTagInfo, &info, sizeof(info))) {
        spdlog::warn(L"Could not inspect the Windscribe data parent directory ({})",
                     orgError != ERROR_SUCCESS ? orgError : ::GetLastError());
        return false;
    }
    if ((info.FileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != FILE_ATTRIBUTE_DIRECTORY) {
        spdlog::warn(L"Windscribe's data parent is not an ordinary directory; skipping app data cleanup");
        return false;
    }

    const bool appDeleted = removeEntry(org.getHandle(), WS_SETTINGS_APP_W, 0);
    if (removeEmptyOrganizationDirectory && appDeleted) {
        // The uninstaller may remove the parent if empty. Other apps can use this directory too.
        org.closeHandle();
        if (openChild(localAppData.getHandle(), WS_SETTINGS_ORG_W, DELETE | FILE_READ_ATTRIBUTES, 0,
                      OBJ_CASE_INSENSITIVE, org) == ERROR_SUCCESS &&
            ::GetFileInformationByHandleEx(org.getHandle(), FileAttributeTagInfo, &info, sizeof(info)) &&
            (info.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            FILE_DISPOSITION_INFO disposition = { TRUE };
            ::SetFileInformationByHandle(org.getHandle(), FileDispositionInfo, &disposition, sizeof(disposition));
        }
    }
    return appDeleted && legacyDeleted;
}

}
