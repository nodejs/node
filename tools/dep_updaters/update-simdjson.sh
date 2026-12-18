#!/bin/sh
set -ex
# Shell script to update simdjson in the source tree to a specific version

BASE_DIR=$(cd "$(dirname "$0")/../.." && pwd)
DEPS_DIR="$BASE_DIR/deps"
[ -z "$NODE" ] && NODE="$BASE_DIR/out/Release/node"
[ -x "$NODE" ] || NODE=$(command -v node)

# shellcheck disable=SC1091
. "$BASE_DIR/tools/dep_updaters/utils.sh"

CURRENT_VERSION=$(sed -n 's/^#define SIMDJSON_VERSION "\(.*\)"/\1/p' "$DEPS_DIR/simdjson/simdjson.h")

NODE_OUT="$("$NODE" --input-type=module <<'EOF'
import assert from 'node:assert';
const res = await fetch('https://api.github.com/repos/simdjson/simdjson/releases/latest',
  process.env.GITHUB_TOKEN && {
    headers: {
      "Authorization": `Bearer ${process.env.GITHUB_TOKEN}`
    },
  });
if (!res.ok) throw new Error(`FetchError: ${res.status} ${res.statusText}`, { cause: res });
const { tag_name, assets } = await res.json();
const { browser_download_url, digest } = assets.find(({ name }) => name === 'singleheader.zip');
assert.match(digest, /^sha256:/);
console.log(tag_name.replace(/^v/, ''));
console.log(browser_download_url);
console.log(digest.slice('sha256:'.length));
console.log(tag_name);
EOF
)"
{
  IFS= read -r NEW_VERSION
  IFS= read -r TARBALL_URL
  IFS= read -r TARBALL_SHA256
  IFS= read -r UPSTREAM_TAG
} <<EOF
$NODE_OUT
EOF

# This function exit with 0 if new version and current version are the same
compare_dependency_version "simdjson" "$NEW_VERSION" "$CURRENT_VERSION"

echo "Making temporary workspace..."

WORKSPACE=$(mktemp -d 2> /dev/null || mktemp -d -t 'tmp')

cleanup () {
  EXIT_CODE=$?
  rm -rf "$WORKSPACE"
  exit $EXIT_CODE
}

trap cleanup INT TERM EXIT

SIMDJSON_ZIP="$WORKSPACE/out.zip"
STAGING_DIR="$WORKSPACE/simdjson"

echo "Fetching simdjson source archive..."
curl -fsSLo "$SIMDJSON_ZIP" "$TARBALL_URL"
log_and_verify_sha256sum "simdjson" "$SIMDJSON_ZIP" "$TARBALL_SHA256  $SIMDJSON_ZIP"
unzip "$SIMDJSON_ZIP" -d "$STAGING_DIR"

(
  cd "$STAGING_DIR"
  curl -fsSLO "https://raw.githubusercontent.com/simdjson/simdjson/refs/tags/${UPSTREAM_TAG}/LICENSE"
)

echo "Replacing existing simdjson (except GYP and GN build files)"
mv "$DEPS_DIR/simdjson/"*.gyp "$DEPS_DIR/simdjson/"*.gn "$DEPS_DIR/simdjson/"*.gni "$STAGING_DIR/."
replace_dir "$DEPS_DIR/simdjson" "$STAGING_DIR"

# Update the version number on maintaining-dependencies.md
# and print the new version as the last line of the script as we need
# to add it to $GITHUB_ENV variable
finalize_version_update "simdjson" "$NEW_VERSION"
