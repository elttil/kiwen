# SPDX-License-Identifier: 0BSD
{
  description = "Salsola cross toolchain (x86_64-salsola-gcc/-ld/-as/-ar) and dev shell";

  # Pinned to the channel this toolchain was built/verified against. Bump
  # deliberately (nix flake update) rather than letting it drift.
  inputs.nixpkgs.url = "github:NixOS/nixpkgs/nixos-26.05";

  outputs = { self, nixpkgs }:
    let
      systems = [ "x86_64-linux" "aarch64-linux" ];
      forAllSystems = f: nixpkgs.lib.genAttrs systems f;
    in
    {
      # nix build .#gccSalsola / .#binutilsSalsola / .#rustSalsola
      packages = forAllSystems (system:
        let
          pkgs = import nixpkgs { inherit system; };
          toolchain = import ./toolchain { inherit pkgs; };
        in
        {
          inherit (toolchain) binutilsSalsola gccSalsola rustSalsola;
          default = toolchain.gccSalsola;
        });

      # nix develop
      devShells = forAllSystems (system:
        let pkgs = import nixpkgs { inherit system; };
        in {
          default = import ./shell.nix { inherit pkgs; };
        });
    };
}
