// One-run observation of the native libdrm_nouveau BO allocation/ref/free boundary.
// Diagnostic only: no driver call is executed while holding g_mutex.
#include "lsw_bo_check.h"
#include <switch.h>
extern "C" {
#include <nouveau.h>
void _start();
void lsw_log_path(char* out, size_t capacity, const char* name);
int lsw_bo_check_allocator_observed() __attribute__((weak));
int __real_nouveau_bo_new(nouveau_device*, uint32_t, uint32_t, uint64_t, nouveau_bo_config*, nouveau_bo**);
int __real_nouveau_bo_name_ref(nouveau_device*, uint32_t, nouveau_bo**);
void __real_nouveau_bo_ref(nouveau_bo*, nouveau_bo**);
int __real_nouveau_bo_map(nouveau_bo*, uint32_t, nouveau_client*);
int __real_nouveau_bo_wait(nouveau_bo*, uint32_t, nouveau_client*);
}
#include <cstdio>
#include <cstdlib>
#include <cstddef>
#include <mutex>
#include <unordered_map>
#include <vector>
#include <algorithm>
#include <atomic>

namespace {
using namespace lsw_bo_check;
Ledger g_ledger;
std::mutex g_mutex;
thread_local bool g_inside = false;
std::atomic<bool> g_armed{false};
uint64_t g_run = 0; // set before publishing g_armed / starting graphics workers
// Exact installed v1.0.1 ABI: public BO 80 bytes, private atomic refcnt at +80.
// Qualified against the actual linked nouveau_bo_ref instructions, not just a header.
static_assert(sizeof(nouveau_bo) == 80 && offsetof(nouveau_bo, offset) == 32);
View Read(uintptr_t p) {
    const auto* b = reinterpret_cast<const nouveau_bo*>(p);
    return {reinterpret_cast<uintptr_t>(b->device), b->size, b->offset, b->handle,
            __atomic_load_n(reinterpret_cast<const int32_t*>(p + sizeof(nouveau_bo)), __ATOMIC_ACQUIRE)};
}
Context Here(uintptr_t caller, uintptr_t peer = 0) { return {caller, peer, threadGetCurHandle()}; }
struct Inside { Inside() { g_inside = true; } ~Inside() { g_inside = false; } };
bool Incomplete(Error e) { return e == Error::Unknown || e == Error::Capacity; }
const char* ErrorName(Error e) {
    static const char* names[] = {"none", "unknown-BO-coverage", "table-capacity", "retired-or-reused-storage",
        "immutable-fields-changed", "invalid-reference-count", "free-with-live-references", "live-storage-reallocated",
        "double-free", "BO-storage-realloc"};
    return names[unsigned(e)];
}
void Print(FILE* f, const uintptr_t* candidates = nullptr, size_t count = 0) { // caller owns g_mutex
    const Problem& p = g_ledger.problem;
    const uintptr_t base = reinterpret_cast<uintptr_t>(&_start);
    std::fprintf(f, "[BOCHECK] run=%016llX\n", (unsigned long long)g_run);
    std::fprintf(f, "[BOCHECK] status=%s reason=%s object=%p generation=%llu used=%zu live=%zu events=%llu metadata=%zu\n",
        p.error == Error::None ? "no-violation-observed" : Incomplete(p.error) ? "incomplete" : "violation",
        ErrorName(p.error), reinterpret_cast<void*>(p.object), (unsigned long long)p.record.generation,
        g_ledger.used, g_ledger.live, (unsigned long long)g_ledger.sequence, sizeof(g_ledger));
    std::fprintf(f, "[BOCHECK] expected device=%p handle=%X size=%llu offset=%llX create=+%llX thread=%llX free=+%llX thread=%llX\n",
        reinterpret_cast<void*>(p.record.original.device), p.record.original.handle,
        (unsigned long long)p.record.original.size, (unsigned long long)p.record.original.offset,
        (unsigned long long)(p.record.created.caller ? p.record.created.caller - base : 0),
        (unsigned long long)p.record.created.thread,
        (unsigned long long)(p.record.freed.caller ? p.record.freed.caller - base : 0), (unsigned long long)p.record.freed.thread);
    // A raw driver exception may precede our next hook. Match all saved GPRs to
    // known identities without dereferencing any fault-time pointer or guessing
    // which register contains a BO in this particular build.
    for (size_t i = 0; i < count; ++i) {
        const size_t at = g_ledger.Find(candidates[i]);
        if (at == Ledger::kSlots) continue;
        const Record& r = g_ledger.records[at];
        std::fprintf(f, "[BOCHECK] register=%zu bo=%p gen=%llu state=%u expected_device=%p handle=%X size=%llu offset=%llX create=+%llX thread=%llX free=+%llX thread=%llX\n",
            i, reinterpret_cast<void*>(candidates[i]), (unsigned long long)r.generation, unsigned(r.state),
            reinterpret_cast<void*>(r.original.device), r.original.handle, (unsigned long long)r.original.size,
            (unsigned long long)r.original.offset, (unsigned long long)(r.created.caller ? r.created.caller-base : 0),
            (unsigned long long)r.created.thread, (unsigned long long)(r.freed.caller ? r.freed.caller-base : 0),
            (unsigned long long)r.freed.thread);
    }
    const uint64_t first = g_ledger.sequence > Ledger::kHistory ? g_ledger.sequence - Ledger::kHistory + 1 : 1;
    for (uint64_t n = first; n <= g_ledger.sequence; ++n) {
        const lsw_bo_check::Event& e = g_ledger.history[(n - 1) % Ledger::kHistory];
        std::fprintf(f, "[BOCHECK] event=%llu op=%u bo=%p gen=%llu thread=%llX caller=+%llX peer=%p dev=%p refs=%d handle=%X size=%llu offset=%llX\n",
            (unsigned long long)e.sequence, unsigned(e.op), reinterpret_cast<void*>(e.object), (unsigned long long)e.generation,
            (unsigned long long)e.context.thread, (unsigned long long)(e.context.caller ? e.context.caller - base : 0),
            reinterpret_cast<void*>(e.context.peer), reinterpret_cast<void*>(e.seen.device), e.seen.refs, e.seen.handle,
            (unsigned long long)e.seen.size, (unsigned long long)e.seen.offset);
    }
    std::fprintf(f, "[BOCHECK] limits: boundary observations; internal submission increments not journaled; reused pointer alone does not identify its owner's generation; no pixel/performance validity claim\n");
}
FILE* OpenReport() {
    char path[96];
    lsw_log_path(path, sizeof path, "bocheck.log");
    return std::fopen(path, "w");
}
template<class F> void Observe(F fn) {
    if (g_inside || !g_ledger.enabled.load(std::memory_order_acquire)) return;
    Inside inside;
    Error error;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!g_ledger.enabled.load(std::memory_order_relaxed)) return;
        fn();
        error = g_ledger.problem.error;
    }
    if (error == Error::None) return;
    // enabled is now false. No driver continuation for a known violation; missing
    // coverage disables observation explicitly and leaves baseline behavior intact.
    std::printf("[BOCHECK] %s: %s; details in bocheck.log\n", Incomplete(error) ? "INCOMPLETE" : "STOP", ErrorName(error));
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (FILE* f = OpenReport()) { Print(f); std::fclose(f); }
        else std::printf("[BOCHECK] report file could not be opened\n");
    }
    std::fflush(stdout);
    if (!Incomplete(error)) std::abort();
}
void Access(nouveau_bo* bo, Op op, uintptr_t caller, uintptr_t peer = 0) {
    Observe([&] { g_ledger.Access(reinterpret_cast<uintptr_t>(bo), op, Here(caller, peer), Read); });
}
} // namespace

