{ pkgs ? import <nixpkgs> { } }:

pkgs.mkShell {
  nativeBuildInputs = with pkgs; [
    cargo rustc pkg-config gnumake spirv-tools cmake ninja qt6.wrapQtAppsHook
    (python3.withPackages (ps: [ ps.pillow ]))
  ] ++
    lib.optionals stdenv.hostPlatform.isLinux [ weston xwayland openbox xauth xprop ];
  buildInputs = with pkgs; [
    sdl3
    qt6.qtbase qt6.qtdeclarative qt6.qtshadertools qt6.qtwayland
    shaderc openssl vulkan-headers vulkan-loader vulkan-memory-allocator vulkan-validation-layers zlib
    ffmpeg
  ];
  VK_ADD_LAYER_PATH = "${pkgs.vulkan-validation-layers}/share/vulkan/explicit_layer.d";
  CAFE_QML_DIR = "${pkgs.qt6.qtdeclarative}/lib/qt-6/qml";
  RECOMP_IN_SHELL = "1";
}
