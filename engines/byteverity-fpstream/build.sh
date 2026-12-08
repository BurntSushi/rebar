#!/bin/sh
set -eu

REL="https://github.com/byteverity/byteverity-benchmarks/releases/download/stream-search-v2.0"
TAR="byteverity-stream-search-v2.0-linux-x86_64.tar.gz"
TMP_DIR="$(mktemp -d)"
trap 'rm -rf "$TMP_DIR"' EXIT

curl -fsSL "${REL}/${TAR}" -o "${TMP_DIR}/${TAR}"
curl -fsSL "${REL}/${TAR}.sha256" -o "${TMP_DIR}/${TAR}.sha256"
curl -fsSL "${REL}/${TAR}.sig" -o "${TMP_DIR}/${TAR}.sig"
curl -fsSL "${REL}/BYTEVERITY_RELEASE_PUBKEY.pem" -o "${TMP_DIR}/BYTEVERITY_RELEASE_PUBKEY.pem"

(cd "$TMP_DIR" && sha256sum -c "${TAR}.sha256")
if command -v openssl >/dev/null 2>&1; then
    openssl pkeyutl -verify -pubin -inkey "${TMP_DIR}/BYTEVERITY_RELEASE_PUBKEY.pem" \
        -rawin -in "${TMP_DIR}/${TAR}" -sigfile "${TMP_DIR}/${TAR}.sig"
fi

rm -rf ./sdk
mkdir -p ./sdk
tar -xzf "${TMP_DIR}/${TAR}" -C ./sdk --strip-components=1

cc -O3 -Wall -Wextra -I./sdk/include main.c \
    -L./sdk/lib -lfp_stream_v3 -lpthread \
    -Wl,-rpath,'$ORIGIN/sdk/lib' \
    -o ./rebar-fpstream