extern "C" void lsw_bo_check_init(uint64_t run) {
    FILE* f = std::fopen("bocheck_once", "rb");
    if (!f) return;
    std::fclose(f);
    if (std::remove("bocheck_once") != 0) { std::printf("[BOCHECK] INCOMPLETE: marker could not be consumed; off\n"); return; }
    if (!lsw_bo_check_allocator_observed || lsw_bo_check_allocator_observed() != 1) {
        std::printf("[BOCHECK] INCOMPLETE: allocator hooks unavailable; off\n"); return;
    }
    g_run = run;
    g_armed.store(true, std::memory_order_release);
    g_ledger.enabled.store(true, std::memory_order_release);
    std::printf("[BOCHECK] run=%016llX one-run native BO observation armed: %zu addresses/%zu events/%zu bytes; not a performance run\n",
        (unsigned long long)g_run, Ledger::kSlots, Ledger::kHistory, sizeof(g_ledger));
    // Persist identity before graphics starts. A HOME/process close need not
    // reach main's finish hook; an absent final report is not checker coverage.
    Inside inside;
    if (FILE* report = OpenReport()) {
        std::fprintf(report, "[BOCHECK] phase=armed; graphics coverage not yet observed; periodic coverage is in stdout.log; final shutdown not certified\n");
        Print(report);
        std::fclose(report);
    } else std::printf("[BOCHECK] initial report file could not be opened; periodic coverage will use stdout.log\n");
}
extern "C" void lsw_bo_check_progress(uint64_t swaps) {
    if (!g_armed.load(std::memory_order_acquire) || g_inside) return;
    Inside inside;
    if (!g_mutex.try_lock()) {
        std::printf("[BOCHECK] run=%016llX phase=running swaps=%llu coverage=busy; no sample\n",
            (unsigned long long)g_run, (unsigned long long)swaps);
        return;
    }
    const auto used = g_ledger.used, live = g_ledger.live;
    const auto events = g_ledger.sequence;
    const auto error = g_ledger.problem.error;
    const bool enabled = g_ledger.enabled.load(std::memory_order_relaxed);
    g_mutex.unlock();
    // Reuse the existing flushed render log; never do file I/O under the
    // observation mutex or dump the full event ring at a periodic boundary.
    std::printf("[BOCHECK] run=%016llX phase=running swaps=%llu enabled=%u used=%zu live=%zu events=%llu reason=%s; final shutdown not certified\n",
        (unsigned long long)g_run, (unsigned long long)swaps, unsigned(enabled),
        used, live, (unsigned long long)events, ErrorName(error));
}
extern "C" void lsw_bo_check_allocated(void* p, uintptr_t caller) {
    if (g_inside || !g_ledger.enabled.load(std::memory_order_acquire) || !g_ledger.MayContain(reinterpret_cast<uintptr_t>(p))) return;
    Observe([&] { g_ledger.Allocated(reinterpret_cast<uintptr_t>(p), Here(caller)); });
}
extern "C" void lsw_bo_check_before_free(void* p, uintptr_t caller) {
    if (g_inside || !g_ledger.enabled.load(std::memory_order_acquire) || !g_ledger.MayContain(reinterpret_cast<uintptr_t>(p))) return;
    Observe([&] { g_ledger.Free(reinterpret_cast<uintptr_t>(p), Here(caller), Read); });
}
extern "C" void lsw_bo_check_before_realloc(void* p, uintptr_t caller) {
    if (g_inside || !g_ledger.enabled.load(std::memory_order_acquire) || !g_ledger.MayContain(reinterpret_cast<uintptr_t>(p))) return;
    Observe([&] { g_ledger.Reallocating(reinterpret_cast<uintptr_t>(p), Here(caller)); });
}
extern "C" void lsw_bo_check_dump(FILE* f, const uintptr_t* candidates, size_t count) {
    if (!g_armed.load(std::memory_order_acquire) || !f || g_inside) return;
    Inside inside;
    if (!g_mutex.try_lock()) { std::fprintf(f, "[BOCHECK] history unavailable: observation in progress\n"); return; }
    Print(f, candidates, count);
    g_mutex.unlock();
}
extern "C" void lsw_bo_check_finish() {
    if (!g_armed.load(std::memory_order_acquire)) return;
    if (FILE* f = OpenReport()) { lsw_bo_check_dump(f, nullptr, 0); std::fclose(f); }
}
extern "C" volatile int lsw_nvc0_rt_compress;   // mesa_compress_edits.py
extern "C" uint32_t lsw_heap_free_mb();          // platform_switch.cpp
extern "C" int lsw_glthread_call(void (*fn)(void*), void* arg);   // mesa_glthread_edits.py: fn on Mesa's GL thread, in order

