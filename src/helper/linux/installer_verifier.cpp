#include "installer_verifier.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <climits>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <filesystem>
#include <iterator>
#include <openssl/evp.h>
#include <openssl/x509.h>
#include <spdlog/spdlog.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <utility>
#include <vector>

#include "../../client/client-common/utils/executable_signature/executable_signature_defs.h"
#include "version/ws_version.h"

namespace {

constexpr const char *kStagingDir = "/var/lib/windscribe/update";
constexpr const char *kSignatureFileExtension = ".mldsa";
constexpr const char *kSignatureFileHeader = "windscribe-linux-update-signature-v1";
constexpr const char *kSubkeyMessageHeader = "windscribe-linux-update-subkey-v1\n";
constexpr const char *kPackageMessageHeader = "windscribe-linux-update-package-v1\n";

constexpr size_t kMlDsa87PublicKeyDerBytes = 2614;
constexpr size_t kMlDsa87SignatureBytes = 4627;

constexpr off_t kMaxSignatureFileBytes = 32 * 1024;
constexpr off_t kMaxPackageBytes = 128 * 1024 * 1024;

// Reasons that get tagged in spdlog::error so support can diagnose from journalctl alone.
constexpr const char *kTagSourceRejected = "source-rejected";
constexpr const char *kTagFingerprintMismatch = "fingerprint-mismatch";
constexpr const char *kTagSignatureInvalid = "signature-invalid";
constexpr const char *kTagFormatUnsupported = "format-unsupported";
constexpr const char *kTagVersionOlder = "version-older";
constexpr const char *kTagStagingFailed = "staging-failed";

enum class Format { Unknown, Deb, Rpm, ArchPkg };

Format detectFormat(const std::string &path) {
    if (path.size() > 4 && path.compare(path.size() - 4, 4, ".deb") == 0) {
        return Format::Deb;
    }
    if (path.size() > 4 && path.compare(path.size() - 4, 4, ".rpm") == 0) {
        return Format::Rpm;
    }
    if (path.size() > 12 && path.compare(path.size() - 12, 12, ".pkg.tar.zst") == 0) {
        return Format::ArchPkg;
    }
    return Format::Unknown;
}

const char *formatExtension(Format f) {
    switch (f) {
        case Format::Deb: return ".deb";
        case Format::Rpm: return ".rpm";
        case Format::ArchPkg: return ".pkg.tar.zst";
        case Format::Unknown: return "";
    }
    return "";
}

// Source-side hardening. Rejects symlinks, non-regular files, and packages sitting in a
// world-writable parent directory without sticky bit — both shapes a non-root attacker
// could use to swap content under the helper before the copy below.
bool validateSource(const std::string &path, off_t maxBytes) {
    struct stat st;
    if (::lstat(path.c_str(), &st) != 0) {
        spdlog::error("[{}] lstat({}) failed: {}", kTagSourceRejected, path, std::strerror(errno));
        return false;
    }
    if (!S_ISREG(st.st_mode)) {
        spdlog::error("[{}] {} is not a regular file (mode {:o})", kTagSourceRejected, path, st.st_mode);
        return false;
    }
    if (st.st_size < 0 || st.st_size > maxBytes) {
        spdlog::error("[{}] {} size {} exceeds cap {}", kTagSourceRejected, path,
                      static_cast<long long>(st.st_size), static_cast<long long>(maxBytes));
        return false;
    }
    std::filesystem::path parent = std::filesystem::path(path).parent_path();
    if (parent.empty()) {
        parent = ".";
    }
    struct stat pst;
    if (::stat(parent.c_str(), &pst) != 0) {
        spdlog::error("[{}] stat({}) failed: {}", kTagSourceRejected, parent.string(), std::strerror(errno));
        return false;
    }
    if ((pst.st_mode & S_IWOTH) && !(pst.st_mode & S_ISVTX)) {
        spdlog::error("[{}] parent dir {} is world-writable without sticky bit", kTagSourceRejected, parent.string());
        return false;
    }
    return true;
}

bool readFileBytes(const std::string &path, off_t maxBytes, std::vector<uint8_t> &out) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    struct stat st;
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 || st.st_size > maxBytes) {
        ::close(fd);
        return false;
    }
    out.resize(static_cast<size_t>(st.st_size));
    size_t total = 0;
    while (total < out.size()) {
        ssize_t n = ::read(fd, out.data() + total, out.size() - total);
        if (n == 0) {
            break;
        }
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            ::close(fd);
            return false;
        }
        total += static_cast<size_t>(n);
    }
    ::close(fd);
    out.resize(total);
    return true;
}

