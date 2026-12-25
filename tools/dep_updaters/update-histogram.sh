#!/bin/sh
set -ex
# Shell script to update histogram in the source tree to specific version

BASE_DIR=$(cd "$(dirname "$0")/../.." && pwd)
DEPS_DIR="$BASE_DIR/deps"

[ -z "$NODE" ] && NODE="$BASE_DIR/out/Release/node"
[ -x "$NODE" ] || NODE=$(command -v node)

# shellcheck disable=SC1091
. "$BASE_DIR/tools/dep_updaters/utils.sh"

CURRENT_VERSION=$(sed -nE 's/^#define HDR_HISTOGRAM_VERSION +"([^"]+)".*$/\1/p' "$DEPS_DIR/histogram/include/hdr/hdr_histogram_version.h")

NODE_OUT=$("$NODE" --input-type=module <<'EOF'
const res = await fetch('https://api.github.com/repos/HdrHistogram/HdrHistogram_c/releases/latest');
if (!res.ok) throw new Error(`FetchError: ${res.status} ${res.statusText}`, { cause: res });
const { tag_name, tarball_url } = await res.json();
console.log(tag_name.replace(/^v/, ''));
console.log(tarball_url);
EOF
)
{
  IFS= read -r NEW_VERSION
  IFS= read -r TARBALL_URL
} <<EOF
$NODE_OUT
EOF

# This function exit with 0 if new version and current version are the same
compare_dependency_version "histogram" "$NEW_VERSION" "$CURRENT_VERSION"

echo "Making temporary workspace"

WORKSPACE=$(mktemp -d 2> /dev/null || mktemp -d -t 'tmp')

cleanup () {
  EXIT_CODE=$?
  rm -rf "$WORKSPACE"
  exit $EXIT_CODE
}

trap cleanup INT TERM EXIT

HISTOGRAM_TARBALL="$WORKSPACE/out.tgz"

echo "Fetching histogram source archive"
curl -fsSLo "$HISTOGRAM_TARBALL" "$TARBALL_URL"

log_and_verify_sha256sum "histogram" "$HISTOGRAM_TARBALL"

tar -C "$WORKSPACE" -xzf "$HISTOGRAM_TARBALL" --wildcards --no-wildcards-match-slash \
  '*/include/hdr/hdr_histogram_version.h' \
  '*/include/hdr/hdr_histogram.h' \
  '*/src/hdr_atomic.h' \
  '*/src/hdr_malloc.h' \
  '*/src/hdr_tests.h' \
  '*/src/hdr_histogram_internal.h' \
  '*/src/hdr_histogram.c'
find "$WORKSPACE" -mindepth 2 -maxdepth 2 -type d -print | while IFS= read -r dir; do
  replace_dir "$DEPS_DIR/histogram/$(basename "$dir")" "$dir"
done

# Update the version number on maintaining-dependencies.md
# and print the new version as the last line of the script as we need
# to add it to $GITHUB_ENV variable
finalize_version_update "histogram" "$NEW_VERSION"