// ---- log78: a pool of freed texture storage ----
// Run 79: every new texture's storage was a new buffer object, and on the Switch nouveau_bo_new is a memalign, a memset and two
// calls to the GPU service (nvMapCreate, nvAddressSpaceMap); the render thread spent about 0.6 s of the session there
// (nvc0_miptree_create), the biggest share of a small texture's cost. Freed block-linear buffers (textures and render targets: a
// memory kind other than pitch) of up to 4 MB are now kept, up to 32 MB, and handed to the next request with the same size,
// alignment, flags, kind and tile mode. log79: in any domain. libdrm on the Switch reports no VRAM, so Mesa puts textures in GART;
// run 80's VRAM-only filter matched nothing. Not kept while the heap has less than 256 MB free. Release waits for the buffer's fence first, as libdrm's nouveau_bo_del does, so the GPU
// is done with it. The contents are not cleared: GL leaves new texture storage undefined, and every texture is uploaded whole.
// Mirrors libdrm_nouveau 1.0.1's private BO (private.h); the first buffer the pool sees checks the layout, and the pool turns itself
// off if it does not match. LSWTCS_BOPOOL=0 turns it off. Not used while the BO checker above is armed.
namespace {
struct BoPriv { nouveau_bo base; int32_t refcnt; void* map_addr; uint32_t name; uint32_t access; NvMap map; NvFence fence; };
static_assert(offsetof(BoPriv, refcnt) == 80, "libdrm_nouveau 1.0.1 layout");
struct PoolKey {
    uint64_t size; uint32_t flags, align, memtype, tile_mode;
    bool operator==(const PoolKey& o) const {
        return size == o.size && flags == o.flags && align == o.align && memtype == o.memtype && tile_mode == o.tile_mode;
    }
};
struct PoolKeyHash {
    size_t operator()(const PoolKey& k) const {
        return size_t(k.size * 1000003u) ^ (size_t(k.flags) << 1) ^ (size_t(k.align) << 7) ^ (size_t(k.memtype) << 13) ^ (size_t(k.tile_mode) << 21);
    }
};
std::mutex g_pool_mtx;
std::unordered_map<nouveau_bo*, PoolKey> g_pool_owned;   // buffers made through the pool path, live or kept
std::unordered_multimap<PoolKey, nouveau_bo*, PoolKeyHash> g_pool_free;
uint64_t g_pool_bytes = 0, g_pool_hits = 0, g_pool_misses = 0, g_pool_kept = 0, g_pool_dropped = 0;
int g_pool_state = -1;   // -1: not checked yet, 0: off, 1: on
constexpr uint64_t kPoolMaxBo = 4ull << 20, kPoolCap = 48ull << 20;   // log81: 48 MB (was 32)
constexpr uint32_t kPoolMinFreeMb = 256;
// log81: storage made ahead. Run 83 (log80): a new texture's upload was 85-95 % "waiting for Mesa's GL thread", and that wait is
// mostly the GL thread's work run on the render thread by glthread's finish: the texture's storage (nouveau_bo_new), of which 75 %
// is the GPU service calls (nvMapCreate, nvAddressSpaceMap), about 0.8 ms a texture. The pool only had storage once textures were
// evicted (run 83: first keep at Rescue_A, 7 minutes in). Now each storage kind (size, alignment, flags, memory kind, tile mode)
// remembers the most made in one replay (up to 16), over sessions (bopool.bin, gl_backend.cpp), and in light replays the GL thread
// makes one such buffer ahead (lsw_glthread_call), smallest kinds first, until the pool holds that many of each, within its 48 MB
// and while the heap has 384 MB free. log82: off by default (LSWTCS_BOPOOLFILL=1 turns it on). Run 84: 578 made ahead and 609
// reuses, but upload per new texture 2.23 ms (run 83: 1.81), the render thread's samples in nouveau_bo_new rose 356 -> 461, and
// the pool, full of made-ahead buffers, freed 1083 evicted ones it could have kept. The demand is still learned and saved.
struct Demand { uint32_t frame = 0, peak = 0; };
std::unordered_map<PoolKey, Demand, PoolKeyHash> g_pool_demand;   // under g_pool_mtx
nouveau_device* g_pool_dev = nullptr;                              // under g_pool_mtx: the device textures are made on
uint64_t g_pool_made = 0;                                          // made ahead
bool g_refill_busy = false;                                        // a refill job is queued (render thread sets, job clears)
PoolKey g_refill_key{};
constexpr uint32_t kPeakMax = 16, kRefillMinFreeMb = 384;
bool pool_wanted() {
    static const bool on = [] { const char* e = getenv("LSWTCS_BOPOOL"); return !(e && e[0] == '0'); }();
    return on && g_pool_state != 0 && !g_ledger.enabled.load(std::memory_order_relaxed);
}
bool pool_eligible(uint32_t flags, uint64_t size, const nouveau_bo_config* config) {
    return config && config->nvc0.memtype != 0 && !(flags & NOUVEAU_BO_CONTIG) && size && size <= kPoolMaxBo &&
           !(lsw_nvc0_rt_compress & 1);
}
// The layout check, on a buffer just made by libdrm: its NvMap handle is the public handle, the fence is unset, the CPU copy exists.
bool pool_layout_ok(nouveau_bo* bo) {
    const BoPriv* p = reinterpret_cast<const BoPriv*>(bo);
    return p->map.handle == bo->handle && p->fence.id == UINT32_MAX && p->map_addr &&
           (reinterpret_cast<uintptr_t>(p->map_addr) & 0xFFF) == 0;
}
void pool_release(nouveau_bo* bo, const PoolKey& k) {
    BoPriv* p = reinterpret_cast<BoPriv*>(bo);
    if (int32_t(p->fence.id) >= 0) {   // as nouveau_bo_fence_wait
        nvFenceWait(&p->fence, -1);
        p->fence.id = UINT32_MAX;
        p->fence.value = 0;
    }
    p->access = 0;
    const bool room = lsw_heap_free_mb() >= kPoolMinFreeMb;
    bool keep;
    {
        std::lock_guard<std::mutex> lk(g_pool_mtx);
        keep = room && g_pool_bytes + k.size <= kPoolCap;
        if (keep) { g_pool_free.emplace(k, bo); g_pool_bytes += k.size; ++g_pool_kept; }
        else { g_pool_owned.erase(bo); ++g_pool_dropped; }
    }
    // log80: says when the pool starts working, so a later crash log shows whether it had (run 81's crash came before any keep).
    static bool first = true;
    if (keep && first) { first = false; std::printf("[BOPOOL] first freed texture storage kept (%llu KB)\n", (unsigned long long)(k.size >> 10)); }
    if (!keep) { nouveau_bo* q = bo; __real_nouveau_bo_ref(nullptr, &q); }   // the last reference: libdrm deletes it
}
} // namespace

