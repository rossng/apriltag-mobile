# Third-party code notice

The WebAssembly module shipped by this project links
[AprilRobotics/apriltag](https://github.com/AprilRobotics/apriltag). It is not
vendored in this repository — it is fetched as the `apriltag-src` flake input
(pinned in `flake.nix`) and its compiled object code is linked into the
`apriltag_wasm.wasm` artifact this project ships, together with this
project's own wrapper, `wasm/apriltag_wasm.c`, and faster versions of some of
its code, `wasm/quad_thresh.c` and `wasm/detector.c`. Parts of
`wasm/quad_thresh.c` are adapted from the library, under the same license.

- Copyright (C) 2013-2016, The Regents of The University of Michigan
- SPDX-License-Identifier: `BSD-2-Clause`
- License text: `LICENSE.apriltag`, installed by `nix run .#build` alongside
  the WASM artifacts. Upstream copy:
  <https://github.com/AprilRobotics/apriltag/blob/master/LICENSE.md>

The license permits redistribution in source and binary form provided the
copyright notice and license text are retained.
