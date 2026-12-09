#!/bin/sh
set -ex
# Shell script to update pomodoro in the source tree to a specific version

BASE_DIR=$(cd "$(dirname "$0")/../.." && pwd)
DEPS_DIR="$BASE_DIR/deps"
[ -z "$NODE" ] && NODE="$BASE_DIR/out/Release/node"
[ -x "$NODE" ] || NODE=$(command -v node)

# shellcheck disable=SC1091
. "$BASE_DIR/tools/dep_updaters/utils.sh"

NEW_VERSION="$("$NODE" --input-type=module <<'EOF'
const res = await fetch('https://api.github.com/repos/jasnell/pomodoro/releases/latest');
if (!res.ok) throw new Error(`FetchError: ${res.status} ${res.statusText}`, { cause: res });
const { tag_name } = await res.json();
console.log(tag_name.replace('v', ''));
EOF
)"
CURRENT_VERSION=$(sed -n 's/^#define POMODORO_VERSION_\(MAJOR|MINOR|PATCH\) \([0-9]*\)$/\2/p' "$DEPS_DIR/pomodoro/include/pomodoro/pomodoro.hpp" | paste -sd.)

if [ "$NEW_VERSION" = "$CURRENT_VERSION" ]; then
  echo "Skipped because Pomodoro is on the latest version."
  exit 0
fi

echo "Making temporary workspace..."

WORKSPACE=$(mktemp -d 2> /dev/null || mktemp -d -t 'tmp')

cleanup () {
  EXIT_CODE=$?
  [ -d "$WORKSPACE" ] && rm -rf "$WORKSPACE"
  exit $EXIT_CODE
}

trap cleanup INT TERM EXIT

UPSTREAM_REF="v$NEW_VERSION"
UPSTREAM_TARBALL="$WORKSPACE/$NEW_VERSION.tar.gz"

echo "Fetching Pomodoro source archive..."
curl -sL -o "$UPSTREAM_TARBALL" "https://github.com/jasnell/pomodoro/archive/refs/tags/$UPSTREAM_REF.tar.gz"
log_and_verify_sha256sum "pomodoro" "$UPSTREAM_TARBALL"
tar -C "$WORKSPACE" -xzf "$UPSTREAM_TARBALL"
rm -rf "$DEPS_DIR/pomodoro"
mkdir "$DEPS_DIR/pomodoro"
mv "$WORKSPACE/"*/include "$DEPS_DIR/pomodoro"
mv "$WORKSPACE/"*/LICENSE "$DEPS_DIR/pomodoro"
mv "$WORKSPACE/"*/pomodoro.gyp "$DEPS_DIR/pomodoro"

# Update the version number on maintaining-dependencies.md
# and print the new version as the last line of the script as we need
# to add it to $GITHUB_ENV variable
finalize_version_update "pomodoro" "$NEW_VERSION"
