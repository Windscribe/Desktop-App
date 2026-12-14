#pragma once

#include <array>
#include <cstdint>
#include <ctime>
#include <optional>
#include <string>
#include <vector>

namespace InstallerVerifier {

struct TrustPolicy {
    std::vector<std::string> masterFingerprints;
    std::array<uint64_t, 3> installedVersion{};
    std::time_t now = 0;
};

// Stages a downloaded update package and its .mldsa signature file into /var/lib/windscribe/update/ and verifies
// the copies there: the master key is in the trusted list, the master signed the subkey, the subkey has not expired,
// the subkey signed the package's version and SHA-512, and that version is not older than the installed one.
//
// On success, returns the staged installer path to pass to install-update instead of the source path. On failure,
// removes everything staged, returns std::nullopt and logs a tagged reason via spdlog.
std::optional<std::string> stageAndVerify(const std::string &srcPath);

// Uses the trusted fingerprints, app version and clock given instead of the built-in ones.
std::optional<std::string> stageAndVerify(const std::string &srcPath, const TrustPolicy &policy);

// Removes any state left in /var/lib/windscribe/update/. Safe to call when nothing is staged.
// Invoked from engine init when pendingInstallerCleanup was set by a prior session.
void cleanupStaged();

}  // namespace InstallerVerifier
