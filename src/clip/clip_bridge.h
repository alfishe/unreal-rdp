// SPDX-License-Identifier: GPL-3.0-or-later
// The clipboard between the desktop (mutter's RemoteDesktop clipboard: mime
// types, data through file descriptors) and the RDP client ([MS-RDPECLIP]:
// format lists, data by format id, file contents by index).
//
// No threads and no I/O of its own: events in, calls out on the two
// interfaces below; ClipBridge runs on one thread (the caller's), and calls
// on ClipDesktop may block (they read and write the desktop's pipes). Files
// from the client are written below Config::cache_dir, one directory per
// clipboard, by safe relative names (clip_safe_relative_path), never
// following links, never overwriting. A finished directory outlives the
// bridge (a paste may still be copying from it when the client goes):
// the process keeps the newest two, clip_cache_remove_own() takes the
// rest at its end, clip_cache_cleanup() what a dead process left.
//
// Desktop -> client: the desktop's mime types become a format list; the
// client's data requests are read from the desktop and converted; file
// contents are served by index from the files the desktop listed (as of the
// format data that listed them).
//
// Client -> desktop: the client's format list becomes mime types we offer;
// a desktop paste (SelectionTransfer) asks the client for the data, once
// per clipboard and kind; files are downloaded before their URIs are given.
#pragma once

#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "clip/clip_formats.h"

namespace urdp {

using Bytes = std::vector<uint8_t>;

struct ClipFormat
{
    uint32_t id = 0;
    std::string name;  // empty for the standard formats
    bool operator==(const ClipFormat&) const = default;
};

enum : uint32_t { kFileContentsSize = 0x1, kFileContentsRange = 0x2 };

struct FileContentsRequest
{
    uint32_t stream_id = 0;
    uint32_t index = 0;
    uint32_t flags = 0;  // kFileContentsSize or kFileContentsRange
    uint64_t position = 0;
    uint32_t requested = 0;
    bool operator==(const FileContentsRequest&) const = default;
};

// Our format ids in the lists we send
enum : uint32_t {
    kOurHtmlId = 0xC0A0,
    kOurPngId = 0xC0A1,
    kOurRtfId = 0xC0A2,
    kOurFileGroupId = 0xC0A3,
    kOurFileContentsId = 0xC0A4,
    kOurDropEffectId = 0xC0A5,
};

// The compositor's clipboard
class ClipDesktop
{
public:
    virtual ~ClipDesktop() = default;
    // Offers these mime types as ours (SetSelection); empty: withdraws
    // what we offered (the desktop's clipboard is then empty)
    virtual void offer(const std::vector<std::string>& mimes) = 0;
    // The desktop's clipboard as mime (SelectionRead); nullopt if it fails
    // or holds more than max_bytes
    virtual std::optional<Bytes> read(const std::string& mime, size_t max_bytes) = 0;
    // Takes the answer channel for a paste (SelectionWrite) right away:
    // mutter drops unanswered requests after 15 s. A handle, or < 0.
    virtual int accept(uint32_t serial) = 0;
    // The answer (nullopt: failed), then the channel is closed
    // (SelectionWriteDone)
    virtual void complete(uint32_t serial, int handle, const std::optional<Bytes>& data) = 0;
};

// The RDP channel
class ClipWire
{
public:
    virtual ~ClipWire() = default;
    virtual void format_list(const std::vector<ClipFormat>& formats) = 0;
    virtual void format_list_response(bool ok) = 0;
    virtual void data_request(uint32_t format_id) = 0;
    virtual void data_response(const std::optional<Bytes>& data) = 0;
    virtual void file_contents_request(const FileContentsRequest& r) = 0;
    virtual void file_contents_response(uint32_t stream_id, const std::optional<Bytes>& data) = 0;
};

class ClipBridge
{
public:
    struct Config
    {
        std::string cache_dir;  // for files from the client; empty: no files
        uint64_t max_download_bytes = 4ull << 30;
        uint64_t data_timeout_ms = 15'000;   // a format data request
        uint64_t chunk_timeout_ms = 30'000;  // a file contents request
        uint32_t chunk_bytes = 1u << 20;     // asked for at once
        uint32_t max_serve_chunk = 16u << 20;  // given at once
        std::function<uint64_t()> now_ms;    // a monotonic clock
        std::function<void(const std::string&)> log;
        std::function<void(const std::string&)> trace;  // every event; null: none
    };

