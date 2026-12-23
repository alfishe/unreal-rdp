// SPDX-License-Identifier: GPL-3.0-or-later
// unreal-rdp: RDP server for GNOME on Wayland with a GPU only video path.
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <getopt.h>
#include <pthread.h>
#include <string>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <unistd.h>

#include "auth/pam_auth.h"
#include "capture/egl_context.h"
#include "capture/mutter_session.h"
#include "pipeline/pipeline.h"
#include "rdp/server.h"
#include "capture/audio_sink.h"
#include "session/headless_shell.h"
#include "session/runtime_files.h"
#include "session/session_manager.h"
#include "clip/clip_bridge.h"
#include "util/crash.h"
#include "util/log.h"

namespace {

void usage(const char* prog)
{
    std::fprintf(stderr,
                 "usage: %s --cert FILE --key FILE [options]\n"
                 "\n"
                 "  --port N             listen port (3389)\n"
                 "  --bind ADDR          listen address (all)\n"
                 "  --session KIND       console: mirror the running GNOME session (default)\n"
                 "                       headless: start a private headless GNOME Shell\n"
                 "  --desktop NAME       headless: desktop session to run, a file in\n"
                 "                       wayland-sessions without .desktop (the user's\n"
                 "                       login screen choice)\n"
                 "  --connector NAME     console monitor to mirror (primary)\n"
                 "  --no-resize          headless: the desktop keeps the size the client\n"
                 "                       connected with, the client scales (no display control)\n"
                 "  --no-audio           headless: no sound output, the client gets no sound\n"
                 "  --no-clipboard       no clipboard between the desktop and the client\n"
                 "  --no-client-quirks   send every client what it advertises, also where it\n"
                 "                       is known not to decode it (A/B tests)\n"
                 "  --no-secrets-forward headless: the session's bus starts its own secret\n"
                 "                       service instead of using the user's keyring\n"
                 "  --no-documents-forward headless: the session's bus starts its own document\n"
                 "                       portal (it cannot mount its files: snaps get none)\n"
                 "  --clip-cache DIR     where files copied on the client are kept for pasting\n"
                 "                       (XDG_CACHE_HOME/unreal-rdp/clipboard)\n"
                 "  --audio-block MS     sound is sent in blocks of MS milliseconds (10, 5..100)\n"
                 "  --audio-codec NAME   sound format, if the client takes it, else pcm:\n"
                 "                       pcm (1536 kbit/s), alaw, mulaw (768), ima-adpcm,\n"
                 "                       ms-adpcm (~390; lossy, audible on music),\n"
#if URDP_AAC
                 "                       aac (128),\n"
#else
                 "                       aac (not in this build: URDP_FDK_AAC off),\n"
#endif
                 "                       mp3 (192), opus (128; 2.5 ms delay) (opus)\n"
                 "  --audio-bitrate KBIT  bitrate of aac, mp3, opus (16..512)\n"
                 "  --audio-quantum N    frames per PipeWire cycle of the sound output (256,\n"
                 "                       64..2048; smaller: less delay, more wake-ups)\n"

                 "  --cursor MODE        metadata: shape sent apart, the client draws it (default)\n"
                 "                       embedded: drawn into the video\n"
                 "                       hidden: not shown\n"
                 "  --bus-address ADDR   D-Bus of the console session (DBUS_SESSION_BUS_ADDRESS)\n"
                 "  --render-node PATH   GPU render node (default: NVIDIA's, else the first)\n"
                 "  --fps N              frame rate ceiling (144)\n"
                 "  --refresh HZ         virtual monitor refresh and frame rate (paced without\n"
                 "                       dropping early ones) for clients that ask for none;\n"
                 "                       urdpc asks for its display's; at most --fps (60)\n"
                 "  --keep-rate-limit    headless: keep the compositor's frame rate limit at the\n"
                 "                       monitor refresh (it drops frames that come a little\n"
                 "                       early: fewer frames than the refresh rate)\n"
                 "  --settle MS          time the compositor's drawing gets before a frame is\n"
                 "                       read, if the GPU driver gives nothing to wait on (4)\n"
                 "  --bands N            encoder bands, one encoder session each (one per\n"
                 "                       encoder engine the GPU has, 2 if it does not say)\n"
                 "  --qp N               constant H.264 QP (23); under a bitrate cap the finest\n"
                 "                       QP (harder pictures coarser, to the cap)\n"
                 "  --preset N           NVENC preset P1..P7 (1)\n"
                 "  --depth N            pictures in each encoder at once (2)\n"
                 "  --encoder KIND       auto: NVENC if the GPU has it, else the Rockchip\n"
                 "                       encoder, else x264, else OpenH264 on the CPU\n"
                 "                       (AVC420 only); nvenc, mpp, x264, openh264: that\n"
                 "                       one (auto)\n"
                 "  --h264-color MODE    bt709-full: BT.709, full range, what RDP clients\n"
                 "                       decode (default); nvenc: the driver's limited range,\n"
                 "                       washed out in clients (A/B tests)\n"
                 "  --avc444 MODE        v2, v1: send AVC444v2 / AVC444 (4:4:4 colour, as two\n"
                 "                       H.264 streams) to clients that take it; off: AVC420\n"
                 "                       only (v2)\n"
                 "  --avc444-split on|off off: both views of a frame in one command (LC 0),\n"
                 "                       what every client takes; on: the main view as soon\n"
                 "                       as it is encoded, its colour detail in a GFX frame of\n"
                 "                       its own (experimental: clients show the 4:2:0 colour\n"
                 "                       in between, it flickers) (off)\n"
                 "  --avc444-adaptive on|off  on: frames that come right after each other\n"
                 "                       (moving pictures) go without the colour detail, as\n"
                 "                       AVC420 frames, twice the frame rate from a busy GPU\n"
                 "                       encoder; the detail follows once the picture stands;\n"
                 "                       off: every frame in full colour (off)\n"
                 "\n"
                 "Login: the user name and password the client sends are checked through\n"
                 "PAM; only the user the server runs as may log in.\n"
                 "  --pam-service NAME   PAM service (unreal-rdp; without /etc/pam.d/NAME\n"
                 "                       PAM uses its \"other\" service)\n"
                 "  --pam-confdir DIR    read PAM service files from DIR (tests)\n"
                 "  --insecure-no-auth   accept connections without checking anything\n"
                 "                       (debugging, A/B tests)\n",
                 prog);
}

}  // namespace

