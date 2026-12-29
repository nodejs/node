#!/bin/sh
set -ex
# Shell script to update libffi in the source tree to a specific version

BASE_DIR=$(cd "$(dirname "$0")/../.." && pwd)
DEPS_DIR="$BASE_DIR/deps"

[ -z "$NODE" ] && NODE="$BASE_DIR/out/Release/node"
[ -x "$NODE" ] || NODE=$(command -v node)

# shellcheck disable=SC1091
. "$BASE_DIR/tools/dep_updaters/utils.sh"

CURRENT_VERSION=$(sed -n 's/^AC_INIT(\[libffi\], *\[\([^]]*\)\].*/\1/p' "$DEPS_DIR/libffi/configure.ac")

NODE_OUT=$("$NODE" --input-type=module <<'EOF'
import assert from 'node:assert';
const res = await fetch('https://api.github.com/repos/libffi/libffi/releases/latest',
  process.env.GITHUB_TOKEN && {
    headers: {
      Authorization: `Bearer ${process.env.GITHUB_TOKEN}`,
    },
  });
if (!res.ok) throw new Error(`FetchError: ${res.status} ${res.statusText}`, { cause: res });
const { tag_name, assets } = await res.json();
const { browser_download_url, digest } = assets.find(({ name }) => name.endsWith('.tar.gz'));
assert.match(digest, /^sha256:/);
const version = tag_name.replace(/^v/, '');
assert.match(version, /^\d+\.\d+\.\d+$/, 'Unexpected libffi version');
console.log(version);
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
compare_dependency_version "libffi" "$NEW_VERSION" "$CURRENT_VERSION"

echo "Making temporary workspace..."

WORKSPACE=$(mktemp -d 2> /dev/null || mktemp -d -t 'tmp')
LIBFFI_TARBALL="$WORKSPACE/out.tgz"

cleanup () {
  EXIT_CODE=$?
  rm -rf "$WORKSPACE"
  exit $EXIT_CODE
}

trap cleanup INT TERM EXIT

echo "Fetching libffi source archive..."
curl -fsSLo "$LIBFFI_TARBALL" "$TARBALL_URL"
log_and_verify_sha256sum "libffi" "$LIBFFI_TARBALL" "$TARBALL_SHA256  $LIBFFI_TARBALL"
tar -C "$WORKSPACE" -xzf "$LIBFFI_TARBALL" --wildcards --no-wildcards-match-slash --exclude='*/testsuite/*' --exclude='*/doc/*'
LIBFFI_STAGING=$(find "$WORKSPACE" -mindepth 1 -maxdepth 1 -type d -print -quit)

echo "Generating new generate-headers.py"
NEW_VERSION="$NEW_VERSION" "$NODE" - "$DEPS_DIR/libffi/generate-headers.py" "$LIBFFI_STAGING/generate-headers.py" <<'EOF'
const fs = require('node:fs');
const [input, output] = process.argv.slice(2);
const version = process.env.NEW_VERSION;
const [major, minor, patch] = version.split('.');
const versionNumber = String(Number(major)) + String(Number(minor)).padStart(2, '0') + String(Number(patch)).padStart(2, '0');
const versionPattern = /^LIBFFI_VERSION = '.*'/m;
const versionNumberPattern = /^LIBFFI_VERSION_NUMBER = '.*'/m;
let content = fs.readFileSync(input, 'utf8');
if (!versionPattern.test(content)) {
  throw new Error('LIBFFI_VERSION not found in generate-headers.py');
}
if (!versionNumberPattern.test(content)) {
  throw new Error('LIBFFI_VERSION_NUMBER not found in generate-headers.py');
}
content = content
  .replace(versionPattern, () => `LIBFFI_VERSION = '${version}'`)
  .replace(versionNumberPattern, () => `LIBFFI_VERSION_NUMBER = '${versionNumber}'`);
fs.writeFileSync(output, content);
EOF

echo "Copying existing Node.js-specific files"
cp "$DEPS_DIR/libffi/libffi.gyp" "$LIBFFI_STAGING"
cp "$DEPS_DIR/libffi/preprocess_asm.py" "$LIBFFI_STAGING"
cp "$DEPS_DIR/libffi/generate-configure-headers.py" "$LIBFFI_STAGING"
cp "$DEPS_DIR/libffi/generate-darwin-source-and-headers.py" "$LIBFFI_STAGING"

echo "Replacing existing libffi"
replace_dir "$DEPS_DIR/libffi" "$LIBFFI_STAGING"

# Update the version number on maintaining-dependencies.md
# and print the new version as the last line of the script as we need
# to add it to $GITHUB_ENV variable
finalize_version_update "libffi" "$NEW_VERSION"
