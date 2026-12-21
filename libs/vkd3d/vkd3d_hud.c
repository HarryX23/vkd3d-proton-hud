#define VKD3D_DBG_CHANNEL VKD3D_DBG_CHANNEL_API

#include "vkd3d_private.h"
#include "hud_vert_spv.h"
#include "hud_frag_spv.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#define VKD3D_HUD_MAX_VERTICES 16384u
#define VKD3D_HUD_MIN_REFRESH_S 1.0f
#define VKD3D_HUD_MAX_REFRESH_S 10.0f
#define VKD3D_HUD_CHAR_ADV 9.5f

static const float HUD_COL_HEADER[4] = { 0.961f, 0.651f, 0.137f, 1.00f };
static const float HUD_COL_VALUE[4]  = { 0.973f, 0.980f, 0.988f, 1.00f };
static const float HUD_COL_MUTED[4]  = { 0.796f, 0.835f, 0.882f, 1.00f };
static const float HUD_COL_WARN[4]   = { 0.937f, 0.267f, 0.267f, 1.00f };
static const float HUD_COL_BAR_BG[4] = { 1.000f, 1.000f, 1.000f, 0.16f };
static const float HUD_COL_BORDER[4] = { 0.961f, 0.651f, 0.137f, 0.92f };
static const float HUD_COL_GLOW[4]   = { 0.961f, 0.651f, 0.137f, 0.22f };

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
        else if (!strcasecmp(tok, "hud_top_left"))
            opts->position = VKD3D_HUD_POS_TOP_LEFT;
        else if (!strcasecmp(tok, "hud_top_right"))
            opts->position = VKD3D_HUD_POS_TOP_RIGHT;
        else if (!strcasecmp(tok, "hud_bottom_left"))
            opts->position = VKD3D_HUD_POS_BOTTOM_LEFT;
        else if (!strcasecmp(tok, "hud_bottom_right"))
            opts->position = VKD3D_HUD_POS_BOTTOM_RIGHT;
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

static uint32_t hud_push_tri(struct vkd3d_hud_vertex *v, uint32_t n,
        float x0, float y0, float x1, float y1, float x2, float y2, const float c[4])
{
    if (n + 3 > VKD3D_HUD_MAX_VERTICES)
        return n;
    v[n + 0] = (struct vkd3d_hud_vertex){ { x0, y0 }, { c[0], c[1], c[2], c[3] } };
    v[n + 1] = (struct vkd3d_hud_vertex){ { x1, y1 }, { c[0], c[1], c[2], c[3] } };
    v[n + 2] = (struct vkd3d_hud_vertex){ { x2, y2 }, { c[0], c[1], c[2], c[3] } };
    return n + 3;
}

static uint32_t hud_push_rect(struct vkd3d_hud_vertex *v, uint32_t n,
        float x, float y, float w, float h, const float c[4])
{
    n = hud_push_tri(v, n, x,     y,     x + w, y,     x + w, y + h, c);
    n = hud_push_tri(v, n, x,     y,     x + w, y + h, x,     y + h, c);
    return n;
}

static uint32_t hud_push_seg(struct vkd3d_hud_vertex *v, uint32_t n,
        float x0, float y0, float x1, float y1, float thick, const float c[4])
{
    float dx = x1 - x0, dy = y1 - y0;
    float len = sqrtf(dx * dx + dy * dy);
    float ux, uy, nx, ny, h, e;

    if (len < 0.001f || n + 6 > VKD3D_HUD_MAX_VERTICES)
        return n;

    h = thick * 0.5f;
    e = h * 0.65f;
    ux = dx / len;
    uy = dy / len;
    nx = -uy * h;
    ny = ux * h;

    x0 -= ux * e;
    y0 -= uy * e;
    x1 += ux * e;
    y1 += uy * e;

    n = hud_push_tri(v, n, x0 + nx, y0 + ny, x1 + nx, y1 + ny, x1 - nx, y1 - ny, c);
    n = hud_push_tri(v, n, x0 + nx, y0 + ny, x1 - nx, y1 - ny, x0 - nx, y0 - ny, c);
    return n;
}

