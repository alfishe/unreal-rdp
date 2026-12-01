// SPDX-License-Identifier: GPL-3.0-or-later
#include "rdp/clip_channel.h"

#include <freerdp/channels/cliprdr.h>

#include "util/log.h"

namespace urdp {

namespace {

ClipChannel* self_of(CliprdrServerContext* c) { return static_cast<ClipChannel*>(c->custom); }

}  // namespace

struct ClipChannel::Callbacks
{
    static UINT capabilities(CliprdrServerContext* c, const CLIPRDR_CAPABILITIES*)
    {
        // the flags the client has too are in the context now
        self_of(c)->ready();
        return CHANNEL_RC_OK;
    }

    static UINT format_list(CliprdrServerContext* c, const CLIPRDR_FORMAT_LIST* l)
    {
        ClipChannel* self = self_of(c);
        self->ready();  // a client that sent no capabilities
        std::vector<ClipFormat> formats;
        const UINT32 n = std::min<UINT32>(l->numFormats, 1024);
        size_t bytes = 0;
        for (UINT32 i = 0; i < n; i++) {
            ClipFormat f;
            f.id = l->formats[i].formatId;
            if (l->formats[i].formatName)
                f.name = std::string(l->formats[i].formatName).substr(0, 256);
            bytes += f.name.size() + sizeof(f);
            formats.push_back(std::move(f));
        }
        self->post_([formats = std::move(formats)](ClipBridge& b) { b.client_formats(formats); }, bytes);
        return CHANNEL_RC_OK;
    }

    static UINT format_list_response(CliprdrServerContext*, const CLIPRDR_FORMAT_LIST_RESPONSE*)
    {
        return CHANNEL_RC_OK;
    }

    static UINT data_request(CliprdrServerContext* c, const CLIPRDR_FORMAT_DATA_REQUEST* r)
    {
        const uint32_t id = r->requestedFormatId;
        self_of(c)->post_([id](ClipBridge& b) { b.client_data_request(id); }, 0);
        return CHANNEL_RC_OK;
    }

    static UINT data_response(CliprdrServerContext* c, const CLIPRDR_FORMAT_DATA_RESPONSE* r)
    {
        const bool ok = (r->common.msgFlags & CB_RESPONSE_OK) != 0;
        Bytes data;
        if (ok && r->requestedFormatData && r->common.dataLen <= kMaxClipBytes)
            data.assign(r->requestedFormatData, r->requestedFormatData + r->common.dataLen);
        const bool fits = !ok || r->common.dataLen <= kMaxClipBytes;
        const size_t bytes = data.size();
        self_of(c)->post_(
            [ok = ok && fits, data = std::move(data)](ClipBridge& b) { b.client_data_response(ok, data.data(), data.size()); },
            bytes);
        return CHANNEL_RC_OK;
    }

    static UINT file_contents_request(CliprdrServerContext* c, const CLIPRDR_FILE_CONTENTS_REQUEST* r)
    {
        FileContentsRequest q;
        q.stream_id = r->streamId;
        q.index = r->listIndex;
        q.flags = r->dwFlags;
        q.position = (static_cast<uint64_t>(r->nPositionHigh) << 32) | r->nPositionLow;
        q.requested = r->cbRequested;
        self_of(c)->post_([q](ClipBridge& b) { b.client_file_contents_request(q); }, 0);
        return CHANNEL_RC_OK;
    }

