#!/bin/bash
# Keys for the ML-DSA-87 signature the Linux helper checks on in-app updates.
#   master <dir>                      passphrase-protected master key, kept offline
#   subkey <master.pem> <dir> [days]  CI signing subkey (no passphrase) and its signed-subkey file
#   fingerprint <master.pem>          value for LINUX_UPDATE_MLDSA_MASTER_FINGERPRINTS
# The master passphrase is prompted on a terminal, or read as one line from stdin otherwise.

set -euo pipefail

. "$(dirname "$0")/linux-update-mldsa-common.sh"

usage() {
    echo "usage: $0 master <dir> | subkey <master.pem> <dir> [days] | fingerprint <master.pem>" >&2
    exit 1
}

read_passphrase() {
    if [ -t 0 ]; then
        read -r -s -p "$1" pass
        echo >&2
    else
        read -r pass
    fi
}

O=$(find_mldsa_openssl)
umask 077
pass=""

case "${1:-}" in
    master)
        [ $# -eq 2 ] || usage
        [ -e "$2/master-private.pem" ] && { echo "$2/master-private.pem already exists" >&2; exit 1; }
        mkdir -p "$2"
        read_passphrase "New master key passphrase: "
        [ -n "$pass" ] || { echo "empty passphrase" >&2; exit 1; }
        "$O" genpkey -algorithm ML-DSA-87 | "$O" pkcs8 -topk8 -v2 aes-256-cbc -v2prf hmacWithSHA512 -iter 1000000 \
            -passout fd:3 -out "$2/master-private.pem" 3< <(printf '%s\n' "$pass")
        echo "Created $2/master-private.pem"
        ;;
    subkey)
        [ $# -eq 3 ] || [ $# -eq 4 ] || usage
        master="$2"
        dir="$3"
        days="${4:-730}"
        [[ $days =~ ^[1-9][0-9]{0,4}$ ]] || usage
        [ -e "$dir/subkey-private.pem" ] && { echo "$dir/subkey-private.pem already exists" >&2; exit 1; }
        mkdir -p "$dir"
        read_passphrase "Master key passphrase: "
        tmp=$(mktemp -d)
        trap 'rm -rf "$tmp"' EXIT
        "$O" pkey -passin fd:3 -in "$master" -pubout -outform DER -out "$tmp/master.der" 3< <(printf '%s\n' "$pass")
        "$O" genpkey -algorithm ML-DSA-87 -out "$dir/subkey-private.pem"
        "$O" pkey -in "$dir/subkey-private.pem" -pubout -outform DER -out "$tmp/subkey.der"
        masterB64=$("$O" base64 -A -in "$tmp/master.der")
        subkeyB64=$("$O" base64 -A -in "$tmp/subkey.der")
        expires=$(( $(date +%s) + days * 86400 ))
        subkey_message "$subkeyB64" "$expires" > "$tmp/message"
        "$O" pkeyutl -sign -rawin -passin fd:3 -inkey "$master" -in "$tmp/message" -out "$tmp/signature" 3< <(printf '%s\n' "$pass")
        "$O" pkeyutl -verify -rawin -pubin -keyform DER -inkey "$tmp/master.der" -in "$tmp/message" \
            -sigfile "$tmp/signature" >/dev/null
        subkeySignatureB64=$("$O" base64 -A -in "$tmp/signature")
        {
            printf 'master-key %s\n' "$masterB64"
            printf 'subkey %s\n' "$subkeyB64"
            printf 'subkey-expires %s\n' "$expires"
            printf 'subkey-signature %s\n' "$subkeySignatureB64"
        } > "$dir/signed-subkey"
        chmod 644 "$dir/signed-subkey"
        echo "Created $dir/subkey-private.pem and $dir/signed-subkey, valid until $(date -u -r "$expires" 2>/dev/null \
            || date -u -d "@$expires")"
        ;;
    fingerprint)
        [ $# -eq 2 ] || usage
        read_passphrase "Master key passphrase: "
        # Hashing a file, not a pipe, so a wrong passphrase prints no fingerprint.
        der=$(mktemp)
        trap 'rm -f "$der"' EXIT
        "$O" pkey -passin fd:3 -in "$2" -pubout -outform DER -out "$der" 3< <(printf '%s\n' "$pass")
        "$O" dgst -sha256 -r "$der" | cut -d' ' -f1
        ;;
    *)
        usage
        ;;
esac
