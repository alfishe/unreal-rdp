// SPDX-License-Identifier: GPL-3.0-or-later
// Test application for judging smooth motion, by eye and from the pixels:
// things that move at a constant speed, drawn with Vulkan, one picture per
// present (FIFO: the display's vsync).
//
//   - a white block crossing a dark band at SPEED px/s
//   - yellow bars (every 120 px) scrolling at SPEED / 2 px/s
//   - a row of 60 cells, one lit per frame drawn
//   - a QR code, top right (6 px modules), with all there is to know about
//     the picture: "f=<frame> t=<drawn, CLOCK_MONOTONIC us> x=<block>
//     o=<bars> s=<speed> <w>x<h> fps=<rate>". Positions are computed from t,
//     so a recorded picture says exactly what it shows and when it was drawn
//     (judder_screen.py beside this file; README.md).
//
// Always full screen: checked against the display twice a second (a client
// reconnecting replaces the monitor).
//
// usage: judder SECONDS [SPEED [LOG]]   (SPEED: px/s, 960)
// LOG: one line per frame drawn, CLOCK_MONOTONIC us:
//   "<frame> <loop start> <image acquired = drawn at t> <submitted> <presented>"
//
// Rectangles are vkCmdClearAttachments in one render pass: no shaders,
// nothing of its own that could be slow.
#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>
#include <time.h>
#include <vulkan/vulkan.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "qr4l.h"

