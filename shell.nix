{ pkgs ? import <nixpkgs> { } }:

pkgs.mkShell {
  nativeBuildInputs = with pkgs; [ cargo rustc pkg-config gnumake spirv-tools ] ++
    lib.optionals stdenv.hostPlatform.isLinux [ weston xwayland openbox xauth xprop ];
  buildInputs = with pkgs; [
    sdl3
    shaderc openssl vulkan-headers vulkan-loader vulkan-memory-allocator vulkan-validation-layers zlib
  ];
  VK_ADD_LAYER_PATH = "${pkgs.vulkan-validation-layers}/share/vulkan/explicit_layer.d";
  RECOMP_IN_SHELL = "1";
}