// [HEAPGL] (gl_backend.cpp): buffers handed out from the pool, made new, kept, too many to keep, MB kept now, made ahead.
extern "C" void lsw_bo_pool_stats(uint64_t* hits, uint64_t* misses, uint64_t* kept, uint64_t* dropped, uint64_t* bytes, int* state,
                                  uint64_t* made) {
    std::lock_guard<std::mutex> lk(g_pool_mtx);
    *hits = g_pool_hits; *misses = g_pool_misses; *kept = g_pool_kept; *dropped = g_pool_dropped; *bytes = g_pool_bytes; *state = g_pool_state;
    *made = g_pool_made;
}

// log81: the demand, saved and read by gl_backend.cpp (bopool.bin).
struct LswBoPoolDemand { uint64_t size; uint32_t flags, align, memtype, tile_mode, peak, pad; };
extern "C" size_t lsw_bo_pool_demand(LswBoPoolDemand* out, size_t max) {
    std::lock_guard<std::mutex> lk(g_pool_mtx);
    size_t n = 0;
    for (const auto& kv : g_pool_demand) {
        if (n >= max) break;
        if (!kv.second.peak) continue;
        const PoolKey& k = kv.first;
        out[n++] = {k.size, k.flags, k.align, k.memtype, k.tile_mode, kv.second.peak, 0};
    }
    return n;
}
extern "C" void lsw_bo_pool_seed(const LswBoPoolDemand* in, size_t n) {
    std::lock_guard<std::mutex> lk(g_pool_mtx);
    for (size_t i = 0; i < n; ++i) {
        if (!in[i].size || in[i].size > kPoolMaxBo || !in[i].memtype) continue;
        Demand& d = g_pool_demand[PoolKey{in[i].size, in[i].flags, in[i].align, in[i].memtype, in[i].tile_mode}];
        d.peak = std::max(d.peak, std::min(in[i].peak, kPeakMax));
    }
}
namespace {
// On Mesa's GL thread (lsw_glthread_call), in order with the GL commands: one buffer of g_refill_key, into the pool.
void refill_job(void*) {
    const PoolKey k = g_refill_key;
    nouveau_device* dev;
    { std::lock_guard<std::mutex> lk(g_pool_mtx); dev = g_pool_dev; }
    nouveau_bo* bo = nullptr;
    int rc = -1;
    if (dev) {
        nouveau_bo_config cfg{};
        cfg.nvc0.memtype = k.memtype;
        cfg.nvc0.tile_mode = k.tile_mode;
        rc = __real_nouveau_bo_new(dev, k.flags, k.align, k.size, &cfg, &bo);
    }
    bool keep = false;
    {
        std::lock_guard<std::mutex> lk(g_pool_mtx);
        if (!rc && bo) {
            keep = g_pool_bytes + k.size <= kPoolCap;
            if (keep) { g_pool_owned[bo] = k; g_pool_free.emplace(k, bo); g_pool_bytes += k.size; ++g_pool_made; }
            else g_pool_owned.erase(bo);
        }
        g_refill_busy = false;
    }
    if (!rc && bo && !keep) { nouveau_bo* q = bo; __real_nouveau_bo_ref(nullptr, &q); }
    static bool first = true;
    if (keep && first) { first = false; std::printf("[BOPOOL] first texture storage made ahead (%llu KB)\n", (unsigned long long)(k.size >> 10)); }
}
} // namespace

// Render thread, once per replay: closes the replay's demand count; in a light replay, may queue one buffer to make ahead.
extern "C" void lsw_bo_pool_frame(int light) {
    static const bool fill = [] { const char* e = getenv("LSWTCS_BOPOOLFILL"); return e && e[0] == '1'; }();
    static uint32_t tick = 0;
    bool queue = false;
    {
        std::lock_guard<std::mutex> lk(g_pool_mtx);
        for (auto& kv : g_pool_demand) {
            kv.second.peak = std::max(kv.second.peak, std::min(kv.second.frame, kPeakMax));
            kv.second.frame = 0;
        }
        if (!fill || !light || g_refill_busy || g_pool_state != 1 || !g_pool_dev || (++tick & 1)) return;
        // The kinds within the budget, smallest first; the first one short of its peak.
        std::vector<std::pair<PoolKey, uint32_t>> order;
        order.reserve(g_pool_demand.size());
        for (const auto& kv : g_pool_demand) if (kv.second.peak) order.emplace_back(kv.first, kv.second.peak);
        std::sort(order.begin(), order.end(), [](const auto& a, const auto& b) { return a.first.size < b.first.size; });
        uint64_t budget = 0;
        for (const auto& [k, peak] : order) {
            budget += k.size * peak;
            if (budget > kPoolCap) break;
            if (g_pool_free.count(k) < peak) {
                if (g_pool_bytes + k.size > kPoolCap) break;
                g_refill_key = k;
                queue = true;
                break;
            }
        }
        if (queue) g_refill_busy = true;
    }
    if (!queue) return;
    if (lsw_heap_free_mb() < kRefillMinFreeMb) {
        std::lock_guard<std::mutex> lk(g_pool_mtx);
        g_refill_busy = false;
        return;
    }
    lsw_glthread_call(refill_job, nullptr);
}

