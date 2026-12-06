{
  description = "Spotifast for Android: build environment";

  # Kept apart from the root flake.nix so the Android port leaves upstream's
  # files untouched. `nix develop ./android` from the repository root.
  inputs = {
    nixpkgs.url = "github:NixOS/nixpkgs/nixos-unstable";
    rust-overlay = {
      url = "github:oxalica/rust-overlay";
      inputs.nixpkgs.follows = "nixpkgs";
    };
  };

  outputs =
    { nixpkgs, rust-overlay, ... }:
    let
      system = "x86_64-linux";
      pkgs = import nixpkgs {
        inherit system;
        overlays = [ (import rust-overlay) ];
        config = {
          allowUnfree = true;
          android_sdk.accept_license = true;
        };
      };

      ndkVersion = "29.0.14206865";
      buildToolsVersion = "36.1.0";
      platformVersion = "36";

      android = pkgs.androidenv.composeAndroidPackages {
        platformVersions = [ platformVersion ];
        buildToolsVersions = [ buildToolsVersion ];
        includeNDK = true;
        ndkVersions = [ ndkVersion ];
        includeEmulator = false;
        includeSystemImages = false;
      };
      sdk = "${android.androidsdk}/libexec/android-sdk";

      # Same compiler as upstream (../rust-toolchain.toml), plus the Android target.
      rust = (pkgs.rust-bin.fromRustupToolchainFile ../rust-toolchain.toml).override {
        targets = [ "aarch64-linux-android" ];
      };

      # Soloist is a glibc program: its loader, glibc and the shims that let it
      # run in an app sandbox are built with an aarch64 glibc cross compiler.
      cross = pkgs.pkgsCross.aarch64-multiplatform;
    in
    {
      devShells.${system}.default = pkgs.mkShell {
        packages = [
          rust
          pkgs.cargo-ndk
          pkgs.jdk21
          pkgs.gradle
          android.platform-tools
          cross.stdenv.cc
          pkgs.python3
          pkgs.pkg-config
          pkgs.cmake
          pkgs.rustPlatform.bindgenHook
        ];

        ANDROID_HOME = sdk;
        ANDROID_SDK_ROOT = sdk;
        ANDROID_NDK_HOME = "${sdk}/ndk/${ndkVersion}";
        ANDROID_NDK_ROOT = "${sdk}/ndk/${ndkVersion}";
        JAVA_HOME = pkgs.jdk21.home;
        # Gradle's own aapt2 from Maven is a generic Linux binary that NixOS
        # cannot run; use the SDK's.
        GRADLE_OPTS = "-Dorg.gradle.project.android.aapt2FromMavenOverride=${sdk}/build-tools/${buildToolsVersion}/aapt2";
        # glibc and its runtime libraries for the Soloist bundle (android/soloist/build.sh).
        SOLOIST_CROSS_CC = "${cross.stdenv.cc}/bin/aarch64-unknown-linux-gnu-gcc";
        SOLOIST_GLIBC = "${cross.glibc}/lib";
        SOLOIST_GCC_LIB = "${cross.stdenv.cc.cc.lib}/aarch64-unknown-linux-gnu/lib";
      };
    };
}
