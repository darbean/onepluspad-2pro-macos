// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "device.h"
#include "tu_pipeline.h"
#include <cstring>
#include "util/blob.h"

namespace adreno {

template <chip CHIP>
static size_t tessellationBytes() { return TU_TESS<CHIP>::BO_SIZE; }

// Turnip makes the tessellation buffer when a pipeline first needs it, with no way to say that it could not.
static bool makeTessellationBuffer(tu_device *tu) {
    mtx_lock(&tu->mutex);
    const bool made = tu->tess_bo || tu_bo_init_new(tu, nullptr, &tu->tess_bo, TU_CALLX(tu, tessellationBytes)(),
                                                    TU_BO_ALLOC_INTERNAL_RESOURCE, "tess") == VK_SUCCESS;
    mtx_unlock(&tu->mutex);
    return made;
}

ShaderCode *loadShader(Device *d, std::span<const uint8_t> code) {
    tu_device *tu = state(d).tu;
    blob_reader blob;
    blob_reader_init(&blob, code.data(), code.size());
    tu_shader *shader = tu_shader_read(tu, nullptr, 0, &blob);
    if (!shader)
        return nullptr;
    auto *loaded = reinterpret_cast<ShaderCode *>(shader);
    if (blob.overrun || blob.current != blob.end || (shader->variant->type == MESA_SHADER_TESS_CTRL && !makeTessellationBuffer(tu))) {
        freeShader(d, loaded);
        return nullptr;
    }
    return loaded;
}

void freeShader(Device *d, ShaderCode *code) { vk_pipeline_cache_object_unref(&state(d).tu->vk, &reinterpret_cast<tu_shader *>(code)->base); }

ShaderLink link(ShaderCode *code) {
    static_assert(sizeof(ShaderLink) == sizeof(tu_pipeline_shader_stage_shader_create_info) &&
                  offsetof(ShaderLink, shader) == offsetof(tu_pipeline_shader_stage_shader_create_info, shader));
    return {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_SHADER_CREATE_INFO_TU, nullptr, code};
}

FragmentStats fragmentStats(Device *d, VkPipeline handle) {
    if (!handle) return {};
    const auto *pipeline = tu_pipeline_from_handle(handle);
    if (pipeline->type != TU_PIPELINE_GRAPHICS) return {};
    const auto *fs = pipeline->shaders[MESA_SHADER_FRAGMENT];
    if (!fs || !fs->variant) return {};

    // Match tu_emit_program_state after linking, including a tighter constant budget.
    // Check its recorded stage identity as well. Never report a different cached variant.
    const ir3_shader_variant *variants[MESA_SHADER_STAGES] = {};
    for (unsigned i = 0; i < MESA_SHADER_STAGES; ++i)
        if (pipeline->shaders[i]) variants[i] = pipeline->shaders[i]->variant;
    const bool safe = ir3_trim_constlen(variants, state(d).tu->compiler) & (1u << MESA_SHADER_FRAGMENT);
    const auto *v = safe ? fs->safe_const_variant : fs->variant;
    if (!v || std::memcmp(pipeline->program.stage_blake3[MESA_SHADER_FRAGMENT], v->blake3_str, sizeof v->blake3_str))
        return {};
    const auto &info = v->info;
    FragmentStats result;
    result.valid = true;
    result.safe = safe;
    result.early = info.early_preamble;
    result.perWave = v->pvtmem_per_wave;
    result.instructions = info.instrs_count;
    result.preamble = info.preamble_instrs_count;
    result.registers = uint32_t(info.max_reg + 1);
    result.half = uint32_t(info.max_half_reg + 1);
    result.waves = info.max_waves > 0 ? uint32_t(info.max_waves) : 0;
    result.privateBytes = v->pvtmem_size;
    result.loads = info.ldp_count;
    result.stores = info.stp_count;
    result.ss = info.ss;
    result.sy = info.sy;
    result.ssStall = info.sstall;
    result.syStall = info.systall;
    for (unsigned i = 0; i < 8; ++i) result.categories[i] = info.instrs_per_cat[i];
    return result;
}

}  // namespace adreno