// log142: GPU submit probe (LSWTCS_GPUPROBE=1) over the first 60 s after the first submit. The title menu's slow submits (100-600 ms,
// GPU load near 0) come in handheld sessions only (none in the 3 docked sessions archived, some in 42 of 43 handheld ones) and vary
// twentyfold between launches (run 131). Two questions. Was the GPU still behind on earlier work when a slow submit began? (The
// channel's syncpoint, read just before each submit, against the previous submit's fence.) And while a submit is slow, does the GPU
// service still answer a call that only reads a syncpoint, and one that needs the GPU itself (its timer)? A thread on core 0 makes
// both calls every 10 ms. A fast syncpoint read with a slow timer read points at the GPU (power, engine); both slow at the service.
namespace gpuprobe {
// log143: each slow submit is printed once it is over (a launch closed before 60 s keeps what it had), with the GPU and memory
// clocks the probe thread read around it (clkrst, every 10 ms, beside the two calls) and this process's own slow GPU memory work
// that overlapped it: buffer creation, the last reference (the buffer's unmapping and freeing) and CPU mappings, each kept when it
// took 1 ms or more or was 4 MB or bigger. Run 132: in 9 of 9 slow submits the syncpoint read answered at once while the GPU timer
// call waited the whole stall, with the GPU 0-2 increments behind and the game at 60 frames a second just before: the GPU itself was
// unavailable. A clock change or our own map/unmap work holding the GPU are the two candidates these lines tell apart.
constexpr uint64_t kWindowNs = 60000000000ull;
constexpr uint32_t kMaxSamples = 6400, kMaxSlow = 64, kMaxOps = 4096;
constexpr uint64_t kSlowNs = 100000000;
struct Sample { uint64_t t; uint32_t sync_us, timer_us; uint16_t gpu_mhz, emc_mhz; };
struct Slow { uint64_t t0, t1; int32_t behind; uint32_t read_us, id; };
struct Op { std::atomic<uint64_t> t0{0}; uint32_t dur_us, size_kb; uint8_t kind, core; };
const char* const kOpName[] = {"create", "free", "map"};
Sample g_samples[kMaxSamples];
std::atomic<uint32_t> g_nsamples{0};
Slow g_slow[kMaxSlow];
std::atomic<uint32_t> g_nslow{0};
Op g_ops[kMaxOps];
std::atomic<uint32_t> g_nops{0};
std::atomic<uint32_t> g_id{0};
std::atomic<uint64_t> g_start{0};
std::atomic<uint64_t> g_subs{0}, g_behind{0}, g_read_ns{0}, g_read_max{0};
std::atomic<bool> g_done{false};
std::once_flag g_once;
Thread g_thread;
inline uint64_t now() { return armTicksToNs(armGetSystemTick()); }
bool on() {
    static const bool v = [] { const char* e = getenv("LSWTCS_GPUPROBE"); return e && e[0] == '1'; }();
    return v;
}
bool running() { return on() && !g_done.load(std::memory_order_relaxed) && g_start.load(std::memory_order_relaxed); }
// A GPU memory operation of this process: kept when slow or big, inside the window.
void op(uint8_t kind, uint64_t t0, uint64_t t1, uint64_t bytes) {
    if (!running()) return;
    const uint64_t dur = t1 - t0;
    if (dur < 1000000 && bytes < (4u << 20)) return;
    const uint32_t i = g_nops.fetch_add(1, std::memory_order_relaxed);
    if (i >= kMaxOps) return;
    Op& o = g_ops[i];
    o.dur_us = uint32_t(std::min<uint64_t>(dur / 1000, UINT32_MAX));
    o.size_kb = uint32_t(bytes >> 10);
    o.kind = kind;
    o.core = uint8_t(svcGetCurrentProcessorNumber());
    o.t0.store(t0, std::memory_order_release);
}
uint32_t pct(std::vector<uint32_t>& v, double p) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    return v[std::min(v.size() - 1, size_t(p * double(v.size() - 1) + 0.5))];
}
void print_slow(const Slow& w, uint32_t ns) {
    const uint64_t start = g_start.load();
    uint32_t n = 0, sync_fast = 0, timer_fast = 0, sync_max = 0, timer_max = 0;
    uint16_t gpu_lo = 0xFFFF, gpu_hi = 0, emc_lo = 0xFFFF, emc_hi = 0, gpu_before = 0, emc_before = 0;
    for (uint32_t i = 0; i < ns; ++i) {
        const Sample& s = g_samples[i];
        if (s.t < w.t0) { gpu_before = s.gpu_mhz; emc_before = s.emc_mhz; continue; }
        if (s.t > w.t1 + 30000000) break;
        if (s.gpu_mhz) { gpu_lo = std::min(gpu_lo, s.gpu_mhz); gpu_hi = std::max(gpu_hi, s.gpu_mhz); }
        if (s.emc_mhz) { emc_lo = std::min(emc_lo, s.emc_mhz); emc_hi = std::max(emc_hi, s.emc_mhz); }
        if (s.t >= w.t1) continue;
        ++n;
        if (s.sync_us < 5000) ++sync_fast;
        if (s.timer_us < 5000) ++timer_fast;
        sync_max = std::max(sync_max, s.sync_us);
        timer_max = std::max(timer_max, s.timer_us);
    }
    if (gpu_lo == 0xFFFF) gpu_lo = gpu_hi = gpu_before;
    if (emc_lo == 0xFFFF) emc_lo = emc_hi = emc_before;
    // Our GPU memory work that overlapped the stall or ended in the 50 ms before it.
    const uint32_t no = std::min(g_nops.load(std::memory_order_acquire), kMaxOps);
    uint32_t count[3] = {0, 0, 0}, straddle = 0;
    uint64_t kb = 0;
    int longest = -1;
    for (uint32_t i = 0; i < no; ++i) {
        const uint64_t t0 = g_ops[i].t0.load(std::memory_order_acquire);
        if (!t0) continue;
        const uint64_t t1 = t0 + uint64_t(g_ops[i].dur_us) * 1000;
        if (t1 + 50000000 < w.t0 || t0 > w.t1) continue;
        ++count[g_ops[i].kind];
        kb += g_ops[i].size_kb;
        if (t0 <= w.t0 && t1 >= w.t0) ++straddle;
        if (longest < 0 || g_ops[i].dur_us > g_ops[longest].dur_us) longest = int(i);
    }
    char lng[96] = "none";
    if (longest >= 0) {
        const Op& o = g_ops[longest];
        snprintf(lng, sizeof lng, "%s %u KB, %.1f ms on core %u, from %+.0f ms", kOpName[o.kind], o.size_kb, o.dur_us / 1000.0, o.core,
                 (double(int64_t(o.t0.load() - w.t0))) / 1e6);
    }
    std::printf("[GPUPROBE] slow submit at %.2f s: %.0f ms (syncpoint %u read %.2f ms before it: GPU %d behind) | probe pairs begun "
                "inside %u: syncpoint read under 5 ms %u (longest %.1f ms), GPU timer under 5 ms %u (longest %.1f ms) | clocks before "
                "gpu %u emc %u MHz, during gpu %u-%u emc %u-%u | our GPU memory work overlapping: create %u, free %u, map %u, %llu KB, "
                "%u already running at its start; longest: %s\n",
                (w.t0 - start) / 1e9, (w.t1 - w.t0) / 1e6, w.id, w.read_us / 1000.0, w.behind, n, sync_fast, sync_max / 1000.0,
                timer_fast, timer_max / 1000.0, gpu_before, emc_before, gpu_lo, gpu_hi, emc_lo, emc_hi, count[0], count[1], count[2],
                (unsigned long long)kb, straddle, lng);
    std::fflush(stdout);
}
void report() {
    const uint32_t ns = std::min(g_nsamples.load(std::memory_order_acquire), kMaxSamples);
    const uint32_t nk = std::min(g_nslow.load(std::memory_order_acquire), kMaxSlow);
    std::vector<uint32_t> sync_out, timer_out;
    for (uint32_t i = 0; i < ns; ++i) {
        const Sample& s = g_samples[i];
        const uint64_t e = s.t + (uint64_t(s.sync_us) + s.timer_us) * 1000;
        bool inside = false;
        for (uint32_t k = 0; k < nk && !inside; ++k) inside = s.t < g_slow[k].t1 && e > g_slow[k].t0;
        if (!inside) { sync_out.push_back(s.sync_us); timer_out.push_back(s.timer_us); }
    }
    const uint64_t subs = g_subs.load();
    const size_t outside = sync_out.size();
    const uint32_t s50 = pct(sync_out, 0.5), s99 = pct(sync_out, 0.99), smax = pct(sync_out, 1.0);
    const uint32_t t50 = pct(timer_out, 0.5), t99 = pct(timer_out, 0.99), tmax = pct(timer_out, 1.0);
    std::printf("[GPUPROBE] first %.0f s: %llu submits, %llu of them began with the GPU behind on earlier work; syncpoint read before each "
                "%.3f ms average, longest %.1f ms | probe pairs %u, %zu outside slow submits: syncpoint read us p50 %u p99 %u max %u, "
                "GPU timer us p50 %u p99 %u max %u | slow submits (100 ms+, read included) %u | GPU memory operations kept %u\n",
                kWindowNs / 1e9, (unsigned long long)subs, (unsigned long long)g_behind.load(),
                subs ? g_read_ns.load() / 1e6 / double(subs) : 0.0, g_read_max.load() / 1e6, ns, outside, s50, s99, smax, t50, t99, tmax, nk,
                std::min(g_nops.load(), kMaxOps));
    std::fflush(stdout);
}
}  // namespace gpuprobe
extern "C" double lsw_hw_clock_mhz(int which);   // hw_monitor.cpp: 1 GPU, 2 memory; -1 = not read
namespace gpuprobe {
void thread_main(void*) {
    const uint64_t end = g_start.load() + kWindowNs;
    uint32_t fails = 0, printed = 0;
    uint16_t gpu_prev = 0, emc_prev = 0;
    while (now() < end && fails <= 50) {
        const uint32_t id = g_id.load(std::memory_order_relaxed);
        uint32_t v = 0;
        u64 ts = 0;
        const uint64_t t0 = now();
        const Result r1 = nvioctlNvhostCtrl_SyncptRead(nvFenceGetFd(), id, &v);
        const uint64_t t1 = now();
        const Result r2 = nvGpuGetTimestamp(&ts);
        const uint64_t t2 = now();
        const double g = lsw_hw_clock_mhz(1), m = lsw_hw_clock_mhz(2);
        const uint16_t gpu = g > 0 ? uint16_t(g + 0.5) : 0, emc = m > 0 ? uint16_t(m + 0.5) : 0;
        if ((R_FAILED(r1) || R_FAILED(r2)) && fails++ == 0) {
            std::printf("[GPUPROBE] a probe call failed: syncpoint read 0x%X, GPU timer 0x%X\n", r1, r2);
            std::fflush(stdout);
        }
        if (gpu_prev && emc_prev && (gpu != gpu_prev || emc != emc_prev)) {
            std::printf("[GPUPROBE] clock change at %.2f s: gpu %u -> %u, emc %u -> %u MHz\n", (t0 - g_start.load()) / 1e9, gpu_prev, gpu,
                        emc_prev, emc);
            std::fflush(stdout);
        }
        if (gpu && emc) { gpu_prev = gpu; emc_prev = emc; }
        const uint32_t i = g_nsamples.load(std::memory_order_relaxed);
        if (i < kMaxSamples) {
            g_samples[i] = {t0, uint32_t((t1 - t0) / 1000), uint32_t((t2 - t1) / 1000), gpu, emc};
            g_nsamples.store(i + 1, std::memory_order_release);
        }
        // Slow submits that have been over for 30 ms: printed now.
        const uint32_t nk = std::min(g_nslow.load(std::memory_order_acquire), kMaxSlow);
        while (printed < nk && now() > g_slow[printed].t1 + 30000000) {
            print_slow(g_slow[printed], std::min(g_nsamples.load(std::memory_order_acquire), kMaxSamples));
            ++printed;
        }
        svcSleepThread(10000000);
    }
    g_done.store(true);
    const uint32_t nk = std::min(g_nslow.load(std::memory_order_acquire), kMaxSlow);
    for (; printed < nk; ++printed) print_slow(g_slow[printed], std::min(g_nsamples.load(std::memory_order_acquire), kMaxSamples));
    report();
}
// True while the probe runs; the first call starts it.
bool active(uint32_t id) {
    if (!on() || g_done.load(std::memory_order_relaxed)) return false;
    if (id) g_id.store(id, std::memory_order_relaxed);
    std::call_once(g_once, [] {
        g_start.store(now());
        // Core 0, above the guest threads: two short calls every 10 ms.
        const Result rc = threadCreate(&g_thread, thread_main, nullptr, nullptr, 0x8000, 0x2B, 0);
        const Result rs = R_SUCCEEDED(rc) ? threadStart(&g_thread) : rc;
        std::printf("[GPUPROBE] probe thread on core 0 for %.0f s (rc 0x%X / 0x%X)\n", kWindowNs / 1e9, rc, rs);
        std::fflush(stdout);
        if (R_FAILED(rs)) g_done.store(true);
    });
    return !g_done.load(std::memory_order_relaxed) && now() < g_start.load() + kWindowNs;
}
}  // namespace gpuprobe

