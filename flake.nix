{
  description = "Local emulator for the Raspberry Pi Pico Lua web IDE";

  inputs = {
    nixpkgs.url = "github:NixOS/nixpkgs/nixos-unstable";
  };

  outputs = { self, nixpkgs }:
    let
      systems = [
        "x86_64-linux"
        "aarch64-linux"
      ];
      forAllSystems = f:
        nixpkgs.lib.genAttrs systems (system: f nixpkgs.legacyPackages.${system});
    in {
      devShells = forAllSystems (pkgs: {
        default = pkgs.mkShell {
          packages = [
            pkgs.python3
            pkgs.lua5_4
          ];
          shellHook = ''
            echo "Pico web IDE emulator"
            echo "  python3 -m webide"
            echo "  python3 -m webide --help"
            echo "Lua: $(command -v lua)"
          '';
        };
      });
    };
}
