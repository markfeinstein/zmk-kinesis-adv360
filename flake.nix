{
  description = "Standalone validation shell for zmk-kinesis-adv360";

  inputs = {
    nixpkgs.url = "github:NixOS/nixpkgs/nixos-26.05";
    zephyr-nix.url = "github:nix-community/zephyr-nix/6966fb1cbf2fdb494bea3062c5e8e7d44dd8ac9c";
    zephyr.url = "github:zmkfirmware/zephyr/10ba6d0cb38bc3d258775d27982f707599320085";
    zephyr.flake = false;
    zephyr-nix.inputs.zephyr.follows = "zephyr";
    zephyr-nix.inputs.nixpkgs.follows = "nixpkgs";
  };

  outputs = { nixpkgs, zephyr-nix, ... }:
    let
      systems = [ "x86_64-linux" "aarch64-linux" "x86_64-darwin" "aarch64-darwin" ];
      forAllSystems = f: nixpkgs.lib.genAttrs systems (system: f {
        pkgs = nixpkgs.legacyPackages.${system};
        zephyrPkgs = zephyr-nix.packages.${system};
      });
    in {
      devShells = forAllSystems ({ pkgs, zephyrPkgs }:
        let
          pythonEnv = pkgs.python3.withPackages (ps: with ps; [
            west
            pyelftools
            pyyaml
            protobuf
            pyserial
          ]);
          sdk = zephyrPkgs.sdk-0_16.override { targets = [ "arm-zephyr-eabi" ]; };
        in {
          zephyr = pkgs.mkShellNoCC {
            packages = [
              pkgs.ccache
              pkgs.cmake
              pkgs.dtc
              pkgs.git
              pkgs.ninja
              pkgs.protobuf
              pythonEnv
              sdk
            ];
            env = {
              ZEPHYR_TOOLCHAIN_VARIANT = "zephyr";
              PYTHONPATH = "${pythonEnv}/${pkgs.python3.sitePackages}";
            };
          };
          default = pkgs.mkShellNoCC {
            packages = [ pkgs.git pythonEnv ];
          };
        });

      formatter = forAllSystems ({ pkgs, ... }: pkgs.nixfmt-rfc-style);
    };
}
