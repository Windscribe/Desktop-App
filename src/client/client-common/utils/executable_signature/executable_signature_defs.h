#pragma once

// This should match the 'Name of signer' that appears in the Digital Signatures page of the
// signed executable's file properties dialog.
#define WINDOWS_CERT_SUBJECT_NAME L"Windscribe Limited"

// The Apple Developer Team ID (the subject.OU of the Developer ID Application certificate).
// Runtime code-signing requirement strings pin this rather than the CN (which embeds the organization
// name and would change on a legal-entity rename), and cmake/signing.cmake extracts it as
// DEVELOPMENT_TEAM for codesigning, plist substitution, and entitlements.
#define MACOS_CERT_TEAM_ID "GYZJYS7XUG"

// Codesigning requirement shared by the client-side and helper-side verifiers: a genuine Apple-anchored
// Developer ID chain (marker OIDs) with the leaf pinned to Windscribe's team ID.
#define MACOS_DEVID_REQUIREMENT "anchor apple generic and certificate 1[field.1.2.840.113635.100.6.2.6] and " \
                                "certificate leaf[field.1.2.840.113635.100.6.1.13] and " \
                                "certificate leaf[subject.OU] = \"" MACOS_CERT_TEAM_ID "\""

// SHA-256 (lowercase hex) of the DER public keys of the ML-DSA-87 master keys the Linux helper trusts for in-app
// updates. A master signs subkeys, so CI can change its subkey without a client release; a new master
// must be added here in a release before any package is signed under it.
#define LINUX_UPDATE_MLDSA_MASTER_FINGERPRINTS \
    { "ffc85ce59e17612ee5634b552ee4afb6e947d5246292126b1bb2bdd3f517a3b5" }
