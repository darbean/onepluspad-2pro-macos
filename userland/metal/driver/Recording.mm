// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "Recording.h"
#import "Events.h"

#include <algorithm>
#include <cstring>
#include <mach/mach_time.h>
#include <os/log.h>
#include <stdlib.h>
#include <sys/sysctl.h>

namespace {

os_log_t frameLog() {
    static os_log_t log = os_log_create("org.erhai.metal", "frame");
    return log;
}

bool tracingGPU() {
    int on = 0;
    size_t size = sizeof on;
    return !sysctlbyname("machdep.erhai_trace_gpu_on", &on, &size, nullptr, 0) && on == 1;
}

std::span<const DrawItem> runItems(const FrameStage &s, uint32_t run) {
    if (s.items.size() != s.draws) return {};
    const auto &r = s.choice;
    if (run >= r.work.size()) return {};
    size_t first = 0, total = 0;
    for (size_t i = 0; i < r.work.size(); ++i) {
        if (i == run) first = total;
        total += r.work[i].draws;
    }
    const auto &work = r.work[run];
    if (total != s.draws || work.draws > 32 || (r.probeAfter && run == r.probeRun && r.probeAfter >= work.draws)) return {};
    const auto items = std::span(s.items).subspan(first, work.draws);
    uint64_t pixels = 0, prior = 0;
    uint32_t full = 0, sources = 0, blends = 0;
    for (const auto &item : items) {
        pixels += item.pixels;
        prior |= item.prior;
        full += item.full;
        sources |= item.sources;
        blends |= item.blends;
    }
    if (pixels != work.pixels || prior != work.prior || full != work.full || sources != work.sources || blends != work.blends) return {};
    return items;
}

}  // namespace

NSError *commandBufferError(MTLCommandBufferError code, NSString *text) {
    return [NSError errorWithDomain:MTLCommandBufferErrorDomain code:code userInfo:@{NSLocalizedDescriptionKey: text}];
}

Recording::Recording(AdrenoDevice *device) : device(device) {
    upkeep.begin(device);
    static const bool desktop = !strcmp(getprogname(), "WindowServer");
    traceFrame = desktop && os_log_debug_enabled(frameLog());
    // ALL_COMMANDS drains the GPU. Leave seven of eight buffers uninstrumented on average for comparison.
    traceStages = traceFrame && arc4random_uniform(8) == 0 && tracingGPU();
    if (!traceStages) return;
    const VkQueryPoolCreateInfo stages = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
                                          .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = queryCount};
    if (vkCreateQueryPool(device->_gpu->handle, &stages, nullptr, &_stagePool) != VK_SUCCESS) {
        _incomplete = true;
        traceStages = false;
        return;
    }
    upkeep.retain(_stagePool);
    frameStores = std::make_unique<FrameStores>();
    // Interleave stage-only controls, loop, tile and draw-run markers. Each marker drains the GPU.
    _phaseArm = arc4random_uniform(4);
    if (_phaseArm == 3 && arc4random_uniform(2)) _phaseArm = 4;
    if (!device->_gpu->hostQueryReset) _phaseArm = 0;
    if (_phaseArm) {
        const VkQueryPoolCreateInfo info = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
                                            .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = queryCount};
        VkQueryPool pool;
        if (vkCreateQueryPool(device->_gpu->handle, &info, nullptr, &pool) == VK_SUCCESS) {
            upkeep.retain(pool);
            vkResetQueryPool(device->_gpu->handle, pool, 0, info.queryCount);
            _phases = {pool, 0, _phaseArm >= 2};
            if (_phaseArm >= 3) drawSlots = info.queryCount;
            // The seventh logical run dominated the ten-tile compositor samples. Keep arm 3 as control.
            probeDraws = _phaseArm == 4;
            if (probeDraws) _phases.probeRun = 6;
        } else _incomplete = true;
    }
}

// One recording may span submits. Several recordings may share the same last
// fence. Retain the first value and the recording's position in its last batch.
void Recording::submitted(uint64_t identity, uint64_t first, uint64_t value, uint64_t when, uint32_t index, uint32_t contributors) {
    if (!value) _refused = true;
    if (!_firstJob && value) _firstJob = first;
    _identity = identity;
    _value = value;
    _submitStart = when;
    _batchIndex = index;
    _contributors = contributors;
}