    ClipBridge(ClipDesktop* desktop, ClipWire* wire, Config cfg);
    ~ClipBridge();
    ClipBridge(const ClipBridge&) = delete;
    ClipBridge& operator=(const ClipBridge&) = delete;

    // --- from the client ---
    // The channel is up (capabilities exchanged): our list goes out.
    void client_ready();
    void client_formats(const std::vector<ClipFormat>& formats);
    void client_data_request(uint32_t format_id);
    void client_data_response(bool ok, const uint8_t* data, size_t size);
    void client_file_contents_request(const FileContentsRequest& r);
    void client_file_contents_response(uint32_t stream_id, bool ok, const uint8_t* data, size_t size);

    // --- from the desktop ---
    void desktop_owner_changed(const std::vector<std::string>& mimes, bool ours);
    void desktop_transfer(const std::string& mime, uint32_t serial);

    // Timeouts; call now and then (once a second is plenty)
    void tick();

    // For tests: the directory of the current download, files downloaded
    std::string download_dir() const;

private:
    struct ClipData
    {
        ClipKind kind = ClipKind::Text;
        std::string text;
        Bytes bytes;
        std::vector<ClipFile> files;
    };
    struct RemoteOffer
    {
        ClipKind kind;
        uint32_t format_id;
        std::string format_name;
    };
    struct Waiter
    {
        uint32_t serial;
        int handle;
        std::string mime;
        ClipKind kind;
        uint64_t since_ms;
    };
    struct Download
    {
        std::vector<ClipFile> files;
        std::string root;  // absolute
        int root_fd = -1;
        size_t index = 0;
        uint64_t offset = 0;
        int fd = -1;  // the file being written
        uint64_t total = 0;
        uint32_t stream_id = 0;
        bool on_wire = false;
        uint64_t sent_ms = 0;
        std::vector<std::string> top;  // absolute paths of the top-level entries
    };
    struct LocalFile
    {
        std::string abs;
        ClipFile f;
    };

    void log(const std::string& m) const;
    void trace(const std::string& m) const;
    uint64_t now() const;
    std::vector<ClipFormat> our_formats() const;
    std::optional<Bytes> desktop_as(uint32_t format_id);
    std::optional<Bytes> serve_files(const std::string& uri_list);
    void serve_contents(const FileContentsRequest& r);

    std::optional<ClipData> from_wire(const RemoteOffer& o, const uint8_t* data, size_t size) const;
    std::optional<Bytes> to_mime(const ClipData& d, const std::string& mime) const;
    void ask_client(ClipKind kind);
    void send_next_request();
    void answer_waiters(ClipKind kind, const std::optional<ClipData>& d);
    void fail_all_waiters();

    bool start_download(const std::vector<ClipFile>& files);
    bool open_next_file();
    void request_chunk();
    void end_download(bool ok);
    void remove_tree(const std::string& dir);

    ClipDesktop* desktop_;
    ClipWire* wire_;
    Config cfg_;
    bool ready_ = false;

    // desktop -> client
    std::vector<std::string> desktop_mimes_;
    std::vector<ClipKind> desktop_kinds_;
    std::vector<LocalFile> served_;

    // client -> desktop
    uint64_t gen_ = 0;  // the client's clipboard, counted
    std::vector<RemoteOffer> offers_;
    bool we_offered_ = false;  // the desktop's clipboard is ours (as far as we know)
    std::map<ClipKind, ClipData> cache_;  // of this clipboard
    std::vector<Waiter> waiters_;
    struct Request
    {
        ClipKind kind;
        uint64_t gen;
    };
    std::deque<Request> requests_;
    bool request_on_wire_ = false;
    uint64_t request_sent_ms_ = 0;
    std::optional<Download> dl_;
    uint32_t next_stream_id_ = 1;
};

// Removes the directories of ClipBridges whose process is gone (named
// "<pid>-<n>" below cache_dir), as a crash or a kill leaves them. Returns
// how many.
int clip_cache_cleanup(const std::string& cache_dir);

// Removes this process's directories below cache_dir (at its end)
void clip_cache_remove_own(const std::string& cache_dir);

// Mime types and kinds (also for tests)
std::vector<ClipKind> clip_kinds_of_mimes(const std::vector<std::string>& mimes);
std::vector<std::string> clip_mimes_of_kinds(const std::vector<ClipKind>& kinds);

}  // namespace urdp
