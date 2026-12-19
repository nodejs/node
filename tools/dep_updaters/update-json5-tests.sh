#!/bin/sh

# Updates the copy of https://github.com/json5/json5-tests in
# test/fixtures/json5-tests. The commit it was taken from is recorded in the
# test that runs it.

set -ex

BASE_DIR=$(cd "$(dirname "$0")/../.." && pwd)

TARGET_DIR="$BASE_DIR/test/fixtures/json5-tests"
TEST_FILE="$BASE_DIR/test/parallel/test-formats-json5-suite.js"

CURRENT_SHA=$(sed -n 's#^.*https://github.com/json5/json5-tests/commit/\([0-9a-f]*\).*$#\1#p' "$TEST_FILE")

if [ -z "$CURRENT_SHA" ]; then
  echo "Could not find json5-tests commit marker in $TEST_FILE" >&2
  exit 1
fi

TARBALL_URL=$(curl -fsIo /dev/null -w '%header{Location}' https://github.com/json5/json5-tests/archive/HEAD.tar.gz)
SHA=$(basename "$TARBALL_URL")

# shellcheck disable=SC1091
. "$BASE_DIR/tools/dep_updaters/utils.sh"

compare_dependency_version "json5-tests" "$CURRENT_SHA" "$SHA"

rm -rf "$TARGET_DIR"
mkdir "$TARGET_DIR"
curl -f "$TARBALL_URL" | tar -xz --strip-components 1 -C "$TARGET_DIR" --wildcards --exclude='*/.github'

TMP_FILE=$(mktemp)
sed "s/$CURRENT_SHA/$SHA/" "$TEST_FILE" > "$TMP_FILE"
mv "$TMP_FILE" "$TEST_FILE"

# The last line of the script should always print the new version,
# as we need to add it to $GITHUB_ENV variable.
NEW_VERSION=$(echo "$SHA" | head -c 39)
echo "NEW_VERSION=$NEW_VERSION"