void Recording::beginStage(VkCommandBuffer commands) {
    if (_incomplete) return;
    if (_stages.size() >= queryCount / 2 || _openStage != UINT32_MAX) {
        _incomplete = true;
        return;
    }
    _openStage = uint32_t(_stages.size() * 2);
    vkCmdResetQueryPool(commands, _stagePool, _openStage, 2);
    vkCmdWriteTimestamp2(commands, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, _stagePool, _openStage);
}

adreno::RenderDecision Recording::finishRendering(VkCommandBuffer commands, std::span<const DrawItem> items) {
    if (_openStage == UINT32_MAX) return adreno::finishRendering(commands);
    auto choice = adreno::finishRendering(commands, _phases, items);
    _phases.first += choice.count;
    return choice;
}

void Recording::endStage(VkCommandBuffer commands, FrameStage stage) {
    if (_openStage == UINT32_MAX) return;
    vkCmdWriteTimestamp2(commands, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, _stagePool, _openStage + 1);
    _stages.push_back({_openStage, std::move(stage)});
    _openStage = UINT32_MAX;
}

void Recording::logStages(uint64_t identity) {
    unsigned ordinal = 0;
    std::vector<uint64_t> marks;
    for (const auto &stage : _stages) {
        uint64_t ticks[2];
        if (vkGetQueryPoolResults(device->_gpu->handle, _stagePool, stage.pair, 2, sizeof ticks, ticks,
                                  sizeof ticks[0], VK_QUERY_RESULT_64_BIT) != VK_SUCCESS || ticks[1] < ticks[0]) {
            _incomplete = true;
            break;
        }
        const FrameStage &s = stage.info;
        if (_phaseArm && !strcmp(s.kind, "render")) {
            const auto &r = s.choice;
            RenderPhases p;
            marks.resize(r.count);
            const bool detailed = _phases.split && r.mode && !strcmp(r.mode, "gmem");
            const bool valid = r.mode && r.count && !r.overflow &&
                vkGetQueryPoolResults(device->_gpu->handle, _phases.pool, r.first, r.count, r.count * sizeof(uint64_t),
                                      marks.data(), sizeof(uint64_t), VK_QUERY_RESULT_64_BIT) == VK_SUCCESS &&
                p.decode(ticks[0], ticks[1], marks.data(), r.count, r.tiles, detailed, r.kinds,
                         r.probeAfter ? r.probeRun : UINT32_MAX);
            os_log_debug(frameLog(), "ErhaiPhase q=%{public}llu last=%{public}llu index=%{public}u submit=%{public}llu "
                         "n=%{public}u arm=%{public}u tiles=%{public}u count=%{public}u overflow=%{public}u valid=%{public}u "
                         "setup=%{public}llu prepare=%{public}llu body=%{public}llu tileEnd=%{public}llu tail=%{public}llu",
                         identity, _value, _batchIndex, _submitStart, ordinal, _phaseArm, r.tiles, r.count,
                         unsigned(r.overflow), unsigned(valid), p.setup, p.prepare, p.body, p.tileEnd, p.tail);
            if (drawSlots && detailed)
                os_log_debug(frameLog(), "ErhaiDraw q=%{public}llu last=%{public}llu index=%{public}u submit=%{public}llu "
                             "n=%{public}u runs=%{public}u entries=%{public}u lead=%{public}llu flush=%{public}llu "
                             "m0=%{public}llu m1=%{public}llu m2=%{public}llu m3=%{public}llu "
                             "m4=%{public}llu m5=%{public}llu m6=%{public}llu m7=%{public}llu "
                             "probe=%{public}u after=%{public}u items=%{public}u prefix=%{public}llu probed=%{public}llu",
                             identity, _value, _batchIndex, _submitStart, ordinal, unsigned(r.kinds.size()), p.entries, p.lead, p.run[8],
                             p.run[0], p.run[1], p.run[2], p.run[3], p.run[4], p.run[5], p.run[6], p.run[7],
                             r.probeRun, r.probeAfter, r.probeAfter ? r.work[r.probeRun].draws : 0u, p.prefix, p.probed);
            if (valid && r.probeAfter) {
                const auto items = runItems(s, r.probeRun);
                for (unsigned i = 0; i < items.size(); ++i) {
                    const auto &d = items[i];
                    os_log_debug(frameLog(), "ErhaiItem q=%{public}llu last=%{public}llu index=%{public}u submit=%{public}llu "
                                 "n=%{public}u item=%{public}u pipe=%{public}u planes=%{public}u width=%{public}u "
                                 "height=%{public}u format=%{public}u filters=%{public}u sources=%{public}u blends=%{public}u "
                                 "views=%{public}u full=%{public}u x=%{public}u y=%{public}u w=%{public}u h=%{public}u "
                                 "clipPx=%{public}llu topology=%{public}u flags=%{public}u count=%{public}u instances=%{public}u "
                                 "targeted=%{public}u backing=%{public}llu seed=%{public}u prior=%{public}llu",
                                 identity, _value, _batchIndex, _submitStart, ordinal, i, d.pipeline, d.planes, d.width,
                                 d.height, d.format, d.filters, d.sources, d.blends, d.views, d.full, d.x, d.y, d.w, d.h,
                                 d.pixels, d.topology, d.flags, d.count, d.instances,
                                 unsigned(r.targeted), d.backing, d.seed, d.prior);
                }
            }
            // The hottest textured blend may differ from the run chosen before execution.
            // Use the existing timestamps even if this pass had no eligible interior cut.
            if (valid && probeDraws && p.groups) {
                const auto items = runItems(s, p.hot);
                for (unsigned i = 0; i < items.size(); ++i) {
                    const auto &d = items[i];
                    const auto shader = s.fragments.find(d.pipeline);
                    if (shader == s.fragments.end()) continue;
                    const auto &f = shader->second;
                    const auto &c = f.categories;
                    os_log_debug(frameLog(), "ErhaiShader q=%{public}llu last=%{public}llu index=%{public}u submit=%{public}llu "
                                 "n=%{public}u item=%{public}u pipe=%{public}u run=%{public}u valid=%{public}u safe=%{public}u "
                                 "instr=%{public}u preamble=%{public}u early=%{public}u regs=%{public}u half=%{public}u waves=%{public}u "
                                 "privateBytes=%{public}u perWave=%{public}u ldp=%{public}u stp=%{public}u "
                                 "ss=%{public}u sy=%{public}u ssStall=%{public}u syStall=%{public}u "
                                 "cats=%{public}u,%{public}u,%{public}u,%{public}u,%{public}u,%{public}u,%{public}u,%{public}u",
                                 identity, _value, _batchIndex, _submitStart, ordinal, i, d.pipeline, p.hot, unsigned(f.valid), unsigned(f.safe),
                                 f.instructions, f.preamble, unsigned(f.early), f.registers, f.half, f.waves,
                                 f.privateBytes, unsigned(f.perWave), f.loads, f.stores, f.ss, f.sy, f.ssStall, f.syStall,
                                 c[0], c[1], c[2], c[3], c[4], c[5], c[6], c[7]);
                }
            }
            if (valid && p.groups) {
                uint64_t pixels = 0;
                uint32_t draws = 0, full = 0;
                auto remaining = p.blends();
                for (size_t i = 0; i < r.kinds.size(); ++i) {
                    if (r.kinds[i] != RenderPhases::texturedBlend) continue;
                    const auto &work = r.work[i];
                    pixels += work.pixels;
                    draws += work.draws;
                    full += work.full;
                    if (remaining.empty()) continue;
                    const auto items = runItems(s, unsigned(i));
                    const BlendBindings binding(items);
                    const auto shader = s.fragments.find(binding.pipeline);
                    const bool known = binding.pipeline && shader != s.fragments.end() && shader->second.valid;
                    os_log_debug(frameLog(), "ErhaiBlend q=%{public}llu last=%{public}llu index=%{public}u submit=%{public}llu "
                                 "n=%{public}u run=%{public}u ticks=%{public}llu draws=%{public}u full=%{public}u "
                                 "clipPx=%{public}llu prior=%{public}llu sources=%{public}u blends=%{public}u "
                                 "items=%{public}u pipe=%{public}u backed=%{public}u maxBacking=%{public}llu "
                                 "shader=%{public}u instr=%{public}u",
                                 identity, _value, _batchIndex, _submitStart, ordinal, unsigned(i), remaining.front(),
                                 work.draws, work.full, work.pixels, work.prior, work.sources, work.blends,
                                 unsigned(items.size()), binding.pipeline, binding.backed, binding.maxBacking, unsigned(known),
                                 known ? shader->second.instructions : 0u);
                    remaining = remaining.subspan(1);
                }
                const auto &w = r.work[p.hot];
                os_log_debug(frameLog(), "ErhaiHot q=%{public}llu last=%{public}llu index=%{public}u submit=%{public}llu "
                             "n=%{public}u groups=%{public}u m6Draws=%{public}u m6Full=%{public}u m6Px=%{public}llu "
                             "at=%{public}u ticks=%{public}llu tile=%{public}u peak=%{public}llu "
                             "draws=%{public}u full=%{public}u clipPx=%{public}llu prior=%{public}llu sources=%{public}u blends=%{public}u",
                             identity, _value, _batchIndex, _submitStart, ordinal, p.groups, draws, full, pixels,
                             p.hot, p.hotTicks, p.peakTile, p.peakTicks, w.draws, w.full, w.pixels, w.prior, w.sources, w.blends);
            }
        }
        os_log_debug(frameLog(), "ErhaiStage q=%{public}llu last=%{public}llu index=%{public}u submit=%{public}llu "
                     "n=%{public}u kind=%{public}s begin=%{public}llu end=%{public}llu mode=%{public}s "
                     "scissor=%{public}d,%{public}d,%{public}u,%{public}u area=%{public}d,%{public}d,%{public}u,%{public}u "
                     "draws=%{public}u fetch=%{public}u blend=%{public}u samples=%{public}u layers=%{public}u "
                     "load=%{public}u store=%{public}u resolve=%{public}u temp=%{public}u copies=%{public}llu bytes=%{public}llu "
                     "grid=%{public}llu fullDraws=%{public}u loadFrom=%{public}llu fragmentFrom=%{public}llu historyShort=%{public}u "
                     "clipPx=%{public}llu fetchPx=%{public}llu blendPx=%{public}llu texturePx=%{public}llu "
                     "fullFetch=%{public}u fullBlend=%{public}u fullTexture=%{public}u textureFrom=%{public}llu declaredFrom=%{public}llu "
                     "reason=%{public}s",
                     identity, _value, _batchIndex, _submitStart, ordinal, s.kind, ticks[0], ticks[1],
                     s.choice.mode ?: "unknown", s.scissor.offset.x, s.scissor.offset.y, s.scissor.extent.width, s.scissor.extent.height,
                     s.area.offset.x, s.area.offset.y, s.area.extent.width, s.area.extent.height,
                     s.draws, s.fetches, s.blends, s.samples, s.layers, s.loads, s.stores, s.resolves, s.temporary, s.copies, s.bytes,
                     s.coverage.cells, s.coverage.fullDraws, s.loadFrom, s.fragmentFrom, unsigned(s.historyShort),
                     s.coverage.pixels, s.coverage.fetchPixels, s.coverage.blendPixels, s.coverage.texturePixels,
                     s.coverage.fullFetch, s.coverage.fullBlend, s.coverage.fullTexture, s.sources.textureFrom, s.sources.declaredFrom,
                     s.choice.reason ?: "unlabelled");
        ++ordinal;
    }
}

