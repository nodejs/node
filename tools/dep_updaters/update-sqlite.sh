#!/bin/sh
set -ex
# Shell script to update sqlite in the source tree to a specific version

BASE_DIR=$(cd "$(dirname "$0")/../.." && pwd)
DEPS_DIR="$BASE_DIR/deps"

[ -z "$NODE" ] && NODE="$BASE_DIR/out/Release/node"
[ -x "$NODE" ] || NODE=$(command -v node)

# shellcheck disable=SC1091
. "$BASE_DIR/tools/dep_updaters/utils.sh"

CURRENT_VERSION=$(sed -nE 's/^#define SQLITE_VERSION +"([^"]+)".*$/\1/p' "$DEPS_DIR/sqlite/sqlite3.h")

JOINT_OUTPUT="$("$NODE" --input-type=module <<'EOF'
const res = await fetch('https://sqlite.org/download.html');
if (!res.ok) throw new Error(`FetchError: ${res.status} ${res.statusText}`, { cause: res });
const body = await res.text();
// The downloads page contains product info in a machine readable comment.
const match = body?.match(/PRODUCT,(\d+\.\d+\.\d+),(\d+\/sqlite-amalgamation-\d+\.zip),[^,]+,([0-9a-f]{64})/);
if (!match) throw new Error('Could not find SQLite amalgamation product data');
const [, version, amalgamation, shasum] = match;
console.log(version);
console.log(amalgamation);
console.log(shasum);
EOF
)"

{
  IFS= read -r NEW_VERSION
  IFS= read -r AMALGAMATION
  IFS= read -r EXPECTED_SHA3_256
} <<EOF
$JOINT_OUTPUT
EOF

# This function exits with 0 if new version and current version are the same
compare_dependency_version "sqlite" "$NEW_VERSION" "$CURRENT_VERSION"

echo "Making temporary workspace"

WORKSPACE=$(mktemp -d 2> /dev/null || mktemp -d -t 'tmp')
SQLITE_ZIP=$WORKSPACE/out.zip

cleanup () {
  EXIT_CODE=$?
  [ -d "$WORKSPACE" ] && rm -rf "$WORKSPACE"
  exit $EXIT_CODE
}

trap cleanup INT TERM EXIT

echo "Fetching SQLITE source archive..."
curl -fsSLo "$SQLITE_ZIP" "https://sqlite.org/$AMALGAMATION"

ACTUAL_SHA3_256=$("$NODE" -e '
  fs.createReadStream(process.argv[1]).pipe(
    crypto.createHash("sha3-256")
      .on("finish", function(){
        console.log(this.digest("hex"));
      })
  )' "$SQLITE_ZIP")
[ "$ACTUAL_SHA3_256" = "$EXPECTED_SHA3_256" ]

echo "Unzipping..."
unzip -j "$SQLITE_ZIP" '*/sqlite3.*' '*/sqlite3ext.h' -d "$WORKSPACE/sqlite"

mv "$WORKSPACE/sqlite"/* "$DEPS_DIR/sqlite/."

# Update the version number on maintaining-dependencies.md
# and print the new version as the last line of the script as we need
# to add it to $GITHUB_ENV variable
finalize_version_update "sqlite" "$NEW_VERSION"
