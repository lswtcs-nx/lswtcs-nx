// Copied from lotr360-nx source/switch/source/sd_io.cpp (LOTR builds 272-274) on 10 December 2026; LOTR's comments kept.
// In TCS: LSWTCS_SDIO (census, off), LSWTCS_NVC0BUF (256 KB buffer for lsw_nvc0.bin, on from log147), LSWTCS_WRITEBATCH (our small
// writes batched, on from log145 (run 134); LSWTCS_WRITEAB=1 = A/B by minute). TCS's own evidence: slow GPU submits in 42 of 43 archived handheld
// sessions (run 131), the title menu's stall left as a known issue (run 133).
// Build 272: a census of the SD card traffic, per thread and minute (LSWTCS_SDIO=1, off by default).
//
// Why: console 270p. With the shader caches packed, the stuck GPU submits outside loads went from 3.6 to 0.02 s a minute; what
// is left sits in loads and the boot, and our other writes (order.bin, levels.bin, bopool.bin as a temp file and a rename; the
// logs; hwprof; lsw_nvc0.bin) were never counted. TCS's run131 found the boot's reads alone do not cause the stall. This counts
// every file-system call the process makes, from any library, at libnx's own functions (link wraps: -Wl,--wrap=fsFileRead, ...),
// so nothing escapes: newlib's stdio, Mesa's cache, the guest's file layer, the logs.
//
// [SDIO] minute N (a to b s) | stuck submits n (ms) | <thread>: r calls/MB/ms w calls/MB/ms (longest) c creates m renames
// d deletes o opens/ms f flushes/ms; ...   Threads by their hw_profiler name ("other" before a thread registers).
#include <switch.h>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

extern "C" const char* lsw_prof_name_current();   // hw_profiler.cpp
extern "C" void lsw_gpu_kick_long_stats(uint64_t* n, uint64_t* ns) __attribute__((weak));   // bo_check.cpp

namespace {
inline uint64_t now_ns() { return armTicksToNs(armGetSystemTick()); }
// Set once env.txt is applied (platform_switch.cpp calls lsw_sdio_env_ready): run 512's first form cached "off" on the read of
// env.txt itself, the first file call of all.
std::atomic<bool> g_on{false};
inline bool sdio_on() { return g_on.load(std::memory_order_relaxed); }
// Build 273: our own small writes batched (console 272p: the log writer spent 25-35 s a minute in ~1,000 writes of ~1 KB, with
// single writes of up to 7.2 s; bg_files 15-22 s in ~1,500-2,000 writes, 26-42 temp+delete+rename a minute, for order.bin and
// levels.bin; a 10 s stuck submit in play in the same minute as the 7.2 s log write). LSWTCS_WRITEBATCH=1: always batched.
// LSWTCS_WRITEAB=1: in-session A/B by [SDIO] minute, A (even minutes, from 0) batched, B as before; tools/sdio_report.py.
// Batched: log_async.cpp writes when a ring is a quarter full, every 10 s, or at once when the game is left (HOME);
// gl_backend.cpp saves order.bin and levels.bin once a minute, at a level change and on HOME, each in one write.
std::atomic<int> g_batch_mode{0};   // 0 off, 1 always, 2 A/B
std::atomic<bool> g_batched_now{false}, g_away{false};
std::atomic<bool> g_nvc0buf{false};   // LSWTCS_NVC0BUF, set with g_on (a static read in fopen would cache env.txt's own open)

struct Slot {
    char name[24];
    std::atomic<uint64_t> rd_n{0}, rd_b{0}, rd_ns{0}, wr_n{0}, wr_b{0}, wr_ns{0}, wr_max{0};
    std::atomic<uint64_t> cr_n{0}, rn_n{0}, dl_n{0}, meta_ns{0}, op_n{0}, op_ns{0}, fl_n{0}, fl_ns{0};
};
constexpr int kSlots = 40;
Slot g_slots[kSlots];
std::atomic<int> g_nslots{0};
std::mutex g_mx;
thread_local int t_slot = -1;

Slot& slot_by_name(const char* name) {
    const int n = g_nslots.load(std::memory_order_acquire);
    for (int i = 0; i < n; ++i) if (!strcmp(g_slots[i].name, name)) return g_slots[i];
    std::lock_guard<std::mutex> lk(g_mx);
    const int m = g_nslots.load(std::memory_order_relaxed);
    for (int i = n; i < m; ++i) if (!strcmp(g_slots[i].name, name)) return g_slots[i];
    if (m >= kSlots) return g_slots[kSlots - 1];
    snprintf(g_slots[m].name, sizeof g_slots[m].name, "%s", name);
    g_nslots.store(m + 1, std::memory_order_release);
    return g_slots[m];
}
Slot& me() {
    if (t_slot >= 0) return g_slots[t_slot];
    const char* n = lsw_prof_name_current();
    Slot& s = slot_by_name(n ? n : "other");
    if (n) t_slot = int(&s - g_slots);   // "other" is not kept: the thread may register later
    return s;
}
void note_max(std::atomic<uint64_t>& m, uint64_t v) {
    uint64_t l = m.load(std::memory_order_relaxed);
    while (v > l && !m.compare_exchange_weak(l, v)) {}
}
}  // namespace

