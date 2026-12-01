// SPDX-License-Identifier: GPL-3.0-or-later
// libFuzzer target: clip/clip_bridge driven by any sequence of events from
// the client and the desktop, with any payloads (format lists, data, file
// group descriptors, file contents), the clock moving at random. Checks:
// no crash or leak (ASan/UBSan), every paste the desktop asked for is
// answered exactly once, nothing is written outside the cache directory,
// and the bridge leaves no more than the newest two finished downloads.
// Build: tests/fuzz/README.md.
#include <fcntl.h>
#include <ftw.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdint>
#include <cstdlib>
#include <map>
#include <set>
#include <string>

#include "clip/clip_bridge.h"

using namespace urdp;

#define MUST(c)               \
    do {                      \
        if (!(c))             \
            __builtin_trap(); \
    } while (0)

namespace {

struct Input
{
    const uint8_t* p;
    size_t n;
    bool empty() const { return n == 0; }
    uint8_t u8()
    {
        if (!n)
            return 0;
        n--;
        return *p++;
    }
    uint32_t u32()
    {
        uint32_t v = 0;
        for (int i = 0; i < 4; i++)
            v |= static_cast<uint32_t>(u8()) << (8 * i);
        return v;
    }
    Bytes bytes()
    {
        size_t len = u8();
        if (len == 255)
            len = u32() % 65536;
        len = std::min(len, n);
        Bytes b(p, p + len);
        p += len;
        n -= len;
        return b;
    }
    std::string str()
    {
        const Bytes b = bytes();
        return std::string(b.begin(), b.end());
    }
};

const char* const kMimes[] = {"text/plain;charset=utf-8", "UTF8_STRING", "text/plain", "TEXT", "text/html",
                              "text/rtf", "application/rtf", "image/png", "image/bmp", "image/jpeg",
                              "x-special/gnome-copied-files", "text/uri-list", "application/x-junk"};
constexpr size_t kMimeCount = sizeof(kMimes) / sizeof(kMimes[0]);

const ClipFormat kFormats[] = {
    {1, ""}, {7, ""}, {13, ""}, {8, ""}, {17, ""}, {16, ""},
    {0xC100, "HTML Format"}, {0xC101, "text/html"}, {0xC102, "Rich Text Format"}, {0xC103, "PNG"},
    {0xC104, "image/png"}, {0xC105, "FileGroupDescriptorW"}, {0xC106, "FileContents"}, {0xC107, "Junk"}};
constexpr size_t kFormatCount = sizeof(kFormats) / sizeof(kFormats[0]);

std::string g_base;     // made once, below the working directory
std::string g_cache;    // the bridge's cache directory
std::string g_fixture;  // files the desktop offers

int rm_entry(const char* path, const struct stat*, int, struct FTW*) { return ::remove(path); }

int count_entries(const std::string& dir)
{
    static int n;
    n = 0;
    nftw(dir.c_str(), [](const char*, const struct stat*, int, struct FTW* f) { n += f->level > 0; return 0; }, 16,
         FTW_PHYS);
    return n;
}

int count_entries_top(const std::string& dir)
{
    static int n;
    n = 0;
    nftw(dir.c_str(), [](const char*, const struct stat*, int, struct FTW* f) { n += f->level == 1; return 0; }, 16,
         FTW_PHYS);
    return n;
}

void setup()
{
    if (!g_base.empty())
        return;
    char tmpl[] = "fuzz_clip_bridge.XXXXXX";
    MUST(mkdtemp(tmpl));
    char* real = realpath(tmpl, nullptr);
    g_base = real;
    free(real);
    g_cache = g_base + "/cache";
    g_fixture = g_base + "/fixture";
    MUST(mkdir(g_fixture.c_str(), 0700) == 0);
    MUST(mkdir((g_fixture + "/d").c_str(), 0700) == 0);
    for (const char* f : {"/a.txt", "/d/b.bin"}) {
        const int fd = open((g_fixture + f).c_str(), O_WRONLY | O_CREAT, 0600);
        MUST(fd >= 0);
        MUST(write(fd, "0123456789abcdef", 16) == 16);
        close(fd);
    }
    MUST(symlink("/etc/passwd", (g_fixture + "/d/link").c_str()) == 0);
    atexit([] { nftw(g_base.c_str(), rm_entry, 16, FTW_DEPTH | FTW_PHYS); });
}

struct Desk : ClipDesktop
{
    Input* in = nullptr;
    std::set<uint32_t> open_serials;
    bool twice = false;
    std::map<std::string, Bytes> content;