// log81: GPU submits. Runs 82-83: freezes of 1.9 and 3.6 s with Mesa's GL thread blocked in nvGpuChannelKickoff (88 % of its samples)
// and the GPU load reading 0 %. Counts every submit and its time; one of 100 ms or more prints [GPUSUBMIT] with the channel's
// error notification and error info, which say whether the GPU faulted (a fault would point at a buffer freed too early).
uint64_t g_kick_n = 0, g_kick_ns = 0, g_kick_slow = 0, g_kick_max = 0;   // GL thread (one channel per pushbuf; benign races)
// Submits of 100 ms or more, for sd_pack.cpp's and sd_io.cpp's per-minute lines (from lotr360-nx source/switch/source/bo_check.cpp).
uint64_t g_kick_long = 0, g_kick_long_ns = 0;
extern "C" void lsw_gpu_kick_long_stats(uint64_t* n, uint64_t* ns) { *n = g_kick_long; *ns = g_kick_long_ns; }
extern "C" Result __real_nvGpuChannelKickoff(NvGpuChannel* c);
extern "C" Result __wrap_nvGpuChannelKickoff(NvGpuChannel* c) {
    const uint32_t entries = c ? c->num_entries : 0;
    // log142 probe: how far the GPU is behind the previous submit's fence, read just before this one.
    const bool probe = c && entries && c->fence.id != 0 && c->fence.id != UINT32_MAX && gpuprobe::active(c->fence.id);
    uint64_t p0 = 0, read_ns = 0;
    int32_t behind = 0;
    if (probe) {
        p0 = armTicksToNs(armGetSystemTick());
        uint32_t v = 0;
        if (R_SUCCEEDED(nvioctlNvhostCtrl_SyncptRead(nvFenceGetFd(), c->fence.id, &v))) behind = int32_t(c->fence.value - v);
        read_ns = armTicksToNs(armGetSystemTick()) - p0;
    }
    const uint32_t probe_id = probe ? c->fence.id : 0;
    const uint64_t t0 = armTicksToNs(armGetSystemTick());
    const Result rc = __real_nvGpuChannelKickoff(c);
    const uint64_t ns = armTicksToNs(armGetSystemTick()) - t0;
    if (probe) {
        using namespace gpuprobe;
        g_subs.fetch_add(1, std::memory_order_relaxed);
        if (behind > 0) g_behind.fetch_add(1, std::memory_order_relaxed);
        g_read_ns.fetch_add(read_ns, std::memory_order_relaxed);
        if (read_ns > g_read_max.load(std::memory_order_relaxed)) g_read_max.store(read_ns, std::memory_order_relaxed);
        if (read_ns + ns >= kSlowNs) {
            const uint32_t k = g_nslow.fetch_add(1, std::memory_order_relaxed);
            if (k < kMaxSlow) g_slow[k] = {p0, t0 + ns, behind, uint32_t(read_ns / 1000), probe_id};
        }
    }
    ++g_kick_n;
    g_kick_ns += ns;
    if (ns >= 16000000) ++g_kick_slow;
    if (ns > g_kick_max) g_kick_max = ns;
    if (ns >= 100000000) {
        ++g_kick_long;
        g_kick_long_ns += ns;
        static uint32_t logged = 0;
        if (logged++ < 50) {
            NvNotification note{};
            NvError err{};
            const Result rn = nvGpuChannelGetErrorNotification(c, &note);
            const Result re = nvGpuChannelGetErrorInfo(c, &err);
            std::printf("[GPUSUBMIT] kickoff took %.1f ms (rc 0x%X, %u entries, syncpoint %u value %u+%u) | error notification rc 0x%X "
                        "type %u info16 %u status 0x%X | error info rc 0x%X type %u info %08X %08X %08X %08X\n",
                        ns / 1e6, rc, entries, c->fence.id, c->fence.value, c->fence_incr, rn, note.info32, note.info16, note.status,
                        re, err.type, err.info[0], err.info[1], err.info[2], err.info[3]);
            std::fflush(stdout);
        }
    }
    return rc;
}
extern "C" void lsw_gpu_kick_stats(uint64_t* n, uint64_t* ns, uint64_t* slow, uint64_t* max_ns) {
    *n = g_kick_n; *ns = g_kick_ns; *slow = g_kick_slow; *max_ns = g_kick_max;
}