// The source may have been swapped since validateSource(): O_NOFOLLOW rejects a symlink, O_NONBLOCK keeps a FIFO
// from blocking the open (the S_ISREG check below then rejects it), and the size cap is re-checked on the open fd.
bool copyToStaging(const std::string &src, off_t maxBytes, const std::string &dst) {
    const int srcFd = ::open(src.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (srcFd < 0) {
        spdlog::error("[{}] open({}) failed: {}", kTagStagingFailed, src, std::strerror(errno));
        return false;
    }
    struct stat sst;
    if (::fstat(srcFd, &sst) != 0 || !S_ISREG(sst.st_mode)) {
        spdlog::error("[{}] fstat({}) rejected: not a regular file", kTagStagingFailed, src);
        ::close(srcFd);
        return false;
    }
    if (sst.st_size < 0 || sst.st_size > maxBytes) {
        spdlog::error("[{}] {} size {} exceeds cap {}", kTagStagingFailed, src,
                      static_cast<long long>(sst.st_size), static_cast<long long>(maxBytes));
        ::close(srcFd);
        return false;
    }

    const int dstFd = ::open(dst.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (dstFd < 0) {
        spdlog::error("[{}] open({}) failed: {}", kTagStagingFailed, dst, std::strerror(errno));
        ::close(srcFd);
        return false;
    }

    char buf[64 * 1024];
    off_t copied = 0;
    for (;;) {
        ssize_t n = ::read(srcFd, buf, sizeof(buf));
        if (n == 0) {
            break;
        }
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            spdlog::error("[{}] read({}) failed: {}", kTagStagingFailed, src, std::strerror(errno));
            ::close(srcFd);
            ::close(dstFd);
            ::unlink(dst.c_str());
            return false;
        }
        copied += n;
        if (copied > maxBytes) {
            spdlog::error("[{}] {} grew past cap {} mid-copy", kTagStagingFailed, src,
                          static_cast<long long>(maxBytes));
            ::close(srcFd);
            ::close(dstFd);
            ::unlink(dst.c_str());
            return false;
        }
        ssize_t written = 0;
        while (written < n) {
            ssize_t w = ::write(dstFd, buf + written, n - written);
            if (w < 0) {
                if (errno == EINTR) {
                    continue;
                }
                spdlog::error("[{}] write({}) failed: {}", kTagStagingFailed, dst, std::strerror(errno));
                ::close(srcFd);
                ::close(dstFd);
                ::unlink(dst.c_str());
                return false;
            }
            written += w;
        }
    }
    ::close(srcFd);
    if (::close(dstFd) != 0) {
        spdlog::error("[{}] close({}) failed: {}", kTagStagingFailed, dst, std::strerror(errno));
        ::unlink(dst.c_str());
        return false;
    }
    return true;
}

bool prepareStagingDir() {
    std::error_code ec;
    std::filesystem::remove_all(kStagingDir, ec);
    // remove_all on a non-existent dir is not an error; only fail on a real I/O error.
    if (ec) {
        spdlog::error("[{}] wiping {} failed: {}", kTagStagingFailed, kStagingDir, ec.message());
        return false;
    }
    // Ensure the parent exists (package postinst should create /var/lib/windscribe, but
    // be defensive). std::filesystem::create_directories uses the OS default mode (0755
    // minus umask) for the parent, which is fine — it's the leaf we care about.
    std::filesystem::path parent = std::filesystem::path(kStagingDir).parent_path();
    std::filesystem::create_directories(parent, ec);
    if (ec) {
        spdlog::error("[{}] mkdir parent {} failed: {}", kTagStagingFailed, parent.string(), ec.message());
        return false;
    }
    // Root-only: only this helper and the elevated install-update script use this directory. mkdir(0700) suffices
    // because umask can only clear bits, so the result is never group- or world-accessible.
    if (::mkdir(kStagingDir, 0700) != 0) {
        spdlog::error("[{}] mkdir {} failed: {}", kTagStagingFailed, kStagingDir, std::strerror(errno));
        return false;
    }
    return true;
}

std::string hexLower(const unsigned char *data, size_t len) {
    static const char hex[] = "0123456789abcdef";
    std::string out;
    out.reserve(len * 2);
    for (size_t i = 0; i < len; ++i) {
        out.push_back(hex[(data[i] >> 4) & 0xF]);
        out.push_back(hex[data[i] & 0xF]);
    }
    return out;
}

// Accepts only the canonical encoding, so each field has exactly one valid spelling in the signed messages.
bool decodeBase64(const std::string &in, size_t expectedLen, std::vector<uint8_t> &out) {
    if (in.empty() || in.size() % 4 != 0 || in.size() > static_cast<size_t>(INT_MAX)) {
        return false;
    }
    out.resize(in.size());
    const int decoded = EVP_DecodeBlock(out.data(), reinterpret_cast<const uint8_t *>(in.data()), static_cast<int>(in.size()));
    if (decoded < 0) {
        return false;
    }
    size_t pad = 0;
    while (pad < 2 && in[in.size() - 1 - pad] == '=') {
        ++pad;
    }
    if (static_cast<size_t>(decoded) < pad || static_cast<size_t>(decoded) - pad != expectedLen) {
        return false;
    }
    out.resize(expectedLen);
    std::string reencoded(4 * ((expectedLen + 2) / 3) + 1, '\0');
    const int encodedLen = EVP_EncodeBlock(reinterpret_cast<uint8_t *>(reencoded.data()), out.data(), static_cast<int>(out.size()));
    return encodedLen >= 0 && static_cast<size_t>(encodedLen) == in.size() && reencoded.compare(0, in.size(), in) == 0;
}

bool parseDecimal(const std::string &s, size_t maxDigits, uint64_t &out) {
    if (s.empty() || s.size() > maxDigits || (s.size() > 1 && s[0] == '0')) {
        return false;
    }
    out = 0;
    for (char c : s) {
        if (c < '0' || c > '9') {
            return false;
        }
        out = out * 10 + static_cast<uint64_t>(c - '0');
    }
    return true;
}

bool parseVersion(const std::string &s, std::array<uint64_t, 3> &out) {
    const size_t dot1 = s.find('.');
    const size_t dot2 = dot1 == std::string::npos ? std::string::npos : s.find('.', dot1 + 1);
    if (dot2 == std::string::npos) {
        return false;
    }
    return parseDecimal(s.substr(0, dot1), 9, out[0]) && parseDecimal(s.substr(dot1 + 1, dot2 - dot1 - 1), 9, out[1]) &&
           parseDecimal(s.substr(dot2 + 1), 9, out[2]);
}

struct SignatureFile {
    std::string masterKeyB64;
    std::string subkeyB64;
    std::string subkeyExpires;
    std::string subkeySignatureB64;
    std::string version;
    std::string sha512;
    std::string signatureB64;
};

// The file is exactly these eight lines, in this order, each ending in '\n'.
bool parseSignatureFile(const std::vector<uint8_t> &bytes, SignatureFile &out) {
    const std::string s(reinterpret_cast<const char *>(bytes.data()), bytes.size());
    const char *const keys[] = {"master-key", "subkey", "subkey-expires", "subkey-signature", "version", "sha512", "signature"};
    std::string *const values[] = {&out.masterKeyB64, &out.subkeyB64, &out.subkeyExpires, &out.subkeySignatureB64,
                                   &out.version, &out.sha512, &out.signatureB64};
    size_t pos = 0;
    auto nextLine = [&](std::string &line) {
        const size_t eol = s.find('\n', pos);
        if (eol == std::string::npos) {
            return false;
        }
        line = s.substr(pos, eol - pos);
        pos = eol + 1;
        return true;
    };
    std::string line;
    if (!nextLine(line) || line != kSignatureFileHeader) {
        return false;
    }
    for (size_t i = 0; i < std::size(keys); ++i) {
        const std::string prefix = std::string(keys[i]) + " ";
        if (!nextLine(line) || line.compare(0, prefix.size(), prefix) != 0 || line.size() == prefix.size()) {
            return false;
        }
        *values[i] = line.substr(prefix.size());
    }
    return pos == s.size();
}

EVP_PKEY *parseMlDsa87PublicKey(const std::vector<uint8_t> &der) {
    const unsigned char *p = der.data();
    EVP_PKEY *pkey = d2i_PUBKEY(nullptr, &p, static_cast<long>(der.size()));
    if (!pkey) {
        return nullptr;
    }
    if (p != der.data() + der.size() || EVP_PKEY_is_a(pkey, "ML-DSA-87") != 1) {
        EVP_PKEY_free(pkey);
        return nullptr;
    }
    return pkey;
}

bool verifyMlDsa(EVP_PKEY *pkey, const std::string &message, const std::vector<uint8_t> &signature) {
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    if (!ctx) {
        return false;
    }
    const bool ok = EVP_DigestVerifyInit_ex(ctx, nullptr, nullptr, nullptr, nullptr, pkey, nullptr) == 1 &&
                    EVP_DigestVerify(ctx, signature.data(), signature.size(),
                                     reinterpret_cast<const unsigned char *>(message.data()), message.size()) == 1;
    EVP_MD_CTX_free(ctx);
    return ok;
}

bool sha512OfFile(const std::string &path, std::string &hexOut) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    bool ok = ctx && EVP_DigestInit_ex(ctx, EVP_sha512(), nullptr) == 1;
    std::vector<unsigned char> buf(64 * 1024);
    while (ok) {
        const ssize_t n = ::read(fd, buf.data(), buf.size());
        if (n == 0) {
            break;
        }
        if (n < 0) {
            ok = errno == EINTR;
            continue;
        }
        ok = EVP_DigestUpdate(ctx, buf.data(), static_cast<size_t>(n)) == 1;
    }
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int digestLen = 0;
    ok = ok && EVP_DigestFinal_ex(ctx, digest, &digestLen) == 1 && digestLen == 64;
    EVP_MD_CTX_free(ctx);
    ::close(fd);
    if (ok) {
        hexOut = hexLower(digest, digestLen);
    }
    return ok;
}