static uint32_t hud_push_chamfer_fill(struct vkd3d_hud_vertex *v, uint32_t n,
        float x, float y, float w, float h, float cut, const float c[4])
{
    float cx = x + w * 0.5f, cy = y + h * 0.5f;
    float px[8], py[8];
    int i;

    px[0] = x + cut;     py[0] = y;
    px[1] = x + w - cut; py[1] = y;
    px[2] = x + w;       py[2] = y + cut;
    px[3] = x + w;       py[3] = y + h - cut;
    px[4] = x + w - cut; py[4] = y + h;
    px[5] = x + cut;     py[5] = y + h;
    px[6] = x;           py[6] = y + h - cut;
    px[7] = x;           py[7] = y + cut;

    for (i = 0; i < 8; ++i)
    {
        int j = (i + 1) & 7;
        n = hud_push_tri(v, n, cx, cy, px[i], py[i], px[j], py[j], c);
    }
    return n;
}

static uint32_t hud_push_chamfer_border(struct vkd3d_hud_vertex *v, uint32_t n,
        float x, float y, float w, float h, float cut, float thick, const float c[4])
{
    float px[8], py[8];
    int i;

    px[0] = x + cut;     py[0] = y;
    px[1] = x + w - cut; py[1] = y;
    px[2] = x + w;       py[2] = y + cut;
    px[3] = x + w;       py[3] = y + h - cut;
    px[4] = x + w - cut; py[4] = y + h;
    px[5] = x + cut;     py[5] = y + h;
    px[6] = x;           py[6] = y + h - cut;
    px[7] = x;           py[7] = y + cut;

    for (i = 0; i < 8; ++i)
    {
        int j = (i + 1) & 7;
        n = hud_push_seg(v, n, px[i], py[i], px[j], py[j], thick, c);
    }
    return n;
}

