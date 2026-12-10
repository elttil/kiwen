# SPDX-License-Identifier: 0BSD
{
  description = "Salsola cross toolchain (x86_64-salsola-gcc/-ld/-as/-ar) and dev shell";

  inputs.nixpkgs.url = "github:NixOS/nixpkgs/nixos-26.05";

  outputs = { self, nixpkgs }:
    let
      systems = [ "x86_64-linux" ];
      forAllSystems = f: nixpkgs.lib.genAttrs systems f;
    in
    {
      packages = forAllSystems (system:
        let
          pkgs = import nixpkgs { inherit system; };
          toolchain = import ./toolchain { inherit pkgs; };
        in
        {
          inherit (toolchain) binutilsSalsola gccSalsola rustSalsola;
          default = toolchain.gccSalsola;
        });

      devShells = forAllSystems (system:
        let pkgs = import nixpkgs { inherit system; };
        in {
          default = import ./shell.nix { inherit pkgs; };
        });
    };
}
