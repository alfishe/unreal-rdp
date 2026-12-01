# Fuzzing

libFuzzer targets for code that parses data from the network. Build with
clang, everything instrumented for coverage and checked by AddressSanitizer
and UndefinedBehaviorSanitizer (the unit tests of that build run under the
sanitizers too):

```sh
CC=clang CXX=clang++ cmake -S . -B build-fuzz -G Ninja -DURDP_FUZZ=ON \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DCMAKE_C_FLAGS="-fsanitize=address,undefined,fuzzer-no-link -fno-sanitize-recover=all" \
  -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined,fuzzer-no-link -fno-sanitize-recover=all"
cmake --build build-fuzz
(cd build-fuzz && ctest)
mkdir -p scratch/fuzz/clip_formats
build-fuzz/fuzz_clip_formats -max_total_time=600 -rss_limit_mb=4096 \
  scratch/fuzz/clip_formats tests/fuzz/corpus/clip_formats
```

| Target | What |
|---|---|
| `fuzz_clip_bridge` | the clipboard bridge driven by any sequence of events from the client and the desktop, with any payloads (format lists, data, file group descriptors, file contents) and the clock moving at random, with real downloads into a cache directory. Checks that every paste the desktop asked for is answered exactly once, the local files are left alone, nothing is sent or served over the limits, and at most the newest two downloads stay. |
| `fuzz_qoe_stats` | the QoE frame acknowledgement stats with any sequence of frames sent and acknowledgements (any ids, timestamps that jump and wrap, any times). Checks the summary is sane (finite, ordered percentiles) and the memory bounded. |
| `fuzz_clip_formats` | the clipboard formats (text, CF_HTML, DIB, image files, FileGroupDescriptorW, safe paths, URI lists); the first byte picks the parser. What a parser accepts must survive its encoder unchanged. |

`tests/fuzz/corpus/<target>` holds the seeds (valid examples of each format, written by `tests/fuzz/seeds_<target>.py`); a crash found goes there too once fixed, as a regression case.