void Recording::logFrame(bool measured, Times times, Times ticks) {
    if (_submitStart && tracingGPU()) {
        if (traceStages && measured && !_incomplete && _openStage == UINT32_MAX) logStages(_identity);
        FrameImports imports;
        hazards.forEach([&](AdrenoMemory *memory, bool written) {
            if (memory->_surface) imports.add(memory->_traceImport, memory->_allocation.bytes, written);
        });
        // First and last can differ. A batch can also contain part of the next command buffer.
        os_log_debug(frameLog(), "ErhaiFrame q=%{public}llu first=%{public}llu last=%{public}llu index=%{public}u "
                          "parts=%{public}u submit=%{public}llu valid=%{public}u start=%{public}llu end=%{public}llu "
                          "ticks=%{public}llu passes=%{public}u pixels=%{public}llu w=%{public}u h=%{public}u "
                          "sampled=%{public}u stages=%{public}u partial=%{public}u origin=%{public}llu arm=%{public}u "
                          "imports=%{public}u importXor=%{public}llu newest=%{public}llu newestBytes=%{public}llu",
                     _identity, _firstJob, _value, _batchIndex, _contributors, _submitStart,
                     unsigned(measured), times.start, times.end, measured ? ticks.end - ticks.start : 0ULL,
                     passes, passPixels, targetWidth, targetHeight, unsigned(traceStages), unsigned(_stages.size()),
                     unsigned(_incomplete || _openStage != UINT32_MAX), measured ? ticks.start : 0ULL, _phaseArm,
                     imports.count, imports.serialXor, imports.newest, imports.bytes);
    }
}

