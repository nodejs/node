#!/bin/sh
set -ex
# Shell script to update nghttp2 in the source tree to specific version

BASE_DIR=$(cd "$(dirname "$0")/../.." && pwd)
DEPS_DIR="$BASE_DIR/deps"

[ -z "$NODE" ] && NODE="$BASE_DIR/out/Release/node"
[ -x "$NODE" ] || NODE=$(command -v node)

# shellcheck disable=SC1091
. "$BASE_DIR/tools/dep_updaters/utils.sh"

CURRENT_VERSION=$(sed -n 's/^#define NGHTTP2_VERSION "\(.*\)"/\1/p' "$DEPS_DIR/nghttp2/lib/includes/nghttp2/nghttp2ver.h")

NODE_OUT="$("$NODE" --input-type=module <<'EOF'
import assert from 'node:assert';
const res = await fetch('https://api.github.com/repos/nghttp2/nghttp2/releases/latest',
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
compare_dependency_version "nghttp2" "$NEW_VERSION" "$CURRENT_VERSION"

echo "Making temporary workspace"

WORKSPACE=$(mktemp -d 2> /dev/null || mktemp -d -t 'tmp')

cleanup () {
  EXIT_CODE=$?
  rm -rf "$WORKSPACE"
  exit $EXIT_CODE
}

trap cleanup INT TERM EXIT

NGHTTP2_TARBALL="$WORKSPACE/out.tar.xz"

echo "Fetching nghttp2 source archive"
curl -fsSLo "$NGHTTP2_TARBALL" "$TARBALL_URL"
log_and_verify_sha256sum "nghttp2" "$NGHTTP2_TARBALL" "$TARBALL_SHA256  $NGHTTP2_TARBALL"

echo "Verifying PGP signature"
curl -fsSL "$ASC_URL" \
| gpgv --keyring "$BASE_DIR/tools/dep_updaters/nghttp.kbx" - "$NGHTTP2_TARBALL"

echo "Unpacking archive (keeping only lib/ and COPYING)"
tar -C "$WORKSPACE" -xJf "$NGHTTP2_TARBALL" --wildcards --no-wildcards-match-slash '*/lib' '*/COPYING'
STAGING_DIR="$(find "$WORKSPACE" -mindepth 1 -maxdepth 1 -type d -print -quit)"

# Refs: https://github.com/nodejs/node/issues/45572
echo "Copying config.h file"
cp "$DEPS_DIR/nghttp2/lib/includes/config.h" "$STAGING_DIR/lib/includes"

echo "Copying existing gyp files"
cp "$DEPS_DIR/nghttp2/nghttp2.gyp" "$STAGING_DIR"

echo "Copying existing GN files"
cp "$DEPS_DIR/nghttp2/"*.gn "$DEPS_DIR/nghttp2/"*.gni "$STAGING_DIR"

echo "Replacing existing nghttp2"
replace_dir "$DEPS_DIR/nghttp2" "$STAGING_DIR"

# Update the version number on maintaining-dependencies.md
# and print the new version as the last line of the script as we need
# to add it to $GITHUB_ENV variable
finalize_version_update "nghttp2" "$NEW_VERSION"
