// SPDX-License-Identifier: BSD-2-Clause-Patent
bool Sm8750Thermal::start(IOService *provider) {
    if (!IOService::start(provider) || !prepareHardware()) return false;
    if (fastSwitchReady) {
        registerPerfcontrol();
        taskDemand = true;
    }
    startPolling();
    return true;
}

bool Sm8750Thermal::selectPolicy(unsigned requested, bool force) {
    const bool eligible = taskDemand && fastSwitchReady && __atomic_load_n(&cpuMode, __ATOMIC_RELAXED) == 2 &&
                          !__atomic_load_n(&lowPower, __ATOMIC_RELAXED);
    const unsigned next = eligible ? requested : 0;
    if (!force && next == policy) return false;
    policy = next;
    erhai_gpu_set_policy(policy);
    delivery[0] = delivery[1] = {};
    budget = {};
    // The hot-sensor guard applies to both joint profiles. Keep an active trip when
    // switching between them, but never carry it into the stock or single-domain paths.
    if (policy < 3) {
        guard = {};
        currentSample = guardPoll = 0;
        guardRun = 0;
    }
    if (!++epoch) ++epoch;
    // The first poll can run with SCMI unavailable and no domain locks.
    if (schedState.fcLock[1]) {
        FcGuard lock(schedState.fcLock[1]);
        schedState.prime.down = 0;
        __atomic_store_n(&tracker.adaptive, policy && policy != 2 ? epoch : 0u, __ATOMIC_RELEASE);
    }
    return true;
}
