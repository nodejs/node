#!/bin/sh
set -ex
# Shell script to update uvwasi in the source tree to a specific version

BASE_DIR=$(cd "$(dirname "$0")/../.." && pwd)
DEPS_DIR="$BASE_DIR/deps"

[ -z "$NODE" ] && NODE="$BASE_DIR/out/Release/node"
[ -x "$NODE" ] || NODE=$(command -v node)

# shellcheck disable=SC1091
. "$BASE_DIR/tools/dep_updaters/utils.sh"

CURRENT_MAJOR_VERSION=$(sed -nE 's/^#define UVWASI_VERSION_MAJOR +([0-9]+).*$/\1/p' "$DEPS_DIR/uvwasi/include/uvwasi.h")
CURRENT_MINOR_VERSION=$(sed -nE 's/^#define UVWASI_VERSION_MINOR +([0-9]+).*$/\1/p' "$DEPS_DIR/uvwasi/include/uvwasi.h")
CURRENT_PATCH_VERSION=$(sed -nE 's/^#define UVWASI_VERSION_PATCH +([0-9]+).*$/\1/p' "$DEPS_DIR/uvwasi/include/uvwasi.h")
CURRENT_VERSION="$CURRENT_MAJOR_VERSION.$CURRENT_MINOR_VERSION.$CURRENT_PATCH_VERSION"

NODE_OUT="$("$NODE" --input-type=module <<'EOF'
const res = await fetch('https://api.github.com/repos/nodejs/uvwasi/releases/latest',
  process.env.GITHUB_TOKEN && {
    headers: {
      "Authorization": `Bearer ${process.env.GITHUB_TOKEN}`
    },
  });
if (!res.ok) throw new Error(`FetchError: ${res.status} ${res.statusText}`, { cause: res });
const { tag_name, tarball_url } = await res.json();
console.log(tag_name.replace(/^v/, ''));
console.log(tarball_url);
EOF
)"
{
  IFS= read -r NEW_VERSION
  IFS= read -r TARBALL_URL
} <<EOF
$NODE_OUT
EOF

# This function exit with 0 if new version and current version are the same
compare_dependency_version "uvwasi" "$NEW_VERSION" "$CURRENT_VERSION"

echo "Making temporary workspace"

WORKSPACE=$(mktemp -d 2> /dev/null || mktemp -d -t 'tmp')
UVWASI_TARBALL="$WORKSPACE/out.tgz"

cleanup () {
  EXIT_CODE=$?
  rm -rf "$WORKSPACE"
  exit $EXIT_CODE
}

trap cleanup INT TERM EXIT

echo "Fetching UVWASI source archive..."
curl -fsSLo "$UVWASI_TARBALL" "$TARBALL_URL"
log_and_verify_sha256sum "uvwasi" "$UVWASI_TARBALL"

tar -C "$WORKSPACE" -xzf "$UVWASI_TARBALL" --wildcards --no-wildcards-match-slash '*/LICENSE' '*/include' '*/src'
LOCAL_COPY=$(find "$WORKSPACE" -mindepth 1 -maxdepth 1 -type d -print -quit)
for p in LICENSE include src; do
  rm -rf "$DEPS_DIR/uvwasi/$p"
  mv "$LOCAL_COPY/$p" "$DEPS_DIR/uvwasi/."
done

echo "Make sure to update the deps/uvwasi/uvwasi.gyp if any significant changes have occurred upstream"
echo ""

# Update the version number on maintaining-dependencies.md
# and print the new version as the last line of the script as we need
# to add it to $GITHUB_ENV variable
finalize_version_update "uvwasi" "$NEW_VERSION"
