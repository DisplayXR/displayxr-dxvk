# Stereo mode (fork)

This is a maintained fork of [DXVK](https://github.com/doitsujin/dxvk), used by DisplayXR Play. It adds
an opt-in stereo mode to the D3D11 path: geometry passes are rendered from two eye positions,
screen-space passes are carried per eye, and the result is composed side by side at Present or
handed to an OpenXR runtime. With the mode off, rendering is upstream DXVK's.

Please report faults seen with this fork here, not to the DXVK project.

- Base: upstream commit `cbd2206d`. All of our changes are the commits on top of it.
- Enable: `DXVK_STEREO=1`, or `d3d11.stereo = True` in `dxvk.conf`, which documents every option.
- Submodule `subprojects/dxbc-spirv`: a companion fork that adds a `ViewIndex` built-in.
- Build: as upstream (see the top-level README), after `git submodule update --init --recursive`.
  `.github/workflows/artifacts.yml` is the build that produces the released DLLs.
- License: zlib, as upstream (`LICENSE`). Files carrying an SPDX line keep the license named there.
