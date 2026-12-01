// SPDX-License-Identifier: GPL-3.0-or-later
// clip/clip_bridge: both directions for every kind, the order of requests
// and answers, timeouts, and the files: served only from the list given,
// received only below the cache directory, never over anything, removed
// again. A fake desktop and a fake channel; the files are real (a
// directory made in the working directory).
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <memory>
#include <sstream>

#include "check.h"
#include "clip/clip_bridge.h"

using namespace urdp;

namespace {

struct FakeDesktop : ClipDesktop
{
    std::map<std::string, Bytes> content;  // what read() gives
    std::vector<std::string> reads;
    std::vector<std::vector<std::string>> offers;
    std::vector<uint32_t> accepted;
    struct Done
    {
        uint32_t serial;
        int handle;
        std::optional<Bytes> data;
    };
    std::vector<Done> completed;
    bool refuse_accept = false;

    void offer(const std::vector<std::string>& mimes) override { offers.push_back(mimes); }
    std::optional<Bytes> read(const std::string& mime, size_t max) override
    {
        reads.push_back(mime);
        const auto it = content.find(mime);
        if (it == content.end() || it->second.size() > max)
            return std::nullopt;
        return it->second;
    }
    int accept(uint32_t serial) override
    {
        if (refuse_accept)
            return -1;
        accepted.push_back(serial);
        return static_cast<int>(serial) + 1000;
    }
    void complete(uint32_t serial, int handle, const std::optional<Bytes>& data) override
    {
        completed.push_back({serial, handle, data});
    }
};

struct FakeWire : ClipWire
{
    std::vector<std::vector<ClipFormat>> lists;
    std::vector<bool> list_responses;
    std::vector<uint32_t> requests;
    std::vector<std::optional<Bytes>> responses;
    std::vector<FileContentsRequest> file_requests;
    std::vector<std::pair<uint32_t, std::optional<Bytes>>> file_responses;

