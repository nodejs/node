#!/bin/sh

# Shell script to update postject in the source tree to the latest release.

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

CURRENT_VERSION=$(cd "$BASE_DIR/test/fixtures/postject-copy" && "$NODE" -p "require('postject/package.json').version")
NEW_VERSION=$("$NODE" "$NPM" view postject dist-tags.latest)

# This function exit with 0 if new version and current version are the same
compare_dependency_version "postject" "$NEW_VERSION" "$CURRENT_VERSION"

echo "Making temporary workspace..."

WORKSPACE=$(mktemp -d 2> /dev/null || mktemp -d -t 'tmp')

cleanup () {
  EXIT_CODE=$?
  rm -rf "$WORKSPACE"
  exit $EXIT_CODE
}

trap cleanup INT TERM EXIT

echo "Fetching postject source archive..."

POSTJECT_TGZ="$WORKSPACE/$(cd "$WORKSPACE" && "$NODE" "$NPM" pack "postject@$NEW_VERSION")"

# npm pack already verifies the integrity; logging the shasum in case it needs to be manually verified later.
log_and_verify_sha256sum "postject" "$POSTJECT_TGZ"

tar -C "$WORKSPACE" -xzf "$POSTJECT_TGZ" --strip-components=1 'package/LICENSE' 'package/dist/postject-api.h'
STAGING_DIR="$(find "$WORKSPACE" -mindepth 1 -maxdepth 1 -type d -print -quit)"

echo "Replacing existing postject (except GN build files)"

mv "$WORKSPACE/LICENSE" "$STAGING_DIR"
mv "$DEPS_DIR/postject/"*.gn "$DEPS_DIR/postject/"*.gni "$STAGING_DIR"
replace_dir "$DEPS_DIR/postject" "$STAGING_DIR"

# Update the version number on maintaining-dependencies.md
# and print the new version as the last line of the script as we need
# to add it to $GITHUB_ENV variable
finalize_version_update "postject" "$NEW_VERSION"
