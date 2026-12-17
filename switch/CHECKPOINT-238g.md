# Switch source checkpoint through 238g

This checkpoint carries the engine, native jobs and Horizon changes since 194i. It also supplies the source for the embedded Edge compute shader, the missing job 201 lift checker, a guarded Edge blend loop hook and the Switch game clock observers in port patch 0018. Run the normal Switch lift after updating. A cached lift can lack the frame observers and the 0x4280 hook. Missing hook support keeps GPU blend deferral off.

The integration build used private profile data and separate edits to locally translated PPU units for instrumentation and vector operations. Those generated units, local recordings and device settings are outside this source checkpoint. The profile-use version string identifies the source series. A build from this branch can differ from the integration executable.

## Building

The regular launcher reports `hz-0.238g-src`. The profile-use build reports `hz-0.238g-fill`. For the ordinary link, prepare the two static FFmpeg libraries once in the devkitA64 environment with DEVKITPRO set. The repository script verifies the input archive and expects a fresh output directory.

```sh
bash engine/libs/video/bink_ffmpeg/build.sh switch /path/to/ffmpeg-7.1.tar.xz work/bink-sdk-switch
```

See the [codec build notes](../engine/libs/video/bink_ffmpeg/README.md) for the required source and patch. Then follow the usual [Switch build steps](README.md).

## Experiments

Keep the existing settings when updating. Each of these additional runtime options defaults off. Set one to 1 to test it with the relevant path enabled.

| Option | Dependency | Effect |
|---|---|---|
| `PS3_EDGE_DEFAULTS` | GPU skinning, `PS3_EDGE_DECODE`, `PS3_EDGE_STREAM` and an eligible draw | Snapshot one literal per constant slot for GPU expansion. Unsupported rows and reservation failures use the host path. |
| `PS3_J218_238` | Job 218 fast binary blend and `PS3_J218_MIX_FAST` | Fold the rotation sign into the interpolation factor in bounded groups. |
| `PS3_J220_238` | Job 220 plane cache with compact storage and fast keys | Restore only registers read before the next overwrite. |

These experiments have no demonstrated frame-rate gain on hardware. One warmed emulator pass through a crowded mission recorded zero eligible default slots. The animation and collision shortcuts were active. The combined run was slower than the previous build.

## Focused host checks

From the repository root with a C compiler, sanitizer runtime and Vulkan headers installed, run

```sh
python3 -IB switch/tests/test_game_clock.py
python3 -IB switch/tests/test_edge_blend_hook.py
python3 -IB engine/libs/video/tests/test_edge_stream.py
python3 -IB engine/libs/video/tests/test_vk_acquire_recovery.py
```

The embedded SPIR-V comes from `engine/libs/video/edge_slots_vector.comp` using `glslangValidator -V --target-env vulkan1.0 -S comp`. Keep the shader, the generated word array and the slot tags in sync.
