{ pkgs ? import <nixpkgs> { } }:

pkgs.mkShell {
  nativeBuildInputs = with pkgs; [
    cargo rustc pkg-config gnumake spirv-tools cmake ninja qt6.wrapQtAppsHook
    ccache sccache
    (python3.withPackages (ps: [ ps.pillow ]))
  ] ++
    lib.optionals stdenv.hostPlatform.isLinux [ mold weston xwayland openbox xauth xprop ] ++
    # Compiles the recompiled programs. Unwrapped, so that it adds no flags and leaves cc alone.
    lib.optionals (stdenv.hostPlatform.isLinux && (stdenv.hostPlatform.isx86_64 || stdenv.hostPlatform.isAarch64)) [ llvmPackages_latest.clang-unwrapped ];
  buildInputs = with pkgs; [
    sdl3
    qt6.qtbase qt6.qtdeclarative qt6.qtshadertools qt6.qtwayland
    shaderc openssl vulkan-headers vulkan-loader vulkan-memory-allocator vulkan-validation-layers zlib
    ffmpeg
  ];
  VK_ADD_LAYER_PATH = "${pkgs.vulkan-validation-layers}/share/vulkan/explicit_layer.d";
  CAFE_QML_DIR = "${pkgs.qt6.qtdeclarative}/lib/qt-6/qml";
  RECOMP_IN_SHELL = "1";

  shellHook = ''
    # Cargo gives caller RUSTFLAGS priority. Keep the linker flag off cross targets.
    _target_flags=CARGO_TARGET_${pkgs.lib.toUpper (builtins.replaceStrings [ "-" ] [ "_" ] pkgs.stdenv.hostPlatform.rust.rustcTarget)}_RUSTFLAGS
    if [ -z "''${!_target_flags+x}''${CARGO_BUILD_RUSTFLAGS+x}" ] \
        && [ "$(uname -s)" = Linux ] && command -v mold >/dev/null 2>&1; then
      export "$_target_flags=-C link-arg=-fuse-ld=mold"
    fi
    unset _target_flags
    if [ "''${RECOMP_NO_CACHE:-0}" != "1" ]; then
      _cache_root="''${XDG_CACHE_HOME:-''${HOME:+$HOME/.cache}}"
      if [ -n "$_cache_root" ]; then
        if command -v sccache >/dev/null 2>&1 && [ -z "''${RUSTC_WRAPPER:-}" ]; then
          export RUSTC_WRAPPER="sccache"
          export SCCACHE_DIR="''${SCCACHE_DIR:-$_cache_root/sccache}"
        fi
        case "''${RUSTC_WRAPPER:-}" in
          sccache|*/sccache)
            # sccache cannot reuse incremental Rust compilations.
            export CARGO_INCREMENTAL="''${CARGO_INCREMENTAL:-0}"
            ;;
        esac
        if command -v ccache >/dev/null 2>&1; then
          export CCACHE_DIR="''${CCACHE_DIR:-$_cache_root/ccache}"
          export CCACHE_COMPILERCHECK="''${CCACHE_COMPILERCHECK:-content}"
          export CCACHE_SLOPPINESS="''${CCACHE_SLOPPINESS:-time_macros}"
          # Worktrees share objects only when neither absolute paths nor the working directory are
          # hashed. Debug info in a shared object names the worktree that compiled it.
          export CCACHE_BASEDIR="''${CCACHE_BASEDIR:-''${RECOMP_REPO:-$(git rev-parse --show-toplevel 2>/dev/null || pwd)}}"
          export CCACHE_NOHASHDIR="''${CCACHE_NOHASHDIR:-1}"
          export CCACHE_MAXSIZE="''${CCACHE_MAXSIZE:-20G}"
          _ccache_bin="$_cache_root/rpxrecomp-ccache-bin"
          _ccache_exe="$(command -v ccache)"
          mkdir -p "$_ccache_bin"
          for _tool in cc c++ gcc g++; do
            if [ "$(readlink "$_ccache_bin/$_tool" 2>/dev/null)" != "$_ccache_exe" ]; then
              ln -s "$_ccache_exe" "$_ccache_bin/.$_tool.$$" \
                && mv -f "$_ccache_bin/.$_tool.$$" "$_ccache_bin/$_tool"
            fi
          done
          case "$PATH" in
            "$_ccache_bin:"*) ;;
            *) export PATH="$_ccache_bin:$PATH" ;;
          esac
          unset _ccache_bin _ccache_exe _tool
        fi
      fi
      unset _cache_root
    fi
  '';
}