/* Crisp vector stroke renderer with true diagonals (zero bitmap font data). */
static uint32_t hud_push_char(struct vkd3d_hud_vertex *v, uint32_t n,
        float x, float y, float s, const float c[4], char ch)
{
    float w = 6.8f * s, h = 11.6f * s, t = 1.45f * s;
    float x0 = x, x1 = x + w, xm = x + w * 0.5f;
    float y0 = y, y1 = y + h, ym = y + h * 0.5f;

    switch (ch)
    {
        case '0':
        case 'O': case 'o':
            n = hud_push_seg(v, n, x0 + w * 0.2f, y0, x1 - w * 0.2f, y0, t, c);
            n = hud_push_seg(v, n, x1 - w * 0.2f, y0, x1, y0 + h * 0.18f, t, c);
            n = hud_push_seg(v, n, x1, y0 + h * 0.18f, x1, y1 - h * 0.18f, t, c);
            n = hud_push_seg(v, n, x1, y1 - h * 0.18f, x1 - w * 0.2f, y1, t, c);
            n = hud_push_seg(v, n, x1 - w * 0.2f, y1, x0 + w * 0.2f, y1, t, c);
            n = hud_push_seg(v, n, x0 + w * 0.2f, y1, x0, y1 - h * 0.18f, t, c);
            n = hud_push_seg(v, n, x0, y1 - h * 0.18f, x0, y0 + h * 0.18f, t, c);
            n = hud_push_seg(v, n, x0, y0 + h * 0.18f, x0 + w * 0.2f, y0, t, c);
            break;
        case '1':
            n = hud_push_seg(v, n, x0 + w * 0.2f, y0 + h * 0.2f, xm, y0, t, c);
            n = hud_push_seg(v, n, xm, y0, xm, y1, t, c);
            n = hud_push_seg(v, n, x0 + w * 0.2f, y1, x1 - w * 0.2f, y1, t, c);
            break;
        case '2':
            n = hud_push_seg(v, n, x0 + w * 0.08f, y0 + h * 0.2f, x0 + w * 0.28f, y0, t, c);
            n = hud_push_seg(v, n, x0 + w * 0.28f, y0, x1 - w * 0.22f, y0, t, c);
            n = hud_push_seg(v, n, x1 - w * 0.22f, y0, x1, y0 + h * 0.18f, t, c);
            n = hud_push_seg(v, n, x1, y0 + h * 0.18f, x1, y0 + h * 0.36f, t, c);
            n = hud_push_seg(v, n, x1, y0 + h * 0.36f, x0, y1, t, c);
            n = hud_push_seg(v, n, x0, y1, x1, y1, t, c);
            break;
        case '3':
            n = hud_push_seg(v, n, x0 + w * 0.08f, y0, x1 - w * 0.2f, y0, t, c);
            n = hud_push_seg(v, n, x1 - w * 0.2f, y0, x1, y0 + h * 0.18f, t, c);
            n = hud_push_seg(v, n, x1, y0 + h * 0.18f, x1, y0 + h * 0.34f, t, c);
            n = hud_push_seg(v, n, x1, y0 + h * 0.34f, x1 - w * 0.22f, ym, t, c);
            n = hud_push_seg(v, n, x0 + w * 0.3f, ym, x1 - w * 0.22f, ym, t, c);
            n = hud_push_seg(v, n, x1 - w * 0.22f, ym, x1, ym + h * 0.16f, t, c);
            n = hud_push_seg(v, n, x1, ym + h * 0.16f, x1, y1 - h * 0.18f, t, c);
            n = hud_push_seg(v, n, x1, y1 - h * 0.18f, x1 - w * 0.2f, y1, t, c);
            n = hud_push_seg(v, n, x0 + w * 0.08f, y1, x1 - w * 0.2f, y1, t, c);
            break;
        case '4':
            n = hud_push_seg(v, n, x0 + w * 0.72f, y1, x0 + w * 0.72f, y0, t, c);
            n = hud_push_seg(v, n, x0 + w * 0.72f, y0, x0, y0 + h * 0.66f, t, c);
            n = hud_push_seg(v, n, x0, y0 + h * 0.66f, x1, y0 + h * 0.66f, t, c);
            break;
        case '5':
        case 'S': case 's':
            n = hud_push_seg(v, n, x1 - w * 0.08f, y0, x0 + w * 0.12f, y0, t, c);
            n = hud_push_seg(v, n, x0 + w * 0.12f, y0, x0, y0 + h * 0.16f, t, c);
            n = hud_push_seg(v, n, x0, y0 + h * 0.16f, x0, y0 + h * 0.42f, t, c);
            n = hud_push_seg(v, n, x0, y0 + h * 0.42f, x1 - w * 0.22f, ym, t, c);
            n = hud_push_seg(v, n, x1 - w * 0.22f, ym, x1, ym + h * 0.16f, t, c);
            n = hud_push_seg(v, n, x1, ym + h * 0.16f, x1, y1 - h * 0.18f, t, c);
            n = hud_push_seg(v, n, x1, y1 - h * 0.18f, x1 - w * 0.22f, y1, t, c);
            n = hud_push_seg(v, n, x1 - w * 0.22f, y1, x0 + w * 0.08f, y1, t, c);
            break;
        case '6':
            n = hud_push_seg(v, n, x1 - w * 0.15f, y0, x0 + w * 0.28f, y0, t, c);
            n = hud_push_seg(v, n, x0 + w * 0.28f, y0, x0, y0 + h * 0.24f, t, c);
            n = hud_push_seg(v, n, x0, y0 + h * 0.24f, x0, y1 - h * 0.18f, t, c);
            n = hud_push_seg(v, n, x0, y1 - h * 0.18f, x0 + w * 0.22f, y1, t, c);
            n = hud_push_seg(v, n, x0 + w * 0.22f, y1, x1 - w * 0.22f, y1, t, c);
            n = hud_push_seg(v, n, x1 - w * 0.22f, y1, x1, y1 - h * 0.18f, t, c);
            n = hud_push_seg(v, n, x1, y1 - h * 0.18f, x1, ym + h * 0.1f, t, c);
            n = hud_push_seg(v, n, x1, ym + h * 0.1f, x1 - w * 0.22f, ym - h * 0.04f, t, c);
            n = hud_push_seg(v, n, x1 - w * 0.22f, ym - h * 0.04f, x0, ym - h * 0.04f, t, c);
            break;
        case '7':
            n = hud_push_seg(v, n, x0, y0, x1, y0, t, c);
            n = hud_push_seg(v, n, x1, y0, x0 + w * 0.34f, y1, t, c);
            break;
        case '8':
            n = hud_push_seg(v, n, x0 + w * 0.2f, y0, x1 - w * 0.2f, y0, t, c);
            n = hud_push_seg(v, n, x1 - w * 0.2f, y0, x1, y0 + h * 0.16f, t, c);
            n = hud_push_seg(v, n, x1, y0 + h * 0.16f, x1, ym - h * 0.1f, t, c);
            n = hud_push_seg(v, n, x1, ym - h * 0.1f, x0 + w * 0.2f, ym, t, c);
            n = hud_push_seg(v, n, x0 + w * 0.2f, y0, x0, y0 + h * 0.16f, t, c);
            n = hud_push_seg(v, n, x0, y0 + h * 0.16f, x0, ym - h * 0.1f, t, c);
            n = hud_push_seg(v, n, x0, ym - h * 0.1f, x1 - w * 0.2f, ym, t, c);
            n = hud_push_seg(v, n, x0 + w * 0.2f, ym, x0, ym + h * 0.14f, t, c);
            n = hud_push_seg(v, n, x0, ym + h * 0.14f, x0, y1 - h * 0.16f, t, c);
            n = hud_push_seg(v, n, x0, y1 - h * 0.16f, x0 + w * 0.2f, y1, t, c);
            n = hud_push_seg(v, n, x0 + w * 0.2f, y1, x1 - w * 0.2f, y1, t, c);
            n = hud_push_seg(v, n, x1 - w * 0.2f, y1, x1, y1 - h * 0.16f, t, c);
            n = hud_push_seg(v, n, x1, y1 - h * 0.16f, x1, ym + h * 0.14f, t, c);
            n = hud_push_seg(v, n, x1, ym + h * 0.14f, x1 - w * 0.2f, ym, t, c);
            break;
        case '9':
            n = hud_push_seg(v, n, x0 + w * 0.15f, y1, x1 - w * 0.28f, y1, t, c);
            n = hud_push_seg(v, n, x1 - w * 0.28f, y1, x1, y1 - h * 0.24f, t, c);
            n = hud_push_seg(v, n, x1, y1 - h * 0.24f, x1, y0 + h * 0.18f, t, c);
            n = hud_push_seg(v, n, x1, y0 + h * 0.18f, x1 - w * 0.22f, y0, t, c);
            n = hud_push_seg(v, n, x1 - w * 0.22f, y0, x0 + w * 0.22f, y0, t, c);
            n = hud_push_seg(v, n, x0 + w * 0.22f, y0, x0, y0 + h * 0.18f, t, c);
            n = hud_push_seg(v, n, x0, y0 + h * 0.18f, x0, ym - h * 0.1f, t, c);
            n = hud_push_seg(v, n, x0, ym - h * 0.1f, x0 + w * 0.22f, ym + h * 0.04f, t, c);
            n = hud_push_seg(v, n, x0 + w * 0.22f, ym + h * 0.04f, x1, ym + h * 0.04f, t, c);
            break;
        case 'A': case 'a':
            n = hud_push_seg(v, n, x0, y1, xm, y0, t, c);
            n = hud_push_seg(v, n, xm, y0, x1, y1, t, c);
            n = hud_push_seg(v, n, x0 + w * 0.2f, y0 + h * 0.64f, x1 - w * 0.2f, y0 + h * 0.64f, t, c);
            break;
        case 'B': case 'b':
            n = hud_push_seg(v, n, x0, y0, x0, y1, t, c);
            n = hud_push_seg(v, n, x0, y0, x1 - w * 0.22f, y0, t, c);
            n = hud_push_seg(v, n, x1 - w * 0.22f, y0, x1 - w * 0.06f, y0 + h * 0.16f, t, c);
            n = hud_push_seg(v, n, x1 - w * 0.06f, y0 + h * 0.16f, x1 - w * 0.06f, ym - h * 0.12f, t, c);
            n = hud_push_seg(v, n, x1 - w * 0.06f, ym - h * 0.12f, x1 - w * 0.22f, ym, t, c);
            n = hud_push_seg(v, n, x0, ym, x1 - w * 0.2f, ym, t, c);
            n = hud_push_seg(v, n, x1 - w * 0.2f, ym, x1, ym + h * 0.14f, t, c);
            n = hud_push_seg(v, n, x1, ym + h * 0.14f, x1, y1 - h * 0.16f, t, c);
            n = hud_push_seg(v, n, x1, y1 - h * 0.16f, x1 - w * 0.2f, y1, t, c);
            n = hud_push_seg(v, n, x0, y1, x1 - w * 0.2f, y1, t, c);
            break;
        case 'C': case 'c':
            n = hud_push_seg(v, n, x1, y0 + h * 0.18f, x1 - w * 0.22f, y0, t, c);
            n = hud_push_seg(v, n, x1 - w * 0.22f, y0, x0 + w * 0.22f, y0, t, c);
            n = hud_push_seg(v, n, x0 + w * 0.22f, y0, x0, y0 + h * 0.2f, t, c);
            n = hud_push_seg(v, n, x0, y0 + h * 0.2f, x0, y1 - h * 0.2f, t, c);
            n = hud_push_seg(v, n, x0, y1 - h * 0.2f, x0 + w * 0.22f, y1, t, c);
            n = hud_push_seg(v, n, x0 + w * 0.22f, y1, x1 - w * 0.22f, y1, t, c);
            n = hud_push_seg(v, n, x1 - w * 0.22f, y1, x1, y1 - h * 0.18f, t, c);
            break;
        case 'D': case 'd':
            n = hud_push_seg(v, n, x0, y0, x0, y1, t, c);
            n = hud_push_seg(v, n, x0, y0, x1 - w * 0.32f, y0, t, c);
            n = hud_push_seg(v, n, x1 - w * 0.32f, y0, x1, y0 + h * 0.24f, t, c);
            n = hud_push_seg(v, n, x1, y0 + h * 0.24f, x1, y1 - h * 0.24f, t, c);
            n = hud_push_seg(v, n, x1, y1 - h * 0.24f, x1 - w * 0.32f, y1, t, c);
            n = hud_push_seg(v, n, x1 - w * 0.32f, y1, x0, y1, t, c);
            break;
        case 'E': case 'e':
            n = hud_push_seg(v, n, x0, y0, x0, y1, t, c);
            n = hud_push_seg(v, n, x0, y0, x1 - w * 0.08f, y0, t, c);
            n = hud_push_seg(v, n, x0, ym, x1 - w * 0.24f, ym, t, c);
            n = hud_push_seg(v, n, x0, y1, x1 - w * 0.08f, y1, t, c);
            break;
        case 'F': case 'f':
            n = hud_push_seg(v, n, x0, y0, x0, y1, t, c);
            n = hud_push_seg(v, n, x0, y0, x1 - w * 0.08f, y0, t, c);
            n = hud_push_seg(v, n, x0, ym, x1 - w * 0.26f, ym, t, c);
            break;
        case 'G': case 'g':
            n = hud_push_seg(v, n, x1 - w * 0.05f, y0 + h * 0.18f, x1 - w * 0.25f, y0, t, c);
            n = hud_push_seg(v, n, x1 - w * 0.25f, y0, x0 + w * 0.24f, y0, t, c);
            n = hud_push_seg(v, n, x0 + w * 0.24f, y0, x0, y0 + h * 0.2f, t, c);
            n = hud_push_seg(v, n, x0, y0 + h * 0.2f, x0, y1 - h * 0.2f, t, c);
            n = hud_push_seg(v, n, x0, y1 - h * 0.2f, x0 + w * 0.24f, y1, t, c);
            n = hud_push_seg(v, n, x0 + w * 0.24f, y1, x1 - w * 0.22f, y1, t, c);
            n = hud_push_seg(v, n, x1 - w * 0.22f, y1, x1, y1 - h * 0.2f, t, c);
            n = hud_push_seg(v, n, x1, y1 - h * 0.2f, x1, ym + h * 0.04f, t, c);
            n = hud_push_seg(v, n, x1, ym + h * 0.04f, xm + w * 0.02f, ym + h * 0.04f, t, c);
            break;
        case 'H': case 'h':
            n = hud_push_seg(v, n, x0, y0, x0, y1, t, c);
            n = hud_push_seg(v, n, x1, y0, x1, y1, t, c);
            n = hud_push_seg(v, n, x0, ym, x1, ym, t, c);
            break;
        case 'I': case 'i':
            n = hud_push_seg(v, n, x0 + w * 0.22f, y0, x1 - w * 0.22f, y0, t, c);
            n = hud_push_seg(v, n, xm, y0, xm, y1, t, c);
            n = hud_push_seg(v, n, x0 + w * 0.22f, y1, x1 - w * 0.22f, y1, t, c);
            break;
        case 'L': case 'l':
            n = hud_push_seg(v, n, x0, y0, x0, y1, t, c);
            n = hud_push_seg(v, n, x0, y1, x1 - w * 0.08f, y1, t, c);
            break;
        case 'M': case 'm':
            n = hud_push_seg(v, n, x0, y1, x0, y0, t, c);
            n = hud_push_seg(v, n, x0, y0, xm, y0 + h * 0.56f, t, c);
            n = hud_push_seg(v, n, xm, y0 + h * 0.56f, x1, y0, t, c);
            n = hud_push_seg(v, n, x1, y0, x1, y1, t, c);
            break;
        case 'P': case 'p':
            n = hud_push_seg(v, n, x0, y0, x0, y1, t, c);
            n = hud_push_seg(v, n, x0, y0, x1 - w * 0.22f, y0, t, c);
            n = hud_push_seg(v, n, x1 - w * 0.22f, y0, x1, y0 + h * 0.16f, t, c);
            n = hud_push_seg(v, n, x1, y0 + h * 0.16f, x1, ym - h * 0.12f, t, c);
            n = hud_push_seg(v, n, x1, ym - h * 0.12f, x1 - w * 0.22f, ym + h * 0.02f, t, c);
            n = hud_push_seg(v, n, x1 - w * 0.22f, ym + h * 0.02f, x0, ym + h * 0.02f, t, c);
            break;
        case 'R': case 'r':
            n = hud_push_seg(v, n, x0, y0, x0, y1, t, c);
            n = hud_push_seg(v, n, x0, y0, x1 - w * 0.22f, y0, t, c);
            n = hud_push_seg(v, n, x1 - w * 0.22f, y0, x1, y0 + h * 0.16f, t, c);
            n = hud_push_seg(v, n, x1, y0 + h * 0.16f, x1, ym - h * 0.12f, t, c);
            n = hud_push_seg(v, n, x1, ym - h * 0.12f, x1 - w * 0.22f, ym + h * 0.02f, t, c);
            n = hud_push_seg(v, n, x1 - w * 0.22f, ym + h * 0.02f, x0, ym + h * 0.02f, t, c);
            n = hud_push_seg(v, n, xm - w * 0.04f, ym + h * 0.02f, x1, y1, t, c);
            break;
        case 'T': case 't':
            n = hud_push_seg(v, n, x0, y0, x1, y0, t, c);
            n = hud_push_seg(v, n, xm, y0, xm, y1, t, c);
            break;
        case 'U': case 'u':
            n = hud_push_seg(v, n, x0, y0, x0, y1 - h * 0.2f, t, c);
            n = hud_push_seg(v, n, x0, y1 - h * 0.2f, x0 + w * 0.22f, y1, t, c);
            n = hud_push_seg(v, n, x0 + w * 0.22f, y1, x1 - w * 0.22f, y1, t, c);
            n = hud_push_seg(v, n, x1 - w * 0.22f, y1, x1, y1 - h * 0.2f, t, c);
            n = hud_push_seg(v, n, x1, y1 - h * 0.2f, x1, y0, t, c);
            break;
        case 'V': case 'v':
            n = hud_push_seg(v, n, x0, y0, xm, y1, t, c);
            n = hud_push_seg(v, n, x1, y0, xm, y1, t, c);
            break;
        case '-':
            n = hud_push_seg(v, n, x0 + w * 0.14f, ym, x1 - w * 0.14f, ym, t, c);
            break;
        case '.':
            n = hud_push_rect(v, n, xm - t * 0.65f, y1 - t * 1.15f, t * 1.3f, t * 1.3f, c);
            break;
        case ':':
            n = hud_push_rect(v, n, xm - t * 0.65f, y0 + h * 0.24f, t * 1.3f, t * 1.3f, c);
            n = hud_push_rect(v, n, xm - t * 0.65f, y0 + h * 0.66f, t * 1.3f, t * 1.3f, c);
            break;
        case '/':
            n = hud_push_seg(v, n, x0 + w * 0.14f, y1, x1 - w * 0.14f, y0, t, c);
            break;
        default:
            break;
    }
    return n;
}

