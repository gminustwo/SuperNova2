// Shared by the two halves of the game's Vulkan: guest.c (instance to present) and guest_cmd.c (what it records).
#pragma once
#include "../hle.h"
#include "vk.h"

int vk_trace_level(void);  // LARECOMP_VK_TRACE

// The game takes the console's formats for granted. AMD's GPUs have no 24-bit depth (D24_UNORM_S8_UINT): 32-bit float
// there, for its images, their views and the passes drawing to them.
VkFormat vk_guest_format(VkFormat f);

// A host version of a Vulkan function the game calls (hle.h HLE_FUNC), traced at LARECOMP_VK_TRACE=2
#define GUEST_VK(sym, fn)                                                                                  \
    static void fn##_do(Cpu *c);                                                                           \
    HLE_FUNC(sym, fn) {                                                                                    \
        uint64_t a0 = c->x[0], a1 = c->x[1], a2 = c->x[2], a3 = c->x[3];                                   \
        fn##_do(c);                                                                                        \
        if (vk_trace_level() > 1) LOG("[gvk] " sym "(%llx, %llx, %llx, %llx) = %d\n", (unsigned long long)a0, \
                                      (unsigned long long)a1, (unsigned long long)a2, (unsigned long long)a3, (int)c->x[0]); \
    }                                                                                                      \
    static void fn##_do(Cpu *c)

// ---- guest_cmd.c
void *vk_guest_get(uint64_t handle);  // what was put there, NULL nothing
void vk_guest_put(uint64_t handle, void *data);
void *vk_guest_take(uint64_t handle);
typedef struct {
    VkImage img;
    VkFormat format;
    uint32_t w, h, levels, layers;
    VkImageUsageFlags usage;
    bool linear;
    VkDeviceMemory mem;  // (linear ones: where they are, for what the game writes into them - prompts.c)
    VkDeviceSize at;
    VkDeviceMemory own_mem;  // (guest.c vkBindImageMemory: where it is instead, if this GPU doesn't take it there)
    // a target's twin at the internal resolution (scale.c)
    VkImage twin;
    VkDeviceMemory twin_mem;
    uint32_t tw, th, gen;
    // what the frames in between draw into in its place, and the last of them that did (between.c)
    VkImage shadow;
    VkDeviceMemory shadow_mem;
    uint32_t sw, sh, drawn;
} GuestImage;
typedef struct { GuestImage *img; VkImage image; VkFormat format; VkImageViewCreateInfo ci; VkImageView twin; VkImage twin_of; VkImageView shadow; VkImage shadow_of; } GuestView;
typedef struct { uint32_t n, w, h; GuestView *view[4]; VkRenderPass pass; VkFramebuffer twin; VkImageView twin_view[4]; VkFramebuffer shadow; VkImageView shadow_view[4]; } GuestFb;
void vk_guest_image_made(VkImage img, VkFormat format);  // (an image that starts UNDEFINED)
void vk_guest_image_bound(VkImage img);
void vk_guest_image_gone(VkImage img);
void vk_guest_images_ready(void);  // before each submission, the queue locked: the new ones' first transition
void vk_guest_cmd_stats(uint64_t *passes, uint64_t *splits);

void vk_full_barrier(VkCommandBuffer cb);
VkRect2D vk_scaled_rect(VkRect2D r, float kx, float ky);

// ---- scale.c: the internal resolution
void vk_scale_set(float w, float h);  // the picture's size in the window
void vk_scale_frame(void);
void vk_scale_image_gone(GuestImage *g);
void vk_scale_view_gone(GuestView *v);
void vk_scale_framebuffer_gone(GuestFb *f);
VkImageView vk_scale_view(VkImageView view);
VkFramebuffer vk_scale_framebuffer(VkFramebuffer fb, float *kx, float *ky);
void vk_scale_copy_from(VkCommandBuffer cb, VkImage img);
void vk_scale_copy_to(VkCommandBuffer cb, VkImage img);
VkImageView vk_scale_presented(VkImage img, VkImageView own, VkFormat format);

// ---- prompts.c: the button icons of the controller in use
void vk_prompts_upload(GuestImage *from, GuestImage *to, const VkImageCopy *r);  // (as the game copies a texture to the GPU)
void vk_prompts_image_gone(GuestImage *g);
// ---- texpack.c: Dolphin texture packs
void vk_texpack_upload(GuestImage *from, GuestImage *to, const VkImageCopy *r);  // (as the game copies a texture to the GPU)
VkImageView vk_texpack_view(VkImageView view);  // the pack's picture in a texture's place, VK_NULL_HANDLE: none
void vk_texpack_image_gone(GuestImage *g);
void vk_prompts_frame(void);

// ---- spirv.c
uint32_t *vk_spirv_fix(const uint32_t *words, size_t n, size_t *out_n);
