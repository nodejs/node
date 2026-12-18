#!/bin/sh
set -ex
# Shell script to update brotli in the source tree to a specific version

BASE_DIR=$(cd "$(dirname "$0")/../.." && pwd)
DEPS_DIR="$BASE_DIR/deps"

[ -z "$NODE" ] && NODE="$BASE_DIR/out/Release/node"
[ -x "$NODE" ] || NODE=$(command -v node)

# shellcheck disable=SC1091
. "$BASE_DIR/tools/dep_updaters/utils.sh"

VERSION_H="$DEPS_DIR/brotli/c/common/version.h"
CURRENT_MAJOR_VERSION=$(sed -n 's/^#define BROTLI_VERSION_MAJOR //p' "$VERSION_H")
CURRENT_MINOR_VERSION=$(sed -n 's/^#define BROTLI_VERSION_MINOR //p' "$VERSION_H")
CURRENT_PATCH_VERSION=$(sed -n 's/^#define BROTLI_VERSION_PATCH //p' "$VERSION_H")
CURRENT_VERSION="$CURRENT_MAJOR_VERSION.$CURRENT_MINOR_VERSION.$CURRENT_PATCH_VERSION"

NEW_VERSION="$("$NODE" --input-type=module <<'EOF'
const res = await fetch('https://api.github.com/repos/google/brotli/releases/latest',
  process.env.GITHUB_TOKEN && {
    headers: {
      "Authorization": `Bearer ${process.env.GITHUB_TOKEN}`
    },
  });
if (!res.ok) throw new Error(`FetchError: ${res.status} ${res.statusText}`, { cause: res });
const { tag_name } = await res.json();
console.log(tag_name.replace(/^v/, ''));
EOF
)"

# This function exit with 0 if new version and current version are the same
compare_dependency_version "brotli" "$NEW_VERSION" "$CURRENT_VERSION"

echo "Making temporary workspace"

WORKSPACE=$(mktemp -d 2> /dev/null || mktemp -d -t 'tmp')

cleanup () {
  EXIT_CODE=$?
  rm -rf "$WORKSPACE"
  exit $EXIT_CODE
}

trap cleanup INT TERM EXIT

BROTLI_TARBALL="$WORKSPACE/out.tgz"

echo "Fetching brotli source archive"
curl -fsSLo "$BROTLI_TARBALL" "https://github.com/google/brotli/archive/v$NEW_VERSION.tar.gz"
log_and_verify_sha256sum "brotli" "$BROTLI_TARBALL"

FILES_TO_COPY="LICENSE c"
(
  set --
  for p in $FILES_TO_COPY; do
    set -- "$@" "*/$p"
  done
  tar -C "$WORKSPACE" -xzf "$BROTLI_TARBALL" --wildcards --no-wildcards-match-slash "$@"
)
LOCAL_COPY="$(find "$WORKSPACE" -mindepth 1 -maxdepth 1 -type d -print -quit)"
for p in $FILES_TO_COPY; do
  replace_dir "$DEPS_DIR/brotli/$p" "$LOCAL_COPY/$p"
done

# Update the version number on maintaining-dependencies.md
# and print the new version as the last line of the script as we need
# to add it to $GITHUB_ENV variable
finalize_version_update "brotli" "$NEW_VERSION"
