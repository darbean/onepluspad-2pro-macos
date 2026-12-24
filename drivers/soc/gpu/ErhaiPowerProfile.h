// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

// The thermal driver owns the combined sysctl. Keep user writes out of one
// another's way without holding a lock over sysctl copyin/copyout or GPU work.
extern "C" bool erhai_power_try_write();
extern "C" void erhai_power_end_write();
extern "C" void erhai_gpu_adaptive(unsigned mode);
// A pending fence with ample slack and little recent work gets one step.
// Near the deadline or after a real miss use the existing full response.
inline bool erhaiGentleLead(unsigned mode, bool miss, unsigned busy, bool fresh, bool slack)
{
    return mode == 2 && !miss && fresh && slack && busy <= 250;
}
inline bool erhaiLightWindow(bool adaptive, unsigned busyPermille, bool boosted)
{
    return adaptive && !boosted && busyPermille <= 150;
}
extern "C" int erhai_gpu_profile(int requested);
extern "C" int erhai_gpu_startup_rails();

struct ErhaiPowerWrite {
    bool acquired = erhai_power_try_write();
    ErhaiPowerWrite() = default;
    ErhaiPowerWrite(const ErhaiPowerWrite &) = delete;
    ErhaiPowerWrite &operator=(const ErhaiPowerWrite &) = delete;
    ~ErhaiPowerWrite() { if (acquired) erhai_power_end_write(); }
};

// -1 identifies individual settings that do not form a preset.
inline int erhaiPowerProfile(int cpuMode, int prime, int gpu)
{
    if (cpuMode != 2 || gpu < 0 || gpu > 3) return -1;
    return prime == (gpu ? 4 : 0) ? gpu : -1;
}
