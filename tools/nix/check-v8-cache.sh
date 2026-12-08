#!/bin/sh
# Source from the root of a Node.js checkout or unpacked source tarball.
V8_DRV=$(nix-instantiate -E '(import ./tools/nix/ci-shell.nix {}).v8Derivation')
V8_STORE_PATH=$(nix-store -q --outputs "$V8_DRV")

v8_cache_status() {
  curl -ISsw "%{http_code}" "$@" -o /dev/null \
    "https://nodejs.cachix.org/$(basename "${V8_STORE_PATH%-v8-*}").narinfo"
}