    void offer(const std::vector<std::string>&) override {}
    std::optional<Bytes> read(const std::string& mime, size_t max) override
    {
        const auto it = content.find(mime);
        if (it == content.end() || it->second.size() > max)
            return std::nullopt;
        return it->second;
    }
    int accept(uint32_t serial) override
    {
        if (open_serials.count(serial))
            return -1;  // mutter would not give one twice
        open_serials.insert(serial);
        return static_cast<int>(serial & 0xFFFF);
    }
    void complete(uint32_t serial, int, const std::optional<Bytes>&) override
    {
        if (!open_serials.erase(serial))
            twice = true;
    }
};

struct Wire : ClipWire
{
    std::vector<FileContentsRequest> file_requests;
    void format_list(const std::vector<ClipFormat>& f) override { MUST(f.size() <= 16); }
    void format_list_response(bool) override {}
    void data_request(uint32_t) override {}
    void data_response(const std::optional<Bytes>& d) override { MUST(!d || d->size() <= kMaxClipBytes); }
    void file_contents_request(const FileContentsRequest& r) override
    {
        MUST(r.requested > 0 && r.requested <= 4096);
        file_requests.push_back(r);
    }
    void file_contents_response(uint32_t, const std::optional<Bytes>& d) override { MUST(!d || d->size() <= 4096); }
};

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size)
{
    setup();
    Input in{data, size};
    uint64_t clock = 0;
    Desk desk;
    Wire wire;
    {
        ClipBridge::Config c;
        c.cache_dir = g_cache;
        c.max_download_bytes = 1u << 20;
        c.chunk_bytes = 4096;
        c.max_serve_chunk = 4096;
        c.now_ms = [&clock] { return clock; };
        ClipBridge br(&desk, &wire, c);
        desk.in = &in;
        int steps = 0;
        while (!in.empty() && steps++ < 200) {
            switch (in.u8() % 12) {
            case 0:
                br.client_ready();
                break;
            case 1: {
                std::vector<ClipFormat> f;
                const uint8_t n = in.u8() % 8;
                for (uint8_t i = 0; i < n; i++)
                    f.push_back(kFormats[in.u8() % kFormatCount]);
                br.client_formats(f);
                break;
            }
            case 2: {
                static const uint32_t ids[] = {13, 8, 17, 0xC0A0, 0xC0A1, 0xC0A2, 0xC0A3, 0xC0A4, 0xC0A5, 1};
                br.client_data_request(ids[in.u8() % 10]);
                break;
            }
            case 3: {
                const bool ok = in.u8() & 1;
                const Bytes b = in.bytes();
                br.client_data_response(ok, b.data(), b.size());
                break;
            }
            case 4: {
                FileContentsRequest r;
                r.stream_id = in.u32();
                r.index = in.u8() % 6;
                r.flags = in.u8() % 4;
                r.position = in.u32() % 64;
                r.requested = in.u32();
                br.client_file_contents_request(r);
                break;
            }
            case 5: {
                // an answer to a request we sent (mostly), or to anything
                uint32_t stream = in.u32();
                if (!wire.file_requests.empty() && (stream & 1))
                    stream = wire.file_requests.back().stream_id;
                const bool ok = in.u8() & 1;
                const Bytes b = in.bytes();
                br.client_file_contents_response(stream, ok, b.data(), b.size());
                break;
            }
            case 6: {
                std::vector<std::string> m;
                const uint8_t n = in.u8() % 6;
                for (uint8_t i = 0; i < n; i++)
                    m.emplace_back(kMimes[in.u8() % kMimeCount]);
                br.desktop_owner_changed(m, in.u8() % 4 == 0);
                break;
            }
            case 7:
                br.desktop_transfer(kMimes[in.u8() % kMimeCount], in.u8());
                break;
            case 8:
                clock += in.u32() % 200'000;
                br.tick();
                break;
            case 9: {
                // the desktop's content: fuzz bytes for anything but files
                const std::string mime = kMimes[in.u8() % kMimeCount];
                if (mime == "x-special/gnome-copied-files" || mime == "text/uri-list")
                    break;
                desk.content[mime] = in.bytes();
                break;
            }
            case 10: {
                // files the desktop offers: the fixture, the link, a missing one
                std::string list = "copy\n";
                const uint8_t pick = in.u8();
                if (pick & 1)
                    list += clip_file_uri(g_fixture + "/a.txt") + "\n";
                if (pick & 2)
                    list += clip_file_uri(g_fixture + "/d") + "\n";
                if (pick & 4)
                    list += clip_file_uri(g_fixture + "/missing") + "\n";
                desk.content["x-special/gnome-copied-files"] = Bytes(list.begin(), list.end());
                break;
            }
            case 11: {
                // a file group descriptor from parts: a data response that
                // decodes, so downloads really start
                std::vector<ClipFile> files;
                const uint8_t n = 1 + in.u8() % 4;
                for (uint8_t i = 0; i < n; i++) {
                    ClipFile f;
                    static const char* const names[] = {"a", "b", "a/b", "d", "d/e", "x.txt", "A", "..", "a//b"};
                    f.path = names[in.u8() % 9];
                    f.directory = in.u8() % 4 == 0;
                    f.has_size = in.u8() % 8 != 0;
                    f.size = in.u32() % 10'000;
                    files.push_back(f);
                }
                const auto g = clip_file_group_encode(files);
                if (g)
                    br.client_data_response(true, g->data(), g->size());
                break;
            }
            }
            // never anything outside the cache: the fixture is unchanged
            MUST(count_entries(g_fixture) == 4);
        }
    }
    // every paste answered once; nothing left behind
    MUST(!desk.twice);
    MUST(desk.open_serials.empty());
    // finished downloads stay (the newest two of the process): no more
    MUST(count_entries_top(g_cache) <= 2);
    clip_cache_remove_own(g_cache);
    MUST(count_entries(g_cache) == 0);
    return 0;
}
