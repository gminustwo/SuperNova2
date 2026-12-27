// Vulkan on the host. Galaxy itself draws with Vulkan (Hagi, Nintendo's Wii library inside it, has a Vulkan renderer;
// the console's driver is subsdk4), so there is no console GPU to translate: guest.c gives the game the host's Vulkan,
// and device.c owns the instance, the device, the window and its swapchain, which the start screen and the menus share.
//
// The game's swapchain is ours (guest.c): its images are ordinary ones, and presenting one draws it into the window's
// image with the menus on top.
#pragma once
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#ifdef __APPLE__
#define VK_ENABLE_BETA_EXTENSIONS  // (VK_KHR_portability_subset: MoltenVK, device.c)
#endif
#include <vulkan/vulkan.h>

#include "../rt.h"

void vk_device_fault_report(void);
uint32_t vk_mark_pass(VkCommandBuffer cb, VkFormat format, uint32_t w, uint32_t h);  // before a pass: its number, 0: none are kept
void vk_mark_done(VkCommandBuffer cb, uint32_t pass);                                // after it
#define VK_CHECK(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { if (r_ == VK_ERROR_DEVICE_LOST) vk_device_fault_report(); \
    FATAL("%s failed: %d (%s:%d)\n", #x, r_, __FILE__, __LINE__); } } while (0)

typedef struct {
    VkInstance inst;
    VkPhysicalDevice phys;
    VkDevice dev;
    VkQueue queue;
    pthread_mutex_t qlock;  // the one queue: the game's submissions, ours, presents, idle waits (vk_queue_*)
    uint32_t qfam;
    uint32_t api;           // the version the device is used at (1.1 .. 1.3)
    VkPhysicalDeviceProperties props;
    VkPhysicalDeviceFeatures features;  // enabled (all the GPU has, but for robustness)
    VkPhysicalDeviceMemoryProperties mem;
    VkPipelineCache pcache;
    VkCommandPool pool;     // the frame thread's
    // window
    VkSurfaceKHR surface;
    VkSwapchainKHR swapchain;
    VkFormat sc_format;
    VkExtent2D sc_extent;
    uint32_t sc_count;
    VkImage sc_images[8];
    VkImageView sc_views[8];
    VkFramebuffer sc_fbs[8];
    VkRenderPass pass;      // the window image: cleared, drawn, left as a color attachment (ImGui's pipelines too)
    bool hdr, colorspaces;  // the window takes HDR10 (hdr.c); the instance can say what it takes
} VkG;
extern VkG g_vk;

// ---- device.c
typedef struct { VkBuffer buf; VkDeviceMemory mem; void *ptr; uint64_t size; } VkHostBuf;
uint32_t vk_mem_type(uint32_t bits, VkMemoryPropertyFlags want, VkMemoryPropertyFlags prefer);  // UINT32_MAX: none
VkHostBuf vk_host_buffer(uint64_t size, VkBufferUsageFlags usage, bool cached);
void vk_host_buffer_free(VkHostBuf *b);
VkShaderModule vk_glsl(const char *src, bool fragment, const char *name);
VkSampler vk_linear_sampler(void);
void vk_queue_lock(void);
void vk_queue_unlock(void);
void vk_idle(void);  // the whole device, with the queue locked
// A command buffer of its own, submitted and waited for (uploads at the start screen, readbacks)
VkCommandBuffer vk_once_begin(void);
void vk_once_end(VkCommandBuffer cb);
void vk_image_barrier(VkCommandBuffer cb, VkImage img, VkImageLayout from, VkImageLayout to);

// A frame in the window: begin (false: nothing to draw into), draw into vk_frame_cmd() inside g_vk.pass, end.
bool vk_frame_begin(const float clear[4]);
void *vk_frame_cmd(void);
void vk_frame_end(const char *shot_path);  // shot_path: the window's image as a PNG too
// The game's frame: before its pass begins (layouts), and the semaphores its present waits for
bool vk_frame_acquire(void);
void vk_frame_pass(const float clear[4]);
void vk_save_png(const char *path, const uint8_t *rgba, uint32_t w, uint32_t h);

// ---- hdr.c
VkFormat vk_hdr_format(void);
VkFramebuffer vk_hdr_framebuffer(void);
VkRenderPass vk_hdr_out_pass(void);
void vk_hdr_show(float v[2]);
void vk_hdr_window(VkFormat format, uint32_t w, uint32_t h);
void vk_hdr_metadata(void);
void vk_hdr_finish(VkCommandBuffer cb, VkFramebuffer to);
void vk_hdr_to_png(uint8_t *px, uint64_t n);

// ---- guest.c
void vk_guest_represent(void);  // the last frame again (the menu while the game is paused)

const char *vk_gpu_name(void);
void vk_pipeline_cache_save(void);
extern _Atomic uint64_t vk_last_build_ns;  // when a pipeline was last built (0: none yet)