static uint32_t hud_push_text(struct vkd3d_hud_vertex *v, uint32_t n,
        float x, float y, float s, const float c[4], const char *text)
{
    while (*text)
    {
        n = hud_push_char(v, n, x, y, s, c, *text++);
        x += VKD3D_HUD_CHAR_ADV * s;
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
    float s, pad_x, pad_y, margin, cut, line_h, box_w = 0.0f, box_h, ox, oy;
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
    if (!hud->fps_window_ns)
        hud->fps_window_ns = now_ns;
    hud->fps_frames++;
    if (now_ns - hud->fps_window_ns >= 1000000000ull)
    {
        double elapsed_s = (double)(now_ns - hud->fps_window_ns) / 1000000000.0;
        hud->smoothed_fps = (float)((double)hud->fps_frames / elapsed_s);
        hud->frametime_ms = hud->fps_frames > 0 ? (float)(elapsed_s * 1000.0 / hud->fps_frames) : 0.0f;
        hud->fps_frames = 0;
        hud->fps_window_ns = now_ns;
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
        snprintf(lines[line_count], sizeof(lines[0]), "DEV: %s / %s", u, b);
        colors[line_count++] = HUD_COL_MUTED;
    }

    s = hud->opts.scale;
    margin = 16.0f * s;
    line_h = 18.0f * s;
    pad_y = 12.0f * s;
    box_h = line_count * line_h + pad_y * 2.0f + ((hud->opts.items & VKD3D_HUD_ITEM_BAR) ? 10.0f * s : 0.0f);

    cut = box_h * 0.24f;
    if (cut < 10.0f * s) cut = 10.0f * s;
    if (cut > 22.0f * s) cut = 22.0f * s;
    pad_x = 12.0f * s + cut * 0.72f;

    for (i = 0; i < line_count; ++i)
    {
        float w = (float)strlen(lines[i]) * VKD3D_HUD_CHAR_ADV * s;
        if (w > box_w) box_w = w;
    }
    box_w += pad_x * 2.0f;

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

    /* Prolonged chamfered hexagon panel with soft glow + accent tabs */
    bg[0] = 0.043f; bg[1] = 0.055f; bg[2] = 0.078f; bg[3] = hud->opts.opacity;
    vert_count = hud_push_chamfer_fill(verts, vert_count, ox, oy, box_w, box_h, cut, bg);
    vert_count = hud_push_chamfer_border(verts, vert_count, ox, oy, box_w, box_h, cut, 4.2f * s, HUD_COL_GLOW);
    vert_count = hud_push_chamfer_border(verts, vert_count, ox, oy, box_w, box_h, cut, 1.5f * s, HUD_COL_BORDER);

    /* Decorative edge accent ticks (matches the green overlay style) */
    vert_count = hud_push_rect(verts, vert_count, ox + box_w * 0.5f - 22.0f * s, oy - 1.5f * s, 14.0f * s, 3.0f * s, HUD_COL_HEADER);
    vert_count = hud_push_rect(verts, vert_count, ox + box_w * 0.5f - 4.0f * s,  oy - 1.5f * s, 10.0f * s, 3.0f * s, HUD_COL_HEADER);
    vert_count = hud_push_rect(verts, vert_count, ox + box_w * 0.5f + 10.0f * s, oy - 1.5f * s, 10.0f * s, 3.0f * s, HUD_COL_HEADER);
    vert_count = hud_push_rect(verts, vert_count, ox + box_w * 0.5f - 22.0f * s, oy + box_h - 1.5f * s, 14.0f * s, 3.0f * s, HUD_COL_HEADER);
    vert_count = hud_push_rect(verts, vert_count, ox + box_w * 0.5f - 4.0f * s,  oy + box_h - 1.5f * s, 10.0f * s, 3.0f * s, HUD_COL_HEADER);
    vert_count = hud_push_rect(verts, vert_count, ox + box_w * 0.5f + 10.0f * s, oy + box_h - 1.5f * s, 10.0f * s, 3.0f * s, HUD_COL_HEADER);
    vert_count = hud_push_rect(verts, vert_count, ox - 1.5f * s, oy + box_h * 0.5f - 10.0f * s, 3.0f * s, 20.0f * s, HUD_COL_HEADER);
    vert_count = hud_push_rect(verts, vert_count, ox + box_w - 1.5f * s, oy + box_h * 0.5f - 10.0f * s, 3.0f * s, 20.0f * s, HUD_COL_HEADER);

    for (i = 0; i < line_count; ++i)
        vert_count = hud_push_text(verts, vert_count, ox + pad_x, oy + pad_y + i * line_h, s, colors[i], lines[i]);

    if ((hud->opts.items & VKD3D_HUD_ITEM_BAR) && hud->snapshot.driver_budget_bytes > 0)
    {
        float bx = ox + pad_x, by = oy + pad_y + line_count * line_h + 2.0f * s;
        float bw = box_w - pad_x * 2.0f, bh = 5.0f * s;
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