// The order matters: each step trusts only what the step before it has already verified.
bool verifySignatureFile(const std::vector<uint8_t> &fileBytes, const std::string &packageSha512,
                         const InstallerVerifier::TrustPolicy &policy) {
    SignatureFile f;
    if (!parseSignatureFile(fileBytes, f)) {
        spdlog::error("[{}] signature file is malformed", kTagSignatureInvalid);
        return false;
    }

    std::vector<uint8_t> masterDer;
    std::vector<uint8_t> subkeyDer;
    std::vector<uint8_t> subkeySignature;
    std::vector<uint8_t> signature;
    if (!decodeBase64(f.masterKeyB64, kMlDsa87PublicKeyDerBytes, masterDer) ||
        !decodeBase64(f.subkeyB64, kMlDsa87PublicKeyDerBytes, subkeyDer) ||
        !decodeBase64(f.subkeySignatureB64, kMlDsa87SignatureBytes, subkeySignature) ||
        !decodeBase64(f.signatureB64, kMlDsa87SignatureBytes, signature)) {
        spdlog::error("[{}] signature file has a key or signature of the wrong size or encoding", kTagSignatureInvalid);
        return false;
    }

    unsigned char fprDigest[EVP_MAX_MD_SIZE];
    unsigned int fprLen = 0;
    if (EVP_Digest(masterDer.data(), masterDer.size(), fprDigest, &fprLen, EVP_sha256(), nullptr) != 1) {
        return false;
    }
    const std::string fpr = hexLower(fprDigest, fprLen);
    if (std::find(policy.masterFingerprints.begin(), policy.masterFingerprints.end(), fpr) == policy.masterFingerprints.end()) {
        spdlog::error("[{}] master key fingerprint {} is not in the trusted set", kTagFingerprintMismatch, fpr);
        return false;
    }

    EVP_PKEY *master = parseMlDsa87PublicKey(masterDer);
    if (!master) {
        spdlog::error("[{}] master key is not an ML-DSA-87 public key", kTagSignatureInvalid);
        return false;
    }
    const std::string subkeyMessage = std::string(kSubkeyMessageHeader) + "subkey " + f.subkeyB64 + "\nsubkey-expires " +
                                      f.subkeyExpires + "\n";
    const bool subkeyOk = verifyMlDsa(master, subkeyMessage, subkeySignature);
    EVP_PKEY_free(master);
    if (!subkeyOk) {
        spdlog::error("[{}] master signature over the subkey does not verify", kTagSignatureInvalid);
        return false;
    }

    uint64_t expires = 0;
    if (!parseDecimal(f.subkeyExpires, 12, expires) || policy.now < 0 || static_cast<uint64_t>(policy.now) >= expires) {
        spdlog::error("[{}] subkey expired at {} (now {})", kTagSignatureInvalid, f.subkeyExpires,
                      static_cast<long long>(policy.now));
        return false;
    }

    EVP_PKEY *subkey = parseMlDsa87PublicKey(subkeyDer);
    if (!subkey) {
        spdlog::error("[{}] subkey is not an ML-DSA-87 public key", kTagSignatureInvalid);
        return false;
    }
    const std::string packageMessage = std::string(kPackageMessageHeader) + "version " + f.version + "\nsha512 " + f.sha512 + "\n";
    const bool packageOk = verifyMlDsa(subkey, packageMessage, signature);
    EVP_PKEY_free(subkey);
    if (!packageOk) {
        spdlog::error("[{}] subkey signature over the package version and hash does not verify", kTagSignatureInvalid);
        return false;
    }

    if (f.sha512 != packageSha512) {
        spdlog::error("[{}] package SHA-512 {} does not match the signed {}", kTagSignatureInvalid, packageSha512, f.sha512);
        return false;
    }

    std::array<uint64_t, 3> version{};
    if (!parseVersion(f.version, version)) {
        spdlog::error("[{}] signed version {} is malformed", kTagSignatureInvalid, f.version);
        return false;
    }
    if (version < policy.installedVersion) {
        spdlog::error("[{}] signed version {} is older than the installed {}.{}.{}", kTagVersionOlder, f.version,
                      policy.installedVersion[0], policy.installedVersion[1], policy.installedVersion[2]);
        return false;
    }
    return true;
}