    static UINT file_contents_response(CliprdrServerContext* c, const CLIPRDR_FILE_CONTENTS_RESPONSE* r)
    {
        const bool ok = (r->common.msgFlags & CB_RESPONSE_OK) != 0;
        Bytes data;
        if (ok && r->requestedData && r->cbRequested <= kMaxClipBytes)
            data.assign(r->requestedData, r->requestedData + r->cbRequested);
        const bool fits = !ok || r->cbRequested <= kMaxClipBytes;
        const uint32_t stream = r->streamId;
        const size_t bytes = data.size();
        self_of(c)->post_(
            [stream, ok = ok && fits, data = std::move(data)](ClipBridge& b) {
                b.client_file_contents_response(stream, ok, data.data(), data.size());
            },
            bytes);
        return CHANNEL_RC_OK;
    }
};

std::unique_ptr<ClipChannel> ClipChannel::create(HANDLE vcm, rdpContext* rc, Post post)
{
    std::unique_ptr<ClipChannel> ch(new ClipChannel());
    ch->post_ = std::move(post);
    ch->ctx_ = cliprdr_server_context_new(vcm);
    if (!ch->ctx_)
        return nullptr;
    CliprdrServerContext* c = ch->ctx_;
    c->custom = ch.get();
    c->rdpcontext = rc;
    c->autoInitializationSequence = TRUE;
    c->useLongFormatNames = TRUE;
    c->streamFileClipEnabled = TRUE;
    c->fileClipNoFilePaths = TRUE;
    c->canLockClipData = FALSE;
    c->hasHugeFileSupport = TRUE;
    c->ClientCapabilities = Callbacks::capabilities;
    c->ClientFormatList = Callbacks::format_list;
    c->ClientFormatListResponse = Callbacks::format_list_response;
    c->ClientFormatDataRequest = Callbacks::data_request;
    c->ClientFormatDataResponse = Callbacks::data_response;
    c->ClientFileContentsRequest = Callbacks::file_contents_request;
    c->ClientFileContentsResponse = Callbacks::file_contents_response;
    return ch;
}

bool ClipChannel::start()
{
    if (ctx_->Start(ctx_) != CHANNEL_RC_OK) {
        LOG_WARN("clipboard: cannot open the channel");
        return false;
    }
    started_ = true;
    return true;
}

ClipChannel::~ClipChannel()
{
    if (!ctx_)
        return;
    if (started_)
        (void)ctx_->Stop(ctx_);
    cliprdr_server_context_free(ctx_);
}

void ClipChannel::ready()
{
    if (!ready_.exchange(true))
        post_([](ClipBridge& b) { b.client_ready(); }, 0);
}

void ClipChannel::format_list(const std::vector<ClipFormat>& formats)
{
    std::vector<CLIPRDR_FORMAT> f(formats.size());
    for (size_t i = 0; i < formats.size(); i++) {
        f[i].formatId = formats[i].id;
        f[i].formatName = formats[i].name.empty() ? nullptr : const_cast<char*>(formats[i].name.c_str());
    }
    CLIPRDR_FORMAT_LIST l{};
    l.common.msgType = CB_FORMAT_LIST;
    l.numFormats = static_cast<UINT32>(f.size());
    l.formats = f.data();
    if (ctx_->ServerFormatList(ctx_, &l) != CHANNEL_RC_OK)
        LOG_WARN("clipboard: cannot send the format list");
}

void ClipChannel::format_list_response(bool ok)
{
    CLIPRDR_FORMAT_LIST_RESPONSE r{};
    r.common.msgType = CB_FORMAT_LIST_RESPONSE;
    r.common.msgFlags = ok ? CB_RESPONSE_OK : CB_RESPONSE_FAIL;
    (void)ctx_->ServerFormatListResponse(ctx_, &r);
}

void ClipChannel::data_request(uint32_t format_id)
{
    CLIPRDR_FORMAT_DATA_REQUEST r{};
    r.common.msgType = CB_FORMAT_DATA_REQUEST;
    r.requestedFormatId = format_id;
    (void)ctx_->ServerFormatDataRequest(ctx_, &r);
}

void ClipChannel::data_response(const std::optional<Bytes>& data)
{
    CLIPRDR_FORMAT_DATA_RESPONSE r{};
    r.common.msgType = CB_FORMAT_DATA_RESPONSE;
    r.common.msgFlags = data ? CB_RESPONSE_OK : CB_RESPONSE_FAIL;
    r.common.dataLen = data ? static_cast<UINT32>(data->size()) : 0;
    r.requestedFormatData = data ? data->data() : nullptr;
    (void)ctx_->ServerFormatDataResponse(ctx_, &r);
}

void ClipChannel::file_contents_request(const FileContentsRequest& q)
{
    CLIPRDR_FILE_CONTENTS_REQUEST r{};
    r.common.msgType = CB_FILECONTENTS_REQUEST;
    r.streamId = q.stream_id;
    r.listIndex = q.index;
    r.dwFlags = q.flags;
    r.nPositionLow = static_cast<UINT32>(q.position);
    r.nPositionHigh = static_cast<UINT32>(q.position >> 32);
    r.cbRequested = q.requested;
    (void)ctx_->ServerFileContentsRequest(ctx_, &r);
}

void ClipChannel::file_contents_response(uint32_t stream_id, const std::optional<Bytes>& data)
{
    CLIPRDR_FILE_CONTENTS_RESPONSE r{};
    r.common.msgType = CB_FILECONTENTS_RESPONSE;
    r.common.msgFlags = data ? CB_RESPONSE_OK : CB_RESPONSE_FAIL;
    r.streamId = stream_id;
    r.cbRequested = data ? static_cast<UINT32>(data->size()) : 0;
    r.requestedData = data ? data->data() : nullptr;
    (void)ctx_->ServerFileContentsResponse(ctx_, &r);
}

}  // namespace urdp
