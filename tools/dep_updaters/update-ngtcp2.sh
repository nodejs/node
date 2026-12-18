#!/bin/sh
set -ex
# Shell script to update ngtcp2 in the source tree to a specific version

BASE_DIR=$(cd "$(dirname "$0")/../.." && pwd)
DEPS_DIR="$BASE_DIR/deps"
[ -z "$NODE" ] && NODE="$BASE_DIR/out/Release/node"
[ -x "$NODE" ] || NODE=$(command -v node)

# shellcheck disable=SC1091
. "$BASE_DIR/tools/dep_updaters/utils.sh"

NGTCP2_VERSION_H="$DEPS_DIR/ngtcp2/ngtcp2/lib/includes/ngtcp2/version.h"

CURRENT_VERSION=$(sed -n 's/^#define NGTCP2_VERSION "\(.*\)"/\1/p' "$NGTCP2_VERSION_H")

NEW_VERSION="$("$NODE" --input-type=module <<'EOF'
const res = await fetch('https://api.github.com/repos/ngtcp2/ngtcp2/releases',
  process.env.GITHUB_TOKEN && {
    headers: {
      "Authorization": `Bearer ${process.env.GITHUB_TOKEN}`
    },
  });
if (!res.ok) throw new Error(`FetchError: ${res.status} ${res.statusText}`, { cause: res });
const releases = await res.json()
const { tag_name } = releases.at(0);
console.log(tag_name.replace(/^v/, ''));
EOF
)"

# This function exit with 0 if new version and current version are the same
compare_dependency_version "ngtcp2" "$NEW_VERSION" "$CURRENT_VERSION"

WORKSPACE=$(mktemp -d 2> /dev/null || mktemp -d -t 'tmp')

cleanup () {
  EXIT_CODE=$?
  rm -rf "$WORKSPACE"
  exit $EXIT_CODE
}

trap cleanup INT TERM EXIT

NGTCP2_REF="v$NEW_VERSION"

echo "Fetching ngtcp2 source archive..."
git clone --depth 1 --branch "$NGTCP2_REF" https://github.com/ngtcp2/ngtcp2.git "$WORKSPACE/ngtcp2"

(
  cd "$WORKSPACE/ngtcp2"
  git submodule update --init --recursive
  autoreconf -i

  # For Mac users who have installed libev with MacPorts, append
  # ',-L/opt/local/lib' to LDFLAGS, and also pass
  # CPPFLAGS="-I/opt/local/include" to ./configure.

  ./configure --prefix="$PWD/build" --enable-lib-only
)

replace_dir "$DEPS_DIR/ngtcp2/ngtcp2/lib" "$WORKSPACE/ngtcp2/lib"
replace_dir "$DEPS_DIR/ngtcp2/ngtcp2/crypto" "$WORKSPACE/ngtcp2/crypto"
replace_dir "$DEPS_DIR/ngtcp2/ngtcp2/examples" "$WORKSPACE/ngtcp2/examples"
replace_dir "$DEPS_DIR/ngtcp2/ngtcp2/third-party" "$WORKSPACE/ngtcp2/third-party"

# Libev is a dependency of ngtcp2's examples. It really hasn't been updated
# in a long time, sticking with the same version should be fine.
LIBEV_TARBALL="$WORKSPACE/libev.tar.gz"
curl -fsSLo "$LIBEV_TARBALL" "https://dist.schmorp.de/libev/libev-4.33.tar.gz"
tar -C "$WORKSPACE" -xzf "$LIBEV_TARBALL"

replace_dir "$DEPS_DIR/ngtcp2/ngtcp2/third-party/libev" "$WORKSPACE/libev-4.33"

# Update the version number on maintaining-dependencies.md
# and print the new version as the last line of the script as we need
# to add it to $GITHUB_ENV variable
finalize_version_update "ngtcp2" "$NEW_VERSION"
