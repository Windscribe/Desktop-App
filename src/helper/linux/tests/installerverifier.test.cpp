#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <openssl/evp.h>
#include <openssl/x509.h>
#include <optional>
#include <spdlog/spdlog.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

#include "../installer_verifier.h"

namespace
{

int g_failures = 0;

void check(bool ok, const char *expr, int line)
{
    if (!ok) {
        ++g_failures;
        fprintf(stderr, "FAILED line %d: %s\n", line, expr);
    }
}

#define VERIFY(expr) check(!!(expr), #expr, __LINE__)

const std::string kSourceDir = "/tmp/windscribe-installerverifier-test";
const std::string kPackage = kSourceDir + "/windscribe_2.26.8_amd64.deb";
const std::string kStagingDir = "/var/lib/windscribe/update";
const std::time_t kNow = 1800000000;

EVP_PKEY *newKey(const char *alg = "ML-DSA-87")
{
    return EVP_PKEY_Q_keygen(nullptr, nullptr, alg);
}

std::string base64(const std::vector<unsigned char> &in)
{
    std::string out(4 * ((in.size() + 2) / 3) + 1, '\0');
    const int n = EVP_EncodeBlock(reinterpret_cast<unsigned char *>(out.data()), in.data(), static_cast<int>(in.size()));
    out.resize(static_cast<size_t>(n));
    return out;
}

std::string publicKeyB64(EVP_PKEY *key)
{
    unsigned char *der = nullptr;
    const int len = i2d_PUBKEY(key, &der);
    std::vector<unsigned char> v(der, der + len);
    OPENSSL_free(der);
    return base64(v);
}

std::string sign(EVP_PKEY *key, const std::string &message)
{
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    size_t len = 0;
    EVP_DigestSignInit_ex(ctx, nullptr, nullptr, nullptr, nullptr, key, nullptr);
    EVP_DigestSign(ctx, nullptr, &len, reinterpret_cast<const unsigned char *>(message.data()), message.size());
    std::vector<unsigned char> sig(len);
    EVP_DigestSign(ctx, sig.data(), &len, reinterpret_cast<const unsigned char *>(message.data()), message.size());
    EVP_MD_CTX_free(ctx);
    sig.resize(len);
    return base64(sig);
}

std::string sha512Hex(const std::string &data)
{
    unsigned char d[64];
    unsigned int len = 0;
    EVP_Digest(data.data(), data.size(), d, &len, EVP_sha512(), nullptr);
    static const char hex[] = "0123456789abcdef";
    std::string out;
    for (unsigned int i = 0; i < len; ++i) {
        out.push_back(hex[d[i] >> 4]);
        out.push_back(hex[d[i] & 0xF]);
    }
    return out;
}

std::string fingerprint(EVP_PKEY *key)
{
    unsigned char *der = nullptr;
    const int len = i2d_PUBKEY(key, &der);
    unsigned char d[32];
    unsigned int dlen = 0;
    EVP_Digest(der, static_cast<size_t>(len), d, &dlen, EVP_sha256(), nullptr);
    OPENSSL_free(der);
    static const char hex[] = "0123456789abcdef";
    std::string out;
    for (unsigned int i = 0; i < dlen; ++i) {
        out.push_back(hex[d[i] >> 4]);
        out.push_back(hex[d[i] & 0xF]);
    }
    return out;
}

struct Signer {
    EVP_PKEY *master = nullptr;
    EVP_PKEY *subkey = nullptr;
    EVP_PKEY *subkeyCertSigner = nullptr;
    EVP_PKEY *packageSigner = nullptr;
    std::time_t expires = kNow + 3600;
    std::string version = "2.26.8";
    std::string signedPackage;
};

std::string signatureFile(const Signer &s)
{
    const std::string subkeyB64 = publicKeyB64(s.subkey);
    const std::string expires = std::to_string(static_cast<long long>(s.expires));
    const std::string subkeyMessage = "windscribe-linux-update-subkey-v1\nsubkey " + subkeyB64 + "\nsubkey-expires " + expires + "\n";
    const std::string hash = sha512Hex(s.signedPackage);
    const std::string packageMessage = "windscribe-linux-update-package-v1\nversion " + s.version + "\nsha512 " + hash + "\n";
    return "windscribe-linux-update-signature-v1\n"
           "master-key " + publicKeyB64(s.master) + "\n"
           "subkey " + subkeyB64 + "\n"
           "subkey-expires " + expires + "\n"
           "subkey-signature " + sign(s.subkeyCertSigner ? s.subkeyCertSigner : s.master, subkeyMessage) + "\n"
           "version " + s.version + "\n"
           "sha512 " + hash + "\n"
           "signature " + sign(s.packageSigner ? s.packageSigner : s.subkey, packageMessage) + "\n";
}

void writeFile(const std::string &path, const std::string &data)
{
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    f << data;
}

std::string readFile(const std::string &path)
{
    std::ifstream f(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}

void resetSource()
{
    std::filesystem::remove_all(kSourceDir);
    std::filesystem::create_directories(kSourceDir);
    ::chmod(kSourceDir.c_str(), 0755);
}

InstallerVerifier::TrustPolicy policyFor(EVP_PKEY *master)
{
    InstallerVerifier::TrustPolicy p;
    p.masterFingerprints = {fingerprint(master)};
    p.installedVersion = {2, 26, 8};
    p.now = kNow;
    return p;
}

const std::string kPackageBytes = "package bytes for the test";

std::optional<std::string> run(const std::string &signature, const InstallerVerifier::TrustPolicy &policy,
                               const std::string &package = kPackageBytes)
{
    resetSource();
    writeFile(kPackage, package);
    writeFile(kPackage + ".mldsa", signature);
    return InstallerVerifier::stageAndVerify(kPackage, policy);
}

bool refusedAndWiped(const std::optional<std::string> &result)
{
    return !result && !std::filesystem::exists(kStagingDir);
}

struct Keys {
    EVP_PKEY *master = newKey();
    EVP_PKEY *subkey = newKey();
    EVP_PKEY *other = newKey();
};

Signer validSigner(const Keys &k)
{
    Signer s;
    s.master = k.master;
    s.subkey = k.subkey;
    s.signedPackage = kPackageBytes;
    return s;
}

void testValidPackageIsStaged(const Keys &k)
{
    const auto result = run(signatureFile(validSigner(k)), policyFor(k.master));
    VERIFY(result && *result == kStagingDir + "/installer.deb");
    VERIFY(readFile(kStagingDir + "/installer.deb") == kPackageBytes);
    VERIFY(!std::filesystem::exists(kStagingDir + "/incoming.deb.mldsa"));
    VERIFY(std::filesystem::exists(kPackage));
}

void testOtherFormatsAreStaged(const Keys &k)
{
    for (const std::string ext : {".rpm", ".pkg.tar.zst"}) {
        resetSource();
        const std::string pkg = kSourceDir + "/windscribe" + ext;
        writeFile(pkg, kPackageBytes);
        writeFile(pkg + ".mldsa", signatureFile(validSigner(k)));
        const auto result = InstallerVerifier::stageAndVerify(pkg, policyFor(k.master));
        VERIFY(result && *result == kStagingDir + "/installer" + ext);
    }
}

void testVersionComparison(const Keys &k)
{
    struct Case {
        const char *version;
        bool accepted;
    };
    const Case cases[] = {
        {"2.26.8", true}, {"2.26.9", true}, {"2.27.0", true}, {"3.0.0", true}, {"2.100.0", true},
        {"2.26.7", false}, {"2.25.99", false}, {"1.99.99", false},
    };
    for (const Case &c : cases) {
        Signer s = validSigner(k);
        s.version = c.version;
        const auto result = run(signatureFile(s), policyFor(k.master));
        VERIFY(c.accepted ? result.has_value() : refusedAndWiped(result));
        if (c.accepted != result.has_value()) {
            fprintf(stderr, "  version %s\n", c.version);
        }
    }
    InstallerVerifier::TrustPolicy p = policyFor(k.master);
    p.installedVersion = {2, 9, 0};
    Signer s = validSigner(k);
    s.version = "2.10.0";
    VERIFY(run(signatureFile(s), p).has_value());
    for (const char *bad : {"2.26", "2.26.8.1", "2.26.08", "2.26.8_beta", "v2.26.8", "2.26.-1", "2..8", ""}) {
        s.version = bad;
        VERIFY(refusedAndWiped(run(signatureFile(s), policyFor(k.master))));
    }
}

void testUntrustedMasterIsRefused(const Keys &k)
{
    VERIFY(refusedAndWiped(run(signatureFile(validSigner(k)), policyFor(k.other))));
    InstallerVerifier::TrustPolicy none = policyFor(k.master);
    none.masterFingerprints.clear();
    VERIFY(refusedAndWiped(run(signatureFile(validSigner(k)), none)));
}

void testAnyListedMasterIsTrusted(const Keys &k)
{
    InstallerVerifier::TrustPolicy p = policyFor(k.other);
    p.masterFingerprints.push_back(fingerprint(k.master));
    VERIFY(run(signatureFile(validSigner(k)), p).has_value());
}

void testNewSubkeyUnderSameMasterIsAccepted(const Keys &k)
{
    Signer s = validSigner(k);
    s.subkey = newKey();
    VERIFY(run(signatureFile(s), policyFor(k.master)).has_value());
    EVP_PKEY_free(s.subkey);
}

void testSubkeyNotSignedByMasterIsRefused(const Keys &k)
{
    Signer s = validSigner(k);
    s.subkeyCertSigner = k.other;
    VERIFY(refusedAndWiped(run(signatureFile(s), policyFor(k.master))));
}

void testExpiredSubkeyIsRefused(const Keys &k)
{
    Signer s = validSigner(k);
    s.expires = kNow;
    VERIFY(refusedAndWiped(run(signatureFile(s), policyFor(k.master))));
    s.expires = kNow - 1;
    VERIFY(refusedAndWiped(run(signatureFile(s), policyFor(k.master))));
    s.expires = kNow + 1;
    VERIFY(run(signatureFile(s), policyFor(k.master)).has_value());
}

void testPackageNotSignedBySubkeyIsRefused(const Keys &k)
{
    Signer s = validSigner(k);
    s.packageSigner = k.other;
    VERIFY(refusedAndWiped(run(signatureFile(s), policyFor(k.master))));
    s.packageSigner = k.master;
    VERIFY(refusedAndWiped(run(signatureFile(s), policyFor(k.master))));
}

void testChangedPackageIsRefused(const Keys &k)
{
    const std::string sig = signatureFile(validSigner(k));
    VERIFY(refusedAndWiped(run(sig, policyFor(k.master), kPackageBytes + "x")));
    std::string flipped = kPackageBytes;
    flipped[0] ^= 1;
    VERIFY(refusedAndWiped(run(sig, policyFor(k.master), flipped)));
}

void testChangedSignedFieldsAreRefused(const Keys &k)
{
    const std::string good = signatureFile(validSigner(k));
    auto replaceLine = [&](const std::string &prefix, const std::string &value) {
        std::string s = good;
        const size_t a = s.find("\n" + prefix + " ") + 1;
        const size_t b = s.find('\n', a);
        return s.replace(a, b - a, prefix + " " + value);
    };
    VERIFY(refusedAndWiped(run(replaceLine("version", "9.9.9"), policyFor(k.master))));
    VERIFY(refusedAndWiped(run(replaceLine("subkey-expires", std::to_string(static_cast<long long>(kNow + 7200))),
                               policyFor(k.master))));
    VERIFY(refusedAndWiped(run(replaceLine("subkey", publicKeyB64(k.other)), policyFor(k.master))));
}

void testMalformedFilesAreRefused(const Keys &k)
{
    const std::string good = signatureFile(validSigner(k));
    VERIFY(run(good, policyFor(k.master)).has_value());
    VERIFY(refusedAndWiped(run(good + "\n", policyFor(k.master))));
    VERIFY(refusedAndWiped(run(good + "extra 1\n", policyFor(k.master))));
    VERIFY(refusedAndWiped(run(good.substr(0, good.size() - 1), policyFor(k.master))));
    VERIFY(refusedAndWiped(run("", policyFor(k.master))));

    std::string crlf = good;
    crlf.insert(crlf.find('\n'), "\r");
    VERIFY(refusedAndWiped(run(crlf, policyFor(k.master))));

    std::string header = good;
    header.replace(0, header.find('\n'), "windscribe-linux-update-signature-v2");
    VERIFY(refusedAndWiped(run(header, policyFor(k.master))));

    std::string swapped = good;
    const size_t v = swapped.find("\nversion ");
    const size_t h = swapped.find("\nsha512 ");
    const size_t e = swapped.find("\nsignature ");
    swapped = swapped.substr(0, v) + swapped.substr(h, e - h) + swapped.substr(v, h - v) + swapped.substr(e);
    VERIFY(refusedAndWiped(run(swapped, policyFor(k.master))));
}

void testOtherKeyTypesAreRefused(const Keys &k)
{
    EVP_PKEY *master65 = newKey("ML-DSA-65");
    Signer s = validSigner(k);
    s.master = master65;
    VERIFY(refusedAndWiped(run(signatureFile(s), policyFor(master65))));
    EVP_PKEY_free(master65);

    EVP_PKEY *ed = newKey("ED25519");
    s = validSigner(k);
    s.master = ed;
    VERIFY(refusedAndWiped(run(signatureFile(s), policyFor(ed))));
    EVP_PKEY_free(ed);
}

void testMissingSignatureFileIsRefused(const Keys &k)
{
    resetSource();
    writeFile(kPackage, kPackageBytes);
    writeFile(kPackage + ".asc", "-----BEGIN PGP SIGNATURE-----\n");
    writeFile(kPackage + ".pub", "-----BEGIN PGP PUBLIC KEY BLOCK-----\n");
    VERIFY(refusedAndWiped(InstallerVerifier::stageAndVerify(kPackage, policyFor(k.master))));
}

void testUnsafeSourcesAreRefused(const Keys &k)
{
    const std::string sig = signatureFile(validSigner(k));
    resetSource();
    writeFile(kPackage, kPackageBytes);
    writeFile(kPackage + ".mldsa", sig);
    ::chmod(kSourceDir.c_str(), 0777);
    VERIFY(refusedAndWiped(InstallerVerifier::stageAndVerify(kPackage, policyFor(k.master))));

    resetSource();
    writeFile(kSourceDir + "/real.mldsa", sig);
    writeFile(kPackage, kPackageBytes);
    ::symlink((kSourceDir + "/real.mldsa").c_str(), (kPackage + ".mldsa").c_str());
    VERIFY(refusedAndWiped(InstallerVerifier::stageAndVerify(kPackage, policyFor(k.master))));

    resetSource();
    writeFile(kSourceDir + "/windscribe.tar", kPackageBytes);
    writeFile(kSourceDir + "/windscribe.tar.mldsa", sig);
    VERIFY(refusedAndWiped(InstallerVerifier::stageAndVerify(kSourceDir + "/windscribe.tar", policyFor(k.master))));

    resetSource();
    writeFile(kPackage, kPackageBytes);
    writeFile(kPackage + ".mldsa", sig + std::string(40 * 1024, 'x'));
    VERIFY(refusedAndWiped(InstallerVerifier::stageAndVerify(kPackage, policyFor(k.master))));
}

void testBuiltInPolicyRefusesTestKeys(const Keys &k)
{
    resetSource();
    writeFile(kPackage, kPackageBytes);
    writeFile(kPackage + ".mldsa", signatureFile(validSigner(k)));
    VERIFY(refusedAndWiped(InstallerVerifier::stageAndVerify(kPackage)));
}

}  // namespace

int main()
{
    // Staging needs root: /var/lib/windscribe/update is root-only.
    if (::geteuid() != 0) {
        fprintf(stderr, "SKIP: must run as root\n");
        return 77;
    }
    spdlog::set_level(spdlog::level::off);
    Keys k;
    testValidPackageIsStaged(k);
    testOtherFormatsAreStaged(k);
    testVersionComparison(k);
    testUntrustedMasterIsRefused(k);
    testAnyListedMasterIsTrusted(k);
    testNewSubkeyUnderSameMasterIsAccepted(k);
    testSubkeyNotSignedByMasterIsRefused(k);
    testExpiredSubkeyIsRefused(k);
    testPackageNotSignedBySubkeyIsRefused(k);
    testChangedPackageIsRefused(k);
    testChangedSignedFieldsAreRefused(k);
    testMalformedFilesAreRefused(k);
    testOtherKeyTypesAreRefused(k);
    testMissingSignatureFileIsRefused(k);
    testUnsafeSourcesAreRefused(k);
    testBuiltInPolicyRefusesTestKeys(k);
    InstallerVerifier::cleanupStaged();
    std::filesystem::remove_all(kSourceDir);

    if (g_failures) {
        fprintf(stderr, "%d check(s) failed\n", g_failures);
        return 1;
    }
    printf("all installer verifier checks passed\n");
    return 0;
}
