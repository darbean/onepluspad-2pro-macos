// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <mach/mach_time.h>
#include <os/lock.h>
#include <pthread.h>
#include <dispatch/dispatch.h>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <sys/stat.h>
#include <unistd.h>

// WindowServer only. The background worker owns session changes and file I/O.
// Render and submit threads never wait for the recorder or export raw pointers.
namespace nm_ws_trace {
struct Event {
    uint64_t ticks, thread, frame, cb, value;
    const char *kind;
    uint32_t draws, dispatches, blits, flags;
};
constexpr unsigned capacity = 16384;
constexpr int64_t captureDuration = 6 * NSEC_PER_SEC;
static Event ring[capacity];
static os_unfair_lock gate = OS_UNFAIR_LOCK_INIT;
static std::atomic<bool> active{false}, pending{false};
static std::atomic<uint64_t> sequence{0}, dropped{0};
static uint64_t count, frame;

struct Buffer {
    std::atomic<uint64_t> id{0};
    std::atomic<uint32_t> blits{0};

    uint64_t token() {
        if (!active.load(std::memory_order_relaxed)) return 0;
        uint64_t n = id.load(std::memory_order_relaxed);
        if (!n) {
            const auto next = sequence.fetch_add(1, std::memory_order_relaxed) + 1;
            if (id.compare_exchange_strong(n, next, std::memory_order_relaxed)) n = next;
        }
        return n;
    }
};

static void record(const char *kind, uint64_t cb = 0, uint64_t value = 0,
                   uint32_t draws = 0, uint32_t dispatches = 0, uint32_t blits = 0,
                   uint32_t flags = 0, bool boundary = false) {
    if (!active.load(std::memory_order_relaxed)) return;
    if (!os_unfair_lock_trylock(&gate)) {
        dropped.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (active.load(std::memory_order_relaxed)) {
        if (boundary) ++frame;
        ring[count++ % capacity] = {mach_absolute_time(), pthread_mach_thread_np(pthread_self()),
                                    frame, cb, value, kind,
                                    draws, dispatches, blits, flags};
    }
    os_unfair_lock_unlock(&gate);
}

struct Scope {
    const char *end;
    uint64_t cb;
    Scope(Buffer &buffer, const char *start, const char *finish)
        : end(finish), cb(buffer.token()) {
        if (cb) record(start, cb);
    }
    ~Scope() { if (cb) record(end, cb); }
};

static void finish() {
    os_unfair_lock_lock(&gate);
    active.store(false, std::memory_order_relaxed);
    os_unfair_lock_unlock(&gate);
    char path[96];
    snprintf(path, sizeof(path), "/tmp/nm_ws_trace_%d_XXXXXX", getpid());
    const int fd = mkstemp(path);
    if (fd < 0) return;
    FILE *out = fdopen(fd, "w");
    if (!out) {
        close(fd);
        unlink(path);
        return;
    }
    mach_timebase_info_data_t tb{};
    mach_timebase_info(&tb);
    const uint64_t first = count > capacity ? count - capacity : 0;
    fprintf(out, "# numer=%u denom=%u overwritten=%llu dropped=%llu\n",
            tb.numer, tb.denom, first, dropped.load());
    fprintf(out, "ticks,thread,frame,cb,event,value,draws,dispatches,blits,flags\n");
    for (uint64_t i = first; i < count; ++i) {
        const auto &e = ring[i % capacity];
        fprintf(out, "%llu,%llu,%llu,%llu,%s,%llu,%u,%u,%u,%u\n",
                e.ticks, e.thread, e.frame, e.cb, e.kind, e.value,
                e.draws, e.dispatches, e.blits, e.flags);
    }
    const bool failed = ferror(out);
    if (fclose(out) || failed) unlink(path);
}

static void begin() {
    if (active.load(std::memory_order_relaxed)) {
        record("begin", 0, 0, 0, 0, 0, 0, true);
        return;
    }
    static std::atomic<unsigned> polls{0};
    if ((polls.fetch_add(1, std::memory_order_relaxed) % 64) || pending.exchange(true)) return;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        static timespec last{};
        char path[96];
        snprintf(path, sizeof(path), "/tmp/nm_ws_trigger_%d", getpid());
        struct stat st{};
        if (lstat(path, &st) || !S_ISREG(st.st_mode) || st.st_uid != 0 ||
            (st.st_mtimespec.tv_sec == last.tv_sec && st.st_mtimespec.tv_nsec == last.tv_nsec)) {
            pending.store(false);
            return;
        }
        last = st.st_mtimespec;
        os_unfair_lock_lock(&gate);
        count = 0;
        frame = 0;
        dropped.store(0);
        active.store(true, std::memory_order_relaxed);
        os_unfair_lock_unlock(&gate);
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, captureDuration),
                       dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
            finish();
            pending.store(false);
        });
    });
}
} // namespace nm_ws_trace
