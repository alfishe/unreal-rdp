// SPDX-License-Identifier: GPL-3.0-or-later
#include "clip/clip_bridge.h"

#include <dirent.h>
#include <fcntl.h>
#include <ftw.h>
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <mutex>
#include <cerrno>
#include <climits>
#include <cstdlib>
#include <cstring>

namespace urdp {

namespace {

constexpr const char* kTextMimes[] = {"text/plain;charset=utf-8", "UTF8_STRING", "text/plain", "STRING", "TEXT"};
constexpr const char* kHtmlMimes[] = {"text/html"};
constexpr const char* kRtfMimes[] = {"text/rtf", "application/rtf"};
// what we read from the desktop (any of these), what we offer (PNG)
constexpr const char* kImageReadMimes[] = {"image/png", "image/bmp", "image/x-bmp", "image/jpeg", "image/gif"};
constexpr const char* kImageOfferMimes[] = {"image/png"};
constexpr const char* kFilesMimes[] = {"x-special/gnome-copied-files", "text/uri-list"};
constexpr std::string_view kDropEffectName = "Preferred DropEffect";

constexpr uint64_t kHardTimeoutFactor = 8;

// Finished downloads of all bridges of this process, oldest first; the
// newest kKeepDone stay
constexpr size_t kKeepDone = 2;
std::mutex g_done_mu;
std::deque<std::string> g_done;
std::atomic<unsigned> g_dir_counter{0};  // a request is given up for good after this many timeouts

template <size_t N>
bool in(const char* const (&list)[N], const std::string& m)
{
    for (const char* x : list)
        if (m == x)
            return true;
    return false;
}

template <size_t N>
std::optional<std::string> first_present(const char* const (&prefs)[N], const std::vector<std::string>& have)
{
    for (const char* p : prefs)
        if (std::find(have.begin(), have.end(), p) != have.end())
            return std::string(p);
    return std::nullopt;
}

std::optional<ClipKind> kind_of_mime(const std::string& m)
{
    if (in(kTextMimes, m))
        return ClipKind::Text;
    if (in(kHtmlMimes, m))
        return ClipKind::Html;
    if (in(kRtfMimes, m))
        return ClipKind::Rtf;
    if (in(kImageReadMimes, m))
        return ClipKind::Image;
    if (in(kFilesMimes, m))
        return ClipKind::Files;
    return std::nullopt;
}

std::optional<ClipKind> kind_of_our_format(uint32_t id)
{
    switch (id) {
    case kCfUnicodeText:
        return ClipKind::Text;
    case kOurHtmlId:
        return ClipKind::Html;
    case kOurRtfId:
        return ClipKind::Rtf;
    case kOurPngId:
    case kCfDibV5:
    case kCfDib:
        return ClipKind::Image;
    case kOurFileGroupId:
        return ClipKind::Files;
    default:
        return std::nullopt;
    }
}

bool has_kind(const std::vector<ClipKind>& v, ClipKind k) { return std::find(v.begin(), v.end(), k) != v.end(); }

Bytes as_bytes(std::string_view s) { return Bytes(s.begin(), s.end()); }

bool write_all(int fd, const uint8_t* p, size_t n)
{
    while (n > 0) {
        const ssize_t w = write(fd, p, n);
        if (w < 0 && errno == EINTR)
            continue;
        if (w <= 0)
            return false;
        p += w;
        n -= static_cast<size_t>(w);
    }
    return true;
}

bool mkdirs(const std::string& path)
{
    std::string cur;
    size_t i = 0;
    while (i <= path.size()) {
        const size_t j = path.find('/', i);
        const size_t end = j == std::string::npos ? path.size() : j;
        cur = path.substr(0, end);
        if (!cur.empty() && mkdir(cur.c_str(), 0700) != 0 && errno != EEXIST)
            return false;
        if (j == std::string::npos)
            break;
        i = j + 1;
    }
    struct stat st{};
    return lstat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

// Opens (creating as needed) the directory of rel's parent below root_fd,
// never following links; *leaf gets the last component. -1 on failure.
int open_parent(int root_fd, const std::string& rel, std::string* leaf)
{
    int fd = dup(root_fd);
    if (fd < 0)
        return -1;
    size_t i = 0;
    for (;;) {
        const size_t j = rel.find('/', i);
        if (j == std::string::npos) {
            *leaf = rel.substr(i);
            return fd;
        }
        const std::string c = rel.substr(i, j - i);
        if (mkdirat(fd, c.c_str(), 0700) != 0 && errno != EEXIST) {
            close(fd);
            return -1;
        }
        const int next = openat(fd, c.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        close(fd);
        if (next < 0)
            return -1;
        fd = next;
        i = j + 1;
    }
}

int remove_entry(const char* path, const struct stat*, int, struct FTW*) { return ::remove(path); }

}  // namespace

int clip_cache_cleanup(const std::string& cache_dir)
{
    DIR* d = opendir(cache_dir.c_str());
    if (!d)
        return 0;
    std::vector<std::string> gone;
    while (dirent* e = readdir(d)) {
        const std::string n = e->d_name;
        const size_t dash = n.find('-');
        if (dash == std::string::npos || dash == 0 || dash > 10 ||
            n.find_first_not_of("0123456789") != dash || n.size() == dash + 1 ||
            n.find_first_not_of("0123456789", dash + 1) != std::string::npos)
            continue;  // not ours
        const long pid = std::strtol(n.substr(0, dash).c_str(), nullptr, 10);
        if (pid <= 0 || pid > INT_MAX)
            continue;
        if (kill(static_cast<pid_t>(pid), 0) == 0 || errno == EPERM)
            continue;  // still there
        gone.push_back(cache_dir + "/" + n);
    }
    closedir(d);
    for (const auto& g : gone)
        nftw(g.c_str(), remove_entry, 16, FTW_DEPTH | FTW_PHYS);
    return static_cast<int>(gone.size());
}

void clip_cache_remove_own(const std::string& cache_dir)
{
    {
        std::lock_guard lk(g_done_mu);
        g_done.clear();
    }
    DIR* d = opendir(cache_dir.c_str());
    if (!d)
        return;
    const std::string prefix = std::to_string(getpid()) + "-";
    std::vector<std::string> own;
    while (dirent* e = readdir(d)) {
        const std::string n = e->d_name;
        if (n.rfind(prefix, 0) == 0 && n.size() > prefix.size() &&
            n.find_first_not_of("0123456789", prefix.size()) == std::string::npos)
            own.push_back(cache_dir + "/" + n);
    }
    closedir(d);
    for (const auto& o : own)
        nftw(o.c_str(), remove_entry, 16, FTW_DEPTH | FTW_PHYS);
}

std::vector<ClipKind> clip_kinds_of_mimes(const std::vector<std::string>& mimes)
{
    std::vector<ClipKind> out;
    for (const auto& m : mimes) {
        const auto k = kind_of_mime(m);
        if (k && !has_kind(out, *k))
            out.push_back(*k);
    }
    // in a fixed order: text first
    std::sort(out.begin(), out.end());
    return out;
}

std::vector<std::string> clip_mimes_of_kinds(const std::vector<ClipKind>& kinds)
{
    std::vector<std::string> out;
    const auto add = [&](const auto& list) {
        for (const char* m : list)
            out.emplace_back(m);
    };
    for (const ClipKind k : kinds) {
        switch (k) {
        case ClipKind::Text:
            add(kTextMimes);
            break;
        case ClipKind::Html:
            add(kHtmlMimes);
            break;
        case ClipKind::Rtf:
            add(kRtfMimes);
            break;
        case ClipKind::Image:
            add(kImageOfferMimes);
            break;
        case ClipKind::Files:
            add(kFilesMimes);
            break;
        }
    }
    return out;
}

ClipBridge::ClipBridge(ClipDesktop* desktop, ClipWire* wire, Config cfg)
    : desktop_(desktop), wire_(wire), cfg_(std::move(cfg))
{
}

ClipBridge::~ClipBridge()
{
    fail_all_waiters();
    end_download(false);  // a partial one goes; finished ones stay
}

void ClipBridge::log(const std::string& m) const
{
    if (cfg_.log)
        cfg_.log("clipboard: " + m);
}

void ClipBridge::trace(const std::string& m) const
{
    if (cfg_.trace)
        cfg_.trace("clipboard: " + m);
}

uint64_t ClipBridge::now() const { return cfg_.now_ms ? cfg_.now_ms() : 0; }

std::string ClipBridge::download_dir() const { return dl_ ? dl_->root : std::string(); }

// --- desktop -> client ---

std::vector<ClipFormat> ClipBridge::our_formats() const
{
    std::vector<ClipFormat> f;
    for (const ClipKind k : desktop_kinds_) {
        switch (k) {
        case ClipKind::Text:
            f.push_back({kCfUnicodeText, ""});
            break;
        case ClipKind::Html:
            f.push_back({kOurHtmlId, std::string(kClipHtmlName)});
            break;
        case ClipKind::Rtf:
            f.push_back({kOurRtfId, std::string(kClipRtfName)});
            break;
        case ClipKind::Image:
            f.push_back({kOurPngId, std::string(kClipPngName)});
            f.push_back({kCfDibV5, ""});
            f.push_back({kCfDib, ""});
            break;
        case ClipKind::Files:
            f.push_back({kOurFileGroupId, std::string(kClipFileGroupName)});
            f.push_back({kOurFileContentsId, std::string(kClipFileContentsName)});
            f.push_back({kOurDropEffectId, std::string(kDropEffectName)});
            break;
        }
    }
    return f;
}

void ClipBridge::client_ready()
{
    trace("client ready");
    ready_ = true;
    wire_->format_list(our_formats());
}

void ClipBridge::desktop_owner_changed(const std::vector<std::string>& mimes, bool ours)
{
    std::string all;
    for (const auto& m : mimes)
        all += " " + m;
    trace(std::string("desktop owner changed") + (ours ? " (us):" : ":") + all);
    if (ours)
        return;  // what we offered ourselves
    we_offered_ = false;
    desktop_mimes_ = mimes;
    desktop_kinds_ = clip_kinds_of_mimes(mimes);
    served_.clear();
    if (ready_)
        wire_->format_list(our_formats());
}

std::optional<Bytes> ClipBridge::desktop_as(uint32_t format_id)
{
    const auto kind = kind_of_our_format(format_id);
    if (!kind || !has_kind(desktop_kinds_, *kind))
        return std::nullopt;
    std::optional<std::string> mime;
    switch (*kind) {
    case ClipKind::Text:
        mime = first_present(kTextMimes, desktop_mimes_);
        break;
    case ClipKind::Html:
        mime = first_present(kHtmlMimes, desktop_mimes_);
        break;
    case ClipKind::Rtf:
        mime = first_present(kRtfMimes, desktop_mimes_);
        break;
    case ClipKind::Image:
        mime = first_present(kImageReadMimes, desktop_mimes_);
        break;
    case ClipKind::Files:
        mime = first_present(kFilesMimes, desktop_mimes_);
        break;
    }
    if (!mime)
        return std::nullopt;
    const auto raw = desktop_->read(*mime, kMaxClipBytes);
    if (!raw) {
        log("cannot read " + *mime + " from the desktop");
        return std::nullopt;
    }
    const std::string_view sv(reinterpret_cast<const char*>(raw->data()), raw->size());
    switch (*kind) {
    case ClipKind::Text:
        return clip_utf8_to_unicode_text(clip_valid_utf8(sv));
    case ClipKind::Html:
        return as_bytes(clip_html_to_cf_html(clip_valid_utf8(sv)));
    case ClipKind::Rtf: {
        if (sv.substr(0, 5) != "{\\rtf")
            return std::nullopt;
        Bytes b = *raw;
        b.push_back(0);
        return b;
    }
    case ClipKind::Image: {
        const auto img = clip_image_file_decode(raw->data(), raw->size());
        if (!img)
            return std::nullopt;
        Bytes b = format_id == kOurPngId ? clip_png_encode(*img)
                  : format_id == kCfDibV5 ? clip_dibv5_encode(*img)
                                          : clip_dib_encode(*img);
        if (b.empty())
            return std::nullopt;
        return b;
    }
    case ClipKind::Files:
        return serve_files(std::string(sv));
    }
    return std::nullopt;
}

std::optional<Bytes> ClipBridge::serve_files(const std::string& uri_list)
{
    served_.clear();
    std::vector<LocalFile> out;
    bool too_many = false;
    // depth first below a directory, links not followed
    std::function<void(const std::string&, const std::string&)> walk = [&](const std::string& abs,
                                                                           const std::string& rel) {
        DIR* d = opendir(abs.c_str());
        if (!d)
            return;
        std::vector<std::string> names;
        while (dirent* e = readdir(d)) {
            const std::string n = e->d_name;
            if (n != "." && n != "..")
                names.push_back(n);
        }
        closedir(d);
        std::sort(names.begin(), names.end());
        for (const auto& n : names) {
            if (out.size() >= kMaxClipFiles) {
                too_many = true;
                return;
            }
            const std::string a = abs + "/" + n;
            struct stat st{};
            if (lstat(a.c_str(), &st) != 0)
                continue;
            const auto r = clip_safe_relative_path(rel + "/" + n);
            if (!r) {
                log("skipped a name the client cannot take: " + a);
                continue;
            }
            LocalFile f;
            f.abs = a;
            f.f.path = *r;
            f.f.write_time = clip_unix_to_filetime(st.st_mtime);
            if (S_ISDIR(st.st_mode)) {
                f.f.directory = true;
                out.push_back(f);
                walk(a, *r);
            } else if (S_ISREG(st.st_mode)) {
                f.f.size = static_cast<uint64_t>(st.st_size);
                f.f.has_size = true;
                out.push_back(f);
            }
        }
    };
    for (const auto& p : clip_parse_uri_list(uri_list)) {
        char* real = realpath(p.c_str(), nullptr);
        if (!real)
            continue;
        const std::string abs = real;
        free(real);
        struct stat st{};
        if (stat(abs.c_str(), &st) != 0)
            continue;
        const std::string base = abs.substr(abs.rfind('/') + 1);
        const auto r = clip_safe_relative_path(base);
        if (!r)
            continue;
        LocalFile f;
        f.abs = abs;
        f.f.path = *r;
        f.f.write_time = clip_unix_to_filetime(st.st_mtime);
        if (S_ISDIR(st.st_mode)) {
            f.f.directory = true;
            out.push_back(f);
            walk(abs, *r);
        } else if (S_ISREG(st.st_mode)) {
            f.f.size = static_cast<uint64_t>(st.st_size);
            f.f.has_size = true;
            out.push_back(f);
        }
        if (too_many || out.size() > kMaxClipFiles) {
            log("too many files");
            return std::nullopt;
        }
    }
    if (out.empty())
        return std::nullopt;
    std::vector<ClipFile> files;
    files.reserve(out.size());
    for (const auto& f : out)
        files.push_back(f.f);
    auto enc = clip_file_group_encode(files);
    if (!enc)
        return std::nullopt;
    served_ = std::move(out);
    return enc;
}

void ClipBridge::client_data_request(uint32_t format_id)
{
    trace("client asks for format " + std::to_string(format_id));
    if (format_id == kOurDropEffectId) {
        if (has_kind(desktop_kinds_, ClipKind::Files))
            wire_->data_response(Bytes{1, 0, 0, 0});  // DROPEFFECT_COPY
        else
            wire_->data_response(std::nullopt);
        return;
    }
    auto data = desktop_as(format_id);
    if (data && data->size() > kMaxClipBytes)
        data.reset();
    wire_->data_response(data);
}

void ClipBridge::serve_contents(const FileContentsRequest& r)
{
    if (r.index >= served_.size() || served_[r.index].f.directory) {
        wire_->file_contents_response(r.stream_id, std::nullopt);
        return;
    }
    const int fd = open(served_[r.index].abs.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    struct stat st{};
    if (fd < 0 || fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        if (fd >= 0)
            close(fd);
        wire_->file_contents_response(r.stream_id, std::nullopt);
        return;
    }
    if (r.flags & kFileContentsSize) {
        Bytes b(8);
        const auto size = static_cast<uint64_t>(st.st_size);
        for (int i = 0; i < 8; i++)
            b[static_cast<size_t>(i)] = static_cast<uint8_t>(size >> (8 * i));
        close(fd);
        wire_->file_contents_response(r.stream_id, b);
        return;
    }
    const uint32_t want = std::min(r.requested, cfg_.max_serve_chunk);
    Bytes b(want);
    size_t got = 0;
    while (got < want) {
        const ssize_t n = pread(fd, b.data() + got, want - got, static_cast<off_t>(r.position + got));
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            break;
        got += static_cast<size_t>(n);
    }
    close(fd);
    b.resize(got);
    wire_->file_contents_response(r.stream_id, b);
}

void ClipBridge::client_file_contents_request(const FileContentsRequest& r)
{
    const uint32_t which = r.flags & (kFileContentsSize | kFileContentsRange);
    if (which != kFileContentsSize && which != kFileContentsRange) {
        wire_->file_contents_response(r.stream_id, std::nullopt);
        return;
    }
    serve_contents(r);
}

// --- client -> desktop ---

void ClipBridge::client_formats(const std::vector<ClipFormat>& formats)
{
    {
        std::string all;
        for (const auto& f : formats)
            all += " " + std::to_string(f.id) + (f.name.empty() ? "" : "(" + f.name + ")");
        trace("client formats:" + all);
    }
    gen_++;
    cache_.clear();
    fail_all_waiters();
    end_download(false);
    // what waits and is not on the wire was for the old clipboard
    while (requests_.size() > (request_on_wire_ ? 1u : 0u))
        requests_.pop_back();

    struct Best
    {
        int rank = 0;
        RemoteOffer offer{ClipKind::Text, 0, {}};
    };
    Best best[5];
    const auto consider = [&](ClipKind k, int rank, const ClipFormat& f) {
        Best& b = best[static_cast<int>(k)];
        if (rank > b.rank) {
            b.rank = rank;
            b.offer = {k, f.id, f.name};
        }
    };
    for (const auto& f : formats) {
        if (f.name.empty()) {
            if (f.id == kCfUnicodeText)
                consider(ClipKind::Text, 3, f);
            else if (f.id == kCfText)
                consider(ClipKind::Text, 2, f);
            else if (f.id == kCfOemText)
                consider(ClipKind::Text, 1, f);
            else if (f.id == kCfDibV5)
                consider(ClipKind::Image, 2, f);
            else if (f.id == kCfDib)
                consider(ClipKind::Image, 1, f);
        } else if (f.name == kClipHtmlName) {
            consider(ClipKind::Html, 2, f);
        } else if (f.name == "text/html") {
            consider(ClipKind::Html, 1, f);
        } else if (f.name == kClipRtfName) {
            consider(ClipKind::Rtf, 1, f);
        } else if (f.name == kClipPngName || f.name == "image/png") {
            consider(ClipKind::Image, 3, f);
        } else if (f.name == kClipFileGroupName && !cfg_.cache_dir.empty()) {
            consider(ClipKind::Files, 1, f);
        }
    }
    offers_.clear();
    std::vector<ClipKind> kinds;
    for (const Best& b : best)
        if (b.rank) {
            offers_.push_back(b.offer);
            kinds.push_back(b.offer.kind);
        }
    // Nothing we can give: the desktop keeps its clipboard (a client that
    // connects with an empty one does not wipe it), unless what it holds
    // is our offer of the client's previous clipboard
    const auto mimes = clip_mimes_of_kinds(kinds);
    if (!mimes.empty()) {
        desktop_->offer(mimes);
        we_offered_ = true;
    } else if (we_offered_) {
        desktop_->offer({});
        we_offered_ = false;
    }
    wire_->format_list_response(true);
}

void ClipBridge::desktop_transfer(const std::string& mime, uint32_t serial)
{
    const auto kind = kind_of_mime(mime);
    trace("desktop paste of " + mime + ", serial " + std::to_string(serial));
    const int handle = desktop_->accept(serial);
    if (handle < 0)
        return;
    if (!kind) {
        desktop_->complete(serial, handle, std::nullopt);
        return;
    }
    waiters_.push_back({serial, handle, mime, *kind, now()});
    ask_client(*kind);
}

void ClipBridge::ask_client(ClipKind kind)
{
    const auto c = cache_.find(kind);
    if (c != cache_.end()) {
        answer_waiters(kind, c->second);
        return;
    }
    const bool offered = std::any_of(offers_.begin(), offers_.end(), [&](const RemoteOffer& o) { return o.kind == kind; });
    if (!offered) {
        answer_waiters(kind, std::nullopt);
        return;
    }
    if (kind == ClipKind::Files && dl_)
        return;  // being downloaded
    for (const auto& r : requests_)
        if (r.kind == kind && r.gen == gen_)
            return;  // asked already
    requests_.push_back({kind, gen_});
    send_next_request();
}

void ClipBridge::send_next_request()
{
    while (!request_on_wire_ && !requests_.empty()) {
        const Request& r = requests_.front();
        const auto it = std::find_if(offers_.begin(), offers_.end(), [&](const RemoteOffer& o) { return o.kind == r.kind; });
        if (r.gen != gen_ || it == offers_.end()) {
            requests_.pop_front();
            continue;
        }
        wire_->data_request(it->format_id);
        request_on_wire_ = true;
        request_sent_ms_ = now();
    }
}

void ClipBridge::client_data_response(bool ok, const uint8_t* data, size_t size)
{
    if (!request_on_wire_ || requests_.empty()) {
        log("a data response nobody asked for");
        return;
    }
    const Request r = requests_.front();
    requests_.pop_front();
    request_on_wire_ = false;
    trace(std::string("client data for ") + clip_kind_name(r.kind) + (ok ? ", " : ", refused, ") +
          std::to_string(size) + " bytes" + (r.gen == gen_ ? "" : " (an old clipboard's)"));
    if (r.gen == gen_) {
        std::optional<ClipData> d;
        const auto it = std::find_if(offers_.begin(), offers_.end(), [&](const RemoteOffer& o) { return o.kind == r.kind; });
        if (ok && it != offers_.end())
            d = from_wire(*it, data, size);
        if (!d) {
            log(std::string("no ") + clip_kind_name(r.kind) + " from the client");
            answer_waiters(r.kind, std::nullopt);
        } else if (r.kind == ClipKind::Files) {
            if (!start_download(d->files))
                answer_waiters(ClipKind::Files, std::nullopt);
        } else {
            cache_[r.kind] = *d;
            answer_waiters(r.kind, d);
        }
    }
    send_next_request();
}

std::optional<ClipBridge::ClipData> ClipBridge::from_wire(const RemoteOffer& o, const uint8_t* data, size_t size) const
{
    if (size > kMaxClipBytes)
        return std::nullopt;
    ClipData d;
    d.kind = o.kind;
    switch (o.kind) {
    case ClipKind::Text:
        d.text = o.format_id == kCfUnicodeText ? clip_unicode_text_to_utf8(data, size) : clip_ansi_text_to_utf8(data, size);
        return d;
    case ClipKind::Html:
        if (o.format_name == kClipHtmlName) {
            auto h = clip_cf_html_to_html(data, size);
            if (!h)
                return std::nullopt;
            d.text = std::move(*h);
        } else {
            d.text = clip_valid_utf8(std::string_view(reinterpret_cast<const char*>(data), size));
        }
        return d;
    case ClipKind::Rtf: {
        size_t n = size;
        while (n > 0 && data[n - 1] == 0)
            n--;
        if (n < 5 || std::memcmp(data, "{\\rtf", 5) != 0)
            return std::nullopt;
        d.bytes.assign(data, data + n);
        return d;
    }
    case ClipKind::Image: {
        const auto img = o.format_name.empty() ? clip_dib_decode(data, size) : clip_image_file_decode(data, size);
        if (!img)
            return std::nullopt;
        d.bytes = clip_png_encode(*img);
        if (d.bytes.empty())
            return std::nullopt;
        return d;
    }
    case ClipKind::Files: {
        auto f = clip_file_group_decode(data, size);
        if (!f || f->empty())
            return std::nullopt;
        d.files = std::move(*f);
        return d;
    }
    }
    return std::nullopt;
}

std::optional<Bytes> ClipBridge::to_mime(const ClipData& d, const std::string& mime) const
{
    switch (d.kind) {
    case ClipKind::Text:
    case ClipKind::Html:
        return as_bytes(d.text);
    case ClipKind::Rtf:
    case ClipKind::Image:
        return d.bytes;
    case ClipKind::Files: {
        std::vector<std::string> top;
        for (const auto& f : d.files)
            top.push_back(f.path);  // absolute here (see end_download)
        return as_bytes(mime == "x-special/gnome-copied-files" ? clip_gnome_copied_files(top) : clip_uri_list(top));
    }
    }
    return std::nullopt;
}

void ClipBridge::answer_waiters(ClipKind kind, const std::optional<ClipData>& d)
{
    std::vector<Waiter> rest;
    std::vector<Waiter> these;
    for (auto& w : waiters_)
        (w.kind == kind ? these : rest).push_back(w);
    waiters_ = std::move(rest);
    for (const auto& w : these) {
        const auto data = d ? to_mime(*d, w.mime) : std::nullopt;
        trace("paste " + std::to_string(w.serial) + " answered: " +
              (data ? std::to_string(data->size()) + " bytes" : std::string("failed")));
        desktop_->complete(w.serial, w.handle, data);
    }
}

void ClipBridge::fail_all_waiters()
{
    std::vector<Waiter> all;
    all.swap(waiters_);
    for (const auto& w : all) {
        trace("paste " + std::to_string(w.serial) + " failed: the client's clipboard changed or the end");
        desktop_->complete(w.serial, w.handle, std::nullopt);
    }
}

// --- files from the client ---

bool ClipBridge::start_download(const std::vector<ClipFile>& files)
{
    if (cfg_.cache_dir.empty())
        return false;
    uint64_t total = 0;
    for (const auto& f : files) {
        if (f.directory)
            continue;
        if (!f.has_size) {
            log("a file without its size");
            return false;
        }
        total += f.size;
        if (total > cfg_.max_download_bytes) {
            log("files over the size limit");
            return false;
        }
    }
    if (!mkdirs(cfg_.cache_dir))
        return false;
    Download d;
    d.root = cfg_.cache_dir + "/" + std::to_string(getpid()) + "-" + std::to_string(++g_dir_counter);
    if (mkdir(d.root.c_str(), 0700) != 0)
        return false;
    d.root_fd = open(d.root.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (d.root_fd < 0) {
        remove_tree(d.root);
        return false;
    }
    d.files = files;
    d.total = total;
    for (const auto& f : files) {
        const std::string first = f.path.substr(0, f.path.find('/'));
        const std::string abs = d.root + "/" + first;
        if (std::find(d.top.begin(), d.top.end(), abs) == d.top.end())
            d.top.push_back(abs);
    }
    dl_ = std::move(d);
    if (!open_next_file()) {
        end_download(false);
        return false;
    }
    if (dl_ && dl_->index >= dl_->files.size()) {
        end_download(true);  // only directories and empty files
        return true;
    }
    request_chunk();
    return true;
}

// Creates directories and empty files up to the next file with contents,
// and opens that one. False on failure.
bool ClipBridge::open_next_file()
{
    Download& d = *dl_;
    while (d.index < d.files.size()) {
        const ClipFile& f = d.files[d.index];
        std::string leaf;
        const int dir = open_parent(d.root_fd, f.path, &leaf);
        if (dir < 0)
            return false;
        if (f.directory) {
            const bool ok = mkdirat(dir, leaf.c_str(), 0700) == 0 || errno == EEXIST;
            struct stat st{};
            const bool is_dir = ok && fstatat(dir, leaf.c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISDIR(st.st_mode);
            close(dir);
            if (!is_dir)
                return false;
            d.index++;
            continue;
        }
        const int fd = openat(dir, leaf.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        close(dir);
        if (fd < 0)
            return false;  // twice the same name, or something in the way
        if (f.size == 0) {
            close(fd);
            d.index++;
            continue;
        }
        d.fd = fd;
        d.offset = 0;
        return true;
    }
    return true;
}

void ClipBridge::request_chunk()
{
    Download& d = *dl_;
    const ClipFile& f = d.files[d.index];
    FileContentsRequest r;
    r.stream_id = next_stream_id_++;
    r.index = static_cast<uint32_t>(d.index);
    r.flags = kFileContentsRange;
    r.position = d.offset;
    r.requested = static_cast<uint32_t>(std::min<uint64_t>(cfg_.chunk_bytes, f.size - d.offset));
    d.stream_id = r.stream_id;
    d.on_wire = true;
    d.sent_ms = now();
    wire_->file_contents_request(r);
}

void ClipBridge::client_file_contents_response(uint32_t stream_id, bool ok, const uint8_t* data, size_t size)
{
    if (!dl_ || !dl_->on_wire || stream_id != dl_->stream_id) {
        log("file contents nobody asked for");
        return;
    }
    Download& d = *dl_;
    d.on_wire = false;
    const ClipFile& f = d.files[d.index];
    const uint64_t want = std::min<uint64_t>(cfg_.chunk_bytes, f.size - d.offset);
    if (!ok || size == 0 || size > want || !write_all(d.fd, data, size)) {
        log("file contents failed: " + f.path);
        end_download(false);
        answer_waiters(ClipKind::Files, std::nullopt);
        return;
    }
    d.offset += size;
    if (d.offset == f.size) {
        close(d.fd);
        d.fd = -1;
        d.index++;
        if (!open_next_file()) {
            end_download(false);
            answer_waiters(ClipKind::Files, std::nullopt);
            return;
        }
        if (d.index >= d.files.size()) {
            end_download(true);
            return;
        }
    }
    request_chunk();
}

void ClipBridge::end_download(bool ok)
{
    if (!dl_)
        return;
    Download d = std::move(*dl_);
    dl_.reset();
    if (d.fd >= 0)
        close(d.fd);
    if (d.root_fd >= 0)
        close(d.root_fd);
    if (!ok) {
        remove_tree(d.root);
        return;
    }
    {
        // the previous clipboard's stays too (a paste may still read it)
        std::lock_guard lk(g_done_mu);
        g_done.push_back(d.root);
        while (g_done.size() > kKeepDone) {
            remove_tree(g_done.front());
            g_done.pop_front();
        }
    }
    ClipData data;
    data.kind = ClipKind::Files;
    for (const auto& t : d.top) {
        ClipFile f;
        f.path = t;
        data.files.push_back(f);
    }
    log("received " + std::to_string(d.files.size()) + " file(s), " + std::to_string(d.total) + " bytes, in " + d.root);
    cache_[ClipKind::Files] = data;
    answer_waiters(ClipKind::Files, data);
}

void ClipBridge::remove_tree(const std::string& dir)
{
    if (dir.empty())
        return;
    nftw(dir.c_str(), remove_entry, 16, FTW_DEPTH | FTW_PHYS);
}

// --- time ---

void ClipBridge::tick()
{
    const uint64_t t = now();
    if (request_on_wire_ && t - request_sent_ms_ >= cfg_.data_timeout_ms) {
        const ClipKind k = requests_.front().kind;
        if (std::any_of(waiters_.begin(), waiters_.end(), [&](const Waiter& w) { return w.kind == k; })) {
            log(std::string("the client does not answer for ") + clip_kind_name(k));
            answer_waiters(k, std::nullopt);
        }
        // The answer may still come (no ids: it is matched by order), so
        // the request stays on the wire, but not for ever.
        if (t - request_sent_ms_ >= cfg_.data_timeout_ms * kHardTimeoutFactor) {
            requests_.pop_front();
            request_on_wire_ = false;
            send_next_request();
        }
    }
    if (dl_ && dl_->on_wire && t - dl_->sent_ms >= cfg_.chunk_timeout_ms) {
        log("the client does not send file contents");
        end_download(false);
        answer_waiters(ClipKind::Files, std::nullopt);
    }
}

}  // namespace urdp
