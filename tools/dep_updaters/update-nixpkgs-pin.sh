#!/bin/sh
set -ex
# Shell script to update Nixpkgs pin in the source tree to the most recent
# version on the unstable channel, and the 26.05 one for Intel Mac support.

BASE_DIR=$(cd "$(dirname "$0")/../.." && pwd)
NIXPKGS_PIN_FILE="$BASE_DIR/tools/nix/pkgs.nix"
NIXPKGS_COMPAT_PIN_FILE="$BASE_DIR/tools/nix/pkgs-26.05.nix"
OPENSSL_MATRIX_FILE="$BASE_DIR/tools/nix/openssl-matrix.nix"
TRACE_PROCESSOR_FILE_GENERATOR="$BASE_DIR/tools/nix/cross-compile-perfetto-tools.nix"
TRACE_PROCESSOR_FILE="$BASE_DIR/tools/perfetto/trace_processor_shell.json"

NIXPKGS_REPO=$(grep -m 1 'repo =' "$NIXPKGS_PIN_FILE" | awk -F'"' '{ print $2 }')
CURRENT_VERSION_SHA1=$(grep -m 1 'rev =' "$NIXPKGS_PIN_FILE" | awk -F'"' '{ print $2 }')

NEW_UPSTREAM_SHA1=$(git ls-remote "$NIXPKGS_REPO.git" nixpkgs-unstable | awk '{print $1}')
NEW_VERSION=$(echo "$NEW_UPSTREAM_SHA1" | head -c 35)


# shellcheck disable=SC1091
. "$BASE_DIR/tools/dep_updaters/utils.sh"

compare_dependency_version "nixpkgs-unstable" "$CURRENT_VERSION_SHA1" "$NEW_UPSTREAM_SHA1"

update_pkgs_file() {
  PIN_FILE=$1
  PREVIOUS_SHA1=$2
  UPSTREAM_SHA1=$3

  CURRENT_TARBALL_HASH=$(grep -m 1 'sha256 =' "$PIN_FILE" | awk -F'"' '{ print $2 }')
  NEW_TARBALL_HASH=$(nix-prefetch-url --unpack "$NIXPKGS_REPO/archive/$UPSTREAM_SHA1.tar.gz")

  TMP_FILE=$(mktemp)
  sed "s/$PREVIOUS_SHA1/$UPSTREAM_SHA1/;s/$CURRENT_TARBALL_HASH/$NEW_TARBALL_HASH/" "$PIN_FILE" > "$TMP_FILE"
  mv "$TMP_FILE" "$PIN_FILE"
}

update_pkgs_file "$NIXPKGS_PIN_FILE" "$CURRENT_VERSION_SHA1" "$NEW_UPSTREAM_SHA1"

# Unstable channel no longer supports Intel architecture for macOS. We can use the 26.05 channel
# to keep testing on that platform for a little longer.
# TODO: remove this when 26.05 is EOL (end of 2026)
COMPAT_VERSION_SHA1=$(grep -m 1 'rev =' "$NIXPKGS_COMPAT_PIN_FILE" | awk -F'"' '{ print $2 }')
COMPAT_UPSTREAM_SHA1=$(git ls-remote "$NIXPKGS_REPO.git" nixpkgs-26.05-darwin | awk '{print $1}')
update_pkgs_file "$NIXPKGS_COMPAT_PIN_FILE" "$COMPAT_VERSION_SHA1" "$COMPAT_UPSTREAM_SHA1"

# === Update openssl-matrix.nix ===
# When bumping the pin, we want to update the openssl-matrix.nix file to keep the list in sync nixpkgs
# i.e. add newly added release lines, remove newly dropped release lines), and make sure the "openssl"
# attribute still refers to the same release line as the bundled version in deps/openssl/.

OPENSSL_MAJOR=$(awk -F= '/^MAJOR=[0-9]+$/ { print $2; exit }' "$BASE_DIR/deps/openssl/openssl/VERSION.dat")
OPENSSL_MINOR=$(awk -F= '/^MINOR=[0-9]+$/ { print $2; exit }' "$BASE_DIR/deps/openssl/openssl/VERSION.dat")

nix-instantiate -I "nixpkgs=$NIXPKGS_PIN_FILE" --eval --strict --json -E "
  let
    pkgs = import <nixpkgs> {};
    opensslAttrs = builtins.filter
      (n: builtins.match \"openssl_[0-9]+(_[0-9]+)?\" n != null)
      (builtins.attrNames pkgs);
    extraMatrixAttrs = [ \"boringssl\" ];
    default = builtins.head (builtins.filter (n:
      let
        inherit (pkgs.lib) versions;
        t = builtins.tryEval pkgs.\${n};
        v = if t.success then builtins.tryEval t.value.version else t;
        majorVersion = pkgs.lib.optionalString v.success (versions.major v.value);
        minorVersion = pkgs.lib.optionalString v.success (versions.minor v.value);
      in
        majorVersion == ''$OPENSSL_MAJOR'' && minorVersion == ''$OPENSSL_MINOR'') opensslAttrs);
    attrs = builtins.filter
      (n:
        let t = builtins.tryEval pkgs.\${n}; in
        n != default && t.success && (builtins.tryEval t.value.version).success
      )
      (opensslAttrs ++ extraMatrixAttrs);
  in
  {
    inherit attrs default;
    permittedInsecurePackages = builtins.map (attr: pkgs.\${attr}.name) (
      builtins.filter (attr: (pkgs.\${attr}.meta.insecure)) attrs
    );
  }
" | jq -r '"{
  pkgs ? import ./pkgs.nix {
    config.permittedInsecurePackages = [\(
    .permittedInsecurePackages |
      if length == 0 then
        " "
      elif length == 1 then
        " \(first | @json) "
      else
        "\n      \(map(@json) | join("\n      "))\n    "
      end
    )];
  },
}:

{
  # \"default\" OpenSSL release line, should be kept in sync with the bundled version:
  openssl = pkgs.\(.default);

  # Other OpenSSL variants we want to test for:
  inherit (pkgs)
    \(.attrs | sort | join("\n    "))
    ;

  openssl_fips = import ./openssl-fips.nix { };
}"' > "$OPENSSL_MATRIX_FILE"

JSON=$(
  nix-instantiate \
    -I "nixpkgs=$NIXPKGS_PIN_FILE" \
    --eval --strict --json \
    --arg jsonFile "$TRACE_PROCESSOR_FILE" \
    "$TRACE_PROCESSOR_FILE_GENERATOR" -A rawData \
  | jq
)
echo "$JSON" > "$TRACE_PROCESSOR_FILE"

cat -<<EOF
All done!

Please git add and commit the new version:

$ git add $NIXPKGS_PIN_FILE $OPENSSL_MATRIX_FILE $TRACE_PROCESSOR_FILE
$ git commit -m 'tools: bump nixpkgs-unstable pin to $NEW_VERSION'
EOF

# The last line of the script should always print the new version,
# as we need to add it to $GITHUB_ENV variable.
echo "NEW_VERSION=$NEW_VERSION"
