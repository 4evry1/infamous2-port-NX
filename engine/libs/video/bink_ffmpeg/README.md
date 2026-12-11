# Native Bink video

`bink_native.h` is the title-independent C interface. FFmpeg reconstructs the
YUV420 picture. The included FFmpeg 7.1 patch also exports the maximum coded
block percentage across the three planes. The guest's video job writes that
percentage into its completion register. Stock FFmpeg lacks the value, so the
wrapper declines the frame before copying pixels.

## Build from a clean checkout

Use the [FFmpeg 7.1 release archive](https://ffmpeg.org/releases/ffmpeg-7.1.tar.xz).
The build script checks its SHA-256, extracts it into the chosen output directory
and applies the patch. The output directory must have no existing `ffmpeg-7.1`
subdirectory. An offline build can use a previously downloaded archive.

From the engine repository root, run these commands inside the devkitA64/libnx
build environment with `DEVKITPRO` set. FFmpeg's configure requires an
executable temporary directory. The validated local Docker image ID is
`sha256:d222e34188568076e65c73f328039b3f997c2397d5d0d1d5011be752e9538d26`.

```sh
bash engine/libs/video/bink_ffmpeg/build.sh switch /archives/ffmpeg-7.1.tar.xz /build/bink-switch
```

Add `engine/libs/video` to the title adapter's include path. Link these archives,
in this order, after the adapter object in the title's normal libnx link group.

```text
/build/bink-switch/libbink_native.a
/build/bink-switch/ffmpeg-7.1/libavcodec/libavcodec.a
/build/bink-switch/ffmpeg-7.1/libavutil/libavutil.a
-lnx -lm
```

The FFmpeg build enables the Bink video decoder only. Route FFmpeg usage through
this wrapper in the NRO since the Switch libraries use single-threaded global
initialization: the wrapper serializes opens and closes (the decoder builds its
static tables on the first open), so up to 16 movies can be open at once; one
instance must not be used from two threads at the same time. Neither libavcodec
nor the wrapper reads a system register (the AArch64 build has no cpu-feature or
timer code path that does, checked in RESULT.md of the inFAMOUS 2 integration).

## Title integration

The adapter owns the movie identity, frame sequence, guest address validation,
endianness and guest DMA semantics. Match the title's video job and supported
movie contract before opening a decoder at frame zero. Pass the original Bink
fourcc, dimensions and video flags. For each frame, pass its complete file-order
bytes, including the little-endian size and payload for each audio track. The
wrapper skips those audio bytes. The game's existing audio path consumes them.

On success, publish tight Y/V/U pixels to the validated guest destination and
use the returned coded percentage for guest completion. Preserve guest buffer
rotation. Close at the final frame, movie replacement or cancellation. An open
failure permits the original guest path from the start. After native decoding
begins, returning to the guest mid-movie requires valid guest reference pictures
and any other state its next predicted frame reads. Each title must verify that
handoff or resume guest decoding from a verified restart point. A failed decode
leaves the destination untouched and poisons that movie instance.

## Host regression

Use a host C compiler, GNU make, patch and Python 3. Supply the US inFAMOUS
intro from a local disc copy. The test checks all 353 original guest Y/V/U
picture hashes and completion-register values, rejection of malformed inputs,
overlapping opens, and a second playback.

```sh
bash engine/libs/video/bink_ffmpeg/build.sh host /archives/ffmpeg-7.1.tar.xz /build/bink-host
python3 engine/tests/bink_native/test_splash.py /build/bink-host/bink_native.so /disc/splash_america.bik
```
