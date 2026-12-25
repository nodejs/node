#!/bin/sh

# Shell script to update undici in the source tree to the latest release.

# This script must be in the tools directory when it runs because it uses the
# script source file path to determine directories to work in.

set -ex

BASE_DIR=$(cd "$(dirname "$0")/../.." && pwd)
DEPS_DIR="$BASE_DIR/deps"
[ -z "$NODE" ] && NODE="$BASE_DIR/out/Release/node"
[ -x "$NODE" ] || NODE=$(command -v node)
NPM="$BASE_DIR/deps/npm/bin/npm-cli.js"

# shellcheck disable=SC1091
. "$BASE_DIR/tools/dep_updaters/utils.sh"

CURRENT_VERSION=$("$NODE" -p "require(process.argv[1]).version" "$DEPS_DIR/undici/src/package.json")

NEW_VERSION="$("$NODE" --input-type=module <<'EOF'
const res = await fetch('https://api.github.com/repos/nodejs/undici/releases/latest',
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
compare_dependency_version "undici" "$NEW_VERSION" "$CURRENT_VERSION"

echo "Making temporary workspace..."

WORKSPACE=$(mktemp -d 2> /dev/null || mktemp -d -t 'tmp')

cleanup () {
  EXIT_CODE=$?
  rm -rf "$WORKSPACE"
  exit $EXIT_CODE
}

trap cleanup INT TERM EXIT

TARBALL="$WORKSPACE/out.tgz"

echo "Fetching UNDICI source archive..."
curl -fsSLo "$TARBALL" "https://github.com/nodejs/undici/archive/refs/tags/v$NEW_VERSION.tar.gz"

log_and_verify_sha256sum "undici" "$TARBALL"

echo "Unzipping..."
tar -xzf "$TARBALL" -C "$WORKSPACE"
STAGING_DIR="$(find "$WORKSPACE" -mindepth 1 -maxdepth 1 -type d -print -quit)"

(
  cd "$STAGING_DIR"

  # remove components we don't need to keep in nodejs/deps
  rm -rf .husky || true
  rm -rf .github || true
  rm -rf test
  rm -rf benchmarks
  rm -rf docs-tmp
  mv docs docs-tmp
  mkdir docs
  mv docs-tmp/docs docs/docs
  rm -rf docs-tmp

  # Rebuild components from source
  rm lib/llhttp/llhttp*.*
  "$NODE" "$NPM" ci --ignore-scripts
  "$NODE" "$NPM" run build:wasm > lib/llhttp/wasm_build_env.txt
  "$NODE" "$NPM" run build:node
  "$NODE" "$NPM" prune --production
)

replace_dir "$DEPS_DIR/undici" "$STAGING_DIR"

# update version information in src/undici_version.h
cat > "$BASE_DIR/src/undici_version.h" <<EOF
// This is an auto generated file, please do not edit.
// Refer to tools/dep_updaters/update-undici.sh
#ifndef SRC_UNDICI_VERSION_H_
#define SRC_UNDICI_VERSION_H_
#define UNDICI_VERSION "$NEW_VERSION"
#endif  // SRC_UNDICI_VERSION_H_
EOF

# Update the version number on maintaining-dependencies.md
# and print the new version as the last line of the script as we need
# to add it to $GITHUB_ENV variable
finalize_version_update "undici" "$NEW_VERSION" "src/undici_version.h"
