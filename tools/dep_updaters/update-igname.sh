#!/bin/sh
set -ex
# Shell script to update igname in the source tree to the most recent version.
# igname has no releases yet, so the latest commit on the main branch is used.

BASE_DIR=$(cd "$(dirname "$0")/../.." && pwd)
DEPS_DIR="$BASE_DIR/deps"

# shellcheck disable=SC1091
. "$BASE_DIR/tools/dep_updaters/utils.sh"

NEW_UPSTREAM_SHA1=$(git ls-remote "https://github.com/jasnell/igname.git" HEAD | awk '{print $1}')
NEW_VERSION=$(echo "$NEW_UPSTREAM_SHA1" | head -c 7)

echo "Making temporary workspace..."

WORKSPACE=$(mktemp -d 2> /dev/null || mktemp -d -t 'tmp')

cleanup () {
  EXIT_CODE=$?
  rm -rf "$WORKSPACE"
  exit $EXIT_CODE
}

trap cleanup INT TERM EXIT

echo "Fetching igname source archive..."
IGNAME_TARBALL="$WORKSPACE/out.tgz"
curl -fsSLo "$IGNAME_TARBALL" "https://github.com/jasnell/igname/archive/$NEW_UPSTREAM_SHA1.tar.gz"
log_and_verify_sha256sum "igname" "$IGNAME_TARBALL"

echo "Comparing $NEW_VERSION with the current files"

# The files that are vendored: the headers, the GYP file, the license and the
# README.
IGNAME_FILES="LICENSE README.md igname.gyp include"

(
  set --
  for p in $IGNAME_FILES; do
    set -- "$@" "*/$p"
  done
  tar -xzf "$IGNAME_TARBALL" -C "$WORKSPACE" --wildcards --no-wildcards-match-slash "$@"
)
STAGING_DIR="$(find "$WORKSPACE" -mindepth 1 -maxdepth 1 -type d -print -quit)"

UP_TO_DATE=true
for p in $IGNAME_FILES; do
  if ! diff -r "$STAGING_DIR/$p" "$DEPS_DIR/igname/$p" > /dev/null 2>&1; then
    UP_TO_DATE=false
  fi
done

if [ "$UP_TO_DATE" = "true" ]; then
  echo "Skipped because igname is on the latest version."
  exit 0
fi

echo "Replacing existing igname (except GN build files)"
for p in $IGNAME_FILES; do
  replace_dir "$DEPS_DIR/igname/$p" "$STAGING_DIR/$p"
done

# Update the version number on maintaining-dependencies.md
# and print the new version as the last line of the script as we need
# to add it to $GITHUB_ENV variable
finalize_version_update "igname" "$NEW_VERSION"
