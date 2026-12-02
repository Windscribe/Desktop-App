#pragma once

#include <Windows.h>

namespace wsl {

// The calling thread must be impersonating token, with COM initialized.
bool deleteUserAppFiles(HANDLE token, bool removeEmptyOrganizationDirectory = false);

}
