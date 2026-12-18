#!/bin/sh
set -ex
# Shell script to update GoogleTest in the source tree to the most recent version.

BASE_DIR=$(cd "$(dirname "$0")/../.." && pwd)
DEPS_DIR="$BASE_DIR/deps"
[ -z "$NODE" ] && NODE="$BASE_DIR/out/Release/node"
[ -x "$NODE" ] || NODE=$(command -v node)

# shellcheck disable=SC1091
. "$BASE_DIR/tools/dep_updaters/utils.sh"

CURRENT_VERSION=$(cat "$DEPS_DIR/googletest/VERSION.txt")

NODE_OUT=$("$NODE" --input-type=module <<'EOF'
import assert from 'node:assert';
const res = await fetch('https://api.github.com/repos/google/googletest/releases/latest',
  process.env.GITHUB_TOKEN && {
    headers: {
      "Authorization": `Bearer ${process.env.GITHUB_TOKEN}`
    },
  });
if (!res.ok) throw new Error(`FetchError: ${res.status} ${res.statusText}`, { cause: res });
const { tag_name, assets } = await res.json();
const { browser_download_url, digest } = assets.find(({ name }) => name.endsWith('.tar.gz'));
assert.match(digest, /^sha256:/);
console.log(tag_name.replace(/^v/, ''));
console.log(browser_download_url);
console.log(digest.slice('sha256:'.length));
EOF
)
{
  IFS= read -r NEW_VERSION
  IFS= read -r TARBALL_URL
  IFS= read -r TARBALL_SHA256
} <<EOF
$NODE_OUT
EOF

# This function exit with 0 if new version and current version are the same
compare_dependency_version "googletest" "$NEW_VERSION" "$CURRENT_VERSION"

echo "Creating temporary work tree"

WORKSPACE=$(mktemp -d 2> /dev/null || mktemp -d -t 'tmp')
LOCAL_TARBALL="$WORKSPACE/out.tgz"

cleanup () {
  EXIT_CODE=$?
  rm -rf "$WORKSPACE"
  exit $EXIT_CODE
}
trap cleanup INT TERM EXIT

curl -fsSLo "$LOCAL_TARBALL" "$TARBALL_URL"

log_and_verify_sha256sum "googletest" "$LOCAL_TARBALL" "$TARBALL_SHA256  $LOCAL_TARBALL"

FILES_TO_COPY="LICENSE googletest/include googletest/src"
(
  set --
  for p in $FILES_TO_COPY; do
    set -- "$@" "*/$p"
  done
  tar -C "$WORKSPACE" -xzf "$LOCAL_TARBALL" --wildcards --no-wildcards-match-slash "$@"
)
STAGING_DIR="$(find "$WORKSPACE" -mindepth 1 -maxdepth 1 -type d -print -quit)"

echo "Generating googletest.gyp"

GTEST_SOURCE=$(
  cd "$STAGING_DIR/googletest" && \
  find include src -type f \( -iname '*.h' -o -iname '*.cc' \) \
  | LANG=C LC_ALL=C sort --stable
)
{
  sed "/'googletest_sources': \[/q" "$DEPS_DIR/googletest/googletest.gyp"
  while IFS= read -r f; do
    case "$(basename "$f")" in
      gtest_main.cc|gtest-all.cc|gtest_prod.h) ;;
      *) echo "      '$f'," ;;
    esac
  done <<EOF
$GTEST_SOURCE
EOF
  sed -ne '/\]/,$ p' "$DEPS_DIR/googletest/googletest.gyp"
} > "$STAGING_DIR/googletest.gyp"

for p in $FILES_TO_COPY googletest.gyp; do
  replace_dir "$DEPS_DIR/googletest/$(basename "$p")" "$STAGING_DIR/$p"
done
echo "$NEW_VERSION" > "$DEPS_DIR/googletest/VERSION.txt"

# Update the version number on maintaining-dependencies.md
# and print the new version as the last line of the script as we need
# to add it to $GITHUB_ENV variable
finalize_version_update "googletest" "$NEW_VERSION"
