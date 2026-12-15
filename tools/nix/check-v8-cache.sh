#!/bin/sh
set -eux

V8_DRV=$(cd "$(dirname "$0")" && nix-instantiate -E '(import ./ci-shell.nix {}).v8Derivation')
V8_STORE_PATH=$(nix-store -q --outputs "$V8_DRV")
name=$(basename "$V8_STORE_PATH")
status=$(curl -sS -I -o /dev/null -w '%{http_code}' "https://nodejs.cachix.org/${name%%-*}.narinfo") || status="curl exit $?"

cached=false
case "$status" in
  200) cached=true ;;
  404) ;;
  *) echo "V8 cache lookup failed ($status), treating it as a cache miss" >&2 ;;
esac
echo "V8_DRV=$V8_DRV"
echo "cached=$cached"
