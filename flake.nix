{
  description = "Fcitx 5 development environment";

  inputs.nixpkgs.url = "nixpkgs";

  outputs = { nixpkgs, ... }: {
    devShells = nixpkgs.lib.genAttrs [ "x86_64-linux" "aarch64-linux" ] (
      system:
      let
        pkgs = nixpkgs.legacyPackages.${system};
      in
      {
        default = pkgs.mkShell {
          inputsFrom = [ pkgs.fcitx5 ];
          buildInputs = [
            pkgs.libsysprof-capture
            pkgs.pcre2
            pkgs.dav1d
            pkgs.libxml2
          ];
          packages = [
            pkgs.ninja
            pkgs.xvfb
            pkgs.fcitx5
            pkgs.dbus
          ];
        };
      }
    );
  };
}
