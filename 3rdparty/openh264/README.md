# OpenH264 API headers

`wels/*.h` from OpenH264 2.4.1 (https://github.com/cisco/openh264, tag v2.4.1),
BSD 2-Clause (in each header). Only the API headers: the library itself is
loaded at run time (`libopenh264.so.7`, the distribution's package or Cisco's
binary), as `src/encode/openh264_gl.cpp` does; the build needs nothing of it.