    void format_list(const std::vector<ClipFormat>& f) override { lists.push_back(f); }
    void format_list_response(bool ok) override { list_responses.push_back(ok); }
    void data_request(uint32_t id) override { requests.push_back(id); }
    void data_response(const std::optional<Bytes>& d) override { responses.push_back(d); }
    void file_contents_request(const FileContentsRequest& r) override { file_requests.push_back(r); }
    void file_contents_response(uint32_t s, const std::optional<Bytes>& d) override { file_responses.emplace_back(s, d); }
};

Bytes b(std::string_view s) { return Bytes(s.begin(), s.end()); }
std::string str(const std::optional<Bytes>& v) { return v ? std::string(v->begin(), v->end()) : std::string("<none>"); }

std::string make_temp_dir()
{
    char tmpl[] = "clip_bridge_test.XXXXXX";
    const char* d = mkdtemp(tmpl);
    CHECK(d != nullptr);
    char* real = realpath(d, nullptr);
    std::string s = real;
    free(real);
    return s;
}

void write_file(const std::string& p, const std::string& content)
{
    std::ofstream f(p, std::ios::binary);
    f << content;
}

std::string read_file(const std::string& p)
{
    std::ifstream f(p, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

bool exists(const std::string& p)
{
    struct stat st{};
    return lstat(p.c_str(), &st) == 0;
}

int count_entries(const std::string& dir)
{
    int n = 0;
    const std::string cmd = "find '" + dir + "' -mindepth 1 | wc -l";
    if (FILE* f = popen(cmd.c_str(), "r")) {
        if (fscanf(f, "%d", &n) != 1)
            n = -1;
        pclose(f);
    }
    return n;
}

struct Rig
{
    FakeDesktop desk;
    FakeWire wire;
    uint64_t t = 1000;
    std::vector<std::string> logs;
    std::unique_ptr<ClipBridge> br;

    explicit Rig(const std::string& cache = {}, uint32_t chunk = 1u << 20)
    {
        ClipBridge::Config c;
        c.cache_dir = cache;
        c.chunk_bytes = chunk;
        c.now_ms = [this] { return t; };
        c.log = [this](const std::string& m) { logs.push_back(m); };
        br = std::make_unique<ClipBridge>(&desk, &wire, c);
    }
};

// --- desktop -> client ---

void test_desktop_text_html_rtf()
{
    Rig r;
    r.desk.content["text/plain;charset=utf-8"] = b("h\xC3\xA9llo");
    r.desk.content["UTF8_STRING"] = b("wrong one");
    r.desk.content["text/html"] = b("<b>x</b>");
    r.desk.content["text/rtf"] = b("{\\rtf1 x}");
    // before the channel is up: remembered, sent when it is
    r.br->desktop_owner_changed({"UTF8_STRING", "text/plain;charset=utf-8", "text/html", "text/rtf", "application/x-other"}, false);
    CHECK(r.wire.lists.empty());
    r.br->client_ready();
    CHECK_EQ(r.wire.lists.size(), 1u);
    CHECK(r.wire.lists[0] == (std::vector<ClipFormat>{{kCfUnicodeText, ""},
                                                      {kOurHtmlId, "HTML Format"},
                                                      {kOurRtfId, "Rich Text Format"}}));
    // the best mime is read, whatever the order offered
    r.br->client_data_request(kCfUnicodeText);
    CHECK(r.desk.reads.back() == "text/plain;charset=utf-8");
    CHECK(r.wire.responses.back() == clip_utf8_to_unicode_text("h\xC3\xA9llo"));
    r.br->client_data_request(kOurHtmlId);
    CHECK(r.wire.responses.back() == b(clip_html_to_cf_html("<b>x</b>")));
    r.br->client_data_request(kOurRtfId);
    CHECK(str(r.wire.responses.back()) == std::string("{\\rtf1 x}") + '\0');
    // what is not there, or not ours
    r.br->client_data_request(kOurPngId);
    CHECK(!r.wire.responses.back());
    r.br->client_data_request(0x1234);
    CHECK(!r.wire.responses.back());
    r.br->client_data_request(kOurDropEffectId);
    CHECK(!r.wire.responses.back());
    // RTF that is not RTF; text that is not UTF-8 gets replaced characters
    r.desk.content["text/rtf"] = b("plain");
    r.br->client_data_request(kOurRtfId);
    CHECK(!r.wire.responses.back());
    r.desk.content["text/plain;charset=utf-8"] = b("a\xFF");
    r.br->client_data_request(kCfUnicodeText);
    CHECK(r.wire.responses.back() == clip_utf8_to_unicode_text(clip_valid_utf8("a\xFF")));
    // a read that fails
    r.desk.content.erase("text/html");
    r.br->client_data_request(kOurHtmlId);
    CHECK(!r.wire.responses.back());
    // our own offer coming back: nothing sent
    r.br->desktop_owner_changed({"image/png"}, true);
    CHECK_EQ(r.wire.lists.size(), 1u);
    // the desktop's clipboard emptied: an empty list
    r.br->desktop_owner_changed({}, false);
    CHECK(r.wire.lists.back().empty());
}

ClipImage test_image()
{
    ClipImage img;
    img.width = 5;
    img.height = 3;
    for (uint32_t i = 0; i < 15; i++)
        img.rgba.insert(img.rgba.end(), {static_cast<uint8_t>(i * 17), static_cast<uint8_t>(255 - i), 7, 255});
    return img;
}

void test_desktop_image()
{
    Rig r;
    const ClipImage img = test_image();
    r.desk.content["image/png"] = clip_png_encode(img);
    r.br->client_ready();
    r.br->desktop_owner_changed({"image/png", "image/jpeg"}, false);
    CHECK(r.wire.lists.back() == (std::vector<ClipFormat>{{kOurPngId, "PNG"}, {kCfDibV5, ""}, {kCfDib, ""}}));
    for (const uint32_t id : {static_cast<uint32_t>(kOurPngId), static_cast<uint32_t>(kCfDibV5), static_cast<uint32_t>(kCfDib)}) {
        r.br->client_data_request(id);
        const auto& resp = r.wire.responses.back();
        CHECK(resp.has_value());
        if (!resp)
            continue;
        const auto dec = id == kOurPngId ? clip_image_file_decode(resp->data(), resp->size())
                                         : clip_dib_decode(resp->data(), resp->size());
        CHECK(dec && dec->width == 5 && dec->height == 3 && dec->rgba == img.rgba);
    }
    // not an image
    r.desk.content["image/png"] = b("garbage");
    r.br->client_data_request(kCfDib);
    CHECK(!r.wire.responses.back());
}

void test_desktop_files()
{
    const std::string root = make_temp_dir();
    mkdir((root + "/dir").c_str(), 0700);
    mkdir((root + "/dir/sub").c_str(), 0700);
    write_file(root + "/a.txt", "abc");
    std::string big;
    for (int i = 0; i < 1000; i++)
        big.push_back(static_cast<char>(i));
    write_file(root + "/dir/b.bin", big);
    CHECK(symlink("/etc/passwd", (root + "/dir/link").c_str()) == 0);  // not followed below a directory
    write_file(root + "/dir/bad\x01name", "x");                          // a name the client cannot take

    Rig r;
    r.br->client_ready();
    r.desk.content["x-special/gnome-copied-files"] =
        b("copy\n" + clip_file_uri(root + "/a.txt") + "\n" + clip_file_uri(root + "/dir") + "\n" + clip_file_uri(root + "/missing"));
    r.br->desktop_owner_changed({"text/uri-list", "x-special/gnome-copied-files", "text/plain"}, false);
    CHECK(r.wire.lists.back() == (std::vector<ClipFormat>{{kCfUnicodeText, ""},
                                                          {kOurFileGroupId, "FileGroupDescriptorW"},
                                                          {kOurFileContentsId, "FileContents"},
                                                          {kOurDropEffectId, "Preferred DropEffect"}}));
    // contents before the list: nothing to serve
    FileContentsRequest q;
    q.stream_id = 1;
    q.index = 0;
    q.flags = kFileContentsSize;
    r.br->client_file_contents_request(q);
    CHECK(r.wire.file_responses.back().first == 1 && !r.wire.file_responses.back().second);

    r.br->client_data_request(kOurDropEffectId);
    CHECK(r.wire.responses.back() == (Bytes{1, 0, 0, 0}));
    r.br->client_data_request(kOurFileGroupId);
    CHECK(r.desk.reads.back() == "x-special/gnome-copied-files");
    const auto& g = r.wire.responses.back();
    CHECK(g.has_value());
    const auto files = g ? clip_file_group_decode(g->data(), g->size()) : std::nullopt;
    CHECK(files.has_value());
    if (!files)
        return;
    std::vector<std::string> paths;
    for (const auto& f : *files)
        paths.push_back(f.path + (f.directory ? "/" : "") + (f.has_size ? ":" + std::to_string(f.size) : ""));
    CHECK(paths == (std::vector<std::string>{"a.txt:3", "dir/", "dir/b.bin:1000", "dir/sub/"}));

    // sizes and ranges by index
    q.stream_id = 2;
    q.index = 2;
    r.br->client_file_contents_request(q);
    CHECK(r.wire.file_responses.back().first == 2 &&
          r.wire.file_responses.back().second == (Bytes{0xE8, 0x03, 0, 0, 0, 0, 0, 0}));
    q.stream_id = 3;
    q.flags = kFileContentsRange;
    q.position = 990;
    q.requested = 100;
    r.br->client_file_contents_request(q);
    CHECK(str(r.wire.file_responses.back().second) == big.substr(990));
    q.position = 5000;  // past the end: nothing
    r.br->client_file_contents_request(q);
    CHECK(r.wire.file_responses.back().second == Bytes{});
    // a directory, an index past the list, both or neither flag
    q.index = 1;
    r.br->client_file_contents_request(q);
    CHECK(!r.wire.file_responses.back().second);
    q.index = 4;
    r.br->client_file_contents_request(q);
    CHECK(!r.wire.file_responses.back().second);
    q.index = 0;
    q.flags = kFileContentsSize | kFileContentsRange;
    r.br->client_file_contents_request(q);
    CHECK(!r.wire.file_responses.back().second);
    q.flags = 0;
    r.br->client_file_contents_request(q);
    CHECK(!r.wire.file_responses.back().second);
    // a file swapped for a link after it was listed: not followed
    unlink((root + "/a.txt").c_str());
    CHECK(symlink("/etc/passwd", (root + "/a.txt").c_str()) == 0);
    q.flags = kFileContentsRange;
    q.position = 0;
    r.br->client_file_contents_request(q);
    CHECK(!r.wire.file_responses.back().second);
    // a new desktop clipboard: the old list no longer served
    r.br->desktop_owner_changed({"text/plain"}, false);
    q.index = 2;
    r.br->client_file_contents_request(q);
    CHECK(!r.wire.file_responses.back().second);
    // only file:// URIs of this host
    r.desk.content["text/uri-list"] = b("http://example.com/a\nfile://otherhost/etc/passwd\n");
    r.br->desktop_owner_changed({"text/uri-list"}, false);
    r.br->client_data_request(kOurFileGroupId);
    CHECK(!r.wire.responses.back());
    (void)!std::system(("rm -rf '" + root + "'").c_str());
}

// --- client -> desktop ---

void test_client_text_and_order()
{
    Rig r;
    r.br->client_ready();
    r.br->client_formats({{kCfText, ""}, {kCfUnicodeText, ""}, {0xC100, "HTML Format"}, {0xC101, "Unknown"}, {kCfLocale, ""}});
    CHECK(r.wire.list_responses == std::vector<bool>{true});
    CHECK(r.desk.offers.size() == 1);
    CHECK(r.desk.offers[0] == clip_mimes_of_kinds({ClipKind::Text, ClipKind::Html}));
    // two pastes of text: one request, both answered
    r.br->desktop_transfer("UTF8_STRING", 7);
    r.br->desktop_transfer("text/plain", 8);
    CHECK(r.wire.requests == std::vector<uint32_t>{kCfUnicodeText});
    CHECK(r.desk.completed.empty());
    // HTML asked for while text is on the wire: waits its turn
    r.br->desktop_transfer("text/html", 9);
    CHECK_EQ(r.wire.requests.size(), 1u);
    const Bytes u = clip_utf8_to_unicode_text("h\xC3\xA9llo");
    r.br->client_data_response(true, u.data(), u.size());
    CHECK_EQ(r.desk.completed.size(), 2u);
    CHECK(r.desk.completed[0].serial == 7 && r.desk.completed[0].handle == 1007 &&
          str(r.desk.completed[0].data) == "h\xC3\xA9llo");
    CHECK(r.desk.completed[1].serial == 8 && str(r.desk.completed[1].data) == "h\xC3\xA9llo");
    CHECK(r.wire.requests == (std::vector<uint32_t>{kCfUnicodeText, 0xC100}));
    const std::string cf = clip_html_to_cf_html("<p>hi</p>");
    r.br->client_data_response(true, reinterpret_cast<const uint8_t*>(cf.data()), cf.size());
    CHECK(r.desk.completed.back().serial == 9 && str(r.desk.completed.back().data) == "<p>hi</p>");
    // the same clipboard again: from what we have
    r.br->desktop_transfer("TEXT", 10);
    CHECK_EQ(r.wire.requests.size(), 2u);
    CHECK(r.desk.completed.back().serial == 10 && str(r.desk.completed.back().data) == "h\xC3\xA9llo");
    // kinds the client does not have, mimes we do not know: refused at once
    r.br->desktop_transfer("image/png", 11);
    CHECK(r.desk.completed.back().serial == 11 && !r.desk.completed.back().data);
    r.br->desktop_transfer("application/x-whatever", 12);
    CHECK(r.desk.completed.back().serial == 12 && !r.desk.completed.back().data);
    CHECK_EQ(r.wire.requests.size(), 2u);
    // the compositor would not take the answer: nothing asked
    r.desk.refuse_accept = true;
    r.br->desktop_transfer("text/html", 13);
    CHECK_EQ(r.wire.requests.size(), 2u);
    // a response nobody asked for
    r.br->client_data_response(true, u.data(), u.size());
    CHECK(!r.logs.empty() && r.logs.back().find("nobody asked") != std::string::npos);
}

void test_client_formats_ansi_and_refusals()
{
    Rig r;
    r.br->client_formats({{kCfText, ""}, {0xC200, "Rich Text Format"}, {kCfDib, ""}});
    r.br->desktop_transfer("text/plain;charset=utf-8", 1);
    CHECK(r.wire.requests.back() == kCfText);
    const Bytes ansi = {'h', 'i', 0};
    r.br->client_data_response(true, ansi.data(), ansi.size());
    CHECK(str(r.desk.completed.back().data) == "hi");
    // refused by the client
    r.br->desktop_transfer("text/rtf", 2);
    CHECK(r.wire.requests.back() == 0xC200u);
    r.br->client_data_response(false, nullptr, 0);
    CHECK(r.desk.completed.back().serial == 2 && !r.desk.completed.back().data);
    // not RTF
    r.br->desktop_transfer("application/rtf", 3);
    const Bytes not_rtf = b("hello");
    r.br->client_data_response(true, not_rtf.data(), not_rtf.size());
    CHECK(r.desk.completed.back().serial == 3 && !r.desk.completed.back().data);
    // RTF, NUL dropped
    r.br->desktop_transfer("text/rtf", 4);
    const Bytes rtf = b(std::string("{\\rtf1 y}") + '\0');
    r.br->client_data_response(true, rtf.data(), rtf.size());
    CHECK(str(r.desk.completed.back().data) == "{\\rtf1 y}");
    // a DIB comes out as PNG
    const ClipImage img = test_image();
    r.br->desktop_transfer("image/png", 5);
    CHECK(r.wire.requests.back() == kCfDib);
    const Bytes dib = clip_dib_encode(img);
    r.br->client_data_response(true, dib.data(), dib.size());
    const auto& png = r.desk.completed.back().data;
    CHECK(png.has_value());
    if (png) {
        const auto dec = clip_image_file_decode(png->data(), png->size());
        CHECK(dec && dec->width == 5 && dec->rgba.size() == img.rgba.size());
    }
    r.br->desktop_transfer("image/png", 6);  // cached
    CHECK(r.desk.completed.back().serial == 6 && r.desk.completed.back().data == png);
    // bad image data: refused, and not cached
    r.br->client_formats({{kCfDib, ""}});
    r.br->desktop_transfer("image/png", 7);
    const Bytes junk = b("not a bitmap");
    r.br->client_data_response(true, junk.data(), junk.size());
    CHECK(r.desk.completed.back().serial == 7 && !r.desk.completed.back().data);
    r.br->desktop_transfer("image/png", 8);
    CHECK(r.wire.requests.back() == kCfDib && r.desk.completed.back().serial == 7);
    // the client's clipboard holds nothing we know: nothing offered
    r.br->client_formats({{0xC555, "Something"}});
    CHECK(r.desk.offers.back().empty());
    // files without a cache directory: not offered
    r.br->client_formats({{0xC300, "FileGroupDescriptorW"}});
    CHECK(r.desk.offers.back().empty());
}

void test_empty_client_clipboard_keeps_the_desktops()
{
    Rig r;
    r.br->desktop_owner_changed({"text/plain"}, false);
    r.br->client_ready();
    // the client connects with nothing: the desktop's clipboard stays
    r.br->client_formats({});
    r.br->client_formats({{0xC555, "Unknown"}});
    CHECK(r.desk.offers.empty());
    CHECK(r.wire.list_responses == (std::vector<bool>{true, true}));
    // the client copies text: offered; then nothing: withdrawn, once
    r.br->client_formats({{kCfUnicodeText, ""}});
    CHECK(r.desk.offers.size() == 1 && !r.desk.offers[0].empty());
    r.br->client_formats({});
    r.br->client_formats({});
    CHECK(r.desk.offers.size() == 2 && r.desk.offers[1].empty());
    // offered, then the desktop copies something: nothing to withdraw
    r.br->client_formats({{kCfUnicodeText, ""}});
    r.br->desktop_owner_changed({"text/plain"}, true);   // ours: still ours
    r.br->client_formats({});
    CHECK(r.desk.offers.size() == 4 && r.desk.offers[3].empty());
    r.br->client_formats({{kCfUnicodeText, ""}});
    r.br->desktop_owner_changed({"text/html"}, false);  // taken over
    r.br->client_formats({});
    CHECK_EQ(r.desk.offers.size(), 5u);
}

void test_new_clipboard_while_waiting()
{
    Rig r;
    r.br->client_formats({{kCfUnicodeText, ""}, {0xC100, "HTML Format"}});
    r.br->desktop_transfer("text/plain", 1);  // on the wire
    r.br->desktop_transfer("text/html", 2);   // waits
    CHECK_EQ(r.wire.requests.size(), 1u);
    // a new clipboard: both pastes fail, the queued request is dropped
    r.br->client_formats({{kCfUnicodeText, ""}});
    CHECK_EQ(r.desk.completed.size(), 2u);
    CHECK(!r.desk.completed[0].data && !r.desk.completed[1].data);
    // a paste of the new one waits for the old answer to come first
    r.br->desktop_transfer("text/plain", 3);
    CHECK_EQ(r.wire.requests.size(), 1u);
    const Bytes old = clip_utf8_to_unicode_text("old");
    r.br->client_data_response(true, old.data(), old.size());
    CHECK_EQ(r.desk.completed.size(), 2u);  // the old answer is not given
    CHECK_EQ(r.wire.requests.size(), 2u);
    const Bytes neu = clip_utf8_to_unicode_text("new");
    r.br->client_data_response(true, neu.data(), neu.size());
    CHECK(r.desk.completed.back().serial == 3 && str(r.desk.completed.back().data) == "new");
}

void test_timeouts()
{
    Rig r;
    r.br->client_formats({{kCfUnicodeText, ""}, {0xC100, "HTML Format"}});
    r.br->desktop_transfer("text/plain", 1);
    r.t += 14'999;
    r.br->tick();
    CHECK(r.desk.completed.empty());
    r.t += 1;
    r.br->tick();
    CHECK(r.desk.completed.size() == 1 && !r.desk.completed[0].data);
    // the answer may still come: kept for the next paste
    r.br->desktop_transfer("text/html", 2);  // waits behind it
    CHECK_EQ(r.wire.requests.size(), 1u);
    const Bytes late = clip_utf8_to_unicode_text("late");
    r.br->client_data_response(true, late.data(), late.size());
    CHECK(r.wire.requests.back() == 0xC100u);
    r.br->desktop_transfer("text/plain", 3);
    CHECK(r.desk.completed.back().serial == 3 && str(r.desk.completed.back().data) == "late");
    // never answered: given up for good after a while, the next goes out
    r.t += 15'000;
    r.br->tick();
    CHECK(r.desk.completed.back().serial == 2 && !r.desk.completed.back().data);
    r.br->client_formats({{kCfUnicodeText, ""}, {0xC100, "HTML Format"}});
    r.br->desktop_transfer("text/plain", 4);
    CHECK_EQ(r.wire.requests.size(), 2u);  // the HTML request is still on the wire
    r.t += 8 * 15'000;
    r.br->tick();
    CHECK_EQ(r.wire.requests.size(), 3u);
    CHECK(r.wire.requests.back() == kCfUnicodeText);
}

// --- files from the client ---

Bytes group(const std::vector<ClipFile>& files)
{
    const auto g = clip_file_group_encode(files);
    CHECK(g.has_value());
    return g.value_or(Bytes{});
}

ClipFile file(const std::string& path, uint64_t size)
{
    ClipFile f;
    f.path = path;
    f.size = size;
    f.has_size = true;
    return f;
}

ClipFile dir(const std::string& path)
{
    ClipFile f;
    f.path = path;
    f.directory = true;
    return f;
}

std::string pattern(size_t n, int seed)
{
    std::string s(n, 0);
    for (size_t i = 0; i < n; i++)
        s[i] = static_cast<char>((i * 31 + static_cast<size_t>(seed)) & 0xFF);
    return s;
}

// Answers the file contents requests from these contents until none is
// left on the wire.
void serve(Rig& r, const std::vector<std::string>& contents, size_t* answered)
{
    while (*answered < r.wire.file_requests.size()) {
        const auto q = r.wire.file_requests[(*answered)++];
        CHECK(q.flags == kFileContentsRange);
        const std::string& c = contents.at(q.index);
        const std::string part = c.substr(static_cast<size_t>(q.position), q.requested);
        r.br->client_file_contents_response(q.stream_id, true, reinterpret_cast<const uint8_t*>(part.data()), part.size());
    }
}

void test_files_from_the_client()
{
    const std::string cache = make_temp_dir() + "/cache";
    {
        Rig r(cache, 1000);
        r.br->client_formats({{kCfUnicodeText, ""}, {0xC300, "FileGroupDescriptorW"}, {0xC301, "FileContents"}});
        CHECK(r.desk.offers.back() == clip_mimes_of_kinds({ClipKind::Text, ClipKind::Files}));
        r.br->desktop_transfer("text/uri-list", 1);
        r.br->desktop_transfer("x-special/gnome-copied-files", 2);
        CHECK(r.wire.requests == std::vector<uint32_t>{0xC300});
        const std::vector<std::string> contents = {"", "", pattern(2500, 1), "", pattern(5, 2)};
        const Bytes g = group({dir("d"), dir("d/e"), file("d/e/x.bin", 2500), file("empty.txt", 0), file("f.txt", 5)});
        r.br->client_data_response(true, g.data(), g.size());
        // in chunks of 1000, one at a time
        CHECK_EQ(r.wire.file_requests.size(), 1u);
        CHECK(r.wire.file_requests[0].index == 2 && r.wire.file_requests[0].position == 0 &&
              r.wire.file_requests[0].requested == 1000);
        // a paste while downloading: no second request
        r.br->desktop_transfer("text/uri-list", 3);
        CHECK_EQ(r.wire.requests.size(), 1u);
        size_t answered = 0;
        serve(r, contents, &answered);
        CHECK_EQ(r.wire.file_requests.size(), 4u);  // 1000, 1000, 500, then f.txt
        CHECK_EQ(r.desk.completed.size(), 3u);
        const std::string root = r.desk.completed.empty() ? "" : str(r.desk.completed[0].data);
        const auto paths = clip_parse_uri_list(root);
        CHECK_EQ(paths.size(), 3u);
        if (paths.size() == 3) {
            CHECK(paths[0].rfind(cache + "/", 0) == 0);
            CHECK(read_file(paths[0] + "/e/x.bin") == contents[2]);
            CHECK(read_file(paths[1]) == "");
            CHECK(read_file(paths[2]) == contents[4]);
            struct stat st{};
            CHECK(stat((paths[0] + "/e/x.bin").c_str(), &st) == 0 && (st.st_mode & 0777) == 0600);
        }
        CHECK(str(r.desk.completed[1].data).rfind("copy\n", 0) == 0);
        CHECK(clip_parse_uri_list(str(r.desk.completed[1].data)) == paths);
        CHECK(clip_parse_uri_list(str(r.desk.completed[2].data)) == paths);
        // the same files again: no new download
        r.br->desktop_transfer("text/uri-list", 4);
        CHECK_EQ(r.wire.file_requests.size(), 4u);
        CHECK(clip_parse_uri_list(str(r.desk.completed.back().data)) == paths);

        // a second and a third clipboard of files: the newest older one stays
        for (int round = 0; round < 2; round++) {
            r.br->client_formats({{0xC300, "FileGroupDescriptorW"}});
            r.br->desktop_transfer("text/uri-list", 10 + round);
            const Bytes g2 = group({file("n.txt", 3)});
            r.br->client_data_response(true, g2.data(), g2.size());
            serve(r, {"abc"}, &answered);
        }
        CHECK_EQ(count_entries(cache), 4);  // two clipboards, a file each
        CHECK(exists(paths[0]) == false);   // the first one is gone
    }
    // finished downloads outlive the bridge (a paste may still copy); the
    // process's end takes them
    CHECK_EQ(count_entries(cache), 4);
    clip_cache_remove_own(cache);
    CHECK_EQ(count_entries(cache), 0);
    (void)!std::system(("rm -rf '" + cache.substr(0, cache.rfind('/')) + "'").c_str());
}

void test_files_refused()
{
    const std::string base = make_temp_dir();
    const std::string cache = base + "/cache";
    Rig r(cache, 1000);
    const auto fails = [&](const std::vector<ClipFile>& files, const std::string& why, bool no_size = false) {
        r.br->client_formats({{0xC300, "FileGroupDescriptorW"}});
        const uint32_t serial = static_cast<uint32_t>(r.desk.accepted.size() + 100);
        r.br->desktop_transfer("text/uri-list", serial);
        size_t answered = r.wire.file_requests.size();
        Bytes g = group(files);
        if (no_size && g.size() >= 8)
            g[4] &= static_cast<uint8_t>(~0x40);  // FD_FILESIZE off in the first descriptor
        r.br->client_data_response(true, g.data(), g.size());
        serve(r, std::vector<std::string>(files.size(), std::string(10, 'x')), &answered);
        const bool failed = !r.desk.completed.empty() && r.desk.completed.back().serial == serial &&
                            !r.desk.completed.back().data;
        if (!failed)
            std::fprintf(stderr, "not refused: %s\n", why.c_str());
        CHECK(failed);
        CHECK_EQ(count_entries(cache), 0);  // nothing left behind
    };
    // twice the same name: never over what is there
    fails({file("a.txt", 3), file("a.txt", 3)}, "duplicate");
    // a file where a directory must go, and the other way round
    fails({file("a", 3), file("a/b", 3)}, "file as directory");
    fails({file("a/b", 3), file("a", 3)}, "directory as file");
    // over the size limit
    {
        ClipFile huge = file("big", 5ull << 30);
        fails({huge}, "too big");
    }
    // no size
    {
        fails({file("nosize", 3)}, "no size", true);
    }
    // chunks that do not fit
    const auto bad_chunk = [&](bool ok, size_t n, bool wrong_stream) {
        r.br->client_formats({{0xC300, "FileGroupDescriptorW"}});
        r.br->desktop_transfer("text/uri-list", 500);
        const Bytes g = group({file("c.bin", 100)});
        r.br->client_data_response(true, g.data(), g.size());
        const auto q = r.wire.file_requests.back();
        const std::string data(n, 'y');
        r.br->client_file_contents_response(q.stream_id + (wrong_stream ? 1 : 0), ok,
                                            reinterpret_cast<const uint8_t*>(data.data()), data.size());
    };
    bad_chunk(false, 10, false);
    CHECK(!r.desk.completed.back().data);
    CHECK_EQ(count_entries(cache), 0);
    bad_chunk(true, 0, false);
    CHECK(!r.desk.completed.back().data);
    bad_chunk(true, 101, false);
    CHECK(!r.desk.completed.back().data);
    CHECK_EQ(count_entries(cache), 0);
    // a stream we did not ask for: ignored, the download goes on, then
    // times out
    const size_t before = r.desk.completed.size();
    bad_chunk(true, 100, true);
    CHECK_EQ(r.desk.completed.size(), before);  // still waiting
    r.t += 30'000;
    r.br->tick();
    CHECK(r.desk.completed.back().serial == 500 && !r.desk.completed.back().data);
    CHECK_EQ(count_entries(cache), 0);
    // the client changes its clipboard mid-download: stopped, removed
    r.br->client_formats({{0xC300, "FileGroupDescriptorW"}});
    r.br->desktop_transfer("text/uri-list", 600);
    const Bytes g = group({file("p.bin", 5000)});
    r.br->client_data_response(true, g.data(), g.size());
    const auto q = r.wire.file_requests.back();
    const std::string part(1000, 'z');
    r.br->client_file_contents_response(q.stream_id, true, reinterpret_cast<const uint8_t*>(part.data()), part.size());
    CHECK_EQ(count_entries(cache), 2);  // its directory and the partial file
    r.br->client_formats({{kCfUnicodeText, ""}});
    CHECK_EQ(count_entries(cache), 0);
    CHECK(r.desk.completed.back().serial == 600 && !r.desk.completed.back().data);
    (void)!std::system(("rm -rf '" + base + "'").c_str());
}

void test_kinds_and_mimes()
{
    CHECK(clip_kinds_of_mimes({"text/uri-list", "TEXT", "image/jpeg", "text/html", "x"}) ==
          (std::vector<ClipKind>{ClipKind::Text, ClipKind::Html, ClipKind::Image, ClipKind::Files}));
    CHECK(clip_kinds_of_mimes({}).empty());
    CHECK(clip_mimes_of_kinds({ClipKind::Image}) == std::vector<std::string>{"image/png"});
}

}  // namespace

int main()
{
    test_kinds_and_mimes();
    test_desktop_text_html_rtf();
    test_desktop_image();
    test_desktop_files();
    test_client_text_and_order();
    test_client_formats_ansi_and_refusals();
    test_new_clipboard_while_waiting();
    test_empty_client_clipboard_keeps_the_desktops();
    test_timeouts();
    test_files_from_the_client();
    test_files_refused();
    return test_result();
}
