#!/bin/sh
set -eu

OS="$(uname -s)"
ARCH="$(uname -m)"
if [ "$OS" != "Linux" ] || [ "$ARCH" != "x86_64" ]; then
    echo "error: byteverity/fpstream evaluation binary currently supports Linux x86_64 (x86-64-v3) only; detected ${OS}/${ARCH}" >&2
    exit 1
fi

for tool in cc curl openssl sha256sum tar; do
    if ! command -v "$tool" >/dev/null 2>&1; then
        echo "error: required build dependency '$tool' not found in PATH" >&2
        exit 1
    fi
done

REL="https://github.com/byteverity/byteverity-benchmarks/releases/download/stream-search-v2.0"
TAR="byteverity-stream-search-v2.0-linux-x86_64.tar.gz"
ARCHIVE_SHA256="0a124c52194151af2a8a8b74a9dac2c8724eaab5b1fcdec4d1d4532080381abe"
PUBKEY_SHA256="c274ef1051cdc5d064141672b4ef4426682c85453bf68e7ee55aa07c210237a5"

TMP_DIR="$(mktemp -d)"
trap 'rm -rf "$TMP_DIR"' EXIT

curl -fsSL "${REL}/${TAR}" -o "${TMP_DIR}/${TAR}"
curl -fsSL "${REL}/${TAR}.sig" -o "${TMP_DIR}/${TAR}.sig"
curl -fsSL "${REL}/BYTEVERITY_RELEASE_PUBKEY.pem" -o "${TMP_DIR}/BYTEVERITY_RELEASE_PUBKEY.pem"

(
    cd "$TMP_DIR"
    printf '%s  %s\n' "$ARCHIVE_SHA256" "$TAR" | sha256sum -c -
    printf '%s  %s\n' "$PUBKEY_SHA256" "BYTEVERITY_RELEASE_PUBKEY.pem" | sha256sum -c -
    openssl pkeyutl -verify \
        -pubin \
        -inkey BYTEVERITY_RELEASE_PUBKEY.pem \
        -rawin \
        -in "$TAR" \
        -sigfile "${TAR}.sig"
)

rm -rf ./sdk
mkdir -p ./sdk
tar -xzf "${TMP_DIR}/${TAR}" -C ./sdk --strip-components=1

cc -O3 -std=c99 -Wall -Wextra -Werror -I./sdk/include main.c \
    -L./sdk/lib -lfp_stream_v3 \
    -Wl,-rpath,'$ORIGIN/sdk/lib' \
    -o ./rebar-fpstream
