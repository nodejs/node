def _llvm_toolchain_impl(ctx):
    # Find the workspace root by resolving a label in the main repository
    # This assumes the main repo is "@" or the default.
    workspace_root = ctx.path(Label("@//:BUILD.bazel")).dirname

    # Construct the path to the LLVM build directory within the workspace
    # ctx.attr.path should be relative to the workspace root,
    # e.g. "third_party/llvm-build/Release+Asserts"
    # We manually split and traverse because get_child handles one component.
    llvm_path = workspace_root
    for component in ctx.attr.path.split("/"):
        llvm_path = llvm_path.get_child(component)

    # Symlink top-level directories and files
    items = ["bin", "lib", "include", "share"]
    for item in items:
        # Check if the item exists before symlinking to avoid errors
        src_path = llvm_path.get_child(item)
        if src_path.exists:
            ctx.symlink(src_path, item)

    # Detect Clang resource version directory (e.g. "24") under lib/clang/.
    clang_version = "24"
    clang_lib_dir = llvm_path.get_child("lib").get_child("clang")
    if clang_lib_dir.exists:
        versions = [
            entry.basename
            for entry in clang_lib_dir.readdir()
            if entry.basename.isdigit() and entry.get_child("include").exists
        ]
        if versions:
            clang_version = sorted(versions, key = int)[-1]

    # On macOS, use the hermetic SDK from build/mac_files if present, otherwise
    # fall back to the active system SDK via xcrun.
    macos_sdk_root = ""
    is_macos = ctx.os.name.lower().startswith("mac")
    if is_macos:
        hermetic_sdk = (
            workspace_root
                .get_child("build")
                .get_child("mac_files")
                .get_child("xcode_binaries")
                .get_child("Contents")
                .get_child("Developer")
                .get_child("Platforms")
                .get_child("MacOSX.platform")
                .get_child("Developer")
                .get_child("SDKs")
                .get_child("MacOSX.sdk")
        )
        ctx.watch(hermetic_sdk)
        if hermetic_sdk.exists:
            macos_sdk_root = str(hermetic_sdk)
        else:
            res = ctx.execute(["xcrun", "--sdk", "macosx", "--show-sdk-path"])
            if res.return_code != 0:
                fail("Failed to find macOS SDK via xcrun --sdk macosx --show-sdk-path: " + res.stderr)
            macos_sdk_root = res.stdout.strip()

    false_bin = "/usr/bin/false" if is_macos else "/bin/false"

    # Create the config file
    config_content = (
        ctx.attr.config_file_content
            .replace("{WORKSPACE_ROOT}", str(workspace_root))
            .replace("{CLANG_VERSION}", clang_version)
            .replace("{MACOS_SDK_ROOT}", macos_sdk_root)
            .replace("{FALSE_BIN}", false_bin)
    )
    ctx.file("cc_toolchain_config.bzl", config_content)

    # Create the BUILD file
    ctx.file("BUILD.bazel", ctx.attr.build_file_content)

llvm_toolchain_repository = repository_rule(
    implementation = _llvm_toolchain_impl,
    attrs = {
        "path": attr.string(mandatory = True,
                            doc = "Path to the LLVM install directory relative to workspace root"),
        "build_file_content": attr.string(mandatory = True, doc = "Content of the BUILD file"),
        "config_file_content": attr.string(mandatory = True,
                                           doc = "Content of the cc_toolchain_config.bzl file"),
    },
    local = True,
    configure = True, # Indicates this rule depends on system configuration/files
)