int main(int argc, char** argv)
{
    urdp::install_crash_handler();
    urdp::ServerConfig cfg;
    // full colour for clients that ask for it (AVC444 comes with GFX 10.x);
    // the library's default stays off for its own users and tests
    cfg.encoder.avc444 = urdp::EncoderConfig::Avc444::V2;
    // and in motion too: a client asking for AVC444 wants it (the library's
    // adaptive default sends moving content as AVC420)
    cfg.encoder.avc444_adaptive = false;
    std::string session = "console";
    std::string desktop;
    urdp::SessionForwards forwards;
    bool audio = true;
    int audio_quantum = 256;
    enum { kCert = 1000, kKey, kNoAuth, kBus, kRenderNode, kSession, kConnector, kBind, kCursor, kDesktop, kSettle, kNoResize, kPamService, kPamConfdir, kNoAudio, kAudioBlock, kAudioQuantum,
    kAudioCodec,
    kAudioBitrate, kKeepRateLimit, kNoSecretsForward, kNoDocumentsForward, kRefresh, kNoClipboard, kNoClientQuirks, kClipCache, kH264Color, kAvc444, kAvc444Split,
    kAvc444Adaptive, kEncoder };
    static const option opts[] = {
        {"port", required_argument, nullptr, 'p'},
        {"bind", required_argument, nullptr, kBind},
        {"cert", required_argument, nullptr, kCert},
        {"key", required_argument, nullptr, kKey},
        {"insecure-no-auth", no_argument, nullptr, kNoAuth},
        {"pam-service", required_argument, nullptr, kPamService},
        {"pam-confdir", required_argument, nullptr, kPamConfdir},
        {"session", required_argument, nullptr, kSession},
        {"connector", required_argument, nullptr, kConnector},
        {"cursor", required_argument, nullptr, kCursor},
        {"no-resize", no_argument, nullptr, kNoResize},
        {"no-audio", no_argument, nullptr, kNoAudio},
        {"no-clipboard", no_argument, nullptr, kNoClipboard},
        {"no-client-quirks", no_argument, nullptr, kNoClientQuirks},
        {"no-secrets-forward", no_argument, nullptr, kNoSecretsForward},
        {"no-documents-forward", no_argument, nullptr, kNoDocumentsForward},
        {"clip-cache", required_argument, nullptr, kClipCache},
        {"h264-color", required_argument, nullptr, kH264Color},
        {"avc444", required_argument, nullptr, kAvc444},
        {"avc444-split", required_argument, nullptr, kAvc444Split},
        {"avc444-adaptive", required_argument, nullptr, kAvc444Adaptive},
        {"encoder", required_argument, nullptr, kEncoder},
        {"audio-block", required_argument, nullptr, kAudioBlock},
        {"audio-quantum", required_argument, nullptr, kAudioQuantum},
        {"audio-codec", required_argument, nullptr, kAudioCodec},
        {"audio-bitrate", required_argument, nullptr, kAudioBitrate},
        {"desktop", required_argument, nullptr, kDesktop},
        {"bus-address", required_argument, nullptr, kBus},
        {"render-node", required_argument, nullptr, kRenderNode},
        {"fps", required_argument, nullptr, 'f'},
        {"settle", required_argument, nullptr, kSettle},
        {"keep-rate-limit", no_argument, nullptr, kKeepRateLimit},
        {"refresh", required_argument, nullptr, kRefresh},
        {"bands", required_argument, nullptr, 'b'},
        {"qp", required_argument, nullptr, 'q'},
        {"preset", required_argument, nullptr, 'P'},
        {"depth", required_argument, nullptr, 'd'},
        {"help", no_argument, nullptr, 'h'},
        {nullptr, 0, nullptr, 0},
    };
    int c;
    while ((c = getopt_long(argc, argv, "p:f:b:q:P:d:h", opts, nullptr)) != -1) {
        switch (c) {
        case 'p': cfg.port = std::atoi(optarg); break;
        case kBind: cfg.bind_address = optarg; break;
        case kCert: cfg.cert_file = optarg; break;
        case kKey: cfg.key_file = optarg; break;
        case kNoAuth: cfg.allow_no_auth = true; break;
        case kPamService: cfg.pam_service = optarg; break;
        case kPamConfdir: cfg.pam_confdir = optarg; break;
        case kSession: session = optarg; break;
        case kConnector: cfg.connector = optarg; break;
        case kDesktop: desktop = optarg; break;
        case kNoResize: cfg.display_control = false; break;
        case kNoAudio: audio = false; break;
        case kNoClipboard: cfg.clipboard = false; break;
        case kNoClientQuirks: cfg.client_quirks = false; break;
        case kNoSecretsForward: forwards.secrets = false; break;
        case kNoDocumentsForward: forwards.documents = false; break;
        case kClipCache: cfg.clip_cache_dir = optarg; break;
        case kH264Color:
            if (std::strcmp(optarg, "bt709-full") == 0)
                cfg.encoder.color = urdp::EncoderConfig::Color::Bt709Full;
            else if (std::strcmp(optarg, "nvenc") == 0)
                cfg.encoder.color = urdp::EncoderConfig::Color::NvencDefault;
            else {
                usage(argv[0]);
                return 2;
            }
            break;
        case kAvc444:
            if (std::strcmp(optarg, "off") == 0)
                cfg.encoder.avc444 = urdp::EncoderConfig::Avc444::Off;
            else if (std::strcmp(optarg, "v1") == 0)
                cfg.encoder.avc444 = urdp::EncoderConfig::Avc444::V1;
            else if (std::strcmp(optarg, "v2") == 0)
                cfg.encoder.avc444 = urdp::EncoderConfig::Avc444::V2;
            else {
                usage(argv[0]);
                return 2;
            }
            break;
        case kAvc444Split:
            if (std::strcmp(optarg, "on") == 0 || std::strcmp(optarg, "off") == 0)
                cfg.encoder.avc444_split = std::strcmp(optarg, "on") == 0;
            else {
                usage(argv[0]);
                return 2;
            }
            break;
        case kEncoder:
            if (std::strcmp(optarg, "auto") == 0)
                cfg.encoder.backend = urdp::EncoderConfig::Backend::Auto;
            else if (std::strcmp(optarg, "nvenc") == 0)
                cfg.encoder.backend = urdp::EncoderConfig::Backend::Nvenc;
            else if (std::strcmp(optarg, "mpp") == 0)
                cfg.encoder.backend = urdp::EncoderConfig::Backend::Mpp;
            else if (std::strcmp(optarg, "x264") == 0)
                cfg.encoder.backend = urdp::EncoderConfig::Backend::X264;
            else if (std::strcmp(optarg, "openh264") == 0)
                cfg.encoder.backend = urdp::EncoderConfig::Backend::OpenH264;
            else {
                usage(argv[0]);
                return 2;
            }
            break;
        case kAvc444Adaptive:
            if (std::strcmp(optarg, "on") == 0 || std::strcmp(optarg, "off") == 0)
                cfg.encoder.avc444_adaptive = std::strcmp(optarg, "on") == 0;
            else {
                usage(argv[0]);
                return 2;
            }
            break;
        case kAudioBlock: {
            const int ms = std::atoi(optarg);
            if (ms < 5 || ms > 100) {
                usage(argv[0]);
                return 2;
            }
            cfg.audio_block_ms = static_cast<uint32_t>(ms);
            break;
        }
        case kAudioCodec: {
            const auto c = urdp::audio_codec_by_name(optarg);
            if (!c) {
                usage(argv[0]);
                return 2;
            }
            cfg.audio_codec = *c;
            break;
        }
        case kAudioBitrate: {
            const int k = std::atoi(optarg);
            if (k < 16 || k > 512) {
                usage(argv[0]);
                return 2;
            }
            cfg.audio_bitrate = static_cast<uint32_t>(k) * 1000;
            break;
        }
        case kAudioQuantum:
            audio_quantum = std::atoi(optarg);
            if (audio_quantum < 64 || audio_quantum > 2048) {
                usage(argv[0]);
                return 2;
            }
            break;
        case kCursor:
            if (std::string(optarg) == "embedded")
                cfg.cursor = urdp::MutterSession::Cursor::Embedded;
            else if (std::string(optarg) == "metadata")
                cfg.cursor = urdp::MutterSession::Cursor::Metadata;
            else if (std::string(optarg) == "hidden")
                cfg.cursor = urdp::MutterSession::Cursor::Hidden;
            else {
                usage(argv[0]);
                return 2;
            }
            break;
        case kBus: cfg.bus_address = optarg; break;
        case kRenderNode: cfg.render_node = optarg; break;
        case 'f': cfg.max_fps = std::atoi(optarg); break;
        case kKeepRateLimit: cfg.lift_rate_limit = false; break;
        case kRefresh: cfg.refresh_hz = std::atoi(optarg); break;
        case kSettle: {
            const int ms = std::atoi(optarg);
            if (ms < 0 || ms > 50) {
                usage(argv[0]);
                return 2;
            }
            cfg.settle_ns = static_cast<uint64_t>(ms) * 1'000'000ULL;
            break;
        }
        case 'b': cfg.bands = std::atoi(optarg); break;
        case 'q': cfg.encoder.qp = std::atoi(optarg); break;
        case 'P': cfg.encoder.preset = std::atoi(optarg); break;
        case 'd': cfg.encoder.depth = std::atoi(optarg); break;
        default: usage(argv[0]); return c == 'h' ? 0 : 2;
        }
    }
    if (cfg.cert_file.empty() || cfg.key_file.empty() || (session != "console" && session != "headless") ||
        cfg.max_fps < 1 || cfg.refresh_hz < 1 || cfg.bands < 0 || cfg.encoder.depth < 1 || cfg.encoder.depth > 8) {
        usage(argv[0]);
        return 2;
    }
    if (cfg.allow_no_auth) {
        LOG_WARN("running WITHOUT authentication: anyone who can reach port %d gets the desktop", cfg.port);
    } else {
        const std::string user = urdp::current_user();
        if (user.empty()) {
            LOG_ERR("cannot tell which user the server runs as");
            return 1;
        }
        LOG_INFO("login: user %s, password checked by PAM service %s", user.c_str(), cfg.pam_service.c_str());
    }

    // Signals are handled by one thread; every other thread blocks them.
    sigset_t sigs;
    sigemptyset(&sigs);
    sigaddset(&sigs, SIGINT);
    sigaddset(&sigs, SIGTERM);
    sigaddset(&sigs, SIGUSR1);
    pthread_sigmask(SIG_BLOCK, &sigs, nullptr);
    signal(SIGPIPE, SIG_IGN);

    // Headless: the desktop's sound goes to a sink of ours, which the
    // applications of the session play to (PULSE_SINK)
    urdp::AudioSink audio_sink;
    bool have_audio = false;
    if (session == "headless" && audio) {
        const std::string name = "unreal-rdp-" + std::to_string(getpid());
        have_audio = audio_sink.start(name, "Remote desktop", static_cast<uint32_t>(audio_quantum));
        if (have_audio)
            setenv("PULSE_SINK", name.c_str(), 1);
        else
            LOG_WARN("no sound output: the client gets no sound");
    } else if (session == "headless") {
        LOG_INFO("sound off (--no-audio)");
    }

    if (cfg.clipboard) {
        if (cfg.clip_cache_dir.empty()) {
            const char* xdg = getenv("XDG_CACHE_HOME");
            const char* home = getenv("HOME");
            if (xdg && *xdg == '/')
                cfg.clip_cache_dir = std::string(xdg) + "/unreal-rdp/clipboard";
            else if (home && *home == '/')
                cfg.clip_cache_dir = std::string(home) + "/.cache/unreal-rdp/clipboard";
        }
        // what earlier runs left (a crash, a kill)
        if (!cfg.clip_cache_dir.empty())
            urdp::clip_cache_cleanup(cfg.clip_cache_dir);
    } else {
        LOG_INFO("clipboard off (--no-clipboard)");
    }

    urdp::HeadlessShell shell;
    // browser profiles of this server's desktop, apart from other servers'
    const std::string profile = "headless-" + std::to_string(cfg.port);
    if (session == "headless") {
        // the sockets of earlier sessions killed before they could clean up
        if (const char* dir = getenv("XDG_RUNTIME_DIR"); dir && *dir) {
            if (const size_t n = urdp::remove_stale_locked_sockets(dir, "urdp-"))
                LOG_INFO("removed %zu stale wayland sockets of earlier sessions", n);
        }
        if (!shell.start("urdp-" + std::to_string(getpid()), desktop, profile, forwards))
            return 1;
        cfg.bus_address = shell.bus_address();
        cfg.stream_kind = urdp::MutterSession::StreamKind::VirtualMonitor;
    } else {
        cfg.stream_kind = urdp::MutterSession::StreamKind::Monitor;
        if (cfg.connector.empty())
            cfg.connector = urdp::MutterSession::primary_connector(cfg.bus_address);
        if (cfg.connector.empty()) {
            LOG_ERR("no monitor to mirror in the console session");
            return 1;
        }
        LOG_INFO("mirroring monitor %s of the console session", cfg.connector.c_str());
    }

    if (cfg.render_node.empty()) {
        std::string driver;
        cfg.render_node = urdp::default_render_node(&driver);
        LOG_INFO("render node %s (%s)", cfg.render_node.c_str(), driver.empty() ? "driver unknown" : driver.c_str());
    }

    urdp::Server server(cfg);
    if (have_audio)
        server.set_audio(&audio_sink);

    // Headless: Log Out in the desktop ends it. The client is told why and
    // disconnected, and the next connection gets a fresh desktop.
    urdp::SessionManager manager;
    std::mutex logout_mx;
    std::condition_variable logout_cv;
    bool logout = false;
    bool quit = false;
    auto on_logout = [&] {
        std::lock_guard lk(logout_mx);
        logout = true;
        logout_cv.notify_all();
    };
    std::thread desktop_thread;
    if (session == "headless") {
        // the shell's startup animation runs with the first monitor; its
        // overview is closed (SessionManager)
        server.set_on_new_monitor([&manager] { manager.first_monitor(); });
        if (!manager.start(shell.bus_address(), on_logout))
            LOG_WARN("no session manager: Log Out will not work");
        desktop_thread = std::thread([&] {
            for (int n = 1;; n++) {
                {
                    std::unique_lock lk(logout_mx);
                    logout_cv.wait(lk, [&] { return logout || quit; });
                    if (quit)
                        return;
                    logout = false;
                }
                LOG_INFO("the user logged out, starting a new desktop");
                constexpr uint32_t kErrinfoLogoffByUser = 0x0000000C;
                server.end_desktop(kErrinfoLogoffByUser);
                manager.stop();
                shell.stop();
                if (!shell.start("urdp-" + std::to_string(getpid()) + "-" + std::to_string(n), desktop, profile,
                                 forwards)) {
                    LOG_ERR("cannot start a new desktop");
                    server.stop();
                    return;
                }
                if (!manager.start(shell.bus_address(), on_logout))
                    LOG_WARN("no session manager: Log Out will not work");
                server.desktop_ready(shell.bus_address());
            }
        });
    }

    std::thread sig_thread([&server, sigs] {
        int sig = 0;
        while (sigwait(&sigs, &sig) == 0 && sig == SIGUSR1)
            urdp::request_frame_dump();
        LOG_INFO("signal %d, shutting down", sig);
        server.stop();
    });
    sig_thread.detach();
    const int rc = server.run();
    {
        std::lock_guard lk(logout_mx);
        quit = true;
        logout_cv.notify_all();
    }
    if (desktop_thread.joinable())
        desktop_thread.join();
    sleep(1);  // let the connection threads tear down their sessions
    manager.stop();
    shell.stop();
    if (cfg.clipboard && !cfg.clip_cache_dir.empty())
        urdp::clip_cache_remove_own(cfg.clip_cache_dir);  // files from the clients
    audio_sink.stop();
    return rc;
}
