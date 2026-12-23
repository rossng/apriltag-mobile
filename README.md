# AprilTag Mobile Detector

A mobile-first web app for detecting AprilTags using your device's camera. The
detector is the upstream [AprilRobotics/apriltag](https://github.com/AprilRobotics/apriltag)
C library compiled to WebAssembly via Emscripten, driven from TypeScript /
[Solid](https://www.solidjs.com/).

## Linking to Tags

A link can open the app ready to find particular tags, given their family and
their IDs or ranges of IDs:

<https://www.rossng.eu/apriltag-mobile/?family=tagStandard52h13&ids=35000,42631-42640>

The address follows the search as it's edited. Share Link, beside the search
and under collected tags, makes these links too. Without `ids`, a link just
selects the family; without `family`, the IDs are for tag36h11.

## Local Development

The whole build is driven by Nix. `apriltag-src` is fetched as a flake input
(pinned in `flake.nix`) and compiled to WASM alongside the small wrapper in
`wasm/apriltag_wasm.c`. The slowest parts of the library are replaced by faster
SIMD versions in `wasm/quad_thresh.c` and `wasm/detector.c`. Browsers without
SIMD load a second build, `apriltag_wasm_fallback`, of the unmodified library.

```bash
git clone https://github.com/rossng/apriltag-mobile.git
cd apriltag-mobile

# Build the WASM module and start the dev server:
nix run .#serve

# Or build the WASM artifacts only:
nix run .#build

# Or get a shell with emcc, node, and npm available:
nix develop
```

To test the app on a phone, open `/test-tags/` on another screen (e.g.
<http://localhost:3000/test-tags/>; it isn't linked from the app). It shows a
page of tags, with controls for the family, size and IDs, each of which can be
randomised. Its settings are kept in the URL.

To check the speed and accuracy of the detector against unmodified upstream, on
random images of tags:

```bash
nix run .#compare
```

To update the apriltag library:

1. Look for changes to `apriltag_quad_thresh.c`, and to `refine_edges()` in
   `apriltag.c`, upstream since the commit pinned in `flake.nix`. Carry any that
   matter over to `wasm/quad_thresh.c` and `wasm/detector.c`, which replace them.
2. Change the commit in `flake.nix`, and run `nix flake lock`.
3. Run `nix run .#compare`, then `nix run .#build` and the tests.

## License

The mobile app code, including the WebAssembly wrapper in `wasm/`, is MIT
licensed. The compiled WebAssembly module links in the BSD-2-Clause licensed
[AprilTag](https://github.com/AprilRobotics/apriltag) library (Regents of the
University of Michigan); see [`wasm/NOTICE.md`](./wasm/NOTICE.md). The build
copies its license text into `public/` so the deployed site ships it alongside
the WASM binary.
