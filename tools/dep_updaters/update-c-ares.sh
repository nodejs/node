#!/bin/sh
set -ex
# Shell script to update c-ares in the source tree to a specific version

BASE_DIR=$(cd "$(dirname "$0")/../.." && pwd)
DEPS_DIR="$BASE_DIR/deps"

[ -z "$NODE" ] && NODE="$BASE_DIR/out/Release/node"
[ -x "$NODE" ] || NODE=$(command -v node)

# shellcheck disable=SC1091
. "$BASE_DIR/tools/dep_updaters/utils.sh"

CURRENT_VERSION=$(sed -nE 's/^#define ARES_VERSION_STR +"([^"]+)".*$/\1/p' "$DEPS_DIR/cares/include/ares_version.h")

NODE_OUT="$("$NODE" --input-type=module <<'EOF'
import assert from 'node:assert';
const res = await fetch('https://api.github.com/repos/c-ares/c-ares/releases/latest',
  process.env.GITHUB_TOKEN && {
    headers: {
      "Authorization": `Bearer ${process.env.GITHUB_TOKEN}`
    },
  });
if (!res.ok) throw new Error(`FetchError: ${res.status} ${res.statusText}`, { cause: res });
const { tag_name, assets } = await res.json();
const { browser_download_url, name, digest } = assets.find(({ name }) => name.endsWith('.tar.gz'));
assert.match(digest, /^sha256:/);
console.log(tag_name.replace(/^v/, ''));
console.log(browser_download_url);
console.log(digest.slice('sha256:'.length));
console.log(assets.find(p => p.name === `${name}.asc`).browser_download_url);
EOF
)"
{
  IFS= read -r NEW_VERSION
  IFS= read -r TARBALL_URL
  IFS= read -r TARBALL_SHA256
  IFS= read -r TARBALL_ASC_URL
} <<EOF
$NODE_OUT
EOF

# This function exit with 0 if new version and current version are the same
compare_dependency_version "c-ares" "$NEW_VERSION" "$CURRENT_VERSION"

echo "Making temporary workspace"

WORKSPACE=$(mktemp -d 2> /dev/null || mktemp -d -t 'tmp')
ARES_TARBALL="$WORKSPACE/out.tgz"

cleanup () {
  EXIT_CODE=$?
  rm -rf "$WORKSPACE"
  exit $EXIT_CODE
}

trap cleanup INT TERM EXIT

echo "Fetching c-ares source archive"
curl -fsSLo "$ARES_TARBALL" "$TARBALL_URL"

echo "Verifying PGP signature"
curl -fsSLo "$ARES_TARBALL.asc" "$TARBALL_ASC_URL"
gpgv --keyring "$BASE_DIR/tools/dep_updaters/c-ares.kbx" "${ARES_TARBALL}.asc" "${ARES_TARBALL}"

log_and_verify_sha256sum "c-ares" "$ARES_TARBALL" "$TARBALL_SHA256  $ARES_TARBALL"
tar -C "$WORKSPACE" -xzf "$ARES_TARBALL" --wildcards --no-wildcards-match-slash --exclude='*/test/*'

ARES_FOLDER=$(find "$WORKSPACE" -mindepth 1 -maxdepth 1 -type d -print -quit)

echo "Copying existing .gitignore, config, gyp and gn files"
cp -R "$DEPS_DIR/cares/config" "$ARES_FOLDER"
cp "$DEPS_DIR/cares/.gitignore" "$ARES_FOLDER"
cp "$DEPS_DIR/cares/cares.gyp" "$ARES_FOLDER"
cp "$DEPS_DIR/cares/"*.gn "$DEPS_DIR/cares/"*.gni "$ARES_FOLDER"

echo "Replacing existing c-ares"
replace_dir "$DEPS_DIR/cares" "$ARES_FOLDER"

echo "Updating cares.gyp"
"$NODE" "$BASE_DIR/tools/dep_updaters/update-c-ares.mjs"

# Update the version number on maintaining-dependencies.md
# and print the new version as the last line of the script as we need
# to add it to $GITHUB_ENV variable
finalize_version_update "c-ares" "$NEW_VERSION"
