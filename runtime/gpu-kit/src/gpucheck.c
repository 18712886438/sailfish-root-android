/*
 * sfos-gpucheck - Native Vulkan physical-GPU pixel-readback self-test
 *
 * Adapted from zixing131/sailfish-arm64-apk (gpucheck.c) for Sailfish OS 5.2
 * ARM64 Droidspaces Root container.
 *
 * Verifies real hardware Vulkan rendering (Turnip on Adreno /dev/kgsl-3d0 or
 * PanVK-kbase on Mali /dev/mali0) by:
 *   1. Installing a 5-second SIGALRM watchdog so wedged drivers never hang boot.
 *   2. Rejecting software/CPU Vulkan devices (requires INTEGRATED_GPU or DISCRETE_GPU
 *      with VK_QUEUE_GRAPHICS_BIT).
 *   3. Executing two full GPU clear -> image-to-buffer copy -> fence wait ->
 *      cache invalidate -> byte-for-byte pixel readback passes:
 *        Pass 1: RGBA (255, 0, 0, 255)
 *        Pass 2: RGBA (0, 255, 255, 0)
 *
 * Also supports --angle-check to verify ANGLE EGL/GLESv2 shared library loading
 * and entrypoint resolution without needing a Wayland display.
 */
#define _POSIX_C_SOURCE 200809L
#include <dlfcn.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <vulkan/vulkan.h>

#define DEADLINE(stage) "SFOS_GPU_ERROR=deadline-5s stage=" stage " VkResult=n/a\n"
static const char * _Atomic g_deadline = DEADLINE("enumerate");

static void on_timeout(int sig) {
    (void)sig;
    const char *msg = g_deadline;
    ssize_t written = write(STDERR_FILENO, msg, strlen(msg));
    (void)written;
    _Exit(1);
}

static VkResult allocate_mem(VkDevice device, const VkPhysicalDeviceMemoryProperties *props,
                             VkMemoryRequirements req, VkMemoryPropertyFlags flags,
                             VkDeviceMemory *out) {
    for (uint32_t i = 0; i < props->memoryTypeCount; ++i) {
        if (!(req.memoryTypeBits & (1u << i)) ||
            (props->memoryTypes[i].propertyFlags & flags) != flags)
            continue;
        VkMemoryAllocateInfo info = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
            .allocationSize = req.size,
            .memoryTypeIndex = i,
        };
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkResult r = vkAllocateMemory(device, &info, NULL, &memory);
        if (r == VK_SUCCESS) {
            *out = memory;
            return VK_SUCCESS;
        }
        /* Keep trying other matching memory types if one fails */
    }
    return VK_ERROR_FEATURE_NOT_PRESENT;
}

