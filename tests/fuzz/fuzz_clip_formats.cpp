// SPDX-License-Identifier: GPL-3.0-or-later
// libFuzzer target: every clipboard parser of clip/clip_formats on any
// bytes (the first byte picks the parser), with ASan and UBSan watching,
// and what a parser accepts must survive its encoder and come back equal.
// Build: tests/fuzz/README.md.
#include <cstdint>
#include <cstdlib>
#include <string>

#include "clip/clip_formats.h"

using namespace urdp;

#define MUST(c)                    \
    do {                           \
        if (!(c))                  \
            __builtin_trap();      \
    } while (0)

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size)
{
    if (size < 1)
        return 0;
    const uint8_t pick = data[0];
    data++;
    size--;
    const std::string_view text(reinterpret_cast<const char*>(data), size);
    switch (pick % 8) {
    case 0: {
        const std::string s = clip_unicode_text_to_utf8(data, size);
        MUST(clip_valid_utf8(s) == s);
        const auto w = clip_utf8_to_unicode_text(s);
        MUST(w.size() >= 2 && w.size() % 2 == 0 && w[w.size() - 1] == 0 && w[w.size() - 2] == 0);
        break;
    }
    case 1: {
        const std::string s = clip_ansi_text_to_utf8(data, size);
        MUST(clip_valid_utf8(s) == s);
        break;
    }
    case 2: {
        const auto h = clip_cf_html_to_html(data, size);
        if (h) {
            MUST(clip_valid_utf8(*h) == *h);
            const std::string cf = clip_html_to_cf_html(*h);
            const auto back = clip_cf_html_to_html(reinterpret_cast<const uint8_t*>(cf.data()), cf.size());
            MUST(back && *back == *h);
        }
        break;
    }
    case 3: {
        const auto img = clip_dib_decode(data, size);
        if (img) {
            MUST(img->rgba.size() == static_cast<size_t>(img->width) * img->height * 4);
            const auto v5 = clip_dibv5_encode(*img);
            const auto back = clip_dib_decode(v5.data(), v5.size());
            MUST(back && back->width == img->width && back->height == img->height);
            // alpha all zero comes back opaque; otherwise exact
            bool any_alpha = false;
            for (size_t i = 3; i < img->rgba.size(); i += 4)
                any_alpha |= img->rgba[i] != 0;
            if (any_alpha)
                MUST(back->rgba == img->rgba);
            MUST(clip_dib_decode(clip_dib_encode(*img).data(), clip_dib_encode(*img).size()));
        }
        break;
    }
    case 4: {
        const auto img = clip_image_file_decode(data, size);
        if (img) {
            MUST(img->rgba.size() == static_cast<size_t>(img->width) * img->height * 4);
            // a small one through PNG and back (big ones: too slow here)
            if (static_cast<uint64_t>(img->width) * img->height <= 4096) {
                const auto png = clip_png_encode(*img);
                const auto back = clip_image_file_decode(png.data(), png.size());
                MUST(back && back->rgba == img->rgba);
            }
        }
        break;
    }
    case 5: {
        const auto files = clip_file_group_decode(data, size);
        if (files) {
            for (const auto& f : *files)
                MUST(clip_safe_relative_path(f.path) == f.path);
            const auto enc = clip_file_group_encode(*files);
            MUST(enc);
            const auto back = clip_file_group_decode(enc->data(), enc->size());
            MUST(back && back->size() == files->size());
            for (size_t i = 0; i < files->size(); i++)
                MUST((*back)[i].path == (*files)[i].path && (*back)[i].directory == (*files)[i].directory);
        }
        break;
    }
    case 6: {
        const auto paths = clip_parse_uri_list(text);
        for (const auto& p : paths)
            MUST(!p.empty() && p[0] == '/' && p.find('\0') == std::string::npos);
        MUST(clip_parse_uri_list(clip_uri_list(paths)) == paths);
        MUST(clip_parse_uri_list(clip_gnome_copied_files(paths)) == paths);
        break;
    }
    case 7: {
        const auto p = clip_safe_relative_path(text);
        if (p) {
            MUST(clip_safe_relative_path(*p) == p);
            MUST(p->find("..") == std::string::npos || p->find("/../") == std::string::npos);
            MUST((*p)[0] != '/' && p->find('\\') == std::string::npos && p->find(':') == std::string::npos);
            size_t start = 0;
            while (true) {
                const size_t e = p->find('/', start);
                const std::string c = p->substr(start, e == std::string::npos ? std::string::npos : e - start);
                MUST(!c.empty() && c != "." && c != "..");
                if (e == std::string::npos)
                    break;
                start = e + 1;
            }
        }
        break;
    }
    }
    return 0;
}
