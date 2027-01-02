{
  pinFile ? ./pkgs.nix,
  shellFile ? ../../shell.nix,
  jsonFile ? ../perfetto/trace_processor_shell.json,
  system ? "aarch64-linux",
}:
let
  pkgs = import pinFile {
    inherit system;
    overlays = [
      (final: prev: {
        # Disable compiling tools we do not use
        perfetto = prev.perfetto.overrideAttrs (old: {
          gnFlags = old.gnFlags ++ [
            "enable_perfetto_x64_cpu_opt=false"
            ''extra_target_ldflags="-static"''
          ];
          doCheck = false;
          ninjaFlags = [ "trace_processor_shell" ];
          installPhase = "install -Dt $tools/bin $ninjaFlags";
          nativeInstallCheckInputs = [ ];
        });
      })
    ];
    crossOverlays = [
      (
        final: prev:
        prev.lib.optionalAttrs (prev.stdenv.hostPlatform.system == "s390x-linux") (
          let
            zlib = prev.zlib.overrideAttrs (old: {
              postPatch =
                old.postPatch
                # musl only defines HWCAP_S390_VXRS; glibc defines HWCAP_S390_VX as its alias.
                + ''
                  substituteInPlace contrib/crc32vx/crc32_vx.c \
                    --replace-fail 'HWCAP_S390_VX)' 'HWCAP_S390_VXRS)'
                '';
            });
          in
          {
            protobuf = prev.protobuf.override { inherit zlib; };
            perfetto = prev.perfetto.override {
              inherit zlib;
              sqlite = prev.sqlite.override { inherit zlib; };
            };
          }
        )
      )
    ];
  };
  update =
    key: entry:
    let
      crossPkgs = pkgs.pkgsCross.${entry.crossSystem}.pkgsStatic;
      inherit (crossPkgs.perfetto.stdenv.hostPlatform) isStatic isMusl config;
    in
    assert pkgs.lib.assertMsg isStatic
      "${key} (${entry.crossSystem}) must be statically linked (got ${config})";
    assert pkgs.lib.assertMsg isMusl "${key} (${entry.crossSystem}) must target musl (got ${config})";
    entry
    // {
      storePath =
        (import shellFile {
          pkgs = crossPkgs;
          withPerfetto = true;
        }).TRACE_PROCESSOR_SHELL_PATH;
    };
  rawData = builtins.mapAttrs update (builtins.fromJSON (builtins.readFile jsonFile));
in
# The store paths keep their string context, so building this also builds them.
(pkgs.formats.json { }).generate "trace_processor_shell.json" rawData
// {
  # Exposing the raw data so the JSON can be generated without needing to actually cross-compile,
  # allowing to generate the file from a non-aarch64-linux machine.
  inherit rawData;
}
