# Keep the Linux QML compiler at the same Qt release as the UCRT64 libraries.
let
  pkgs = import (builtins.fetchTarball {
    url = "https://releases.nixos.org/nixpkgs/nixpkgs-27.05pre1152040.dc6ea0273c33/nixexprs.tar.zst";
    sha256 = "sha256-9Dq2kXFTMP0NRAIMPKDtOyJBb7jVfp2XY1SnJJqWc7g=";
  }) { system = "x86_64-linux"; };
  win = pkgs.pkgsCross.mingw-ucrt-x86_64;
  # MSYS2's OpenSSL .pc files repeat prefix, which classic pkg-config rejects.
  pkgConfig = pkgs.writeShellScriptBin "pkg-config" ''
    exec ${pkgs.pkgconf-unwrapped}/bin/pkgconf "$@"
  '';
  qtHost = pkgs.symlinkJoin {
    name = "qt6-host";
    paths = with pkgs.qt6; [ qtbase qtdeclarative ];
  };
in {
  inherit (pkgs) nsis;
  wine = pkgs.wineWow64Packages.stable;
  environment = pkgs.writeText "windows-env" ''
    export PATH=${win.stdenv.cc}/bin:${pkgConfig}/bin:${pkgs.cmake}/bin:${pkgs.ninja}/bin:${pkgs.llvmPackages_latest.clang-unwrapped}/bin:$PATH
    export CPPFLAGS="-isystem ${win.windows.mcfgthreads.dev}/include -isystem ${win.windows.pthreads}/include -isystem ${pkgs.vulkan-memory-allocator}/include"
    export LDFLAGS="-L${win.windows.mcfgthreads}/lib -L${win.windows.pthreads}/lib"
    export MCF_BIN=${win.windows.mcfgthreads}/bin
    qt_host=${qtHost}
  '';
}
