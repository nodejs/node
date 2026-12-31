#!/bin/sh
set -e
# Shell script to update igname in the source tree to the most recent version.
# igname has no releases yet, so the latest commit on the main branch is used.

BASE_DIR=$(cd "$(dirname "$0")/../.." && pwd)
DEPS_DIR="$BASE_DIR/deps"
[ -z "$NODE" ] && NODE="$BASE_DIR/out/Release/node"
[ -x "$NODE" ] || NODE=$(command -v node)

# shellcheck disable=SC1091
. "$BASE_DIR/tools/dep_updaters/utils.sh"

VERSION_H="$BASE_DIR/deps/igname/include/igname/igname.hpp"
CURRENT_MAJOR_VERSION=$(sed -n 's/^#define IGNAME_VERSION_MAJOR //p' "$VERSION_H")
CURRENT_MINOR_VERSION=$(sed -n 's/^#define IGNAME_VERSION_MINOR //p' "$VERSION_H")
CURRENT_PATCH_VERSION=$(sed -n 's/^#define IGNAME_VERSION_PATCH //p' "$VERSION_H")
CURRENT_VERSION="$CURRENT_MAJOR_VERSION.$CURRENT_MINOR_VERSION.$CURRENT_PATCH_VERSION"

NODE_OUT="$("$NODE" --input-type=module <<'EOF'
import assert from 'node:assert';
const res = await fetch('https://api.github.com/repos/nodejs/igname/releases/latest',
  process.env.GITHUB_TOKEN && {
    headers: {
      "Authorization": `Bearer ${process.env.GITHUB_TOKEN}`
    },
  });
if (!res.ok) throw new Error(`FetchError: ${res.status} ${res.statusText}`, { cause: res });
const { tag_name, assets } = await res.json();
const { browser_download_url, digest } = assets.find(({ name }) => name.includes('header-only'));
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

compare_dependency_version "igname" "$NEW_VERSION" "$CURRENT_VERSION"

echo "Making temporary workspace..."

WORKSPACE=$(mktemp -d 2> /dev/null || mktemp -d -t 'tmp')

cleanup () {
  EXIT_CODE=$?
  [ -d "$WORKSPACE" ] && rm -rf "$WORKSPACE"
  exit $EXIT_CODE
}

trap cleanup INT TERM EXIT

cd "$WORKSPACE"

echo "Fetching igname source archive..."
IGNAME_TARBALL="$WORKSPACE/out.tgz"
curl -fsSLo "$IGNAME_TARBALL" "$TARBALL_URL"
log_and_verify_sha256sum "igname" "$IGNAME_TARBALL" "$TARBALL_SHA256  $IGNAME_TARBALL"

tar -xzf "$IGNAME_TARBALL" -C "$WORKSPACE"
STAGING_DIR="$(find "$WORKSPACE" -mindepth 1 -maxdepth 1 -type d -print -quit)"

cp "$DEPS_DIR/igname/"*.gn* "$STAGING_DIR/."
replace_dir "$DEPS_DIR/igname" "$STAGING_DIR"

# Update the version number on maintaining-dependencies.md
# and print the new version as the last line of the script as we need
# to add it to $GITHUB_ENV variable
finalize_version_update "igname" "$NEW_VERSION"
