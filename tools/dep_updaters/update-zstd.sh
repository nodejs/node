#!/bin/sh
set -ex
# Shell script to update zstd in the source tree to a specific version

BASE_DIR=$(cd "$(dirname "$0")/../.." && pwd)
DEPS_DIR="$BASE_DIR/deps"

[ -z "$NODE" ] && NODE="$BASE_DIR/out/Release/node"
[ -x "$NODE" ] || NODE=$(command -v node)

# shellcheck disable=SC1091
. "$BASE_DIR/tools/dep_updaters/utils.sh"

CURRENT_MAJOR_VERSION=$(sed -nE 's/^#define ZSTD_VERSION_MAJOR +([0-9]+).*$/\1/p' "$DEPS_DIR/zstd/lib/zstd.h")
CURRENT_MINOR_VERSION=$(sed -nE 's/^#define ZSTD_VERSION_MINOR +([0-9]+).*$/\1/p' "$DEPS_DIR/zstd/lib/zstd.h")
CURRENT_PATCH_VERSION=$(sed -nE 's/^#define ZSTD_VERSION_RELEASE +([0-9]+).*$/\1/p' "$DEPS_DIR/zstd/lib/zstd.h")
CURRENT_VERSION="$CURRENT_MAJOR_VERSION.$CURRENT_MINOR_VERSION.$CURRENT_PATCH_VERSION"

NODE_OUT="$("$NODE" --input-type=module <<'EOF'
import assert from 'node:assert';
const res = await fetch('https://api.github.com/repos/facebook/zstd/releases/latest',
  process.env.GITHUB_TOKEN && {
    headers: {
      "Authorization": `Bearer ${process.env.GITHUB_TOKEN}`
    },
  });
if (!res.ok) throw new Error(`FetchError: ${res.status} ${res.statusText}`, { cause: res });
const { tag_name, assets } = await res.json();
const { browser_download_url, digest } = assets.find(({ name }) => name.endsWith('.tar.gz'));
assert.match(digest, /^sha256:/);
console.log(tag_name.replace(/^v/, ''));
console.log(browser_download_url);
console.log(digest.slice('sha256:'.length));
EOF
)"
{
  IFS= read -r NEW_VERSION
  IFS= read -r TARBALL_URL
  IFS= read -r TARBALL_SHA256
} <<EOF
$NODE_OUT
EOF

# This function exit with 0 if new version and current version are the same
compare_dependency_version "zstd" "$NEW_VERSION" "$CURRENT_VERSION"

echo "Making temporary workspace"

WORKSPACE=$(mktemp -d 2> /dev/null || mktemp -d -t 'tmp')
ZSTD_TARBALL="$WORKSPACE/out.tgz"

cleanup () {
  EXIT_CODE=$?
  rm -rf "$WORKSPACE"
  exit $EXIT_CODE
}

trap cleanup INT TERM EXIT

echo "Fetching zstd source archive"
curl -fsSLo "$ZSTD_TARBALL" "$TARBALL_URL"
log_and_verify_sha256sum "zstd" "$ZSTD_TARBALL" "$TARBALL_SHA256  $ZSTD_TARBALL"

tar -C "$WORKSPACE" -xzf "$ZSTD_TARBALL" --wildcards --no-wildcards-match-slash '*/LICENSE' '*/lib'
LOCAL_COPY=$(find "$WORKSPACE" -mindepth 1 -maxdepth 1 -type d -print -quit)
for p in LICENSE lib; do
  rm -rf "$DEPS_DIR/zstd/$p"
  mv "$LOCAL_COPY/$p" "$DEPS_DIR/zstd/."
done

# Update the version number on maintaining-dependencies.md
# and print the new version as the last line of the script as we need
# to add it to $GITHUB_ENV variable
finalize_version_update "zstd" "$NEW_VERSION"