static int run_angle_dlopen_check(const char *angle_dir, int do_egl_init) {
    char p_wayland[512], p_egl[512], p_gles[512], p_vk[512];
    snprintf(p_wayland, sizeof(p_wayland), "%s/libangle-wayland.so", angle_dir);
    snprintf(p_egl, sizeof(p_egl), "%s/libangle-egl.so", angle_dir);
    snprintf(p_gles, sizeof(p_gles), "%s/libangle-gles.so", angle_dir);
    snprintf(p_vk, sizeof(p_vk), "%s/libvulkan.so.1", angle_dir);

    /* Electron ANGLE dlopens libvulkan.so.1 strictly from libGLESv2.so's own directory */
    void *h_vk = dlopen(p_vk, RTLD_NOW | RTLD_LOCAL);
    if (!h_vk) {
        fprintf(stderr, "SFOS_ANGLE_CHECK_ERROR=dlopen-vulkan path=%s detail=%s\n", p_vk, dlerror());
        return 1;
    }
    void *h_gles = dlopen(p_gles, RTLD_NOW | RTLD_LOCAL);
    if (!h_gles) {
        fprintf(stderr, "SFOS_ANGLE_CHECK_ERROR=dlopen-gles detail=%s\n", dlerror());
        return 1;
    }
    void *h_egl = dlopen(p_egl, RTLD_NOW | RTLD_LOCAL);
    if (!h_egl) {
        fprintf(stderr, "SFOS_ANGLE_CHECK_ERROR=dlopen-egl detail=%s\n", dlerror());
        dlclose(h_gles);
        return 1;
    }
    void *h_wl = dlopen(p_wayland, RTLD_NOW | RTLD_LOCAL);
    if (!h_wl) {
        fprintf(stderr, "SFOS_ANGLE_CHECK_ERROR=dlopen-wayland detail=%s\n", dlerror());
        dlclose(h_egl);
        dlclose(h_gles);
        return 1;
    }
    const char *req_egl[] = {
        "eglGetDisplay", "eglGetPlatformDisplay", "eglInitialize",
        "eglCreateContext", "eglSwapBuffers", "eglQueryString", "eglGetProcAddress"
    };
    for (size_t i = 0; i < sizeof(req_egl) / sizeof(req_egl[0]); ++i) {
        if (!dlsym(h_wl, req_egl[i])) {
            fprintf(stderr, "SFOS_ANGLE_CHECK_ERROR=missing-sym sym=%s\n", req_egl[i]);
            return 1;
        }
    }
    const unsigned char *(*gl_get_string)(unsigned int) =
        (const unsigned char *(*)(unsigned int))dlsym(h_gles, "glGetString");
    if (!gl_get_string || !dlsym(h_gles, "glDrawArrays")) {
        fprintf(stderr, "SFOS_ANGLE_CHECK_ERROR=missing-gles-sym\n");
        return 1;
    }

    if (!do_egl_init) {
        puts("SFOS_ANGLE_CHECK=ok");
        return 0;
    }

    /* Full live ANGLE Vulkan initialization check via surfaceless platform */
    typedef void *(*get_plat_dpy_t)(unsigned int, void *, const intptr_t *);
    typedef unsigned int (*egl_init_t)(void *, int *, int *);
    typedef unsigned int (*egl_term_t)(void *);
    typedef int (*egl_err_t)(void);
    typedef unsigned int (*egl_bind_t)(unsigned int);
    typedef unsigned int (*egl_choose_t)(void *, const int *, void **, int, int *);
    typedef void *(*egl_ctx_t)(void *, void *, void *, const int *);
    typedef unsigned int (*egl_mc_t)(void *, void *, void *, void *);
    typedef unsigned int (*egl_dc_t)(void *, void *);
    typedef const char *(*egl_qs_t)(void *, int);

    get_plat_dpy_t p_get_dpy = (get_plat_dpy_t)dlsym(h_egl, "eglGetPlatformDisplay");
    egl_init_t p_init = (egl_init_t)dlsym(h_egl, "eglInitialize");
    egl_term_t p_term = (egl_term_t)dlsym(h_egl, "eglTerminate");
    egl_err_t p_err = (egl_err_t)dlsym(h_egl, "eglGetError");
    egl_bind_t p_bind = (egl_bind_t)dlsym(h_egl, "eglBindAPI");
    egl_choose_t p_choose = (egl_choose_t)dlsym(h_egl, "eglChooseConfig");
    egl_ctx_t p_ctx = (egl_ctx_t)dlsym(h_egl, "eglCreateContext");
    egl_mc_t p_mc = (egl_mc_t)dlsym(h_egl, "eglMakeCurrent");
    egl_dc_t p_dc = (egl_dc_t)dlsym(h_egl, "eglDestroyContext");
    egl_qs_t p_qs = (egl_qs_t)dlsym(h_egl, "eglQueryString");
    if (!p_get_dpy || !p_init || !p_term || !p_err) {
        fprintf(stderr, "SFOS_ANGLE_CHECK_ERROR=missing-angle-egl-entry\n");
        return 1;
    }

    /* Try surfaceless Vulkan first (works headless before Wayland starts); fallback to default Vulkan */
    const intptr_t attrs_sl[] = {
        0x3203, 0x3450, /* EGL_PLATFORM_ANGLE_TYPE_ANGLE, EGL_PLATFORM_ANGLE_TYPE_VULKAN_ANGLE */
        0x348F, 0x31DD, /* EGL_PLATFORM_ANGLE_NATIVE_PLATFORM_TYPE_ANGLE, EGL_PLATFORM_SURFACELESS_MESA */
        0x3038          /* EGL_NONE */
    };
    const intptr_t attrs_vk[] = {
        0x3203, 0x3450, /* EGL_PLATFORM_ANGLE_TYPE_ANGLE, EGL_PLATFORM_ANGLE_TYPE_VULKAN_ANGLE */
        0x3038          /* EGL_NONE */
    };
    void *dpy = p_get_dpy(0x3202, NULL, attrs_sl);
    int maj = 0, min = 0;
    if (!dpy || !p_init(dpy, &maj, &min)) {
        dpy = p_get_dpy(0x3202, NULL, attrs_vk);
        if (!dpy || !p_init(dpy, &maj, &min)) {
            fprintf(stderr, "SFOS_ANGLE_CHECK_ERROR=eglInitialize err=0x%x\n", p_err());
            return 1;
        }
    }

    const char *egl_ver = p_qs ? p_qs(dpy, 0x3054) : NULL; /* EGL_VERSION */
    fprintf(stderr, "SFOS_ANGLE_EGL=%d.%d version=%s\n", maj, min, egl_ver ? egl_ver : "?");

    if (p_bind && p_choose && p_ctx && p_mc) {
        p_bind(0x30A0); /* EGL_OPENGL_ES_API */
        const int cfg_a[] = { 0x3040, 0x0004, 0x3038 }; /* RENDERABLE_TYPE, ES2_BIT, NONE */
        void *cfg = NULL;
        int ncfg = 0;
        if (p_choose(dpy, cfg_a, &cfg, 1, &ncfg) && ncfg > 0) {
            const int ctx3[] = { 0x3098, 3, 0x3038 };
            const int ctx2[] = { 0x3098, 2, 0x3038 };
            void *ctx = p_ctx(dpy, cfg, NULL, ctx3);
            if (!ctx) ctx = p_ctx(dpy, cfg, NULL, ctx2);
            if (ctx) {
                if (p_mc(dpy, NULL, NULL, ctx)) {
                    const unsigned char *rend = gl_get_string(0x1F01); /* GL_RENDERER */
                    if (rend) {
                        fprintf(stderr, "SFOS_ANGLE_RENDERER=%s\n", (const char *)rend);
                    }
                    p_mc(dpy, NULL, NULL, NULL);
                }
                if (p_dc) p_dc(dpy, ctx);
            }
        }
    }
    p_term(dpy);
    puts("SFOS_ANGLE_INIT=ok");
    return 0;
}

