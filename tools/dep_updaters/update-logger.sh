#!/bin/sh
set -e
# Shell script to update logger in the source tree to the most recent version.
# logger has no releases yet, so the latest commit on the main branch is used.

BASE_DIR=$(cd "$(dirname "$0")/../.." && pwd)
DEPS_DIR="$BASE_DIR/deps"

# shellcheck disable=SC1091
. "$BASE_DIR/tools/dep_updaters/utils.sh"

NEW_UPSTREAM_SHA1=$(git ls-remote "https://github.com/nodejs/logger.git" HEAD | awk '{print $1}')
NEW_VERSION=$(echo "$NEW_UPSTREAM_SHA1" | head -c 7)

echo "Making temporary workspace..."

WORKSPACE=$(mktemp -d 2> /dev/null || mktemp -d -t 'tmp')

cleanup () {
  EXIT_CODE=$?
  [ -d "$WORKSPACE" ] && rm -rf "$WORKSPACE"
  exit $EXIT_CODE
}

trap cleanup INT TERM EXIT

cd "$WORKSPACE"

echo "Fetching logger source archive..."
LOGGER_TARBALL="archive-$NEW_VERSION.tar.gz"
curl -sL -o "$LOGGER_TARBALL" "https://github.com/nodejs/logger/archive/$NEW_UPSTREAM_SHA1.tar.gz"
log_and_verify_sha256sum "logger" "$LOGGER_TARBALL"
gzip -dc "$LOGGER_TARBALL" | tar xf -
mv logger-* source
rm "$LOGGER_TARBALL"

# The ESM entry point is not needed: node:logger is loaded through the
# CommonJS implementation and core provides the ESM facade.
rm source/lib/logger.mjs

echo "Comparing $NEW_VERSION with the current files"

# The files that are vendored. Every file under lib/ must also be listed in
# deps_files in node.gyp.
LOGGER_FILES="LICENSE README.md package.json lib"

UP_TO_DATE=true
for p in $LOGGER_FILES; do
  if ! diff -r "$WORKSPACE/source/$p" "$DEPS_DIR/logger/$p" > /dev/null 2>&1; then
    UP_TO_DATE=false
  fi
done

if [ "$UP_TO_DATE" = "true" ]; then
  echo "Skipped because logger is on the latest version."
  exit 0
fi

echo "Replacing existing logger"
mkdir -p "$DEPS_DIR/logger"
for p in $LOGGER_FILES; do
  rm -rf "${DEPS_DIR:?}/logger/$p"
  cp -R "$WORKSPACE/source/$p" "$DEPS_DIR/logger/$p"
done

for f in $(cd "$DEPS_DIR/logger" && find lib -name '*.js' | sort); do
  if ! grep -q "'deps/logger/$f'" "$BASE_DIR/node.gyp"; then
    echo "WARNING: deps/logger/$f is not listed in deps_files in node.gyp"
  fi
done

# Update the version number on maintaining-dependencies.md
# and print the new version as the last line of the script as we need
# to add it to $GITHUB_ENV variable
finalize_version_update "logger" "$NEW_VERSION"
