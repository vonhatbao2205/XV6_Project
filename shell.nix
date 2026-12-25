{ pkgs ? import <nixpkgs> {} }:

pkgs.mkShell {
  packages = with pkgs; [
    pkgsCross.riscv64-embedded.buildPackages.gcc
    gcc
    gnumake
    qemu
    bc
    perl
    tcpdump
    (python3.withPackages (ps: [ ps.pexpect ]))
  ];

  # The Makefile does not auto-detect Nix's bare-metal compiler prefix.
  TOOLPREFIX = "riscv64-none-elf-";
}
