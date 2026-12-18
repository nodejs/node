#!/bin/sh
set -ex
# Shell script to update v8 patch update

BASE_DIR=$(cd "$(dirname "$0")/../.." && pwd)

# shellcheck disable=SC1091
. "$BASE_DIR/tools/dep_updaters/utils.sh"

CAN_UPDATE=$(cd "$BASE_DIR" && git node v8 minor | grep -q "V8 is up-to-date" || echo "1")

if [ -z "$CAN_UPDATE" ]; then
  echo "Skipped because V8 is on the latest version."
  exit 0
fi

DEPS_DIR="$BASE_DIR/deps"

VERSION_H="$DEPS_DIR/v8/include/v8-version.h"
CURRENT_MAJOR_VERSION=$(sed -n 's/^#define V8_MAJOR_VERSION //p' "$VERSION_H")
CURRENT_MINOR_VERSION=$(sed -n 's/^#define V8_MINOR_VERSION //p' "$VERSION_H")
CURRENT_BUILD_VERSION=$(sed -n 's/^#define V8_BUILD_NUMBER //p' "$VERSION_H")
CURRENT_PATCH_VERSION=$(sed -n 's/^#define V8_PATCH_LEVEL //p' "$VERSION_H")

NEW_VERSION="$CURRENT_MAJOR_VERSION.$CURRENT_MINOR_VERSION.$CURRENT_BUILD_VERSION.$CURRENT_PATCH_VERSION"


echo "All done!"
echo ""

# The last line of the script should always print the new version,
# as we need to add it to $GITHUB_ENV variable.
echo "NEW_VERSION=$NEW_VERSION"
