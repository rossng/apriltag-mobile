{
  description = "AprilTag Mobile - Detect AprilTags from your camera in the browser";

  inputs = {
    nixpkgs.url = "github:NixOS/nixpkgs/nixos-unstable";
    flake-utils.url = "github:numtide/flake-utils";
    # Pinned, since ./wasm/quad_thresh.c replaces some of the library and depends
    # on its internals. See the README for how to update it.
    apriltag-src = {
      url = "github:AprilRobotics/apriltag/b7c0ebe9aa20f82ec7a828579004f9e706bfecd9";
      flake = false;
    };
  };

  outputs =
    {
      self,
      nixpkgs,
      flake-utils,
      apriltag-src,
    }:
    flake-utils.lib.eachDefaultSystem (
      system:
      let
        pkgs = nixpkgs.legacyPackages.${system};

        # Compiles the AprilRobotics/apriltag C sources together with the
        # wrapper in ./wasm/apriltag_wasm.c to `output`, a .js file with a .wasm
        # file beside it. With `simd`, two of the library's sources are replaced
        # by faster versions in ./wasm, which include the originals. Without it,
        # the library is unmodified.
        compile =
          {
            output,
            environment,
            simd,
            flags ? "",
          }:
          let
            replaced = if simd then "_pywrap|_quad_thresh|" else "_pywrap";
          in
          ''
            export HOME=$TMPDIR
            emcc -O3 ${pkgs.lib.optionalString simd "-msimd128"} \
              -s MODULARIZE=1 \
              -s EXPORT_ES6 \
              -s ENVIRONMENT=${environment} \
              -s ALLOW_MEMORY_GROWTH=1 \
              -s EXPORTED_RUNTIME_METHODS='["ccall", "HEAPU8", "HEAPF64"]' \
              -I${apriltag-src} \
              ${flags} \
              -o ${output} \
              $(ls ${apriltag-src}/*.c ${apriltag-src}/common/*.c | grep -v -E '/apriltag(${replaced})\.c$') \
              ${./wasm/apriltag_wasm.c} \
              ${pkgs.lib.optionalString simd "${./wasm/detector.c} ${./wasm/quad_thresh.c}"}
          '';

        # Builds the AprilTag detector to WebAssembly. Produces
        # apriltag_wasm.{js,wasm,d.ts}, and apriltag_wasm_fallback.{js,wasm,d.ts}
        # for browsers without SIMD.
        apriltagWasm = pkgs.stdenv.mkDerivation {
          pname = "apriltag-wasm";
          version = builtins.substring 0 7 apriltag-src.rev;

          nativeBuildInputs = [
            pkgs.emscripten
            pkgs.typescript
          ];

          dontUnpack = true;

          buildPhase = ''
            runHook preBuild

            mkdir -p out
            ${compile {
              output = "out/apriltag_wasm.js";
              environment = "worker";
              simd = true;
              flags = "--emit-tsd apriltag_wasm.d.ts";
            }}
            ${compile {
              output = "out/apriltag_wasm_fallback.js";
              environment = "worker";
              simd = false;
              flags = "--emit-tsd apriltag_wasm_fallback.d.ts";
            }}

            runHook postBuild
          '';

          installPhase = ''
            runHook preInstall
            mkdir -p $out
            cp out/apriltag_wasm{,_fallback}.{js,wasm,d.ts} $out/

            # BSD attribution for the binary distribution.
            install -m 644 ${apriltag-src}/LICENSE.md        $out/LICENSE.apriltag
            install -m 644 ${./wasm/NOTICE.md}               $out/NOTICE.md

            runHook postInstall
          '';
        };

        # The detector built for Node, with and without the faster versions of
        # the library's sources, for ./wasm/compare.mjs.
        comparisonWasm = pkgs.runCommand "apriltag-wasm-comparison" {
          nativeBuildInputs = [ pkgs.emscripten ];
        } ''
          mkdir -p $out
          ${compile {
            output = "$out/upstream.mjs";
            environment = "node";
            simd = false;
          }}
          ${compile {
            output = "$out/ours.mjs";
            environment = "node";
            simd = true;
          }}
        '';

        # Copy the build artifacts into the source tree:
        #   - public/        gets the license text, which Vite copies
        #                    verbatim into the deployed site so the binary
        #                    distribution carries the required BSD attribution.
        #   - src/apriltag/  is consumed by Vite at bundle time: the .wasm
        #                    must sit next to apriltag_wasm.js so Vite can
        #                    resolve the new URL('apriltag_wasm.wasm',
        #                    import.meta.url) reference and emit it as an
        #                    asset; the .d.ts provides types to TypeScript.
        installWasm = pkgs.writeShellScript "install-apriltag-wasm" ''
          set -euo pipefail
          mkdir -p public src/apriltag
          install -m 644 ${apriltagWasm}/LICENSE.apriltag                  public/LICENSE.apriltag
          install -m 644 ${apriltagWasm}/NOTICE.md                         public/NOTICE.md
          install -m 644 ${apriltagWasm}/apriltag_wasm{,_fallback}.{js,wasm,d.ts} src/apriltag/
          echo "✓ WASM artifacts and license notices installed to public/ and src/apriltag/"
        '';
      in
      {
        packages = {
          apriltagWasm = apriltagWasm;
          default = apriltagWasm;
        };

        devShells.default = pkgs.mkShell {
          packages = with pkgs; [
            emscripten
            nodejs
            nodePackages.npm
          ];
        };

        apps.build = {
          type = "app";
          program = toString installWasm;
        };

        apps.serve = {
          type = "app";
          program = toString (
            pkgs.writeShellScript "apriltag-mobile-serve" ''
              set -euo pipefail
              export PATH=${
                pkgs.lib.makeBinPath [
                  pkgs.nodejs
                  pkgs.nodePackages.npm
                ]
              }:$PATH
              ${installWasm}
              [ -d node_modules ] || npm install
              exec npm run dev
            ''
          );
        };

        # Compares the speed and accuracy of the detector with upstream's.
        apps.compare = {
          type = "app";
          program = toString (
            pkgs.writeShellScript "apriltag-mobile-compare" ''
              exec ${pkgs.nodejs}/bin/node ${./wasm/compare.mjs} \
                ${comparisonWasm}/upstream.mjs ${comparisonWasm}/ours.mjs "$@"
            ''
          );
        };

        apps.default = self.apps.${system}.build;
      }
    );
}
