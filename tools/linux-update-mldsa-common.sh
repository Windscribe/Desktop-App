# Shared by the Linux update ML-DSA scripts; sourced, not run.

# A distribution's openssl.cnf can hold options only its own OpenSSL knows (Fedora's crypto policies), and the vcpkg
# OpenSSL then refuses to start; signing needs no config.
export OPENSSL_CONF=/dev/null

# The vcpkg OpenSSL is tried first because CI build images ship a system OpenSSL too old for ML-DSA.
find_mldsa_openssl() {
    local candidates=()
    if [ -n "${VCPKG_ROOT:-}" ]; then
        local c
        for c in "$VCPKG_ROOT"/installed-*/*/tools/openssl/openssl; do
            [ -x "$c" ] && candidates+=("$c")
        done
    fi
    if command -v openssl >/dev/null; then
        candidates+=("$(command -v openssl)")
    fi
    local o
    for o in "${candidates[@]}"; do
        if [[ $("$o" list -signature-algorithms 2>/dev/null) == *ML-DSA-87* ]]; then
            printf '%s\n' "$o"
            return 0
        fi
    done
    echo "no OpenSSL with ML-DSA-87 found (set VCPKG_ROOT for the vcpkg OpenSSL)" >&2
    return 1
}

# The helper rebuilds these exact bytes from the signature file, so they must not change.
subkey_message() {
    printf 'windscribe-linux-update-subkey-v1\nsubkey %s\nsubkey-expires %s\n' "$1" "$2"
}

package_message() {
    printf 'windscribe-linux-update-package-v1\nversion %s\nsha512 %s\n' "$1" "$2"
}
