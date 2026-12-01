# x264 API header

`x264.h` of x264 build 164 (https://code.videolan.org/videolan/x264, commit
31e19f92, the stable branch the distributions ship as libx264.so.164), GPL v2
or later. `x264_config.h` is written by hand with the values of the
distributions' builds (x264.h only includes it). The library itself is loaded
at run time (`libx264.so.164`), as `src/encode/x264_codec.cpp` does: x264's
API is only compatible within one build number.
