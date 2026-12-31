#!/bin/sh
set -ex
# Shell script to update pomodoro in the source tree to a specific version

BASE_DIR=$(cd "$(dirname "$0")/../.." && pwd)
DEPS_DIR="$BASE_DIR/deps"
[ -z "$NODE" ] && NODE="$BASE_DIR/out/Release/node"
[ -x "$NODE" ] || NODE=$(command -v node)

# shellcheck disable=SC1091
. "$BASE_DIR/tools/dep_updaters/utils.sh"

CURRENT_VERSION=$(sed -nE 's/^#define POMODORO_VERSION_(MAJOR|MINOR|PATCH) +([0-9]+)$/\2/p' "$DEPS_DIR/pomodoro/include/pomodoro/pomodoro.hpp" | paste -sd.)
NODE_OUT="$("$NODE" --input-type=module <<'EOF'
const res = await fetch('https://api.github.com/repos/jasnell/pomodoro/releases/latest');
if (!res.ok) throw new Error(`FetchError: ${res.status} ${res.statusText}`, { cause: res });
const { tag_name, tarball_url } = await res.json();
console.log(tag_name.replace(/^v/, ''));
console.log(tarball_url);
EOF
)"
{
  IFS= read -r NEW_VERSION
  IFS= read -r UPSTREAM_TARBALL_URL
} <<EOF
$NODE_OUT
EOF

compare_dependency_version "Pomodoro" "$NEW_VERSION" "$CURRENT_VERSION"

echo "Making temporary workspace..."

WORKSPACE=$(mktemp -d 2> /dev/null || mktemp -d -t 'tmp')

cleanup () {
  EXIT_CODE=$?
  [ -d "$WORKSPACE" ] && rm -rf "$WORKSPACE"
  exit $EXIT_CODE
}

trap cleanup INT TERM EXIT

LOCAL_TARBALL="$WORKSPACE/out.tgz"

echo "Fetching Pomodoro source archive..."
curl -fsSLo "$LOCAL_TARBALL" "$UPSTREAM_TARBALL_URL"
log_and_verify_sha256sum "pomodoro" "$LOCAL_TARBALL"

tar -C "$WORKSPACE" -xzf "$LOCAL_TARBALL" --wildcards '*/LICENSE' '*/include' '*/pomodoro.gyp'
STAGING_DIR="$(find "$WORKSPACE" -mindepth 1 -maxdepth 1 -type d -print -quit)"

replace_dir "$DEPS_DIR/pomodoro" "$STAGING_DIR"

# Update the version number on maintaining-dependencies.md
# and print the new version as the last line of the script as we need
# to add it to $GITHUB_ENV variable
finalize_version_update "pomodoro" "$NEW_VERSION"
