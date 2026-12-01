# H.264 test streams

| File | What |
|---|---|
| `nvenc_avc444_ltr.h264` | 16 pictures, 1008x128: AVC444v2 as one stream (main, aux, main, ...) from NVENC with long-term references, as `src/encode/nvenc_gl.cpp` encodes it, **before** `LtrIndexFix`: picture 1 marks long-term index 1 without MMCO 4 |

Made by `tests/test_nvenc_avc444.cpp` (it writes the stream it encodes to
its working directory, `nvenc_avc444_v2.h264`) with the fix disabled, on a GTX 980 Ti. `tests/test_h264_ltr_fix.cpp`
fixes it and checks that exactly picture 1 changes, by one byte, and that
ffmpeg decodes it to the same pictures.
