/*
 * Copyright 2026 VKD3D-Proton HUD Extension
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 *
 * Real-time VRAMMemory HUD overlay for vkd3d-proton.
 * Enable via: VKD3D_CONFIG="HUD"
 */

#ifndef __VKD3D_HUD_H
#define __VKD3D_HUD_H
#include <stdatomic.h>
struct d3d12_device;

enum vkd3d_hud_item
{
    VKD3D_HUD_ITEM_FPS    = 1u << 0,
    VKD3D_HUD_ITEM_MEMORY = 1u << 1,
    VKD3D_HUD_ITEM_BUDGET = 1u << 2,
    VKD3D_HUD_ITEM_HEAPS  = 1u << 3,
    VKD3D_HUD_ITEM_BAR    = 1u << 4,
};

enum vkd3d_hud_position
{
    VKD3D_HUD_POS_TOP_LEFT = 0,
    VKD3D_HUD_POS_TOP_RIGHT,
    VKD3D_HUD_POS_BOTTOM_LEFT,
    VKD3D_HUD_POS_BOTTOM_RIGHT,
};

struct vkd3d_hud_options
{
    uint32_t items;
    enum vkd3d_hud_position position;
    float scale;
    float opacity;
    bool use_gib;
    uint32_t refresh_ms;
};

struct vkd3d_hud_heap_counters
{
    /* Total VkDeviceMemory reserved from driver via vkAllocateMemory(). */
    _Atomic uint64_t allocated_bytes;
    /* Active resource bytes sub-allocated inside those device memory blocks. */
    _Atomic uint64_t used_bytes;
};

struct vkd3d_hud_memory_snapshot
{
    uint32_t heap_count;
    uint64_t device_used_bytes;
    uint64_t device_allocated_bytes;
    uint64_t driver_usage_bytes;
    uint64_t driver_budget_bytes;
    uint64_t heap_used[VK_MAX_MEMORY_HEAPS];
    uint64_t heap_allocated[VK_MAX_MEMORY_HEAPS];
    uint64_t heap_budget[VK_MAX_MEMORY_HEAPS];
    VkMemoryHeapFlags heap_flags[VK_MAX_MEMORY_HEAPS];
    bool has_memory_budget;
};

struct vkd3d_hud_vertex
{
    float pos[2];
    float color[4];
};

struct vkd3d_hud
{
    bool enabled;
    struct vkd3d_hud_options opts;
    struct d3d12_device *device;

    /* Per-heap atomic counters updated directly by libs/vkd3d/memory.c */
    struct vkd3d_hud_heap_counters heaps[VK_MAX_MEMORY_HEAPS];

    /* Throttled snapshot so vkGetPhysicalDeviceMemoryProperties2 is low cost */
    uint64_t last_sample_ns;
    uint64_t last_frame_ns;
    uint64_t fps_window_ns;
    uint32_t fps_frames;
    float smoothed_fps;
    float frametime_ms;
    struct vkd3d_hud_memory_snapshot snapshot;

    /* Lightweight Vulkan overlay resources */
    VkDescriptorSetLayout descriptor_layout;
    VkDescriptorPool descriptor_pool;
    VkDescriptorSet descriptor_set;
    VkPipelineLayout pipeline_layout;
    VkPipeline pipeline;
    VkRenderPass render_pass;
    VkFormat target_format;

    VkImage font_image;
    VkDeviceMemory font_memory;
    VkImageView font_view;
    VkSampler font_sampler;

    VkBuffer vertex_buffer;
    VkDeviceMemory vertex_memory;
    void *vertex_mapped;
    uint32_t vertex_capacity;
};

/* Parse HUD option from the existing VKD3D_CONFIG environment variable.
 * Returns true when VKD3D_CONFIG contains "HUD" (case-insensitive) or
 * when VKD3D_CONFIG_FLAG_HUD is set in config_flags. */
bool vkd3d_hud_parse_config(struct vkd3d_hud_options *opts, uint64_t config_flags);

HRESULT vkd3d_hud_init(struct vkd3d_hud *hud, struct d3d12_device *device);
void vkd3d_hud_cleanup(struct vkd3d_hud *hud);

/* Lock-free hooks called from libs/vkd3d/memory.c */
static inline void vkd3d_hud_track_alloc(struct vkd3d_hud *hud, uint32_t heap_idx, uint64_t size)
{
    if (hud && hud->enabled && heap_idx < VK_MAX_MEMORY_HEAPS)
        atomic_fetch_add_explicit(&hud->heaps[heap_idx].allocated_bytes, size, memory_order_relaxed);
}

static inline void vkd3d_hud_track_free(struct vkd3d_hud *hud, uint32_t heap_idx, uint64_t size)
{
    if (hud && hud->enabled && heap_idx < VK_MAX_MEMORY_HEAPS)
        atomic_fetch_sub_explicit(&hud->heaps[heap_idx].allocated_bytes, size, memory_order_relaxed);
}

static inline void vkd3d_hud_track_suballoc(struct vkd3d_hud *hud, uint32_t heap_idx, uint64_t size)
{
    if (hud && hud->enabled && heap_idx < VK_MAX_MEMORY_HEAPS)
        atomic_fetch_add_explicit(&hud->heaps[heap_idx].used_bytes, size, memory_order_relaxed);
}

static inline void vkd3d_hud_track_subfree(struct vkd3d_hud *hud, uint32_t heap_idx, uint64_t size)
{
    if (hud && hud->enabled && heap_idx < VK_MAX_MEMORY_HEAPS)
        atomic_fetch_sub_explicit(&hud->heaps[heap_idx].used_bytes, size, memory_order_relaxed);
}

/* Record overlay draw pass into cmd immediately before vkQueuePresentKHR. */
void vkd3d_hud_record(struct vkd3d_hud *hud, VkCommandBuffer cmd,
        VkImage target_image, VkImageView target_view, VkFormat format, VkExtent2D extent);

#endif /* __VKD3D_HUD_H */
