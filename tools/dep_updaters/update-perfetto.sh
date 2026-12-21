#!/bin/sh
set -ex
# Shell script to update perfetto in the source tree to specific version

BASE_DIR=$(cd "$(dirname "$0")/../.." && pwd)
DEPS_DIR="$BASE_DIR/deps"
SHASUMS_FILE="$BASE_DIR/tools/perfetto/SHASUMS256.txt"

[ -z "$NODE" ] && NODE="$BASE_DIR/out/Release/node"
[ -x "$NODE" ] || NODE=$(command -v node)

# shellcheck disable=SC1091
. "$BASE_DIR/tools/dep_updaters/utils.sh"

CURRENT_VERSION=$(cat "$DEPS_DIR/perfetto/VERSION")

NODE_OUT="$("$NODE" --input-type=module <<'EOF'
import assert from 'node:assert';

const res = await fetch('https://api.github.com/repos/google/perfetto/releases/latest',
  process.env.GITHUB_TOKEN && {
    headers: {
      "Authorization": `Bearer ${process.env.GITHUB_TOKEN}`
    },
  });
if (!res.ok) throw new Error(`FetchError: ${res.status} ${res.statusText}`, { cause: res });

const { tag_name, assets } = await res.json();

const shasums = assets
  .filter(({ name }) => /^(?:linux|mac|windows)-.+\.zip$/.test(name))
  .sort((a, b) => (a.name < b.name ? -1 : a.name > b.name ? 1 : 0))
  .map(({ name, digest }) => {
    assert.match(digest, /^sha256:/);
    return `${digest.slice('sha256:'.length)}  ${name}`;
  });
assert(shasums.length > 0, 'No platform release zip assets found');

const { browser_download_url, digest } = assets.find(({ name }) => name === 'perfetto-cpp-sdk-src.zip');
assert.match(digest, /^sha256:/);
console.log(tag_name.replace(/^v/, ''));
console.log(browser_download_url);
console.log(digest.slice('sha256:'.length));
console.log(tag_name);
console.log(shasums.join('\n'));
EOF
)"
{
  IFS= read -r NEW_VERSION
  IFS= read -r TARBALL_URL
  IFS= read -r TARBALL_SHA256
  IFS= read -r UPSTREAM_TAG
  tee "$SHASUMS_FILE"
} <<EOF
$NODE_OUT
EOF

# This function exit with 0 if new version and current version are the same
compare_dependency_version "perfetto" "$NEW_VERSION" "$CURRENT_VERSION"

echo "Making temporary workspace"

WORKSPACE=$(mktemp -d 2> /dev/null || mktemp -d -t 'tmp')

cleanup () {
  EXIT_CODE=$?
  rm -rf "$WORKSPACE"
  exit $EXIT_CODE
}

trap cleanup INT TERM EXIT

PERFETTO_SDK_ZIP="$WORKSPACE/out.zip"

curl -fsSLo "$PERFETTO_SDK_ZIP" "$TARBALL_URL"
log_and_verify_sha256sum "perfetto" "$PERFETTO_SDK_ZIP" "$TARBALL_SHA256  $PERFETTO_SDK_ZIP"

echo "Unpacking archive"
# Only keep C++ API headers.
unzip -d "$WORKSPACE/sdk" "$PERFETTO_SDK_ZIP" 'perfetto.*'
(
  cd "$WORKSPACE/sdk"
  curl -fsSLO "https://raw.githubusercontent.com/google/perfetto/refs/tags/$UPSTREAM_TAG/LICENSE"
)

echo "Copying existing wrapper header"
cp -R "$DEPS_DIR/perfetto/include" "$WORKSPACE/perfetto"

echo "Replacing existing perfetto"
echo "$NEW_VERSION" > "$DEPS_DIR/perfetto/VERSION"
replace_dir "$DEPS_DIR/perfetto/sdk" "$WORKSPACE/sdk"

# Update the version number on maintaining-dependencies.md
# and print the new version as the last line of the script as we need
# to add it to $GITHUB_ENV variable
finalize_version_update "perfetto" "$NEW_VERSION" "tools/perfetto/SHASUMS256.txt"