extern "C" {
Result __real_fsFileRead(FsFile* f, s64 off, void* buf, u64 size, u32 option, u64* got);
Result __real_fsFileWrite(FsFile* f, s64 off, const void* buf, u64 size, u32 option);
Result __real_fsFileFlush(FsFile* f);
Result __real_fsFsCreateFile(FsFileSystem* fs, const char* path, s64 size, u32 option);
Result __real_fsFsRenameFile(FsFileSystem* fs, const char* cur, const char* to);
Result __real_fsFsDeleteFile(FsFileSystem* fs, const char* path);
Result __real_fsFsOpenFile(FsFileSystem* fs, const char* path, u32 mode, FsFile* out);

Result __wrap_fsFileRead(FsFile* f, s64 off, void* buf, u64 size, u32 option, u64* got) {
    if (!sdio_on()) return __real_fsFileRead(f, off, buf, size, option, got);
    const uint64_t t0 = now_ns();
    const Result rc = __real_fsFileRead(f, off, buf, size, option, got);
    Slot& s = me();
    ++s.rd_n; s.rd_b += got ? *got : 0; s.rd_ns += now_ns() - t0;
    return rc;
}
Result __wrap_fsFileWrite(FsFile* f, s64 off, const void* buf, u64 size, u32 option) {
    if (!sdio_on()) return __real_fsFileWrite(f, off, buf, size, option);
    const uint64_t t0 = now_ns();
    const Result rc = __real_fsFileWrite(f, off, buf, size, option);
    const uint64_t d = now_ns() - t0;
    Slot& s = me();
    ++s.wr_n; s.wr_b += size; s.wr_ns += d; note_max(s.wr_max, d);
    return rc;
}
Result __wrap_fsFileFlush(FsFile* f) {
    if (!sdio_on()) return __real_fsFileFlush(f);
    const uint64_t t0 = now_ns();
    const Result rc = __real_fsFileFlush(f);
    Slot& s = me();
    ++s.fl_n; s.fl_ns += now_ns() - t0;
    return rc;
}
Result __wrap_fsFsCreateFile(FsFileSystem* fs, const char* path, s64 size, u32 option) {
    if (!sdio_on()) return __real_fsFsCreateFile(fs, path, size, option);
    const uint64_t t0 = now_ns();
    const Result rc = __real_fsFsCreateFile(fs, path, size, option);
    Slot& s = me();
    ++s.cr_n; s.meta_ns += now_ns() - t0;
    return rc;
}
Result __wrap_fsFsRenameFile(FsFileSystem* fs, const char* cur, const char* to) {
    if (!sdio_on()) return __real_fsFsRenameFile(fs, cur, to);
    const uint64_t t0 = now_ns();
    const Result rc = __real_fsFsRenameFile(fs, cur, to);
    Slot& s = me();
    ++s.rn_n; s.meta_ns += now_ns() - t0;
    return rc;
}
Result __wrap_fsFsDeleteFile(FsFileSystem* fs, const char* path) {
    if (!sdio_on()) return __real_fsFsDeleteFile(fs, path);
    const uint64_t t0 = now_ns();
    const Result rc = __real_fsFsDeleteFile(fs, path);
    Slot& s = me();
    ++s.dl_n; s.meta_ns += now_ns() - t0;
    return rc;
}
Result __wrap_fsFsOpenFile(FsFileSystem* fs, const char* path, u32 mode, FsFile* out) {
    if (!sdio_on()) return __real_fsFsOpenFile(fs, path, mode, out);
    const uint64_t t0 = now_ns();
    const Result rc = __real_fsFsOpenFile(fs, path, mode, out);
    Slot& s = me();
    ++s.op_n; s.op_ns += now_ns() - t0;
    return rc;
}

// LSWTCS_NVC0BUF (build 272; on by default from 273, =0 turns it off): Mesa's nvc0 translation file (our Mesa edit,
// source/switch/mesa/mesa_nvc0disk_edits.py) is read at boot through stdio with newlib's 1 KB buffer: run 514's [SDIO] gave the
// render thread ~4,300 reads for 8 MB in minute 0; 269p's console load took 3.0 s for 14 MB. A 256 KB buffer for that file only,
// without rebuilding Mesa (its libraries live in the TCS checkout). The [NVC0DISK] line's own "in N ms" measures it.
FILE* __real_fopen(const char* path, const char* mode);
FILE* __wrap_fopen(const char* path, const char* mode) {
    FILE* f = __real_fopen(path, mode);
    if (f && g_nvc0buf.load(std::memory_order_relaxed) && mode && mode[0] == 'r' && !strchr(mode, '+')) {
        const size_t n = strlen(path);
        if (n >= 12 && !strcmp(path + n - 12, "lsw_nvc0.bin")) setvbuf(f, nullptr, _IOFBF, 256 << 10);
    }
    return f;
}

// A thread hw_profiler does not sample (it ends: a stale handle there) still gets a name here (the boot's program reader).
void lsw_sdio_name_thread(const char* name) { t_slot = int(&slot_by_name(name) - g_slots); }

void lsw_sdio_env_ready() {
    const char* e = getenv("LSWTCS_SDIO");
    g_on.store(e && e[0] == '1', std::memory_order_relaxed);
    const char* b = getenv("LSWTCS_NVC0BUF");
    // TCS: on from log147 (run 136: lsw_nvc0.bin loaded at 0.040-0.043 ms/KB, against 0.18-0.22 in 15 launches of runs 129-133).
    g_nvc0buf.store(!b || b[0] != '0', std::memory_order_relaxed);   // LSWTCS_NVC0BUF=0: no buffer
    const char* wb = getenv("LSWTCS_WRITEBATCH");
    const char* wa = getenv("LSWTCS_WRITEAB");
    // Build 274: batched by default (console 273p, A/B by minute: hitch time 1.4 against 13.7 s a minute, 90 % +4.5 .. +20.2;
    // card write time 3.6 against 70.6 s). LSWTCS_WRITEBATCH=0 turns it off; LSWTCS_WRITEAB=1 keeps the A/B.
    // TCS: on by default from log145 (run 134, handheld, by minute: the log writer's card time 0.40-0.49 s a batched minute
    // against 4.5-7.4 s a minute as before, 4 of 4 pairs; hitch time per pair not shown). LSWTCS_WRITEBATCH=0 turns it off.
    const int mode = (wa && wa[0] == '1') ? 2 : (wb && wb[0] == '0') ? 0 : 1;
    g_batch_mode.store(mode, std::memory_order_relaxed);
    g_batched_now.store(mode != 0, std::memory_order_relaxed);
    if (mode) printf("[WRITEBATCH] %s (LSWTCS_%s)\n", mode == 2 ? "A/B by minute: A batched (even minutes), B as before" : "on: our small writes batched (default; LSWTCS_WRITEBATCH=0 for off)",
                     mode == 2 ? "WRITEAB" : "WRITEBATCH");
}

// Render thread, once a frame (beside lsw_pack_tick): a line a minute; minute 0 starts at the first frame.
bool lsw_writes_batched() { return g_batched_now.load(std::memory_order_relaxed); }
bool lsw_app_away() { return g_away.load(std::memory_order_relaxed); }

void lsw_sdio_tick() {
    const int mode = g_batch_mode.load(std::memory_order_relaxed);
    if (mode) g_away.store(appletGetFocusState() != AppletFocusState_InFocus, std::memory_order_relaxed);
    if (!sdio_on() && mode != 2) return;
    static uint64_t t_start = 0, t0 = 0, n0 = 0, ns0 = 0;
    static unsigned minute = 0;
    const uint64_t now = now_ns();
    if (!t_start) {
        t_start = t0 = now;
        if (lsw_gpu_kick_long_stats) lsw_gpu_kick_long_stats(&n0, &ns0);
        printf("[SDIO] on: card calls per thread and minute (LSWTCS_SDIO)\n");
        fflush(stdout);
        return;
    }
    if (now - t0 < 60000000000ull) return;
    uint64_t n = 0, ns = 0;
    if (lsw_gpu_kick_long_stats) lsw_gpu_kick_long_stats(&n, &ns);
    char line[4096];
    int k = snprintf(line, sizeof line, "[SDIO] minute %u (%.0f to %.0f s) | stuck submits %llu (%.0f ms)", minute, (t0 - t_start) / 1e9,
                     (now - t_start) / 1e9, (unsigned long long)(n - n0), (ns - ns0) / 1e6);
    if (mode == 2) k += snprintf(line + k, sizeof line - k, " | phase %s", g_batched_now.load() ? "A batched" : "B as before");
    else if (mode == 1) k += snprintf(line + k, sizeof line - k, " | writes batched");
    const int count = g_nslots.load(std::memory_order_acquire);
    for (int i = 0; i < count && k < int(sizeof line) - 200; ++i) {
        Slot& s = g_slots[i];
        const uint64_t rd_n = s.rd_n.exchange(0), rd_b = s.rd_b.exchange(0), rd_ns = s.rd_ns.exchange(0);
        const uint64_t wr_n = s.wr_n.exchange(0), wr_b = s.wr_b.exchange(0), wr_ns = s.wr_ns.exchange(0), wr_max = s.wr_max.exchange(0);
        const uint64_t cr = s.cr_n.exchange(0), rn = s.rn_n.exchange(0), dl = s.dl_n.exchange(0), meta = s.meta_ns.exchange(0);
        const uint64_t op = s.op_n.exchange(0), op_ns = s.op_ns.exchange(0), fl = s.fl_n.exchange(0), fl_ns = s.fl_ns.exchange(0);
        if (!rd_n && !wr_n && !cr && !rn && !dl && !op && !fl) continue;
        k += snprintf(line + k, sizeof line - k, " | %s: r %llu/%.1fMB/%.0fms w %llu/%.2fMB/%.0fms(max %.0f) c%llu m%llu d%llu/%.0fms o%llu/%.0fms f%llu/%.0fms",
                      s.name, (unsigned long long)rd_n, rd_b / 1048576.0, rd_ns / 1e6, (unsigned long long)wr_n, wr_b / 1048576.0, wr_ns / 1e6,
                      wr_max / 1e6, (unsigned long long)cr, (unsigned long long)rn, (unsigned long long)dl, meta / 1e6,
                      (unsigned long long)op, op_ns / 1e6, (unsigned long long)fl, fl_ns / 1e6);
    }
    printf("%s\n", line);
    fflush(stdout);
    ++minute;
    if (mode == 2) g_batched_now.store(minute % 2 == 0, std::memory_order_relaxed);
    t0 = now; n0 = n; ns0 = ns;
}
}  // extern "C"
