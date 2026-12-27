#!/bin/sh

# Shell script to update undici in the source tree to the latest release.

# This script must be in the tools directory when it runs because it uses the
# script source file path to determine directories to work in.

set -ex

ROOT=$(cd "$(dirname "$0")/../.." && pwd)
DEPS_DIR="$ROOT/deps"
[ -z "$NODE" ] && NODE="$ROOT/out/Release/node"
[ -x "$NODE" ] || NODE=$(command -v node)
NPM="$ROOT/deps/npm/bin/npm-cli.js"

# shellcheck disable=SC1091
. "$ROOT/tools/dep_updaters/utils.sh"

NEW_VERSION="$("$NODE" --input-type=module <<'EOF'
const res = await fetch('https://api.github.com/repos/nodejs/undici/releases/latest',
  process.env.GITHUB_TOKEN && {
    headers: {
      "Authorization": `Bearer ${process.env.GITHUB_TOKEN}`
    },
  });
if (!res.ok) throw new Error(`FetchError: ${res.status} ${res.statusText}`, { cause: res });
const { tag_name } = await res.json();
console.log(tag_name.replace('v', ''));
EOF
)"

CURRENT_VERSION=$("$NODE" -p "require('$DEPS_DIR/undici/src/package.json').version")

echo "$CURRENT_VERSION"
echo "$NEW_VERSION"

# This function exit with 0 if new version and current version are the same
compare_dependency_version "undici" "$NEW_VERSION" "$CURRENT_VERSION"

WORKSPACE=$(mktemp -d 2> /dev/null || mktemp -d -t 'tmp')

cleanup () {
  EXIT_CODE=$?
  [ -d "$WORKSPACE" ] && rm -rf "$WORKSPACE"
  exit $EXIT_CODE
}

trap cleanup INT TERM EXIT

TARBALL="$WORKSPACE/out.tgz"

echo "Fetching UNDICI source archive..."
curl -fsSLo "$TARBALL" "https://github.com/nodejs/undici/archive/refs/tags/v$NEW_VERSION.tar.gz"

log_and_verify_sha256sum "undici" "$TARBALL"

echo "Unzipping..."
tar -xzf "$TARBALL" -C "$WORKSPACE" --wildcards --no-wildcards-match-slash \
  --exclude='*/lib/llhttp/llhttp*' \
  '*/deps' '*/lib/' '*/docs/docs' '*/build/' '*/scripts/' \
  '*/LICENSE' '*/package.json' '*/package-lock.json' '*/*.js'
STAGING_DIR="$(find "$WORKSPACE" -mindepth 1 -maxdepth 1 -type d -print -quit)"

(
  cd "$STAGING_DIR"

  "$NODE" "$NPM" ci --ignore-scripts
  "$NODE" "$NPM" run build:wasm > lib/llhttp/wasm_build_env.txt
  "$NODE" "$NPM" run build:node
  "$NODE" "$NPM" prune --production
)

replace_dir "$DEPS_DIR/undici/undici.js" "$STAGING_DIR/undici-fetch.js"
replace_dir "$DEPS_DIR/undici/LICENSE" "$STAGING_DIR/LICENSE"
replace_dir "$DEPS_DIR/undici/src" "$STAGING_DIR"

# update version information in src/undici_version.h
cat > "$ROOT/src/undici_version.h" <<EOF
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
