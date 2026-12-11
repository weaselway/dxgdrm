{
  description = "dxgdrm out-of-tree module for the WSL2 kernel (x86_64 and arm64)";

  # The kernel trees, kgcc and the module builder come from wsl-kernel, with
  # its own pinned nixpkgs; see WEASELWAY.md.
  inputs = {
    wsl-kernel.url = "github:weaselway/wsl-kernel";
    nixpkgs.follows = "wsl-kernel/nixpkgs";
  };

  outputs =
    {
      self,
      nixpkgs,
      wsl-kernel,
    }:
    let
      inherit (nixpkgs) lib;

      forAllSystems =
        f: lib.genAttrs [ "x86_64-linux" "aarch64-linux" ] (system: f nixpkgs.legacyPackages.${system});

      # 6.18.40.1 has no DRM core, 6.18.54.1 and later no KMS helpers. What is missing
      # is built as modules and shipped with dxgdrm, see build-drm-modules.sh.
      # (lib.hasInfix overflows the stack on a file this size.) `kl` is
      # wsl-kernel.lib for x86_64 or wsl-kernel.lib.arm64.
      configHas =
        kl: release: re:
        builtins.length (builtins.split re (builtins.readFile (kl.kernelConfig release))) > 1;
      drmModules =
        kl: release:
        let
          has = configHas kl release;
        in
        if has "\n# CONFIG_DRM is not set\n" then
          [
            "drivers/video/hdmi.ko"
            "drivers/gpu/drm/drm.ko"
            "drivers/gpu/drm/drm_kms_helper.ko"
          ]
        else if !has "\nCONFIG_DRM_KMS_HELPER=" then
          [ "drivers/gpu/drm/drm_kms_helper.ko" ]
        else
          [ ];

      # The DRM modules and dxgdrm, built in one copy of the kernel tree. The
      # package is a module root of its own: `modprobe -d <package> dxgdrm`
      # loads them in order.
      dxgdrmArgs =
        kl: release:
        let
          drm = drmModules kl release;
          # The arm64 kernels have no evdev, through which the compositor reads
          # weaselwayd's input devices. It is a leaf module, so the package
          # brings it along.
          evdev = lib.optional (!configHas kl release "\nCONFIG_INPUT_EVDEV=") "drivers/input/evdev.ko";
        in
        {
          pname = "dxgdrm";
          version = "0-${release}";
          inherit release;
          patches = lib.optional (drm != [ ]) ./kernel-drm-as-modules.patch;
          config = lib.optionalString (evdev != [ ]) "-m INPUT_EVDEV";
          allowed = "INPUT_EVDEV";
          # evdev first: each in-tree build rewrites modules-only.symvers, and
          # dxgdrm needs the DRM modules' exports from it.
          preBuild =
            lib.optionalString (evdev != [ ]) ''
              make $makeFlags -j$NIX_BUILD_CORES ${toString evdev}
            ''
            + lib.optionalString (drm != [ ]) ''
              bash ${./build-drm-modules.sh} $makeFlags -j$NIX_BUILD_CORES
            '';
          external = lib.cleanSource self;
          install = drm ++ evdev ++ [ "M/dxgdrm.ko" ];
          # The modules' BTF refers to the type IDs of the rebuilt vmlinux, not
          # WSL's. The arm64 kernels refuse such a module ("BTF: -22", no
          # MODULE_ALLOW_BTF_MISMATCH); without BTF they skip the check.
          postInstall = ''
            for ko in $out/lib/modules/*/extra/*.ko; do
              "$CROSS_COMPILE"objcopy --remove-section=.BTF --remove-section=.BTF.base "$ko"
            done
            install -Dm644 ${./99-dxgdrm.rules} $out/lib/udev/rules.d/99-dxgdrm.rules
          '';
        };

      perSystem =
        pkgs:
        let
          k = wsl-kernel.legacyPackages.${pkgs.stdenv.hostPlatform.system};
          inherit (wsl-kernel.lib) latest releases;

          modules = lib.genAttrs releases (release: k.mkModules (dxgdrmArgs wsl-kernel.lib release));

          # The same for the arm64 kernel of WSL on Windows on ARM.
          arm64 = wsl-kernel.lib.arm64;
          modulesArm64 = lib.genAttrs arm64.releases (release: k.arm64.mkModules (dxgdrmArgs arm64 release));
          dxgdrm-all-arm64 = pkgs.symlinkJoin {
            name = "dxgdrm-all-arm64";
            paths = lib.attrValues modulesArm64;
          };

          # One package for every supported kernel, laid out as
          # lib/modules/<release>/extra/dxgdrm.ko. The loader picks the one
          # matching `uname -r`.
          dxgdrm-all = pkgs.symlinkJoin {
            name = "dxgdrm-all";
            paths = lib.attrValues modules;
          };

          # The newest tree with the DRM modules built, for `make` in the dev
          # shell. Built on demand only; nothing ships it.
          devTree = k.mkModules (
            dxgdrmArgs wsl-kernel.lib latest
            // {
              pname = "dxgdrm-dev-tree";
              external = null;
              install = drmModules wsl-kernel.lib latest;
              postInstall = ''
                mkdir -p $out/tree
                cp -a . $out/tree/
              '';
              disallowedReferences = [ ];
            }
          );
        in
        {
          packages =
            lib.mapAttrs' (release: drv: lib.nameValuePair "dxgdrm-${release}" drv) modules
            // {
              inherit dxgdrm-all dxgdrm-all-arm64;
              dxgdrm = modules.${latest};
              dxgdrm-arm64 = modulesArm64.${arm64.latest};
              default = dxgdrm-all;
            }
            // lib.mapAttrs' (release: drv: lib.nameValuePair "dxgdrm-arm64-${release}" drv) modulesArm64;

          devShell = pkgs.mkShell (
            k.kbuildEnv
            // {
              packages = k.kbuildTools ++ [ pkgs.git ];
              hardeningDisable = [ "all" ];

              KDIR = "${devTree}/tree";

              shellHook = ''
                echo "kernel tree: $KDIR (${latest})"
                echo "compiler:    $KGCC"
                echo "build with:  make"
              '';
            }
          );
        };
    in
    {
      lib.kernelReleases = wsl-kernel.lib.releases;

      packages = forAllSystems (pkgs: (perSystem pkgs).packages);
      devShells = forAllSystems (pkgs: {
        default = (perSystem pkgs).devShell;
      });
    };
}