#define FAIL(stage) do { \
    fprintf(stderr, "SFOS_GPU_ERROR=%s VkResult=%d pass=%u\n", stage, (int)result, pass); \
    goto done; \
} while (0)
#define CHECK(fn, ...) do { \
    result = fn(__VA_ARGS__); \
    if (result != VK_SUCCESS) FAIL(#fn); \
} while (0)
#define CREATE(out, fn, ...) do { \
    result = fn(__VA_ARGS__, NULL, &(out)); \
    if (result != VK_SUCCESS) { (out) = VK_NULL_HANDLE; FAIL(#fn); } \
} while (0)

int main(int argc, char **argv) {
    int explicit_probe = 0;
    const char *angle_check_dir = NULL;
    int angle_do_init = 0;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--probe") == 0) {
            explicit_probe = 1;
        } else if (strcmp(argv[i], "--angle-check") == 0) {
            angle_check_dir = (i + 1 < argc) ? argv[++i] : "/opt/sfos-gpu/angle/lib";
            angle_do_init = 0;
        } else if (strcmp(argv[i], "--angle-init") == 0) {
            angle_check_dir = (i + 1 < argc) ? argv[++i] : "/opt/sfos-gpu/angle/lib";
            angle_do_init = 1;
        }
    }

    if (angle_check_dir) {
        struct sigaction act = { .sa_handler = on_timeout };
        sigemptyset(&act.sa_mask);
        sigset_t alarms;
        sigemptyset(&alarms);
        sigaddset(&alarms, SIGALRM);
        if (sigaction(SIGALRM, &act, NULL) || sigprocmask(SIG_UNBLOCK, &alarms, NULL)) {
            fputs("SFOS_ANGLE_CHECK_ERROR=watchdog\n", stderr);
            return 1;
        }
        g_deadline = angle_do_init ? DEADLINE("angle-init") : DEADLINE("angle-check");
        alarm(5);
        int rc = run_angle_dlopen_check(angle_check_dir, angle_do_init);
        alarm(0);
        return rc;
    }

    const char *enabled = getenv("SFOS_DEVICE_TESTS");
    const char *probe = getenv("SFOS_GPU_PROBE");
    if (!explicit_probe &&
        (!enabled || strcmp(enabled, "1") != 0) &&
        (!probe || strcmp(probe, "1") != 0)) {
        fprintf(stderr, "Usage: %s --probe | --angle-check [dir] | --angle-init [dir] (or set SFOS_GPU_PROBE=1)\n", argv[0]);
        return 1;
    }

    struct sigaction action = { .sa_handler = on_timeout };
    sigemptyset(&action.sa_mask);
    sigset_t alarms;
    sigemptyset(&alarms);
    sigaddset(&alarms, SIGALRM);
    if (sigaction(SIGALRM, &action, NULL) || sigprocmask(SIG_UNBLOCK, &alarms, NULL)) {
        fputs("SFOS_GPU_ERROR=watchdog VkResult=n/a\n", stderr);
        return 1;
    }
    alarm(5);

    enum { side = 16, bytes = side * side * 4 };
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice *devices = NULL, gpu = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkImage image = VK_NULL_HANDLE;
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory pixels = VK_NULL_HANDLE, host = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    void *mapped = NULL;
    uint32_t count = 0, family = 0;
    unsigned pass = 0;
    int ok = 0, pending = 0;
    VkResult result = VK_SUCCESS;

    VkInstanceCreateInfo ic = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
    CREATE(instance, vkCreateInstance, &ic);
    CHECK(vkEnumeratePhysicalDevices, instance, &count, NULL);
    if (!count) FAIL("no-devices");
    devices = calloc(count, sizeof(*devices));
    if (!devices) FAIL("allocate-devices");
    CHECK(vkEnumeratePhysicalDevices, instance, &count, devices);

    for (uint32_t i = 0; i < count; ++i) {
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(devices[i], &p);
        p.deviceName[strcspn(p.deviceName, "\r\n")] = 0;
        fprintf(stderr, "SFOS_GPU_DEVICE=%u apiVersion=%u.%u.%u deviceName=%s type=%u vendor=0x%x device=0x%x\n",
                i,
                VK_VERSION_MAJOR(p.apiVersion), VK_VERSION_MINOR(p.apiVersion),
                VK_VERSION_PATCH(p.apiVersion), p.deviceName, (unsigned)p.deviceType,
                p.vendorID, p.deviceID);
        if (gpu || (p.deviceType != VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU &&
                    p.deviceType != VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU))
            continue;
        uint32_t n = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(devices[i], &n, NULL);
        if (!n) continue;
        VkQueueFamilyProperties *queues = calloc(n, sizeof(*queues));
        if (!queues) FAIL("allocate-queues");
        vkGetPhysicalDeviceQueueFamilyProperties(devices[i], &n, queues);
        for (family = 0; family < n; ++family) {
            if (queues[family].queueCount && (queues[family].queueFlags & VK_QUEUE_GRAPHICS_BIT)) {
                gpu = devices[i];
                break;
            }
        }
        free(queues);
    }
    if (!gpu) FAIL("no-hardware-graphics-queue");

    g_deadline = DEADLINE("setup");
    float priority = 1.0f;
    VkDeviceQueueCreateInfo qc = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = family,
        .queueCount = 1,
        .pQueuePriorities = &priority,
    };
    VkDeviceCreateInfo dc = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &qc,
    };
    CREATE(device, vkCreateDevice, gpu, &dc);
    VkQueue queue;
    vkGetDeviceQueue(device, family, 0, &queue);
    VkPhysicalDeviceMemoryProperties props;
    vkGetPhysicalDeviceMemoryProperties(gpu, &props);
    VkMemoryRequirements req;

    VkImageCreateInfo im = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_R8G8B8A8_UNORM,
        .extent = { side, side, 1 },
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
    };
    CREATE(image, vkCreateImage, device, &im);
    vkGetImageMemoryRequirements(device, image, &req);
    result = allocate_mem(device, &props, req, 0, &pixels);
    if (result != VK_SUCCESS) FAIL("vkAllocateMemory-image");
    CHECK(vkBindImageMemory, device, image, pixels, 0);

    VkBufferCreateInfo bc = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = bytes,
        .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
    };
    CREATE(buffer, vkCreateBuffer, device, &bc);
    vkGetBufferMemoryRequirements(device, buffer, &req);
    result = allocate_mem(device, &props, req, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, &host);
    if (result != VK_SUCCESS) FAIL("vkAllocateMemory-readback");
    CHECK(vkBindBufferMemory, device, buffer, host, 0);

    void *address = NULL;
    CHECK(vkMapMemory, device, host, 0, VK_WHOLE_SIZE, 0, &address);
    mapped = address;

    VkMappedMemoryRange range = {
        .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
        .memory = host,
        .size = VK_WHOLE_SIZE,
    };
    VkCommandPoolCreateInfo pc = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex = family,
    };
    CREATE(pool, vkCreateCommandPool, device, &pc);
    VkCommandBufferAllocateInfo ca = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    VkCommandBuffer cmd;
    CHECK(vkAllocateCommandBuffers, device, &ca, &cmd);
    VkFenceCreateInfo fc = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    CREATE(fence, vkCreateFence, device, &fc);

    VkCommandBufferBeginInfo begin = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    VkSubmitInfo submit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &cmd,
    };
    VkBufferImageCopy copy = {
        .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .imageExtent = im.extent,
    };
    VkBufferMemoryBarrier read_bar = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .buffer = buffer,
        .size = VK_WHOLE_SIZE,
    };

    const uint8_t expected[2][4] = { { 255, 0, 0, 255 }, { 0, 255, 255, 0 } };
    for (pass = 1; pass <= 2; ++pass) {
        g_deadline = pass == 1 ? DEADLINE("clear-readback-1") : DEADLINE("clear-readback-2");
        const uint8_t *rgba = expected[pass - 1];
        VkClearColorValue color;
        for (int c = 0; c < 4; ++c) color.float32[c] = rgba[c] / 255.0f;
        if (pass == 2) CHECK(vkResetFences, device, 1, &fence);
        CHECK(vkBeginCommandBuffer, cmd, &begin);
        VkImageMemoryBarrier b = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = pass == 1 ? 0 : VK_ACCESS_TRANSFER_READ_BIT,
            .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .oldLayout = pass == 1 ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            .image = image,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
        };
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0, 0, NULL, 0, NULL, 1, &b);
        vkCmdClearColorImage(cmd, image, b.newLayout, &color, 1, &b.subresourceRange);
        b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        b.oldLayout = b.newLayout;
        b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0, 0, NULL, 0, NULL, 1, &b);
        vkCmdCopyImageToBuffer(cmd, image, b.newLayout, buffer, 1, &copy);
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                             0, 0, NULL, 1, &read_bar, 0, NULL);
        CHECK(vkEndCommandBuffer, cmd);
        CHECK(vkQueueSubmit, queue, 1, &submit, fence);
        pending = 1;
        CHECK(vkWaitForFences, device, 1, &fence, VK_TRUE, 5000000000ULL);
        pending = 0;
        CHECK(vkInvalidateMappedMemoryRanges, device, 1, &range);
        for (unsigned i = 0; i < bytes; ++i) {
            uint8_t value = ((const uint8_t *)mapped)[i];
            if (value != rgba[i % 4]) {
                fprintf(stderr, "SFOS_GPU_MISMATCH=pixel:%u channel:%u expected:%u actual:%u\n",
                        i / 4, i % 4, rgba[i % 4], value);
                FAIL("verify");
            }
        }
    }
    ok = 1;

done:
    if (pending) _Exit(1);
    g_deadline = DEADLINE("cleanup");
    if (device) {
        vkDestroyFence(device, fence, NULL);
        vkDestroyCommandPool(device, pool, NULL);
        if (mapped) vkUnmapMemory(device, host);
        vkDestroyBuffer(device, buffer, NULL);
        vkFreeMemory(device, host, NULL);
        vkDestroyImage(device, image, NULL);
        vkFreeMemory(device, pixels, NULL);
        vkDestroyDevice(device, NULL);
    }
    free(devices);
    if (instance) vkDestroyInstance(instance, NULL);
    alarm(0);
    if (!ok) return 1;
    puts("SFOS_GPU_CHECK=clear-readback");
    return 0;
}
