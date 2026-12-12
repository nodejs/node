arg:
let
  repo = "https://github.com/NixOS/nixpkgs";
  rev = "0239e8531fa85b5e6c75eb4bac462c20a9aae230";
  nixpkgs = import (builtins.fetchTarball {
    url = "${repo}/archive/${rev}.tar.gz";
    sha256 = "03y9fkwbr071xms0n4g41c34s508g1w8d3vy61v2g73jjb8nfry9";
  }) arg;
in
# Unstable channel no longer supports Intel architecture for macOS. We can use the 26.05 channel
# to keep testing on that platform for a little longer.
# TODO: remove this when 26.05 is EOL (end of 2026)
if builtins.currentSystem == "x86_64-darwin" then
  (import ./pkgs-26.05.nix arg)
else
  nixpkgs
  // {
    # OpenSSL 3.0.x was removed from unstable, but we want to keep testing it.
    inherit (import ./pkgs-26.05.nix arg)
      openssl_3
      ;

    boringssl =
      let
        inherit (nixpkgs) boringssl lib writeTextFile;
      in
      # BoringSSL does not install the openssl.pc metadata required by configure.
      # https://boringssl-review.googlesource.com/c/boringssl/+/104208
      writeTextFile {
        inherit (boringssl) name;
        passthru = { inherit (boringssl) version; };
        destination = "/lib/pkgconfig/openssl.pc";
        text = ''
          Name: BoringSSL
          Description: BoringSSL cryptography library
          Version: ${boringssl.version}
          Libs: -L${lib.getLib boringssl}/lib -lcrypto -lssl
          Cflags: -I${lib.getInclude boringssl}/include
        '';
      };

    # TODO: remove this pin
    perfetto = nixpkgs.callPackage (nixpkgs.fetchurl {
      url = "https://github.com/NixOS/nixpkgs/raw/031337d1514e5643c136717bcaacfe08aaa52155/pkgs/by-name/pe/perfetto/package.nix";
      hash = "sha256-fQky1fk5nYrkuMb2QfS0VAtTfF8Z4pGZ5AdiQfO1bVo=";
    }) {};
  }
