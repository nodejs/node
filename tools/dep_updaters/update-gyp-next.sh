#!/bin/sh
set -ex
# Shell script to update gyp-next in the source tree to specific version

BASE_DIR=$(cd "$(dirname "$0")/../.." && pwd)

[ -z "$NODE" ] && NODE="$BASE_DIR/out/Release/node"
[ -x "$NODE" ] || NODE=$(command -v node)

# shellcheck disable=SC1091
. "$BASE_DIR/tools/dep_updaters/utils.sh"

CURRENT_VERSION=$(grep -m 1 version "$BASE_DIR/tools/gyp/pyproject.toml" | tr -s ' ' | tr -d '"' | tr -d "'" | cut -d' ' -f3)

NODE_OUT="$("$NODE" --input-type=module <<'EOF'
import assert from 'node:assert';
const res = await fetch('https://api.github.com/repos/nodejs/gyp-next/releases/latest');
if (!res.ok) throw new Error(`FetchError: ${res.status} ${res.statusText}`, { cause: res });
const { tag_name, assets } = await res.json();
const { browser_download_url, name, digest } = assets.find(({ name }) => name.endsWith('.tar.gz'));
assert.match(digest, /^sha256:/);
console.log(tag_name.replace(/^v/, ''));
console.log(browser_download_url);
console.log(digest.slice('sha256:'.length));
EOF
)"
{
  IFS= read -r NEW_VERSION
  IFS= read -r TARBALL_URL
  IFS= read -r TARBALL_SHA256
} <<EOF
$NODE_OUT
EOF

# This function exit with 0 if new version and current version are the same
compare_dependency_version "gyp-next" "$NEW_VERSION" "$CURRENT_VERSION"

echo "Making temporary workspace"

WORKSPACE=$(mktemp -d 2> /dev/null || mktemp -d -t 'tmp')

cleanup () {
  EXIT_CODE=$?
  rm -rf "$WORKSPACE"
  exit $EXIT_CODE
}

trap cleanup INT TERM EXIT

GYP_NEXT_TARBALL="$WORKSPACE/out.tgz"

curl -fsSLo "$GYP_NEXT_TARBALL" "$TARBALL_URL"

log_and_verify_sha256sum "gyp-next" "$GYP_NEXT_TARBALL" "$TARBALL_SHA256  $GYP_NEXT_TARBALL"

tar -C "$WORKSPACE" -xzf "$GYP_NEXT_TARBALL" --wildcards --no-wildcards-match-slash --exclude='*.egg-info' --exclude='*/setup.cfg'
LOCAL_COPY=$(find "$WORKSPACE" -mindepth 1 -maxdepth 1 -type d -print -quit)

replace_dir "$BASE_DIR/tools/gyp" "$LOCAL_COPY"

echo "All done!"
echo ""
echo "Please git add gyp-next and commit the new version:"
echo ""
echo "$ git add -A tools/gyp"
echo "$ git commit -m \"tools: update gyp-next to $NEW_VERSION\""
echo ""

# The last line of the script should always print the new version,
# as we need to add it to $GITHUB_ENV variable.
echo "NEW_VERSION=$NEW_VERSION"
