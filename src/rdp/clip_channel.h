// SPDX-License-Identifier: GPL-3.0-or-later
// The clipboard channel ([MS-RDPECLIP], static channel "cliprdr") over
// FreeRDP's server context: its PDUs become ClipBridge events posted to a
// ClipThread, and the bridge's calls (ClipWire) become PDUs. The context
// runs its own thread; the sends come from the bridge's thread.
#pragma once

#include <atomic>
#include <functional>
#include <memory>

#include <freerdp/freerdp.h>
#include <freerdp/server/cliprdr.h>

#include "clip/clip_bridge.h"
#include "clip/clip_thread.h"

namespace urdp {

class ClipChannel : public ClipWire
{
public:
    using Post = std::function<bool(ClipThread::Event, size_t)>;

    // The channel's context (the client must have joined "cliprdr"); null
    // on failure. start() opens it and starts the exchange (capabilities,
    // Monitor Ready): what comes from then on is posted.
    static std::unique_ptr<ClipChannel> create(HANDLE vcm, rdpContext* ctx, Post post);
    bool start();
    ~ClipChannel() override;

    void format_list(const std::vector<ClipFormat>& formats) override;
    void format_list_response(bool ok) override;
    void data_request(uint32_t format_id) override;
    void data_response(const std::optional<Bytes>& data) override;
    void file_contents_request(const FileContentsRequest& r) override;
    void file_contents_response(uint32_t stream_id, const std::optional<Bytes>& data) override;

private:
    ClipChannel() = default;
    struct Callbacks;
    void ready();

    CliprdrServerContext* ctx_ = nullptr;
    bool started_ = false;
    Post post_;
    std::atomic<bool> ready_{false};
};

}  // namespace urdp