VkCommandBuffer Recording::commands() {
    if (_segments.empty() || !_segments.back().signals.empty()) _segments.emplace_back();
    VkCommandBuffer &commands = _segments.back().commands;
    if (commands) return commands;
    commands = adreno::begin(device->_gpu, VK_COMMAND_BUFFER_LEVEL_PRIMARY, nullptr);
    upkeep.retain(commands);
    if (!_times.contents) {
        _times = upkeep.allocate(sizeof(Times));
        adreno::writeTimestamp(commands, _times.address, false);
    }
    return commands;
}

void Recording::failWith(NSError *error) {
    logRefusal(error.localizedDescription);
    os_unfair_lock_lock(&_lock);
    _failure = _failure ?: error;
    os_unfair_lock_unlock(&_lock);
}
void Recording::fail(NSString *reason) { failWith(commandBufferError(MTLCommandBufferErrorInvalidResource, reason)); }
void Recording::failWithoutMemoryFor(NSString *what) {
    const bool lost = adreno::lost(device->_gpu);      // which gives nobody memory
    failWith(commandBufferError(lost ? MTLCommandBufferErrorDeviceRemoved : MTLCommandBufferErrorOutOfMemory,
                                [@"out of memory for " stringByAppendingString:what]));
}

void Recording::use(AdrenoResidencySet *set) {
    if (!set) return;                                  // see Submissions::add
    os_unfair_lock_lock(&_lock);
    _residencySets.push_back(set);
    os_unfair_lock_unlock(&_lock);
}

