# OpenH264 API headers

`wels/*.h` from OpenH264 2.6.0 (https://github.com/cisco/openh264, tag v2.6.0),
BSD 2-Clause (in each header). Only the API headers: the library itself is
loaded at run time (`libopenh264.so.8` or `.7`, the distribution's package or
Cisco's binary), as `src/encode/openh264_codec.cpp` does; the build needs
nothing of it.

The libraries it takes: 2.6 with these headers' structures, 2.4 and 2.5 (the
same structures as 2.4.1, Ubuntu 24.04 ships 2.4.1) without the PSNR fields
2.6 appended to `SEncParamExt`, `SLayerBSInfo` and `SSourcePicture`. The
encoder reads the frame's bitstream through its own copy of the 2.4 layout
for those (`SLayerBSInfo` is an array element: the 2.6 one is longer).
