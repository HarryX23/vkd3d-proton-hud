#define VKD3D_DBG_CHANNEL VKD3D_DBG_CHANNEL_API

#include "vkd3d_private.h"
#include "hud_vert_spv.h"
#include "hud_frag_spv.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#define VKD3D_HUD_MAX_VERTICES 16384u
#define VKD3D_HUD_MIN_REFRESH_S 1.0f
#define VKD3D_HUD_MAX_REFRESH_S 10.0f

static const float HUD_COL_HEADER[4] = { 0.961f, 0.651f, 0.137f, 1.00f };
static const float HUD_COL_VALUE[4]  = { 0.973f, 0.980f, 0.988f, 1.00f };
static const float HUD_COL_MUTED[4]  = { 0.796f, 0.835f, 0.882f, 1.00f };
static const float HUD_COL_WARN[4]   = { 0.937f, 0.267f, 0.267f, 1.00f };
static const float HUD_COL_BAR_BG[4] = { 1.000f, 1.000f, 1.000f, 0.16f };

static uint64_t hud_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static uint32_t hud_find_mem_type(const VkPhysicalDeviceMemoryProperties *mp,
        uint32_t type_bits, VkMemoryPropertyFlags req)
{
    uint32_t i;
    for (i = 0; i < mp->memoryTypeCount; ++i)
    {
        if ((type_bits & (1u << i)) && (mp->memoryTypes[i].propertyFlags & req) == req)
            return i;
    }
    return UINT32_MAX;
}

bool vkd3d_hud_parse_config(struct vkd3d_hud_options *opts, uint64_t config_flags)
{
    bool enabled = VKD3D_CONFIG_FLAG_IS_SET(HUD) || config_flags != 0;
    const char *env = getenv("VKD3D_CONFIG");
    char *copy, *tok, *save = NULL;

    memset(opts, 0, sizeof(*opts));
    opts->items      = VKD3D_HUD_ITEM_FPS | VKD3D_HUD_ITEM_MEMORY | VKD3D_HUD_ITEM_BUDGET | VKD3D_HUD_ITEM_BAR;
    opts->position   = VKD3D_HUD_POS_TOP_LEFT;
    opts->scale      = 1.0f;
    opts->opacity    = 0.72f;
    opts->use_gib    = false;
    opts->refresh_ms = 1000u;

    if (!env || !env[0])
        return enabled;

    copy = strdup(env);
    if (!copy)
        return enabled;

    for (tok = strtok_r(copy, ",", &save); tok; tok = strtok_r(NULL, ",", &save))
    {
        /* Exact token toggles */
        if (!strcasecmp(tok, "hud"))
            enabled = true;
        else if (!strcasecmp(tok, "hud_gib"))
            opts->use_gib = true;
        else if (!strcasecmp(tok, "hud_nobar"))
            opts->items &= ~VKD3D_HUD_ITEM_BAR;
        else if (!strcasecmp(tok, "hud_nofps"))
            opts->items &= ~VKD3D_HUD_ITEM_FPS;
        else if (!strcasecmp(tok, "hud_nobudget"))
            opts->items &= ~VKD3D_HUD_ITEM_BUDGET;

        /* Position toggles */
        else if (!strcasecmp(tok, "hud_top_left"))
            opts->position = VKD3D_HUD_POS_TOP_LEFT;
        else if (!strcasecmp(tok, "hud_top_right"))
            opts->position = VKD3D_HUD_POS_TOP_RIGHT;
        else if (!strcasecmp(tok, "hud_bottom_left"))
            opts->position = VKD3D_HUD_POS_BOTTOM_LEFT;
        else if (!strcasecmp(tok, "hud_bottom_right"))
            opts->position = VKD3D_HUD_POS_BOTTOM_RIGHT;

        /* Key=value options */
        else if (!strncasecmp(tok, "hud_scale=", 10))
        {
            char *endptr;
            float s = strtof(tok + 10, &endptr);
            if (endptr != tok + 10 && *endptr == '\0')
                opts->scale = s;
        }
        else if (!strncasecmp(tok, "hud_opacity=", 12))
        {
            char *endptr;
            float o = strtof(tok + 12, &endptr);
            if (endptr != tok + 12 && *endptr == '\0')
                opts->opacity = o;
        }
        else if (!strncasecmp(tok, "hud_refresh=", 12))
        {
            char *endptr;
            float seconds = strtof(tok + 12, &endptr);
            if (endptr != tok + 12 && *endptr == '\0')
            {
                if (!(seconds >= VKD3D_HUD_MIN_REFRESH_S))
                    seconds = VKD3D_HUD_MIN_REFRESH_S;
                if (seconds > VKD3D_HUD_MAX_REFRESH_S)
                    seconds = VKD3D_HUD_MAX_REFRESH_S;
                opts->refresh_ms = (uint32_t)(seconds * 1000.0f);
            }
        }
    }

    free(copy);

    if (!(opts->scale >= 0.5f)) opts->scale = 0.5f;
    if (opts->scale > 2.5f) opts->scale = 2.5f;

    if (!(opts->opacity >= 0.1f)) opts->opacity = 0.1f;
    if (opts->opacity > 1.0f) opts->opacity = 1.0f;

    return enabled && opts->items != 0;
}