extern "C" int __wrap_nouveau_bo_new(nouveau_device* d, uint32_t flags, uint32_t align, uint64_t size,
                                      nouveau_bo_config* config, nouveau_bo** out) {
    const bool pooled = out && pool_wanted() && pool_eligible(flags, size, config);
    PoolKey key{};
    if (pooled) {
        key = {(size + 0xFFF) & ~uint64_t(0xFFF), flags, align < 0x1000 ? 0x1000u : align, config->nvc0.memtype, config->nvc0.tile_mode};
        nouveau_bo* got = nullptr;
        {
            std::lock_guard<std::mutex> lk(g_pool_mtx);
            ++g_pool_demand[key].frame;
            if (!g_pool_dev) g_pool_dev = d;
            auto it = g_pool_free.find(key);
            if (it != g_pool_free.end()) { got = it->second; g_pool_free.erase(it); g_pool_bytes -= key.size; ++g_pool_hits; }
            else ++g_pool_misses;
        }
        if (got) {   // still holds the one reference the pool kept
            static bool first = true;
            if (first) { first = false; std::printf("[BOPOOL] first texture storage reused (%llu KB)\n", (unsigned long long)(key.size >> 10)); }
            *out = got;
            return 0;
        }
    }
    // A render target of states Z and J: a big-page mapping, as deko3d gives compressed images. Horizon may otherwise map a compressed kind without compression.
    if ((lsw_nvc0_rt_compress & 1) && config) {
        align = 0x20000;
        size = (size + 0x1FFFF) & ~uint64_t(0x1FFFF);
        printf("[BOKIND] render target kind 0x%02X, %llu KB, aligned 128 KB\n", unsigned(config->nvc0.memtype), (unsigned long long)(size >> 10));
    }
    const uint64_t probe_t0 = gpuprobe::running() ? armTicksToNs(armGetSystemTick()) : 0;
    const int rc = __real_nouveau_bo_new(d, flags, align, size, config, out);
    if (probe_t0) gpuprobe::op(0, probe_t0, armTicksToNs(armGetSystemTick()), size);
    const auto caller = reinterpret_cast<uintptr_t>(__builtin_return_address(0));
    if (!rc && out && *out) {
        // A new buffer at an address the pool knew means libdrm freed the old one without passing here: forget it.
        bool track = false;
        {
            std::lock_guard<std::mutex> lk(g_pool_mtx);
            if (pooled && g_pool_state < 0) {
                g_pool_state = pool_layout_ok(*out) ? 1 : 0;
                std::printf("[BOPOOL] texture storage pool %s (libdrm private layout %s)\n", g_pool_state ? "on" : "OFF",
                            g_pool_state ? "as expected" : "differs");
            }
            track = pooled && g_pool_state == 1;
            if (track) g_pool_owned[*out] = key; else g_pool_owned.erase(*out);
        }
        Observe([&] { g_ledger.Created(reinterpret_cast<uintptr_t>(*out), reinterpret_cast<uintptr_t>(d), Read(reinterpret_cast<uintptr_t>(*out)), Here(caller)); });
    }
    return rc;
}
extern "C" int __wrap_nouveau_bo_name_ref(nouveau_device* d, uint32_t name, nouveau_bo** out) {
    const int rc = __real_nouveau_bo_name_ref(d, name, out);
    const auto caller = reinterpret_cast<uintptr_t>(__builtin_return_address(0));
    if (!rc && out && *out) { std::lock_guard<std::mutex> lk(g_pool_mtx); g_pool_owned.erase(*out); }   // log78 pool: not a pooled buffer
    if (!rc && out && *out) Observe([&] { g_ledger.Created(reinterpret_cast<uintptr_t>(*out), reinterpret_cast<uintptr_t>(d), Read(reinterpret_cast<uintptr_t>(*out)), Here(caller)); });
    return rc;
}
extern "C" void __wrap_nouveau_bo_ref(nouveau_bo* bo, nouveau_bo** out) {
    const auto caller = reinterpret_cast<uintptr_t>(__builtin_return_address(0));
    if (out && *out && *out != bo && g_pool_state == 1 && pool_wanted()) {   // log78 pool: the last reference of a pooled buffer
        nouveau_bo* const last = *out;
        PoolKey key{};
        bool owned;
        {
            std::lock_guard<std::mutex> lk(g_pool_mtx);
            auto it = g_pool_owned.find(last);
            owned = it != g_pool_owned.end();
            if (owned) key = it->second;
        }
        if (owned && __atomic_load_n(&reinterpret_cast<BoPriv*>(last)->refcnt, __ATOMIC_ACQUIRE) == 1) {
            nouveau_bo* taken = nullptr;
            if (bo) __real_nouveau_bo_ref(bo, &taken);   // +1 on the new one, nothing released
            *out = bo;
            pool_release(last, key);
            return;
        }
    }
    nouveau_bo* previous = nullptr;
    if (g_ledger.enabled.load(std::memory_order_acquire)) {
        previous = out ? *out : nullptr;
        Access(bo, Op::Reference, caller, reinterpret_cast<uintptr_t>(out));
        if (previous != bo) Access(previous, Op::Reference, caller, reinterpret_cast<uintptr_t>(out));
    }
    nouveau_bo* const dropped = out ? *out : nullptr;
    const bool probe_free = dropped && dropped != bo && gpuprobe::running() &&
                            __atomic_load_n(&reinterpret_cast<BoPriv*>(dropped)->refcnt, __ATOMIC_ACQUIRE) == 1;
    const uint64_t dropped_size = probe_free ? dropped->size : 0;
    const uint64_t probe_t0 = probe_free ? armTicksToNs(armGetSystemTick()) : 0;
    __real_nouveau_bo_ref(bo, out);
    if (probe_free) gpuprobe::op(1, probe_t0, armTicksToNs(armGetSystemTick()), dropped_size);
    if (bo || previous) Observe([&] { g_ledger.Note(reinterpret_cast<uintptr_t>(bo ? bo : previous), Op::ReferenceDone,
                                                  Here(caller, reinterpret_cast<uintptr_t>(out))); });
}
extern "C" int __wrap_nouveau_bo_map(nouveau_bo* bo, uint32_t access, nouveau_client* client) {
    Access(bo, Op::Map, reinterpret_cast<uintptr_t>(__builtin_return_address(0)), reinterpret_cast<uintptr_t>(client));
    if (!gpuprobe::running() || !bo) return __real_nouveau_bo_map(bo, access, client);
    const uint64_t t0 = armTicksToNs(armGetSystemTick());
    const int rc = __real_nouveau_bo_map(bo, access, client);
    gpuprobe::op(2, t0, armTicksToNs(armGetSystemTick()), bo->size);
    return rc;
}
extern "C" int __wrap_nouveau_bo_wait(nouveau_bo* bo, uint32_t access, nouveau_client* client) {
    Access(bo, Op::Wait, reinterpret_cast<uintptr_t>(__builtin_return_address(0)), reinterpret_cast<uintptr_t>(client));
    return __real_nouveau_bo_wait(bo, access, client);
}
