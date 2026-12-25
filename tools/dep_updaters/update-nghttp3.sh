#!/bin/sh
set -ex
# Shell script to update nghttp3 in the source tree to a specific version

BASE_DIR=$(cd "$(dirname "$0")/../.." && pwd)
DEPS_DIR="$BASE_DIR/deps"
[ -z "$NODE" ] && NODE="$BASE_DIR/out/Release/node"
[ -x "$NODE" ] || NODE=$(command -v node)

# shellcheck disable=SC1091
. "$BASE_DIR/tools/dep_updaters/utils.sh"

NGHTTP3_VERSION_H="$DEPS_DIR/ngtcp2/nghttp3/lib/includes/nghttp3/version.h"

CURRENT_VERSION=$(sed -n 's/^#define NGHTTP3_VERSION "\(.*\)"/\1/p' "$NGHTTP3_VERSION_H")

NODE_OUT="$("$NODE" --input-type=module <<'EOF'
import assert from 'node:assert';
const res = await fetch('https://api.github.com/repos/ngtcp2/nghttp3/releases/latest',
  process.env.GITHUB_TOKEN && {
    headers: {
      "Authorization": `Bearer ${process.env.GITHUB_TOKEN}`
    },
  });
if (!res.ok) throw new Error(`FetchError: ${res.status} ${res.statusText}`, { cause: res });
const { tag_name, assets } = await res.json();
const { browser_download_url, digest } = assets.find(({ name }) => name.endsWith('.tar.xz'));
const { browser_download_url: asc_url } = assets.find(({ name }) => name.endsWith('.tar.xz.asc'));
assert.match(digest, /^sha256:/);
console.log(tag_name.replace(/^v/, ''));
console.log(browser_download_url);
console.log(digest.slice('sha256:'.length));
console.log(asc_url);
EOF
)"
{
  IFS= read -r NEW_VERSION
  IFS= read -r TARBALL_URL
  IFS= read -r TARBALL_SHA256
  IFS= read -r ASC_URL
} <<EOF
$NODE_OUT
EOF

# This function exit with 0 if new version and current version are the same
compare_dependency_version "nghttp3" "$NEW_VERSION" "$CURRENT_VERSION"

WORKSPACE=$(mktemp -d 2> /dev/null || mktemp -d -t 'tmp')

cleanup () {
  EXIT_CODE=$?
  rm -rf "$WORKSPACE"
  exit $EXIT_CODE
}

trap cleanup INT TERM EXIT

NGHTTP3_TARBALL="$WORKSPACE/out.tar.xz"

echo "Fetching nghttp3 source archive..."
curl -fsSLo "$NGHTTP3_TARBALL" "$TARBALL_URL"
log_and_verify_sha256sum "nghttp3" "$NGHTTP3_TARBALL" "$TARBALL_SHA256  $NGHTTP3_TARBALL"

echo "Verifying PGP signature..."
curl -fsSL "$ASC_URL" \
| gpgv --keyring "$BASE_DIR/tools/dep_updaters/nghttp.kbx" - "$NGHTTP3_TARBALL"

echo "Unpacking archive..."
tar -C "$WORKSPACE" -xJf "$NGHTTP3_TARBALL"
STAGING_DIR="$(find "$WORKSPACE" -mindepth 1 -maxdepth 1 -type d -print -quit)"

(
  cd "$STAGING_DIR"
  autoreconf -i
  ./configure --prefix="$PWD/build" --enable-lib-only
)

replace_dir "$DEPS_DIR/ngtcp2/nghttp3/lib" "$STAGING_DIR/lib"

# Update the version number on maintaining-dependencies.md
# and print the new version as the last line of the script as we need
# to add it to $GITHUB_ENV variable
finalize_version_update "nghttp3" "$NEW_VERSION"