HRESULT vkd3d_hud_init(struct vkd3d_hud *hud, struct d3d12_device *device)
{
    const struct vkd3d_vk_device_procs *vk_procs = &device->vk_procs;
    VkBufferCreateInfo buf_info;
    VkMemoryRequirements mem_req;
    VkMemoryAllocateInfo alloc_info;
    VkPushConstantRange pc_range;
    VkPipelineLayoutCreateInfo layout_info;
    uint32_t mem_type;
    VkResult vr;

    memset(hud, 0, sizeof(*hud));
    hud->device = device;
    if (!vkd3d_hud_parse_config(&hud->opts, VKD3D_CONFIG_FLAG_IS_SET(HUD)))
        return S_OK;

    hud->vertex_capacity = VKD3D_HUD_MAX_VERTICES;
    memset(&buf_info, 0, sizeof(buf_info));
    buf_info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    buf_info.size = (VkDeviceSize)hud->vertex_capacity * sizeof(struct vkd3d_hud_vertex);
    buf_info.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;
    buf_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

    if ((vr = VK_CALL(vkCreateBuffer(device->vk_device, &buf_info, NULL, &hud->vertex_buffer))) != VK_SUCCESS)
        return hresult_from_vk_result(vr);

    VK_CALL(vkGetBufferMemoryRequirements(device->vk_device, hud->vertex_buffer, &mem_req));
    mem_type = hud_find_mem_type(&device->memory_properties, mem_req.memoryTypeBits,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (mem_type == UINT32_MAX)
        goto fail;

    memset(&alloc_info, 0, sizeof(alloc_info));
    alloc_info.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    alloc_info.allocationSize = mem_req.size;
    alloc_info.memoryTypeIndex = mem_type;

    if (VK_CALL(vkAllocateMemory(device->vk_device, &alloc_info, NULL, &hud->vertex_memory)) != VK_SUCCESS)
        goto fail;
    {
        VkBindBufferMemoryInfo bind_info = {
            .sType = VK_STRUCTURE_TYPE_BIND_BUFFER_MEMORY_INFO,
            .buffer = hud->vertex_buffer,
            .memory = hud->vertex_memory,
            .memoryOffset = 0,
        };
        if (VK_CALL(vkBindBufferMemory2(device->vk_device, 1, &bind_info)) != VK_SUCCESS)
            goto fail;
    }
    if (VK_CALL(vkMapMemory(device->vk_device, hud->vertex_memory, 0, VK_WHOLE_SIZE, 0, &hud->vertex_mapped)) != VK_SUCCESS)
        goto fail;

    pc_range.stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
    pc_range.offset = 0;
    pc_range.size = sizeof(float) * 2;

    memset(&layout_info, 0, sizeof(layout_info));
    layout_info.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    layout_info.pushConstantRangeCount = 1;
    layout_info.pPushConstantRanges = &pc_range;

    if (VK_CALL(vkCreatePipelineLayout(device->vk_device, &layout_info, NULL, &hud->pipeline_layout)) != VK_SUCCESS)
        goto fail;

    hud->enabled = true;
    hud->target_format = VK_FORMAT_UNDEFINED;
    return S_OK;

fail:
    vkd3d_hud_cleanup(hud);
    return E_FAIL;
}

static bool hud_ensure_pipeline(struct vkd3d_hud *hud, VkFormat format)
{
    const struct vkd3d_vk_device_procs *vk_procs = &hud->device->vk_procs;
    VkShaderModuleCreateInfo sm_info;
    VkShaderModule vs = VK_NULL_HANDLE, fs = VK_NULL_HANDLE;
    VkPipelineShaderStageCreateInfo stages[2];
    VkVertexInputBindingDescription binding;
    VkVertexInputAttributeDescription attrs[2];
    VkPipelineVertexInputStateCreateInfo vi;
    VkPipelineInputAssemblyStateCreateInfo ia;
    VkPipelineViewportStateCreateInfo vp;
    VkPipelineRasterizationStateCreateInfo rs;
    VkPipelineMultisampleStateCreateInfo ms;
    VkPipelineColorBlendAttachmentState cba;
    VkPipelineColorBlendStateCreateInfo cb;
    VkDynamicState dyn_states[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineDynamicStateCreateInfo dyn;
    VkPipelineRenderingCreateInfo rendering_info;
    VkGraphicsPipelineCreateInfo gp;
    VkResult vr;

    if (hud->pipeline != VK_NULL_HANDLE && hud->target_format == format)
        return true;

    if (hud->pipeline != VK_NULL_HANDLE)
    {
        VK_CALL(vkDestroyPipeline(hud->device->vk_device, hud->pipeline, NULL));
        hud->pipeline = VK_NULL_HANDLE;
    }

    memset(&sm_info, 0, sizeof(sm_info));
    sm_info.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    sm_info.codeSize = sizeof(hud_vert_spv);
    sm_info.pCode = hud_vert_spv;
    if (VK_CALL(vkCreateShaderModule(hud->device->vk_device, &sm_info, NULL, &vs)) != VK_SUCCESS)
        return false;

    sm_info.codeSize = sizeof(hud_frag_spv);
    sm_info.pCode = hud_frag_spv;
    if (VK_CALL(vkCreateShaderModule(hud->device->vk_device, &sm_info, NULL, &fs)) != VK_SUCCESS)
    {
        VK_CALL(vkDestroyShaderModule(hud->device->vk_device, vs, NULL));
        return false;
    }

    memset(stages, 0, sizeof(stages));
    stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vs;
    stages[0].pName = "main";
    stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = fs;
    stages[1].pName = "main";

    binding.binding = 0;
    binding.stride = sizeof(struct vkd3d_hud_vertex);
    binding.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;

    attrs[0].location = 0;
    attrs[0].binding = 0;
    attrs[0].format = VK_FORMAT_R32G32_SFLOAT;
    attrs[0].offset = offsetof(struct vkd3d_hud_vertex, pos);
    attrs[1].location = 1;
    attrs[1].binding = 0;
    attrs[1].format = VK_FORMAT_R32G32B32A32_SFLOAT;
    attrs[1].offset = offsetof(struct vkd3d_hud_vertex, color);

    memset(&vi, 0, sizeof(vi));
    vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    vi.vertexBindingDescriptionCount = 1;
    vi.pVertexBindingDescriptions = &binding;
    vi.vertexAttributeDescriptionCount = 2;
    vi.pVertexAttributeDescriptions = attrs;

    memset(&ia, 0, sizeof(ia));
    ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

    memset(&vp, 0, sizeof(vp));
    vp.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    vp.viewportCount = 1;
    vp.scissorCount = 1;

    memset(&rs, 0, sizeof(rs));
    rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.lineWidth = 1.0f;

    memset(&ms, 0, sizeof(ms));
    ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

    memset(&cba, 0, sizeof(cba));
    cba.blendEnable = VK_TRUE;
    cba.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
    cba.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    cba.colorBlendOp = VK_BLEND_OP_ADD;
    cba.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    cba.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    cba.alphaBlendOp = VK_BLEND_OP_ADD;
    cba.colorWriteMask = 0xf;

    memset(&cb, 0, sizeof(cb));
    cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    cb.attachmentCount = 1;
    cb.pAttachments = &cba;

    memset(&dyn, 0, sizeof(dyn));
    dyn.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    dyn.dynamicStateCount = 2;
    dyn.pDynamicStates = dyn_states;

    memset(&rendering_info, 0, sizeof(rendering_info));
    rendering_info.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
    rendering_info.colorAttachmentCount = 1;
    rendering_info.pColorAttachmentFormats = &format;

    memset(&gp, 0, sizeof(gp));
    gp.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    gp.pNext = &rendering_info;
    gp.stageCount = 2;
    gp.pStages = stages;
    gp.pVertexInputState = &vi;
    gp.pInputAssemblyState = &ia;
    gp.pViewportState = &vp;
    gp.pRasterizationState = &rs;
    gp.pMultisampleState = &ms;
    gp.pColorBlendState = &cb;
    gp.pDynamicState = &dyn;
    gp.layout = hud->pipeline_layout;

    vr = VK_CALL(vkCreateGraphicsPipelines(hud->device->vk_device, VK_NULL_HANDLE, 1, &gp, NULL, &hud->pipeline));
    VK_CALL(vkDestroyShaderModule(hud->device->vk_device, vs, NULL));
    VK_CALL(vkDestroyShaderModule(hud->device->vk_device, fs, NULL));

    if (vr == VK_SUCCESS)
    {
        hud->target_format = format;
        return true;
    }
    return false;
}

void vkd3d_hud_cleanup(struct vkd3d_hud *hud)
{
    const struct vkd3d_vk_device_procs *vk_procs;
    VkDevice dev;

    if (!hud || !hud->device)
        return;

    vk_procs = &hud->device->vk_procs;
    dev = hud->device->vk_device;

    if (hud->pipeline != VK_NULL_HANDLE)
        VK_CALL(vkDestroyPipeline(dev, hud->pipeline, NULL));
    if (hud->pipeline_layout != VK_NULL_HANDLE)
        VK_CALL(vkDestroyPipelineLayout(dev, hud->pipeline_layout, NULL));
    if (hud->vertex_mapped)
        VK_CALL(vkUnmapMemory(dev, hud->vertex_memory));
    if (hud->vertex_buffer != VK_NULL_HANDLE)
        VK_CALL(vkDestroyBuffer(dev, hud->vertex_buffer, NULL));
    if (hud->vertex_memory != VK_NULL_HANDLE)
        VK_CALL(vkFreeMemory(dev, hud->vertex_memory, NULL));

    hud->pipeline = VK_NULL_HANDLE;
    hud->pipeline_layout = VK_NULL_HANDLE;
    hud->vertex_buffer = VK_NULL_HANDLE;
    hud->vertex_memory = VK_NULL_HANDLE;
    hud->vertex_mapped = NULL;
    hud->enabled = false;
}

static void hud_sample_memory(struct vkd3d_hud *hud)
{
    const struct vkd3d_vk_instance_procs *vk_inst = &hud->device->vkd3d_instance->vk_procs;
    VkPhysicalDeviceMemoryBudgetPropertiesEXT budget_props;
    VkPhysicalDeviceMemoryProperties2 mem_props2;
    struct vkd3d_hud_memory_snapshot *snap = &hud->snapshot;
    uint32_t i;

    if (!vk_inst->vkGetPhysicalDeviceMemoryProperties2)
        return;

    memset(snap, 0, sizeof(*snap));
    memset(&mem_props2, 0, sizeof(mem_props2));
    memset(&budget_props, 0, sizeof(budget_props));

    mem_props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2;
    if (hud->device->vk_info.EXT_memory_budget)
    {
        budget_props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT;
        mem_props2.pNext = &budget_props;
        snap->has_memory_budget = true;
    }

    vk_inst->vkGetPhysicalDeviceMemoryProperties2(hud->device->vk_physical_device, &mem_props2);
    snap->heap_count = mem_props2.memoryProperties.memoryHeapCount;

    for (i = 0; i < snap->heap_count && i < VK_MAX_MEMORY_HEAPS; ++i)
    {
        uint64_t used = atomic_load_explicit(&hud->heaps[i].used_bytes, memory_order_relaxed);
        uint64_t alloc = atomic_load_explicit(&hud->heaps[i].allocated_bytes, memory_order_relaxed);
        VkMemoryHeapFlags flags = mem_props2.memoryProperties.memoryHeaps[i].flags;

        snap->heap_used[i] = used;
        snap->heap_allocated[i] = alloc;
        snap->heap_flags[i] = flags;
        snap->heap_budget[i] = snap->has_memory_budget
                ? budget_props.heapBudget[i]
                : mem_props2.memoryProperties.memoryHeaps[i].size;

        if (flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)
        {
            snap->device_used_bytes += used;
            snap->device_allocated_bytes += alloc;
            snap->driver_budget_bytes += snap->heap_budget[i];
            if (snap->has_memory_budget)
                snap->driver_usage_bytes += budget_props.heapUsage[i];
        }
    }
}

static uint32_t hud_push_rect(struct vkd3d_hud_vertex *v, uint32_t n,
        float x, float y, float w, float h, const float c[4])
{
    if (n + 6 > VKD3D_HUD_MAX_VERTICES)
        return n;
    v[n + 0] = (struct vkd3d_hud_vertex){ { x,     y     }, { c[0], c[1], c[2], c[3] } };
    v[n + 1] = (struct vkd3d_hud_vertex){ { x + w, y     }, { c[0], c[1], c[2], c[3] } };
    v[n + 2] = (struct vkd3d_hud_vertex){ { x + w, y + h }, { c[0], c[1], c[2], c[3] } };
    v[n + 3] = (struct vkd3d_hud_vertex){ { x,     y     }, { c[0], c[1], c[2], c[3] } };
    v[n + 4] = (struct vkd3d_hud_vertex){ { x + w, y + h }, { c[0], c[1], c[2], c[3] } };
    v[n + 5] = (struct vkd3d_hud_vertex){ { x,     y + h }, { c[0], c[1], c[2], c[3] } };
    return n + 6;
}

/* 14-segment style vector stroke renderer (zero bitmap font data needed). */
static uint32_t hud_push_char(struct vkd3d_hud_vertex *v, uint32_t n,
        float x, float y, float s, const float c[4], char ch)
{
    /* Bits: 0=top, 1=mid, 2=bot, 3=tl, 4=tr, 5=bl, 6=br, 7=vmid, 8=dot, 9=slash */
    unsigned int m = 0;
    float w = 7.0f * s, h = 12.0f * s, t = 1.6f * s, hm = h * 0.5f;

    switch (ch)
    {
        case '0': case 'O': case 'o': m = 0x7d; break;
        case '1': m = 0x50; break;
        case '2': m = 0x37; break;
        case '3': m = 0x57; break;
        case '4': m = 0x5a; break;
        case '5': case 'S': case 's': m = 0x4f; break;
        case '6': m = 0x6f; break;
        case '7': m = 0x51; break;
        case '8': m = 0x7f; break;
        case '9': m = 0x5f; break;
        case 'A': case 'a': m = 0x7b; break;
        case 'B': case 'b': m = 0x6e; break;
        case 'C': case 'c': m = 0x2d; break;
        case 'D': case 'd': m = 0x76; break;
        case 'E': case 'e': m = 0x2f; break;
        case 'F': case 'f': m = 0x2b; break;
        case 'G': case 'g': m = 0x6d; break;
        case 'H': case 'h': m = 0x7a; break;
        case 'I': case 'i': m = 0x85; break;
        case 'L': case 'l': m = 0x2c; break;
        case 'M': case 'm': m = 0xf9; break;
        case 'P': case 'p': m = 0x3b; break;
        case 'R': case 'r': m = 0x3b; break;
        case 'T': case 't': m = 0x81; break;
        case 'U': case 'u': m = 0x7c; break;
        case 'V': case 'v': m = 0x7c; break;
        case '-': m = 0x02; break;
        case '.': m = 0x100; break;
        case ':': m = 0x102; break;
        case '/': m = 0x200; break;
        default: return n;
    }

    if (m & 0x01) n = hud_push_rect(v, n, x, y, w, t, c);
    if (m & 0x02) n = hud_push_rect(v, n, x, y + hm - t * 0.5f, w, t, c);
    if (m & 0x04) n = hud_push_rect(v, n, x, y + h - t, w, t, c);
    if (m & 0x08) n = hud_push_rect(v, n, x, y, t, hm, c);
    if (m & 0x10) n = hud_push_rect(v, n, x + w - t, y, t, hm, c);
    if (m & 0x20) n = hud_push_rect(v, n, x, y + hm, t, hm, c);
    if (m & 0x40) n = hud_push_rect(v, n, x + w - t, y + hm, t, hm, c);
    if (m & 0x80) n = hud_push_rect(v, n, x + w * 0.5f - t * 0.5f, y, t, h, c);
    if (m & 0x100) n = hud_push_rect(v, n, x + w * 0.4f, y + h - t * 1.4f, t * 1.2f, t * 1.2f, c);
    if (m & 0x200) n = hud_push_rect(v, n, x + w * 0.45f, y, t, h, c);
    return n;
}

static uint32_t hud_push_text(struct vkd3d_hud_vertex *v, uint32_t n,
        float x, float y, float s, const float c[4], const char *text)
{
    while (*text)
    {
        n = hud_push_char(v, n, x, y, s, c, *text++);
        x += 10.0f * s;
    }
    return n;
}

static void hud_fmt(char *buf, size_t len, uint64_t bytes, bool use_gib)
{
    if (use_gib)
        snprintf(buf, len, "%.2f G", (double)bytes / (1024.0 * 1024.0 * 1024.0));
    else
        snprintf(buf, len, "%.0f M", (double)bytes / (1024.0 * 1024.0));
}

void vkd3d_hud_record(struct vkd3d_hud *hud, VkCommandBuffer cmd,
        VkImage target_image, VkImageView target_view, VkFormat format, VkExtent2D extent)
{
    const struct vkd3d_vk_device_procs *vk_procs;
    struct vkd3d_hud_vertex *verts;
    char lines[6][64];
    const float *colors[6];
    uint32_t line_count = 0, vert_count = 0, i;
    uint64_t now_ns;
    float s, pad, margin, line_h, box_w = 0.0f, box_h, ox, oy;
    float bg[4];
    float push[2];
    VkViewport viewport;
    VkRect2D scissor;
    VkRenderingAttachmentInfo color_att;
    VkRenderingInfo render_info;
    VkDeviceSize zero = 0;

    if (!hud || !hud->enabled || !hud->vertex_mapped || target_view == VK_NULL_HANDLE ||
            extent.width == 0 || extent.height == 0)
        return;

    if (!hud_ensure_pipeline(hud, format))
        return;

    vk_procs = &hud->device->vk_procs;
    verts = (struct vkd3d_hud_vertex *)hud->vertex_mapped;

    now_ns = hud_now_ns();
    if (hud->last_frame_ns)
    {
        float dt_ms = (float)(now_ns - hud->last_frame_ns) / 1000000.0f;
        if (dt_ms > 0.0f && dt_ms < 2000.0f)
        {
            hud->frametime_ms = hud->frametime_ms * 0.9f + dt_ms * 0.1f;
            hud->smoothed_fps = hud->frametime_ms > 0.0f ? 1000.0f / hud->frametime_ms : 0.0f;
        }
    }
    hud->last_frame_ns = now_ns;

    if (now_ns - hud->last_sample_ns >= (uint64_t)hud->opts.refresh_ms * 1000000ull)
    {
        hud_sample_memory(hud);
        hud->last_sample_ns = now_ns;
    }

    if (hud->opts.items & VKD3D_HUD_ITEM_FPS)
    {
        snprintf(lines[line_count], sizeof(lines[0]), "FPS: %.0f", hud->smoothed_fps);
        colors[line_count++] = HUD_COL_HEADER;
    }
    if (hud->opts.items & VKD3D_HUD_ITEM_MEMORY)
    {
        char u[24], a[24];
        bool near_limit = hud->snapshot.driver_budget_bytes > 0 &&
                hud->snapshot.device_used_bytes > (hud->snapshot.driver_budget_bytes * 9) / 10;
        hud_fmt(u, sizeof(u), hud->snapshot.device_used_bytes, hud->opts.use_gib);
        hud_fmt(a, sizeof(a), hud->snapshot.device_allocated_bytes, hud->opts.use_gib);
        snprintf(lines[line_count], sizeof(lines[0]), "VRAM: %s / %s", u, a);
        colors[line_count++] = near_limit ? HUD_COL_WARN : HUD_COL_VALUE;
    }
    if ((hud->opts.items & VKD3D_HUD_ITEM_BUDGET) && hud->snapshot.has_memory_budget)
    {
        char u[24], b[24];
        hud_fmt(u, sizeof(u), hud->snapshot.driver_usage_bytes, hud->opts.use_gib);
        hud_fmt(b, sizeof(b), hud->snapshot.driver_budget_bytes, hud->opts.use_gib);
        snprintf(lines[line_count], sizeof(lines[0]), "BUD: %s / %s", u, b);
        colors[line_count++] = HUD_COL_MUTED;
    }

    s = hud->opts.scale;
    pad = 10.0f * s;
    margin = 16.0f * s;
    line_h = 18.0f * s;

    for (i = 0; i < line_count; ++i)
    {
        float w = (float)strlen(lines[i]) * 10.0f * s;
        if (w > box_w) box_w = w;
    }
    box_w += pad * 2.0f;
    box_h = line_count * line_h + pad * 2.0f + ((hud->opts.items & VKD3D_HUD_ITEM_BAR) ? 10.0f * s : 0.0f);

    switch (hud->opts.position)
    {
        case VKD3D_HUD_POS_TOP_RIGHT:
            ox = (float)extent.width - box_w - margin;
            oy = margin;
            break;
        case VKD3D_HUD_POS_BOTTOM_LEFT:
            ox = margin;
            oy = (float)extent.height - box_h - margin;
            break;
        case VKD3D_HUD_POS_BOTTOM_RIGHT:
            ox = (float)extent.width - box_w - margin;
            oy = (float)extent.height - box_h - margin;
            break;
        case VKD3D_HUD_POS_TOP_LEFT:
        default:
            ox = margin;
            oy = margin;
            break;
    }
    if (ox < 0.0f) ox = 0.0f;
    if (oy < 0.0f) oy = 0.0f;

    bg[0] = 0.043f; bg[1] = 0.055f; bg[2] = 0.078f; bg[3] = hud->opts.opacity;
    vert_count = hud_push_rect(verts, vert_count, ox, oy, box_w, box_h, bg);

    for (i = 0; i < line_count; ++i)
        vert_count = hud_push_text(verts, vert_count, ox + pad, oy + pad + i * line_h, s, colors[i], lines[i]);

    if ((hud->opts.items & VKD3D_HUD_ITEM_BAR) && hud->snapshot.driver_budget_bytes > 0)
    {
        float bx = ox + pad, by = oy + pad + line_count * line_h + 2.0f * s;
        float bw = box_w - pad * 2.0f, bh = 5.0f * s;
        float ar = (float)hud->snapshot.device_allocated_bytes / (float)hud->snapshot.driver_budget_bytes;
        float ur = (float)hud->snapshot.device_used_bytes / (float)hud->snapshot.driver_budget_bytes;
        float alloc_col[4] = { 0.961f, 0.651f, 0.137f, 0.35f };
        if (ar > 1.0f) ar = 1.0f;
        if (ur > 1.0f) ur = 1.0f;
        vert_count = hud_push_rect(verts, vert_count, bx, by, bw, bh, HUD_COL_BAR_BG);
        vert_count = hud_push_rect(verts, vert_count, bx, by, bw * ar, bh, alloc_col);
        vert_count = hud_push_rect(verts, vert_count, bx, by, bw * ur, bh, ur > 0.9f ? HUD_COL_WARN : HUD_COL_HEADER);
    }

    push[0] = (float)extent.width;
    push[1] = (float)extent.height;
    viewport = (VkViewport){ 0.0f, 0.0f, (float)extent.width, (float)extent.height, 0.0f, 1.0f };
    scissor = (VkRect2D){ { 0, 0 }, extent };

    memset(&color_att, 0, sizeof(color_att));
    color_att.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
    color_att.imageView = target_view;
    color_att.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    color_att.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    color_att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;

    memset(&render_info, 0, sizeof(render_info));
    render_info.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
    render_info.flags = d3d12_device_get_rendering_flags(hud->device);
    render_info.renderArea = scissor;
    render_info.layerCount = 1;
    render_info.colorAttachmentCount = 1;
    render_info.pColorAttachments = &color_att;

    VK_CALL(vkCmdBeginRendering(cmd, &render_info));
    VK_CALL(vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, hud->pipeline));
    VK_CALL(vkCmdSetViewport(cmd, 0, 1, &viewport));
    VK_CALL(vkCmdSetScissor(cmd, 0, 1, &scissor));
    VK_CALL(vkCmdPushConstants(cmd, hud->pipeline_layout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(push), push));
    VK_CALL(vkCmdBindVertexBuffers(cmd, 0, 1, &hud->vertex_buffer, &zero));
    VK_CALL(vkCmdDraw(cmd, vert_count, 1, 0, 0));
    VK_CALL(vkCmdEndRendering(cmd));
}