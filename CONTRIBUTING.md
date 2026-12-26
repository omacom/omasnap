# Contributing to Omasnap

## Building by hand

For build dependencies, see the `depends`, `makedepends` and `checkdepends` arrays in the
[Omasnap PKGBUILD](https://github.com/omacom/omarchy-pkgs/tree/main/pkgbuilds/omasnap).
Run `bin/build` and start `build/omasnap` to try a change without installing it.
To install the binary, desktop entry, icon and font licenses under `~/.local`,
run `cmake --install build --prefix ~/.local`.

## Development and verification

```bash
bin/test
```

`bin/test` builds and runs ctest offscreen: the smoke suite (`omasnap_tests`) and, when `run-clang-tidy` is installed, the clang-tidy checks in `.clang-tidy` (`omasnap_lint`), which fail on any finding. Pass ctest arguments through, as in `bin/test -R omasnap_tests`.

Smoke screenshots, fixtures, and saved captures go in `build/smoke-output/`,
including when the executable is launched directly from the repository root.
For a custom build directory, output lives in `smoke-output/` beside the executable.
Use `--output-dir <directory>` to choose another artifact directory; positional
paths and unknown flags are rejected.

The smoke executable exercises smart/region/window/fullscreen startup modes, capture selection,
working-document persistence (source plus op-log JSON), annotation tools, undo/redo
replay, vector movement and scaling, text editing, OCR, native-DPI output,
endpoint-only line selection, annotation-driven canvas growth and clipping policies,
external crop handles,
and the native-pixel
measurement readout on a scaled monitor.

For live launch profiling, the binary has an opt-in millisecond trace from `main()`
through the first completed overlay paint:

```bash
OMASNAP_PROFILE_STARTUP=1 ./build/omasnap 2>startup.log
```

The trace also breaks native capture into Wayland registry, buffer allocation, frame wait,
and pixel handoff stages, and marks output readiness separately from subsequent
recent-history persistence. It is completely silent by default.

`.github/workflows/test.yml` runs `bin/build` and `bin/test` in an Arch Linux container on every push and pull request, with the dependencies read from omarchy-pkgs' PKGBUILD. A `v*` tag runs `.github/workflows/release.yml`, which attaches a staged Linux build to the GitHub release.