void wipeStaging() {
    std::error_code ec;
    std::filesystem::remove_all(kStagingDir, ec);
}

}  // namespace

namespace InstallerVerifier {

std::optional<std::string> stageAndVerify(const std::string &srcPath, const TrustPolicy &policy) {
    if (!validateSource(srcPath, kMaxPackageBytes)) {
        return std::nullopt;
    }

    const Format fmt = detectFormat(srcPath);
    if (fmt == Format::Unknown) {
        spdlog::error("[{}] unrecognized package extension: {}", kTagFormatUnsupported, srcPath);
        return std::nullopt;
    }

    const std::string srcSignature = srcPath + kSignatureFileExtension;
    if (!validateSource(srcSignature, kMaxSignatureFileBytes)) {
        return std::nullopt;
    }

    if (!prepareStagingDir()) {
        return std::nullopt;
    }

    const std::string stagedPkg = std::string(kStagingDir) + "/incoming" + formatExtension(fmt);
    const std::string stagedSignature = stagedPkg + kSignatureFileExtension;
    if (!copyToStaging(srcPath, kMaxPackageBytes, stagedPkg) ||
        !copyToStaging(srcSignature, kMaxSignatureFileBytes, stagedSignature)) {
        wipeStaging();
        return std::nullopt;
    }

    // Only the root-owned staged copies are read from here on; the user-writable sources may have changed since.
    std::vector<uint8_t> signatureFile;
    std::string packageSha512;
    if (!readFileBytes(stagedSignature, kMaxSignatureFileBytes, signatureFile) || !sha512OfFile(stagedPkg, packageSha512)) {
        spdlog::error("[{}] failed to read the staged package or signature file", kTagStagingFailed);
        wipeStaging();
        return std::nullopt;
    }
    if (!verifySignatureFile(signatureFile, packageSha512, policy)) {
        wipeStaging();
        return std::nullopt;
    }

    // install-update accepts only the installer name, so unverified bytes must never be written under it.
    ::unlink(stagedSignature.c_str());
    const std::string installerPath = std::string(kStagingDir) + "/installer" + formatExtension(fmt);
    if (::rename(stagedPkg.c_str(), installerPath.c_str()) != 0) {
        spdlog::error("[{}] rename({}) failed: {}", kTagStagingFailed, stagedPkg, std::strerror(errno));
        wipeStaging();
        return std::nullopt;
    }
    return installerPath;
}

std::optional<std::string> stageAndVerify(const std::string &srcPath) {
    static const char *const trusted[] = LINUX_UPDATE_MLDSA_MASTER_FINGERPRINTS;
    TrustPolicy policy;
    policy.masterFingerprints.assign(std::begin(trusted), std::end(trusted));
    policy.installedVersion = {WS_VERSION_MAJOR, WS_VERSION_MINOR, WS_VERSION_BUILD};
    policy.now = std::time(nullptr);
    return stageAndVerify(srcPath, policy);
}

void cleanupStaged() {
    wipeStaging();
}

}  // namespace InstallerVerifier
