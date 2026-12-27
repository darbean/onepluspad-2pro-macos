// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "device.h"
#include "tu_cmd_buffer.h"
#include <stdlib.h>

namespace adreno {

static void bindHeap(Device *d, VkCommandBuffer commands) {
    const VkDescriptorBufferBindingInfoEXT heap = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_BUFFER_BINDING_INFO_EXT,
        .address = heapAddress(d),
        .usage = VK_BUFFER_USAGE_RESOURCE_DESCRIPTOR_BUFFER_BIT_EXT | VK_BUFFER_USAGE_SAMPLER_DESCRIPTOR_BUFFER_BIT_EXT,
    };
    vkCmdBindDescriptorBuffersEXT(commands, 1, &heap);
    const uint32_t buffer = 0;
    const VkDeviceSize offset = 0;
    for (VkPipelineBindPoint point : {VK_PIPELINE_BIND_POINT_GRAPHICS, VK_PIPELINE_BIND_POINT_COMPUTE})
        vkCmdSetDescriptorBufferOffsetsEXT(commands, point, d->layout, 0, 1, &buffer, &offset);
}

VkCommandBuffer begin(Device *d, VkCommandBufferLevel level, const VkCommandBufferInheritanceInfo *inheritance) {
    const VkCommandBufferAllocateInfo info = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = state(d).commands,
                                              .level = level, .commandBufferCount = 1};
    VkCommandBuffer commands;
    {
        std::lock_guard lock(state(d).commandsMutex);
        if (vkAllocateCommandBuffers(d->handle, &info, &commands) != VK_SUCCESS)
            return VK_NULL_HANDLE;
    }
    VkCommandBufferUsageFlags usage = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (inheritance && vk_find_struct_const(inheritance->pNext, COMMAND_BUFFER_INHERITANCE_RENDERING_INFO))
        usage |= VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT;
    const VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = usage, .pInheritanceInfo = inheritance};
    vkBeginCommandBuffer(commands, &begin);            // Turnip keeps a failure until the end
    bindHeap(d, commands);
    return commands;
}

void traceDraw(VkCommandBuffer commands, uint32_t slots, uint32_t sources, uint32_t blends, uint64_t prior, uint64_t pixels, bool full,
               bool detail) {
    auto *cmd = tu_cmd_buffer_from_handle(commands);
    cmd->draw_limit = slots;
    cmd->draw_detail = detail;
    cmd->draw_tag = ((sources != 0) << 1) | ((blends != 0) << 2);   // Turnip supplies the attachment read bit.
    cmd->draw_work = {pixels, prior, 1, full, sources, blends};
}

RenderDecision finishRendering(VkCommandBuffer commands, RenderQueries queries) {
    tu_cmd_buffer *cmd = tu_cmd_buffer_from_handle(commands);
    RenderDecision result = {};
    // EndRendering releases the pass storage. Only GMEM reports emitted runs.
    if (auto *t = cmd->draw_trace) {
        result.kinds.reserve(t->count);
        result.work.reserve(t->count);
        // Restore the original grouping before Turnip checks the query budget. Keep at most
        // one interior timestamp per tile. A new secondary always starts a fresh run.
        uint32_t kept = 0;
        for (uint32_t i = 0; i < t->count;) {
            const uint32_t first = i++;
            while (i < t->count && t->cuts[i].continuation) ++i;
            auto w = t->cuts[first].work;
            uint32_t cut = 0;
            // One debug row per draw. Limit bursts to 32 rows per pass.
            if (result.kinds.size() == queries.probeRun && i - first > 1 && i - first <= 32) {
                result.probeRun = queries.probeRun;
                result.probeAfter = 1 + arc4random_uniform(i - first - 1);
                cut = first + result.probeAfter;
            }
            result.kinds.push_back(t->cuts[first].kind);
            t->cuts[kept++] = t->cuts[first];
            for (uint32_t j = first + 1; j < i; ++j) {
                const auto &extra = t->cuts[j].work;
                w.pixels += extra.pixels;
                w.prior |= extra.prior;
                w.draws += extra.draws;
                w.full += extra.full;
                w.sources |= extra.sources;
                w.blends |= extra.blends;
                if (j == cut) t->cuts[kept++] = t->cuts[j];
            }
            result.work.push_back({w.pixels, w.prior, w.draws, w.full, w.sources, w.blends});
        }
        t->count = kept;
    }
    cmd->phase_runs = 0;
    cmd->last_render_mode = nullptr;
    cmd->last_render_reason = nullptr;
    cmd->phase_pool = queries.pool;
    cmd->phase_next = queries.first;
    cmd->phase_tiles = 0;
    cmd->phase_split = queries.split;
    cmd->phase_overflow = false;
    vkCmdEndRendering(commands);
    cmd->phase_pool = VK_NULL_HANDLE;
    result.mode = cmd->last_render_mode;
    result.reason = cmd->last_render_reason;
    result.first = queries.first;
    result.count = cmd->phase_next - queries.first;
    result.tiles = cmd->phase_tiles;
    result.overflow = cmd->phase_overflow;
    if (!cmd->phase_runs) {
        result.kinds.clear();
        result.work.clear();
        result.probeRun = 0;
        result.probeAfter = 0;
    }
    return result;
}

void recycle(Device *d, VkCommandBuffer commands) {
    std::lock_guard lock(state(d).commandsMutex);
    vkFreeCommandBuffers(d->handle, state(d).commands, 1, &commands);
}

void dispatch(VkCommandBuffer commands, const Dispatch &work) {
    tu_cmd_buffer *cmd = tu_cmd_buffer_from_handle(commands);
    tu_dispatch_info info = {.unaligned = work.threadsPerGrid[0] != 0, .indirect = work.indirect, .shared_size = work.threadgroupBytes};
    for (int i = 0; i < 3; i++) {
        info.blocks[i] = info.unaligned ? work.threadsPerGrid[i] : work.threadgroups[i];
        info.local_size[i] = work.threadsPerThreadgroup[i];
    }
    TU_CALLX(cmd->device, tu_dispatch)(cmd, &info);
}

}  // namespace adreno
