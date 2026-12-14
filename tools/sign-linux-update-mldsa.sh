#!/bin/bash
# Writes <package>.mldsa, the ML-DSA-87 signature the Linux helper checks before installing an in-app update.
# Needs LINUX_UPDATE_MLDSA_KEY (subkey private key file) and LINUX_UPDATE_MLDSA_SIGNED_SUBKEY (its signed-subkey file),
# both made by tools/linux-update-mldsa-keys.sh.

set -euo pipefail

if [ $# -ne 2 ]; then
    echo "usage: $0 <package> <version, e.g. 2.26.8>" >&2
    exit 1
fi
package="$1"
version="$2"

. "$(dirname "$0")/linux-update-mldsa-common.sh"

if ! printf '%s' "$version" | grep -qE '^(0|[1-9][0-9]{0,8})\.(0|[1-9][0-9]{0,8})\.(0|[1-9][0-9]{0,8})$'; then
    echo "$0: version must be MAJOR.MINOR.BUILD (got: $version)" >&2
    exit 1
fi
for v in LINUX_UPDATE_MLDSA_KEY LINUX_UPDATE_MLDSA_SIGNED_SUBKEY; do
    if [ -z "${!v:-}" ] || [ ! -f "${!v}" ]; then
        echo "$0: $v must name an existing file" >&2
        exit 1
    fi
done
[ -f "$package" ] || { echo "$0: $package not found" >&2; exit 1; }

O=$(find_mldsa_openssl)
signedSubkey="$LINUX_UPDATE_MLDSA_SIGNED_SUBKEY"
if [ "$(awk 'END{print NR}' "$signedSubkey")" -ne 4 ]; then
    echo "$0: $signedSubkey is not a signed-subkey file" >&2
    exit 1
fi
masterB64=$(sed -n 's/^master-key //p' "$signedSubkey")
subkeyB64=$(sed -n 's/^subkey //p' "$signedSubkey")
expires=$(sed -n 's/^subkey-expires //p' "$signedSubkey")
subkeySignatureB64=$(sed -n 's/^subkey-signature //p' "$signedSubkey")
# A package signed with an expired subkey would be refused by every client.
if ! [[ $expires =~ ^[1-9][0-9]{0,11}$ ]] || [ "$expires" -le "$(date +%s)" ]; then
    echo "$0: the subkey in $signedSubkey has expired or has no valid expiry" >&2
    exit 1
fi

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
# Clients refuse a signed-subkey file whose master key they don't trust, so catch it before publishing.
printf '%s' "$masterB64" | "$O" base64 -d -A > "$tmp/master.der"
printf '%s' "$subkeySignatureB64" | "$O" base64 -d -A > "$tmp/subkey-signature"
subkey_message "$subkeyB64" "$expires" > "$tmp/subkey-message"
"$O" pkeyutl -verify -rawin -pubin -keyform DER -inkey "$tmp/master.der" -in "$tmp/subkey-message" \
    -sigfile "$tmp/subkey-signature" >/dev/null
fingerprint=$("$O" dgst -sha256 -r "$tmp/master.der" | cut -d' ' -f1)
for defs in "$(dirname "$0")"/../src/{client/client-common,common}/utils/executable_signature/executable_signature_defs.h; do
    [ -f "$defs" ] && break
done
trusted=$(sed -n '/LINUX_UPDATE_MLDSA_MASTER_FINGERPRINTS/,/}/p' "$defs")
if [[ $trusted != *"\"$fingerprint\""* ]]; then
    echo "$0: the master key in $signedSubkey is not in LINUX_UPDATE_MLDSA_MASTER_FINGERPRINTS" >&2
    exit 1
fi
sha512=$("$O" dgst -sha512 -r "$package" | cut -d' ' -f1)
package_message "$version" "$sha512" > "$tmp/message"
"$O" pkeyutl -sign -rawin -inkey "$LINUX_UPDATE_MLDSA_KEY" -in "$tmp/message" -out "$tmp/signature"
printf '%s' "$subkeyB64" | "$O" base64 -d -A > "$tmp/subkey.der"
# Catches a key that does not match the signed-subkey file before the package is published.
"$O" pkeyutl -verify -rawin -pubin -keyform DER -inkey "$tmp/subkey.der" -in "$tmp/message" \
    -sigfile "$tmp/signature" >/dev/null
signatureB64=$("$O" base64 -A -in "$tmp/signature")

{
    printf 'windscribe-linux-update-signature-v1\n'
    printf 'master-key %s\nsubkey %s\nsubkey-expires %s\nsubkey-signature %s\n' \
        "$masterB64" "$subkeyB64" "$expires" "$subkeySignatureB64"
    printf 'version %s\n' "$version"
    printf 'sha512 %s\n' "$sha512"
    printf 'signature %s\n' "$signatureB64"
} > "$package.mldsa.tmp"
mv -f "$package.mldsa.tmp" "$package.mldsa"
echo "[sign-linux-update-mldsa] $package.mldsa"
