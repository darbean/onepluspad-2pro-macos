// SPDX-License-Identifier: BSD-2-Clause-Patent
// Which waits the Metal driver puts between encoders: none missing, and none twice.
#include "../../userland/metal/driver/FrameTrace.h"
#include "../../userland/metal/driver/Hazards.h"

#include <cstdio>
#include <memory>

namespace {

struct Memory {
    std::atomic<uint64_t> _place{0};
    bool _tracked = true;
};
using Tracker = HazardTracker<Memory>;

int failures;

void expect(const char *what, const Barrier &got, const Barrier &wanted) {
    if (got == wanted) return;
    failures++;
    fprintf(stderr, "%s:\n", what);
    for (int from = 0; from < UnitCount; from++)
        if (got.waits[from] != wanted.waits[from]) fprintf(stderr, "  for unit %d: %#x, not %#x\n", from, got.waits[from], wanted.waits[from]);
}

Barrier waiting(Unit from, Units to) {
    Barrier barrier;
    barrier.add(bit(from), to);
    return barrier;
}
Barrier both(Barrier a, const Barrier &b) {
    for (int from = 0; from < UnitCount; from++) a.waits[from] |= b.waits[from];
    return a;
}

// One scope that does a single thing, and the barrier it needs.
Barrier step(Tracker &tracker, Memory &memory, Units reads, Units writes) {
    tracker.beginScope();
    tracker.access(&memory, reads, writes);
    return tracker.take();
}

constexpr Units vertex = bit(UnitVertex), fragment = bit(UnitFragment), attachment = bit(UnitAttachment), compute = bit(UnitCompute),
                transfer = bit(UnitTransfer);

void readsAfterWrites() {
    Tracker tracker;
    Memory image;
    expect("the first use waits for nothing", step(tracker, image, 0, attachment), {});
    expect("a pass that samples what a pass drew", step(tracker, image, fragment, 0), waiting(UnitAttachment, fragment));
    expect("sampling it again", step(tracker, image, fragment, 0), {});
    expect("another unit reading it", step(tracker, image, compute, 0), waiting(UnitAttachment, compute));
    expect("a write waits for the readers and the writer", step(tracker, image, 0, transfer),
           both(both(waiting(UnitAttachment, transfer), waiting(UnitFragment, transfer)), waiting(UnitCompute, transfer)));
    expect("reading what was written since", step(tracker, image, fragment, 0), waiting(UnitTransfer, fragment));
}

void eachReaderHasItsOwnTime() {
    Tracker tracker;
    Memory buffer;
    step(tracker, buffer, compute, 0);
    tracker.beginScope();
    tracker.wait(compute, vertex);
    expect("vertex waits for compute", tracker.take(), waiting(UnitCompute, vertex));
    expect("fragment reads", step(tracker, buffer, fragment, 0), {});
    expect("vertex writes, after fragment only", step(tracker, buffer, 0, vertex), waiting(UnitFragment, vertex));
}

void aWriteSettlesWhatWasBeforeIt() {
    Tracker tracker;
    Memory image;
    step(tracker, image, compute, 0);
    step(tracker, image, 0, transfer);
    expect("the next writer waits for the last, not for its readers", step(tracker, image, 0, fragment), waiting(UnitTransfer, fragment));
}

void dispatchesOnOneBuffer() {
    Tracker tracker;
    Memory buffer;
    step(tracker, buffer, compute, compute);
    for (int i = 0; i < 3; i++) expect("a dispatch on the output of the last", step(tracker, buffer, compute, compute), waiting(UnitCompute, compute));
}

void oneBarrierForMany() {
    Tracker tracker;
    Memory first, second, third;
    tracker.beginScope();
    tracker.access(&first, 0, compute);
    tracker.access(&second, 0, compute);
    expect("two writes at once", tracker.take(), {});
    expect("reading the first", step(tracker, first, fragment, 0), waiting(UnitCompute, fragment));
    expect("reading the second, which that wait covered", step(tracker, second, fragment, 0), {});
    expect("something else", step(tracker, third, fragment, 0), {});
    step(tracker, second, 0, compute);
    expect("reading a write made since the wait", step(tracker, second, fragment, 0), waiting(UnitCompute, fragment));
}

void withinAScope() {
    Tracker tracker;
    Memory buffer;
    step(tracker, buffer, 0, transfer);
    tracker.beginScope();
    tracker.access(&buffer, vertex, 0);
    tracker.access(&buffer, fragment, fragment);
    tracker.access(&buffer, vertex, 0);
    expect("reads and writes of one pass wait for what was before it only", tracker.take(), waiting(UnitTransfer, vertex | fragment));
    expect("and all of them are waited for", step(tracker, buffer, 0, transfer),
           both(waiting(UnitVertex, transfer), waiting(UnitFragment, transfer)));
}

void untrackedMemory() {
    Tracker tracker;
    Memory buffer;
    buffer._tracked = false;
    tracker.beginEncoder();
    expect("the first of an encoder's dispatches", step(tracker, buffer, 0, compute), {});
    expect("the next one reads what it wrote", step(tracker, buffer, compute, compute), waiting(UnitCompute, compute));
    tracker.beginEncoder();
    expect("another encoder has to ask", step(tracker, buffer, compute, 0), {});
    expect("and orders its own work", step(tracker, buffer, 0, compute), waiting(UnitCompute, compute));
    tracker.beginEncoder();
    tracker.wait(compute, fragment);
    tracker.access(&buffer, fragment, 0);
    expect("as a fence does", tracker.take(), waiting(UnitCompute, fragment));
    int seen = 0;
    tracker.forEach([&](Memory *memory, bool written) { seen += memory == &buffer && written; });
    if (seen != 1) failures++, fprintf(stderr, "untracked memory is not among what was used\n");
}

void whatWasAccessed() {
    Tracker tracker;
    Memory used, unused;
    if (tracker.accessed(&used)) failures++, fprintf(stderr, "nothing was accessed yet\n");
    step(tracker, used, compute, 0);
    if (!tracker.accessed(&used) || tracker.accessed(&unused)) failures++, fprintf(stderr, "only what was accessed is\n");
}

void manyResourcesAndTwoThreads() {
    Tracker mine, other;
    std::vector<std::unique_ptr<Memory>> memory;
    for (int i = 0; i < 1000; i++) memory.push_back(std::make_unique<Memory>());
    mine.beginScope();
    for (auto &one : memory) mine.access(one.get(), 0, compute);
    mine.take();
    // A command buffer that another thread encodes sees the same resources in between.
    for (auto &one : memory) step(other, *one, compute, 0);
    for (size_t i = 0; i < memory.size(); i++)
        expect("a resource of a thousand", step(mine, *memory[i], fragment, 0), i ? Barrier{} : waiting(UnitCompute, fragment));
    expect("another command buffer has its own order", step(other, *memory[0], fragment, 0), {});
    mine.clear();
    expect("a new command buffer starts over", step(mine, *memory[0], fragment, 0), {});
}

void whatAPassGathered() {
    Tracker tracker;
    Memory drawn, sampled;
    step(tracker, sampled, 0, attachment);
    AccessTable<Memory> accesses;
    accesses[&sampled].reads |= fragment;
    accesses[&drawn].writes |= attachment;
    accesses[&sampled].reads |= vertex;
    tracker.beginScope();
    tracker.access(accesses);
    expect("a pass whose accesses come at its end", tracker.take(), waiting(UnitAttachment, vertex | fragment));
}

// Memory remembers its place in one table; no other may take that for its own.
void tablesOfBothKinds() {
    Memory memory;
    AccessTable<Memory> passes[100];
    AccessTable<Memory> &pass = passes[99];
    for (int i = 0; i < 200; i++) {
        pass[&memory].writes |= attachment;
        Tracker tracker;
        tracker.beginScope();
        tracker.access(pass);
        if (!tracker.accessed(&memory)) failures++;
    }
}

void renderPhases() {
    RenderPhases p;
    const uint64_t marks[] = {10, 12, 22, 23, 27, 32, 35};
    if (!p.decode(7, 40, marks, 7, 2, true) || p.setup != 3 || p.prepare != 6 ||
        p.body != 15 || p.tileEnd != 4 || p.tail != 5) failures++;
    if (!p.decode(7, 40, marks, 2, 2, false) || p.setup != 3 || p.prepare || p.body != 2 || p.tileEnd || p.tail != 28) failures++;
    const uint64_t reversed[] = {10, 12, 11, 14};
    if (p.decode(7, 40, reversed, 4, 1, true) || p.decode(11, 40, marks, 7, 2, true) ||
        p.decode(7, 34, marks, 7, 2, true) || p.decode(7, 40, marks, 6, 2, true) ||
        p.decode(7, 40, marks, 1, 0, true) || p.decode(7, 40, marks, 0, 0, false)) failures++;
    const uint64_t tied[] = {UINT64_MAX, UINT64_MAX};
    if (!p.decode(0, UINT64_MAX, tied, 2, 0, false) || p.setup != UINT64_MAX || p.body || p.tail) failures++;

    const uint8_t runs[] = {6, 8, 1};
    const uint64_t split[] = {10, 12, 14, 16, 17, 22, 23, 27, 27, 29, 30, 32, 35};
    if (!p.decode(7, 40, split, 13, 2, true, runs) || p.setup != 3 || p.prepare != 6 ||
        p.lead != 2 || p.run[6] != 4 || p.run[8] != 2 || p.run[1] != 7 || p.entries != 1 ||
        p.body != 15 || p.tileEnd != 4 || p.tail != 5) failures++;
    const uint8_t bad[] = {6, 9, 1};
    if (p.decode(7, 40, split, 13, 2, true, bad) || p.decode(7, 40, split, 12, 2, true, runs) ||
        p.decode(7, 40, split, 2, 0, false, runs) || p.decode(7, 40, split, 13, UINT32_MAX, true, runs)) failures++;
    // The largest individual interval belongs to the first run. The last wins across both tiles.
    const uint8_t repeated[] = {6, 4, 6};
    const uint64_t uneven[] = {0, 1, 2, 11, 12, 17, 18, 19, 20, 21, 22, 28, 29};
    if (!p.decode(0, 29, uneven, 13, 2, true, repeated) || p.groups != 2 || p.hot != 2 || p.hotTicks != 11 ||
        p.peakTile != 1 || p.peakTicks != 6 || p.run[6] != 21 || p.run[4] != 2 || p.body != 25) failures++;
    if (p.blends().size() != 2 || p.blends()[0] != 10 || p.blends()[1] != 11) failures++;
    const uint64_t earlier[] = {0, 1, 2, 7, 11, 12, 17, 18, 19, 20, 20, 21, 22, 28, 29};
    const uint64_t later[] = {0, 1, 2, 11, 12, 16, 17, 18, 19, 20, 21, 22, 24, 28, 29};
    if (!p.decode(0, 29, earlier, 15, 2, true, repeated, 0) || p.probed != 10 || p.prefix != 5 ||
        p.hot != 2 || p.hotTicks != 11 || p.run[6] != 21 || p.run[4] != 2 || p.body != 25) failures++;
    if (p.blends().size() != 2 || p.blends()[0] != 10 || p.blends()[1] != 11) failures++;
    if (!p.decode(0, 29, later, 15, 2, true, repeated, 2) || p.probed != 11 || p.prefix != 6 ||
        p.hot != 2 || p.peakTile != 1 || p.peakTicks != 6 || p.groups != 2 || p.hotTicks != 11) failures++;
    if (p.blends().size() != 2 || p.blends()[0] != 10 || p.blends()[1] != 11) failures++;
    if (p.decode(0, 29, later, 15, 2, true, repeated, 1) || p.decode(0, 29, later, 15, 2, true, repeated, 3) ||
        p.decode(0, 29, uneven, 13, 2, true, repeated, 0) || p.decode(0, 29, later, 15, 2, true, repeated)) failures++;
    DrawItem item = {};
    item.plane(10, 10, 1);
    item.plane(7, 20, 2);
    item.plane(14, 10, 3);
    if (item.planes != 3 || item.width != 7 || item.height != 20 || item.format != 2) failures++;
    DrawItem draws[4] = {};
    for (auto &d : draws) {
        d.pipeline = 1;
        d.plane(128, 64, 2);
    }
    if (DrawItem::boundary({}) || DrawItem::boundary(draws)) failures++;
    draws[0].width = 64;
    if (DrawItem::boundary(draws) != 1 || DrawItem::boundary({draws, 2})) failures++;
    draws[1].pipeline = 2;
    if (DrawItem::boundary(draws) != 2) failures++;
    draws[2].format = 1;
    if (DrawItem::boundary(draws)) failures++;
    draws[2].format = 2;
    draws[3].plane(1, 1, 3);
    if (DrawItem::boundary(draws)) failures++;
    const uint64_t equal[] = {0, 1, 2, 5, 6, 8, 9, 10, 11, 14, 15, 19, 20};
    if (!p.decode(0, 20, equal, 13, 2, true, repeated) || p.groups != 2 || p.hot || p.hotTicks != 6 ||
        p.peakTile || p.peakTicks != 3 || p.run[6] != 12) failures++;
    if (p.blends().size() != 2 || p.blends()[0] != 6 || p.blends()[1] != 6) failures++;
    const uint8_t last[] = {8, 1, 6};
    const uint64_t zero[7] = {};
    if (!p.decode(0, 0, zero, 7, 1, true, last) || p.groups != 1 || p.hot != 2 || p.hotTicks || p.peakTicks) failures++;
    if (p.blends().size() != 1 || p.blends()[0]) failures++;
    if (!p.decode(7, 40, marks, 7, 2, true) || p.lead || p.entries || p.run[8] || p.run[6] || p.groups || p.hot ||
        p.prefix || p.probed || !p.blends().empty()) failures++;
}

void blendDetails() {
    RenderPhases p;
    uint8_t kinds[66];
    uint64_t ticks[70];
    for (unsigned i = 0; i < 66; ++i) kinds[i] = i % 2 ? 6 : 8;
    for (unsigned i = 0; i < 70; ++i) ticks[i] = uint64_t(i) * i;
    // Run 63 is the 32nd blend. An additional pair suppresses the whole list but keeps the winner.
    if (!p.decode(0, ticks[67], ticks, 68, 1, true, {kinds, 64}) || p.blends().size() != 32 ||
        p.blends().front() != 7 || p.blends().back() != 131 || p.hot != 63) failures++;
    if (!p.decode(0, ticks[69], ticks, 70, 1, true, kinds) || !p.blends().empty() ||
        p.groups != 33 || p.hot != 65 || p.hotTicks != 135 || p.run[6] != 2343) failures++;

    DrawItem draws[3] = {};
    for (auto &d : draws) {
        d.pipeline = 7;
        d.backing = 42;
    }
    const BlendBindings same(draws);
    draws[1].pipeline = 9;
    draws[1].backing = 77;
    const BlendBindings mixed(draws);
    draws[1].pipeline = 7;
    draws[1].backing = 0;
    const BlendBindings unknown(draws);
    const BlendBindings missing(std::span<const DrawItem>{});
    if (same.pipeline != 7 || same.backed != 3 || same.maxBacking != 42 ||
        mixed.pipeline || mixed.backed != 3 || mixed.maxBacking != 77 ||
        unknown.pipeline != 7 || unknown.backed != 2 || unknown.maxBacking != 42 ||
        missing.pipeline || missing.backed || missing.maxBacking) failures++;
}

void frameImports() {
    FrameImports a;
    a.add(0, 40, false);
    a.add(10, 80, true);
    if (a.count || a.newest || a.bytes || a.serialXor) failures++;
    a.add(1, 10, false);
    a.add(9, 90, false);
    a.add(2, 20, false);
    if (a.count != 3 || a.newest != 9 || a.bytes != 90 || a.serialXor != 10) failures++;
    FrameImports b;
    b.add(4, 40, false);
    b.add(7, 70, false);
    b.add(9, 90, false);
    if (a.count != b.count || a.newest != b.newest || a.bytes != b.bytes || a.serialXor != b.serialXor) failures++;
}

void sampledScissors() {
    struct Rect {
        struct { uint32_t x, y; } offset;
        struct { uint32_t width, height; } extent;
    };
    const Rect corners[] = {{{0, 0}, {1, 1}}, {{15, 15}, {1, 1}}, {{0, 0}, {0, 16}}};
    ScissorCoverage a, b;
    a.draw(corners, 3, 16, 16);
    if (a.cells != (uint64_t(1) << 63 | 1) || a.fullDraws) failures++;
    const Rect boundary = {{1, 0}, {1, 1}};
    b.draw(&boundary, 1, 9, 8);
    if (b.cells != 3) failures++;
    b.draw(&boundary, 1, 0, 0);
    if (b.cells != 3) failures++;
    b = {};
    const Rect middle = {{2, 2}, {2, 2}};
    b.draw(&middle, 1, 16, 16);
    a.merge(b);
    if (a.cells != (uint64_t(1) << 63 | uint64_t(1) << 9 | 1) || a.fullDraws) failures++;
    const Rect halves[] = {{{0, 0}, {8, 16}}, {{8, 0}, {8, 16}}};
    b = {};
    b.draw(halves, 2, 16, 16);
    if (b.cells != UINT64_MAX || b.fullDraws) failures++;
    const Rect full[] = {{{0, 0}, {16, 16}}, {{0, 0}, {16, 16}}};
    b.draw(full, 2, 16, 16);
    a.merge(b);
    if (a.cells != UINT64_MAX || a.fullDraws != 1) failures++;
}

void sampledStores() {
    FragmentBindings bindings;
    bindings.add(0, true, true, false, false, false);
    bindings.add(2, true, false, true, true, false);
    bindings.add(4, false, false, false, false, true);
    if (bindings.prior != 6 || bindings.sources != (4 | 16 | 8 | 64 | 128 | 256)) failures++;

    Memory a, b;
    FrameStores history;
    history.record(0, nullptr, &a);                    // resolve from a transient color target
    if (history.prior(&a) != 1 || history.prior(&b)) failures++;
    history.record(3, &a, &b);                         // stages 1 and 2 were not render passes
    history.record(3, &a, nullptr);
    if (history.prior(&a) != 9 || history.prior(&b) != 8) failures++;
    history.record(63, &b, nullptr);
    history.record(64, &b, &a);
    history.record(65, &a, nullptr);
    if (history.prior(&b) != (uint64_t(1) << 63 | 8) || history.prior(&a) != 9) failures++;
    if (FrameStores::stageBit(64) || FrameStores::stageBit(65) || FrameStores().prior(&a)) failures++;
}

void sampledDrawMix() {
    struct Rect {
        struct { uint32_t x, y; } offset;
        struct { uint32_t width, height; } extent;
    };
    const Rect views[] = {{{0, 0}, {8, 8}}, {{0, 0}, {8, 8}}, {{0, 1}, {3, 2}}, {{0, 0}, {0, 8}}};
    ScissorCoverage a, b;
    a.draw(views, 4, 8, 8, true, false, true);
    if (a.pixels != 134 || a.fetchPixels != 134 || a.texturePixels != 134 || a.blendPixels ||
        a.fullDraws != 1 || a.fullFetch != 1 || a.fullBlend || a.fullTexture != 1) failures++;
    a.draw(views + 2, 1, 8, 8, false, true, false);     // grid already full
    b.draw(views, 1, 8, 8, true, true, false);
    b.draw(views, 1, 8, 8, false, false, true);
    b.draw(views + 3, 1, 8, 8, true, true, true);
    a.merge(b);
    if (a.pixels != 268 || a.fetchPixels != 198 || a.blendPixels != 70 || a.texturePixels != 198 ||
        a.fullDraws != 3 || a.fullFetch != 2 || a.fullBlend != 1 || a.fullTexture != 2) failures++;
    const Rect wide = {{0, 0}, {65536, 65536}};
    b = {};
    b.draw(&wide, 1, 65536, 65536, false, false, false);
    if (b.pixels != (uint64_t(1) << 32) || b.fullDraws != 1 || b.fullTexture || b.texturePixels) failures++;

    Memory x, y, z;
    FrameStores stores;
    stores.record(0, &x, nullptr);
    stores.record(1, &z, nullptr);
    stores.record(2, &y, nullptr);
    FragmentSources left{stores.prior(&x), stores.prior(&y)};
    FragmentSources right{stores.prior(&y), stores.prior(&z)};
    left.merge(right);
    if (left.textureFrom != 5 || left.declaredFrom != 6) failures++;
}

}  // namespace

int main() {
    renderPhases();
    blendDetails();
    frameImports();
    sampledScissors();
    sampledStores();
    sampledDrawMix();
    readsAfterWrites();
    eachReaderHasItsOwnTime();
    aWriteSettlesWhatWasBeforeIt();
    dispatchesOnOneBuffer();
    oneBarrierForMany();
    withinAScope();
    untrackedMemory();
    whatWasAccessed();
    manyResourcesAndTwoThreads();
    whatAPassGathered();
    tablesOfBothKinds();
    return failures != 0;
}