void Recording::waitForEvent(AdrenoEvent *event, uint64_t value) {
    if (_segments.empty() || _segments.back().commands || !_segments.back().signals.empty()) _segments.emplace_back();
    _segments.back().waits.push_back({event->_event, value});
    upkeep.retain(event);
}
void Recording::waitBeforeAll(AdrenoEvent *event, uint64_t value) {
    if (_segments.empty()) _segments.emplace_back();
    _segments.front().waits.push_back({event->_event, value});
    upkeep.retain(event);
}
void Recording::signalEvent(AdrenoEvent *event, uint64_t value) {
    if (_segments.empty()) _segments.emplace_back();
    _segments.back().signals.push_back({event->_event, value});
    upkeep.retain(event);
}

void Recording::updateFence(AdrenoFence *fence, Units after) {
    const auto known = std::ranges::find(_updatedFences, fence, &std::pair<AdrenoFence *, Units>::first);
    if (known == _updatedFences.end()) _updatedFences.push_back({fence, after});
    else known->second |= after;
}
void Recording::waitForFence(AdrenoFence *fence, Units before) {
    for (const auto &[updated, by] : _updatedFences)
        if (updated == fence) hazards.wait(by, before);
}

void Recording::close() {
    VkCommandBuffer last = VK_NULL_HANDLE;
    for (const Segment &segment : _segments)
        if (segment.commands) last = segment.commands;
    if (last) adreno::writeTimestamp(last, _times.address + offsetof(Times, end), true);
    else if (_segments.empty()) _segments.emplace_back();
    // What later command buffers find in memory is what this one left there, so no hazard reaches from one into the next.
    Barrier everything;
    everything.add(everyUnit, everyUnit);
    for (const Segment &segment : _segments) {
        if (!segment.commands) continue;
        record(segment.commands, everything);
        if (vkEndCommandBuffer(segment.commands) != VK_SUCCESS) failWithoutMemoryFor(@"commands");
    }
    if (upkeep.lacksMemory()) failWithoutMemoryFor(@"arguments");
    hazards.forEach([&](AdrenoMemory *memory, bool) { if (memory->_givenUp) failWithoutMemoryFor(@"a resource that was purgeable"); });
    // From here until it is done, and no longer, or their owners would find no surface free for the next frame.
    hazards.forEach([](AdrenoMemory *memory, bool) { if (memory->_surface) IOSurfaceIncrementUseCount(memory->_surface); });
}

Recording::Times Recording::finish(bool ran) {
    const uint64_t now = mach_absolute_time();
    Times times = {now, now};
    Times ticks = {};
    const bool measured = ran && !_failure && _times.contents;
    if (measured) {
        memcpy(&ticks, _times.contents, sizeof ticks);
        times = {adreno::hostTime(device->_gpu, ticks.start), adreno::hostTime(device->_gpu, ticks.end)};
    }
    if (traceFrame) logFrame(measured && !_refused && ticks.end >= ticks.start, times, ticks);
    _stages.clear();
    frameStores.reset();
    // A client may keep the command buffer long after; what it used is free from here on.
    hazards.forEach([](AdrenoMemory *memory, bool) { if (memory->_surface) IOSurfaceDecrementUseCount(memory->_surface); });
    upkeep.release();
    hazards.clear();
    _segments.clear();
    _updatedFences.clear();
    _residencySets.clear();
    _times = {};
    return times;
}
