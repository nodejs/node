#!/bin/sh
set -ex
# Shell script to update inspector_protocol in the source tree to the version same with V8's.

BASE_DIR=$(cd "$(dirname "$0")/../.." && pwd)
DEPS_DIR="$BASE_DIR/deps"

# shellcheck disable=SC1091
. "$BASE_DIR/tools/dep_updaters/utils.sh"

echo "Making temporary workspace..."

INSPECTOR_PROTOCOL_DIR=$(mktemp -d 2> /dev/null || mktemp -d -t 'tmp')

cleanup () {
  EXIT_CODE=$?
  [ -d "$INSPECTOR_PROTOCOL_DIR" ] && rm -rf "$INSPECTOR_PROTOCOL_DIR"
  exit $EXIT_CODE
}

trap cleanup INT TERM EXIT

git clone https://chromium.googlesource.com/deps/inspector_protocol.git "$INSPECTOR_PROTOCOL_DIR"

echo "Comparing latest upstream with current revision"

set +e
python "$BASE_DIR/tools/inspector_protocol/roll.py" \
  --ip_src_upstream "$INSPECTOR_PROTOCOL_DIR" \
  --node_src_downstream "$BASE_DIR"
STATUS="$?"
set -e

if [ "$STATUS" = "0" ]; then
  echo "Skipped because inspector_protocol is on the latest version."
  exit 0
fi

python "$BASE_DIR/tools/inspector_protocol/roll.py" \
  --ip_src_upstream "$INSPECTOR_PROTOCOL_DIR" \
  --node_src_downstream "$BASE_DIR" \
  --force

NEW_VERSION=$(sed -n 's/^Revision: \([[:xdigit:]]\{36\}\).*$/\1/p' "$DEPS_DIR/inspector_protocol/README.node")

# Update the version number on maintaining-dependencies.md
# and print the new version as the last line of the script as we need
# to add it to $GITHUB_ENV variable
finalize_version_update "inspector_protocol" "$NEW_VERSION"