namespace {

#define VK(call)                                                                      \
    do {                                                                              \
        const VkResult r_ = (call);                                                   \
        if (r_ != VK_SUCCESS) {                                                       \
            std::fprintf(stderr, "judder: %s: VkResult %d\n", #call, static_cast<int>(r_)); \
            std::exit(1);                                                             \
        }                                                                             \
    } while (0)

uint64_t now_us()
{
    timespec t{};
    clock_gettime(CLOCK_MONOTONIC, &t);
    return static_cast<uint64_t>(t.tv_sec) * 1'000'000u + static_cast<uint64_t>(t.tv_nsec) / 1000u;
}

constexpr int kFrames = 2;  // in flight

struct Vulkan
{
    SDL_Window* window = nullptr;
    VkInstance instance = VK_NULL_HANDLE;
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    VkPhysicalDevice gpu = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t family = 0;
    VkSurfaceFormatKHR format{};
    VkRenderPass pass = VK_NULL_HANDLE;
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    VkExtent2D extent{};
    std::vector<VkImageView> views;
    std::vector<VkFramebuffer> framebuffers;
    std::vector<VkSemaphore> drawn;  // one per image: what its present waits for
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cb[kFrames]{};
    VkSemaphore acquired[kFrames]{};
    VkFence done[kFrames]{};

    void init(SDL_Window* w)
    {
        window = w;
        Uint32 n = 0;
        const char* const* ext = SDL_Vulkan_GetInstanceExtensions(&n);
        VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
        app.apiVersion = VK_API_VERSION_1_1;
        VkInstanceCreateInfo ic{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
        ic.pApplicationInfo = &app;
        ic.enabledExtensionCount = n;
        ic.ppEnabledExtensionNames = ext;
        VK(vkCreateInstance(&ic, nullptr, &instance));
        if (!SDL_Vulkan_CreateSurface(window, instance, nullptr, &surface)) {
            std::fprintf(stderr, "judder: surface: %s\n", SDL_GetError());
            std::exit(1);
        }
        pick_gpu();
        const float prio = 1.0f;
        VkDeviceQueueCreateInfo qc{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
        qc.queueFamilyIndex = family;
        qc.queueCount = 1;
        qc.pQueuePriorities = &prio;
        const char* dext[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
        VkDeviceCreateInfo dc{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
        dc.queueCreateInfoCount = 1;
        dc.pQueueCreateInfos = &qc;
        dc.enabledExtensionCount = 1;
        dc.ppEnabledExtensionNames = dext;
        VK(vkCreateDevice(gpu, &dc, nullptr, &device));
        vkGetDeviceQueue(device, family, 0, &queue);

        uint32_t nf = 0;
        vkGetPhysicalDeviceSurfaceFormatsKHR(gpu, surface, &nf, nullptr);
        std::vector<VkSurfaceFormatKHR> formats(nf);
        vkGetPhysicalDeviceSurfaceFormatsKHR(gpu, surface, &nf, formats.data());
        format = formats.at(0);
        for (const auto& f : formats)
            if (f.format == VK_FORMAT_B8G8R8A8_UNORM)
                format = f;
        make_pass();

        VkCommandPoolCreateInfo pc{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pc.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        pc.queueFamilyIndex = family;
        VK(vkCreateCommandPool(device, &pc, nullptr, &pool));
        VkCommandBufferAllocateInfo ac{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ac.commandPool = pool;
        ac.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ac.commandBufferCount = kFrames;
        VK(vkAllocateCommandBuffers(device, &ac, cb));
        VkSemaphoreCreateInfo sc{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        VkFenceCreateInfo fc{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        fc.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        for (int i = 0; i < kFrames; i++) {
            VK(vkCreateSemaphore(device, &sc, nullptr, &acquired[i]));
            VK(vkCreateFence(device, &fc, nullptr, &done[i]));
        }
        make_swapchain();
    }

    // a discrete GPU that presents to the surface, else any that does
    void pick_gpu()
    {
        uint32_t n = 0;
        vkEnumeratePhysicalDevices(instance, &n, nullptr);
        std::vector<VkPhysicalDevice> all(n);
        vkEnumeratePhysicalDevices(instance, &n, all.data());
        int best = -1;
        for (VkPhysicalDevice d : all) {
            VkPhysicalDeviceProperties p{};
            vkGetPhysicalDeviceProperties(d, &p);
            uint32_t nq = 0;
            vkGetPhysicalDeviceQueueFamilyProperties(d, &nq, nullptr);
            std::vector<VkQueueFamilyProperties> q(nq);
            vkGetPhysicalDeviceQueueFamilyProperties(d, &nq, q.data());
            for (uint32_t i = 0; i < nq; i++) {
                VkBool32 present = VK_FALSE;
                vkGetPhysicalDeviceSurfaceSupportKHR(d, i, surface, &present);
                const int score = p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 2
                                  : p.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU        ? 0
                                                                                       : 1;
                if (present && (q[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && score > best) {
                    best = score;
                    gpu = d;
                    family = i;
                }
            }
        }
        if (best < 0) {
            std::fprintf(stderr, "judder: no GPU presents to this surface\n");
            std::exit(1);
        }
        VkPhysicalDeviceProperties p{};
        vkGetPhysicalDeviceProperties(gpu, &p);
        std::printf("judder: %s, %s\n", SDL_GetCurrentVideoDriver(), p.deviceName);
    }

    void make_pass()
    {
        VkAttachmentDescription a{};
        a.format = format.format;
        a.samples = VK_SAMPLE_COUNT_1_BIT;
        a.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        a.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        a.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        a.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        a.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        a.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        const VkAttachmentReference ref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
        VkSubpassDescription sub{};
        sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        sub.colorAttachmentCount = 1;
        sub.pColorAttachments = &ref;
        // the image's layout changes only once it was acquired
        VkSubpassDependency dep{};
        dep.srcSubpass = VK_SUBPASS_EXTERNAL;
        dep.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        dep.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        dep.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        VkRenderPassCreateInfo rc{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
        rc.attachmentCount = 1;
        rc.pAttachments = &a;
        rc.subpassCount = 1;
        rc.pSubpasses = &sub;
        rc.dependencyCount = 1;
        rc.pDependencies = &dep;
        VK(vkCreateRenderPass(device, &rc, nullptr, &pass));
    }

    void drop_swapchain_objects()
    {
        for (auto f : framebuffers)
            vkDestroyFramebuffer(device, f, nullptr);
        for (auto v : views)
            vkDestroyImageView(device, v, nullptr);
        for (auto s : drawn)
            vkDestroySemaphore(device, s, nullptr);
        framebuffers.clear();
        views.clear();
        drawn.clear();
    }

    void make_swapchain()
    {
        vkDeviceWaitIdle(device);
        VkSurfaceCapabilitiesKHR caps{};
        VK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(gpu, surface, &caps));
        int w = 0, h = 0;
        SDL_GetWindowSizeInPixels(window, &w, &h);
        // Wayland leaves the size to the client
        extent = caps.currentExtent.width != UINT32_MAX
                     ? caps.currentExtent
                     : VkExtent2D{static_cast<uint32_t>(std::max(w, 1)), static_cast<uint32_t>(std::max(h, 1))};
        VkSwapchainCreateInfoKHR sc{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
        sc.surface = surface;
        sc.minImageCount = std::max(caps.minImageCount, 3u);
        if (caps.maxImageCount)
            sc.minImageCount = std::min(sc.minImageCount, caps.maxImageCount);
        sc.imageFormat = format.format;
        sc.imageColorSpace = format.colorSpace;
        sc.imageExtent = extent;
        sc.imageArrayLayers = 1;
        sc.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        sc.preTransform = caps.currentTransform;
        sc.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
        sc.presentMode = VK_PRESENT_MODE_FIFO_KHR;
        sc.clipped = VK_TRUE;
        sc.oldSwapchain = swapchain;
        VkSwapchainKHR next = VK_NULL_HANDLE;
        VK(vkCreateSwapchainKHR(device, &sc, nullptr, &next));
        drop_swapchain_objects();
        if (swapchain)
            vkDestroySwapchainKHR(device, swapchain, nullptr);
        swapchain = next;
        uint32_t n = 0;
        vkGetSwapchainImagesKHR(device, swapchain, &n, nullptr);
        std::vector<VkImage> images(n);
        vkGetSwapchainImagesKHR(device, swapchain, &n, images.data());
        VkSemaphoreCreateInfo semc{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        for (VkImage img : images) {
            VkImageViewCreateInfo vc{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
            vc.image = img;
            vc.viewType = VK_IMAGE_VIEW_TYPE_2D;
            vc.format = format.format;
            vc.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            VkImageView view = VK_NULL_HANDLE;
            VK(vkCreateImageView(device, &vc, nullptr, &view));
            views.push_back(view);
            VkFramebufferCreateInfo fc{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
            fc.renderPass = pass;
            fc.attachmentCount = 1;
            fc.pAttachments = &view;
            fc.width = extent.width;
            fc.height = extent.height;
            fc.layers = 1;
            VkFramebuffer fb = VK_NULL_HANDLE;
            VK(vkCreateFramebuffer(device, &fc, nullptr, &fb));
            framebuffers.push_back(fb);
            VkSemaphore s = VK_NULL_HANDLE;
            VK(vkCreateSemaphore(device, &semc, nullptr, &s));
            drawn.push_back(s);
        }
    }
};

// rectangles of one color in the render pass, clipped to the picture
struct Painter
{
    VkCommandBuffer cb;
    VkExtent2D extent;

    void rect(double x, double y, double w, double h, float r, float g, float b) const
    {
        const int x0 = std::max(static_cast<int>(x + 0.5), 0), y0 = std::max(static_cast<int>(y + 0.5), 0);
        const int x1 = std::min(static_cast<int>(x + w + 0.5), static_cast<int>(extent.width));
        const int y1 = std::min(static_cast<int>(y + h + 0.5), static_cast<int>(extent.height));
        if (x1 <= x0 || y1 <= y0)
            return;
        VkClearAttachment a{};
        a.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        a.clearValue.color = {{r, g, b, 1.0f}};
        VkClearRect area{};
        area.rect = {{x0, y0}, {static_cast<uint32_t>(x1 - x0), static_cast<uint32_t>(y1 - y0)}};
        area.layerCount = 1;
        vkCmdClearAttachments(cb, 1, &a, 1, &area);
    }
};

constexpr int kModule = 6;

// the QR code on white with its quiet zone, top right; runs of dark modules
// as one rectangle each
void qr(const Painter& p, const std::string& text)
{
    const qr4l::Matrix m = qr4l::encode(text);
    const double side = (qr4l::kSize + 8) * kModule;
    const double x0 = p.extent.width - side - 2, y0 = 2;
    p.rect(x0, y0, side, side, 1, 1, 1);
    for (int r = 0; r < qr4l::kSize; r++)
        for (int c = 0; c < qr4l::kSize; c++) {
            if (!m[r][c])
                continue;
            int end = c;
            while (end + 1 < qr4l::kSize && m[r][end + 1])
                end++;
            p.rect(x0 + (4 + c) * kModule, y0 + (4 + r) * kModule, (end - c + 1) * kModule, kModule, 0, 0, 0);
            c = end;
        }
}

void paint(const Painter& p, uint32_t frame, uint64_t t_us, double t, double speed, double fps)
{
    const double w = p.extent.width, h = p.extent.height;
    // the block on a dark band
    const double band_y = h * 0.15, band_h = h * 0.25, bs = band_h * 0.6;
    p.rect(0, band_y, w, band_h, 0.02f, 0.02f, 0.02f);
    const double span = w + bs;
    const double bx = t * speed - static_cast<double>(static_cast<long long>(t * speed / span)) * span - bs;
    p.rect(bx, band_y + (band_h - bs) / 2, bs, bs, 1, 1, 1);
    // scrolling bars
    const double period = 120, bars_y = h * 0.45, bars_h = h * 0.3;
    const double off = t * speed / 2 - static_cast<double>(static_cast<long long>(t * speed / 2 / period)) * period;
    for (double x = off - period; x < w + period; x += period)
        p.rect(x, bars_y, period / 3, bars_h, 0.85f, 0.75f, 0.2f);
    // one cell lit per frame drawn
    const double cw = w / 60.0;
    for (int i = 0; i < 60; i++) {
        const bool lit = i == static_cast<int>(frame % 60);
        const float v = lit ? 1.0f : i % 10 == 0 ? 0.25f : 0.15f;
        p.rect(i * cw + 1, h * 0.82, cw - 2, h * 0.08, v, lit ? 0.2f : v, lit ? 0.2f : v);
    }
    char text[qr4l::kMaxBytes + 1];
    std::snprintf(text, sizeof text, "f=%u t=%llu x=%.1f o=%.2f s=%.0f %ux%u fps=%.0f", frame,
                  static_cast<unsigned long long>(t_us), bx, off, speed, p.extent.width, p.extent.height, fps);
    qr(p, text);
}

}  // namespace

int main(int argc, char** argv)
{
    const double seconds = argc > 1 ? std::atof(argv[1]) : 10.0;
    const double speed = argc > 2 ? std::atof(argv[2]) : 960.0;
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    // nothing here needs D-Bus, and a test session's has no one to answer: SDL
    // asked it for the cursor theme and waited the full 25 s (deaf to SIGTERM)
    setenv("DBUS_SESSION_BUS_ADDRESS", "disabled:", 1);
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        std::fprintf(stderr, "judder: %s\n", SDL_GetError());
        return 1;
    }
    SDL_Window* win = SDL_CreateWindow("judder", 1280, 720,
                                       SDL_WINDOW_VULKAN | SDL_WINDOW_FULLSCREEN | SDL_WINDOW_RESIZABLE);
    if (!win) {
        std::fprintf(stderr, "judder: %s\n", SDL_GetError());
        return 1;
    }
    Vulkan vk;
    vk.init(win);
    std::FILE* log = argc > 3 ? std::fopen(argv[3], "w") : nullptr;
    if (log)
        std::setvbuf(log, nullptr, _IOFBF, 1 << 20);  // written in rare large pieces

    const uint64_t start = now_us();
    uint64_t report_at = start + 2'000'000, check_at = start + 500'000;
    uint32_t frame = 0, reported = 0, last_w = 0, last_h = 0;
    double fps = 0;
    bool running = true;
    while (running) {
        const uint64_t loop_us = now_us();
        SDL_Event e;
        while (SDL_PollEvent(&e))
            if (e.type == SDL_EVENT_QUIT)
                running = false;
        int ww = 0, wh = 0;
        SDL_GetWindowSizeInPixels(win, &ww, &wh);
        if (static_cast<uint32_t>(ww) != vk.extent.width || static_cast<uint32_t>(wh) != vk.extent.height)
            vk.make_swapchain();
        if (vk.extent.width != last_w || vk.extent.height != last_h) {
            last_w = vk.extent.width;
            last_h = vk.extent.height;
            std::printf("judder: size %ux%u\n", last_w, last_h);
        }

        const int slot = static_cast<int>(frame % kFrames);
        VK(vkWaitForFences(vk.device, 1, &vk.done[slot], VK_TRUE, UINT64_MAX));
        uint32_t image = 0;
        // not for ever: a hidden window (another one on top, no monitor) gets
        // no frame callbacks and no image comes back; the loop must still see
        // events, SIGTERM and the time to stop
        VkResult r = vkAcquireNextImageKHR(vk.device, vk.swapchain, 100'000'000, vk.acquired[slot], VK_NULL_HANDLE,
                                           &image);
        if (r == VK_TIMEOUT || r == VK_NOT_READY) {
            if (static_cast<double>(now_us() - start) / 1e6 >= seconds)
                running = false;
            continue;
        }
        if (r == VK_ERROR_OUT_OF_DATE_KHR) {
            vk.make_swapchain();
            continue;
        }
        if (r != VK_SUBOPTIMAL_KHR)
            VK(r);
        VK(vkResetFences(vk.device, 1, &vk.done[slot]));

        VkCommandBuffer cb = vk.cb[slot];
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        VK(vkBeginCommandBuffer(cb, &bi));
        VkClearValue background{};
        background.color = {{0.12f, 0.12f, 0.12f, 1.0f}};
        VkRenderPassBeginInfo rp{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
        rp.renderPass = vk.pass;
        rp.framebuffer = vk.framebuffers[image];
        rp.renderArea = {{0, 0}, vk.extent};
        rp.clearValueCount = 1;
        rp.pClearValues = &background;
        vkCmdBeginRenderPass(cb, &rp, VK_SUBPASS_CONTENTS_INLINE);
        // the time of this picture: taken once the image to draw into is free
        const uint64_t t = now_us();
        paint(Painter{cb, vk.extent}, frame, t, static_cast<double>(t - start) / 1e6, speed, fps);
        vkCmdEndRenderPass(cb);
        VK(vkEndCommandBuffer(cb));

        const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.waitSemaphoreCount = 1;
        si.pWaitSemaphores = &vk.acquired[slot];
        si.pWaitDstStageMask = &stage;
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cb;
        si.signalSemaphoreCount = 1;
        si.pSignalSemaphores = &vk.drawn[image];
        VK(vkQueueSubmit(vk.queue, 1, &si, vk.done[slot]));
        const uint64_t submitted_us = now_us();
        VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
        pi.waitSemaphoreCount = 1;
        pi.pWaitSemaphores = &vk.drawn[image];
        pi.swapchainCount = 1;
        pi.pSwapchains = &vk.swapchain;
        pi.pImageIndices = &image;
        r = vkQueuePresentKHR(vk.queue, &pi);
        if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR)
            vk.make_swapchain();
        else
            VK(r);
        if (log)
            std::fprintf(log, "%u %llu %llu %llu %llu\n", frame, static_cast<unsigned long long>(loop_us),
                         static_cast<unsigned long long>(t), static_cast<unsigned long long>(submitted_us),
                         static_cast<unsigned long long>(now_us()));
        frame++;

        if (t >= check_at) {
            check_at = t + 500'000;
            // full screen for good: on a replaced monitor the window comes
            // back shrunk while still called full screen
            SDL_DisplayID d = SDL_GetDisplayForWindow(win);
            if (!d)
                d = SDL_GetPrimaryDisplay();
            SDL_Rect b{};
            if (d && SDL_GetDisplayBounds(d, &b) && (ww != b.w || wh != b.h)) {
                std::printf("judder: %dx%d on a %dx%d display, full screen again\n", ww, wh, b.w, b.h);
                SDL_SetWindowFullscreen(win, !(SDL_GetWindowFlags(win) & SDL_WINDOW_FULLSCREEN));
            }
        }
        if (t >= report_at) {
            fps = (frame - reported) / 2.0;
            std::printf("judder: %.1f fps\n", fps);
            reported = frame;
            report_at = t + 2'000'000;
        }
        if (static_cast<double>(t - start) / 1e6 >= seconds)
            running = false;
    }
    vkDeviceWaitIdle(vk.device);
    if (log)
        std::fclose(log);
    return 0;  // the process ends: the system takes the Vulkan objects back
}
