// Copied from lotr360-nx source/switch/source/sd_pack.cpp (LOTR builds 270-273) on 10 December 2026; LOTR's comments kept.
// In TCS: glprogs2/progs.pack beside the older read pack glprogs2/pack.bin (log141, LSWTCS_GLPROGPACK, off by default), and
// mesacache/lsw_glsl.pack for Mesa's GLSL cache. The launch counter of LSWTCS_SDPACK_BOOTAB is sdmc:/lswtcs/sdpack_bootab.bin
// (TCS's own LSWTCS_BOOTAB keeps bootab.bin).
// Build 270: shader caches packed into one append-only file each (LSWTCS_SDPACK).
//
// Why: console 268p and 269p. While a GPU submit hangs (up to 22 s in handheld), the GPU service stops answering. Per minute, the
// stuck seconds followed our SD card writes. In 269p's play, LSWTCS_SDSTRESS's small files (10 a second, each a .tmp written then
// renamed, as the shader caches do) came with ~5 s stuck a minute, appends to one file at 1 MB/s with ~2.8 s, and no test writes
// with ~1.5 s (one round each: not shown). One 32 KB file took up to 4 s to write. Every new program cost two such files: Mesa's
// GLSL cache entry (written on the compiling thread, ~7 KB) and our glprogs2 source file (~49 KB, background thread), each a
// create, a write, a rename and directory updates.
//
// What: each cache gets one file that only grows (mesacache/lsw_glsl.pack, glprogs2/progs.pack). New entries are compressed
// (zlib level 1) into RAM; the bg_files thread appends them in one write when 256 KB are waiting, every 15 s, and when the game
// loses focus (HOME). Entries not yet written are served from RAM. The old folders stay readable: nothing is compiled again.
// A crash loses at most the unwritten entries (compiled again next time). A record torn by a crash at the end of a pack is cut
// at the next boot.
//
// Build 271 (console 270p, LSWTCS_SDPACK_AB=60, a new player, 13 min handheld): phase A (packs) against phase B (files), boot's two
// phases left out, 6 against 5 phases with the same new entries (84 against 95 a phase) and loads (0.33 against 0.40): stuck
// submits 0.59 against 4.29 s a phase (B - A +3.70 s, 90 % +2.44 .. +4.95), outside loads 0.02 against 3.57 s, seconds lost in
// hitches 3.0 against 13.4. Writing took 3.4 s for 502 entries packed against 134 s for 476 files. On by default since;
// LSWTCS_SDPACK=0 writes files again and still reads the packs that exist.
// LSWTCS_SDPACK_MIGRATE=1 (off by default until measured): an entry read from an old file (glprogs2/*.glsl3 at boot, Mesa's
// mesacache/xx/... on a get) is packed too, so the next boot reads two packs instead of thousands of files. Why: the boot's reader
// took 33 s for 2,014 files (251p) and 109 s for 3,184 (269p), 16 then 34 ms a file: glprogs2 is one flat FAT folder, so every
// open walks a longer folder. The old files stay where they are (deleting them would be thousands of card writes).
// A pack read in order (the boot's reader goes through the pack in the order it was written) is served from a 512 KB read-ahead.
//
// Record: magic "LSWK", key length, stored size, raw size, CRC-32 of the stored bytes (5 x u32), then the key, then the bytes
// (zlib when stored < raw, else raw). The CRC is checked on every read; a bad record reads as a miss.
//
// LSWTCS_SDPACK: 0 files as before (packs still read), 1 on (the TCS default from log146). LSWTCS_SDPACK_AB=seconds (with LSWTCS_SDPACK=1): in-session A/B, new entries going
// to the packs in phase A and to files in phase B (both read either way); each phase's end prints [SDPACK] with what was written
// each way and the GPU submits of 100 ms+ (bo_check.cpp's counters).
#include <switch.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

bool lsw_bg_submit_other(size_t bytes, std::function<void()> run);   // log_async.cpp
extern "C" void lsw_gpu_kick_long_stats(uint64_t* n, uint64_t* ns) __attribute__((weak));   // bo_check.cpp

namespace {
inline uint64_t now_ns() { return armTicksToNs(armGetSystemTick()); }

int env_int(const char* name, int def) { const char* e = getenv(name); return e && *e ? atoi(e) : def; }
// Read on first use: env.txt is applied after static initialisation.
int sdpack_mode() { static const int v = env_int("LSWTCS_SDPACK", 1); return v; }   // TCS: on from log146 (runs 134-135: stuck submits 0 s in 6 pack phases, 0-2.6 s in 5 file phases); LSWTCS_SDPACK=0 files
// Build 273: on by default (console 272p: the boot reader 89 s from 3,188 old files, 2.8 s from the pack; 269p 109 s from files).
// The first launch over old files pays the writes once (272p launch 1: frame 300 at 93 s). LSWTCS_SDPACK_MIGRATE=0 turns it off.
bool sdpack_migrate() { static const bool v = env_int("LSWTCS_SDPACK_MIGRATE", 1) != 0; return v; }
// Build 272: LSWTCS_SDPACK_BOOTAB=1, launches alternate how the caches are read (as TCS's LSWTCS_BOOTAB, log141): a counter in
// sdmc:/lswtcs/sdpack_bootab.bin; launch 1 and every odd launch read the old files first (the pack only for what no file holds), even
// launches the packs first. Paired launches because TCS's boot stall varied twentyfold between launches at the same reads (run131).
// Migration (LSWTCS_SDPACK_MIGRATE): in launch 1 only until build 273, now in every launch. 0 = not in the test.
unsigned bootab_launch() {
    static const unsigned v = [] {
        if (env_int("LSWTCS_SDPACK_BOOTAB", 0) == 0) return 0u;
        uint32_t n = 0;
        if (FILE* f = fopen("sdmc:/lswtcs/sdpack_bootab.bin", "rb")) { if (fread(&n, sizeof n, 1, f) != 1) n = 0; fclose(f); }
        ++n;
        if (FILE* f = fopen("sdmc:/lswtcs/sdpack_bootab.bin", "wb")) { fwrite(&n, sizeof n, 1, f); fclose(f); }
        return unsigned(n);
    }();
    return v;
}
bool files_first() { const unsigned n = bootab_launch(); return n && (n & 1); }
uint64_t sdpack_ab_ns() { static const uint64_t v = uint64_t(env_int("LSWTCS_SDPACK_AB", 0)) * 1000000000ull; return v; }
std::atomic<bool> g_phase_files{false};   // A/B phase B: new entries go to files

constexpr uint32_t kMagic = 0x4B57534Cu;   // "LSWK"
constexpr size_t kHdr = 20;
constexpr size_t kFlushBytes = size_t(256) << 10;
constexpr size_t kChunk = size_t(64) << 10;
constexpr size_t kWindow = size_t(512) << 10;   // read-ahead for in-order reads
constexpr size_t kScan = size_t(256) << 10;     // header scan at open

// Per-phase counters (reset by the tick at each phase end).
struct Counts {
    std::atomic<uint64_t> pack_n{0}, pack_raw{0}, pack_stored{0};
    std::atomic<uint64_t> flush_n{0}, flush_bytes{0}, flush_ns{0}, flush_longest{0};
    std::atomic<uint64_t> file_n{0}, file_ns{0}, file_longest{0};
    std::atomic<uint64_t> read_n{0}, read_ns{0}, read_win{0}, read_io{0};
    std::atomic<uint64_t> mig_n{0}, mig_raw{0};
};
Counts g_c;
void note_max(std::atomic<uint64_t>& m, uint64_t v) {
    uint64_t l = m.load();
    while (v > l && !m.compare_exchange_weak(l, v)) {}
}

class Pack {
public:
    explicit Pack(const char* tag) : tag_(tag) {}

    // Opens the file (creates it when `create`) and reads the record headers. Called once, from the first user.
    void open(const std::string& path, uint64_t max_bytes, bool create) {
        std::lock_guard<std::mutex> lk(mx_);
        if (opened_) return;
        opened_ = true;
        max_ = max_bytes;
        const uint64_t t0 = now_ns();
        fd_ = ::open(path.c_str(), create ? (O_RDWR | O_CREAT) : O_RDWR, 0644);
        if (fd_ < 0) {
            if (create) { printf("[SDPACK] %s: cannot open %s (errno %d): files as before\n", tag_, path.c_str(), errno); fflush(stdout); }
            return;
        }
        struct stat st;
        const uint64_t size = fstat(fd_, &st) == 0 ? uint64_t(st.st_size) : 0;
        // Build 271: the headers through 256 KB reads (records average ~9 KB): run 508 read 2,007 headers one by one, two reads
        // each, in ~0.4 s in the emulator; the card's cost per read is the unknown, so few large reads.
        std::vector<uint8_t> buf;
        uint64_t buf_off = 0, reads = 0;
        bool io_error = false;
        auto need = [&](uint64_t at, size_t n) -> const uint8_t* {
            if (at >= buf_off && at + n <= buf_off + buf.size()) return buf.data() + (at - buf_off);
            const size_t len = size_t(std::min<uint64_t>(std::max<uint64_t>(kScan, n), size - at));
            if (len < n) return nullptr;
            buf.resize(len);
            ++reads;
            if (lseek(fd_, off_t(at), SEEK_SET) < 0 || read(fd_, buf.data(), len) != ssize_t(len)) { buf.clear(); io_error = true; return nullptr; }
            buf_off = at;
            return buf.data();
        };
        uint64_t off = 0;
        uint32_t bad = 0;
        while (off + kHdr <= size) {
            const uint8_t* p = need(off, kHdr);
            if (!p) break;
            uint32_t h[5];
            memcpy(h, p, sizeof h);
            if (h[0] != kMagic || (h[1] != 8 && h[1] != 20) || h[2] > (16u << 20) || h[3] > (64u << 20) || h[2] > h[3]) { ++bad; break; }
            const uint64_t end = off + kHdr + h[1] + h[2];
            if (end > size) { ++bad; break; }   // torn at the end
            const uint8_t* kp = need(off + kHdr, h[1]);
            if (!kp) break;
            std::string key(reinterpret_cast<const char*>(kp), h[1]);
            if (!idx_.count(key)) { idx_[key] = Ent{off + kHdr + h[1], h[2], h[3], h[4], nullptr}; order_.push_back(key); }
            off = end;
        }
        if (io_error) {
            // A read that failed is no proof of damage: keep the file as it is, read what was indexed, append nothing this session.
            printf("[SDPACK] %s: read error at %llu of %llu bytes: kept, read only this session\n", tag_, (unsigned long long)off, (unsigned long long)size);
            max_ = 0;
        } else if (off < size) {
            printf("[SDPACK] %s: cut at %llu of %llu bytes (%s)\n", tag_, (unsigned long long)off, (unsigned long long)size, bad ? "bad record" : "torn header");
            (void)!ftruncate(fd_, off_t(off));
        }
        end_ = durable_ = off;
        ok_ = true;
        printf("[SDPACK] %s: %zu entries, %.1f MB, headers read in %llu ms (%llu reads)%s\n", tag_, idx_.size(), end_ / 1048576.0,
               (unsigned long long)((now_ns() - t0) / 1000000), (unsigned long long)reads, create ? "" : " (read only: LSWTCS_SDPACK=0)");
        fflush(stdout);
    }

    bool ok() const { return ok_; }

    bool has(const std::string& key) {
        std::lock_guard<std::mutex> lk(mx_);
        return idx_.count(key) != 0;
    }

    std::vector<std::string> keys() {
        std::lock_guard<std::mutex> lk(mx_);
        return order_;
    }

    // Compresses and queues an entry. False: the pack is not usable or full (the caller writes a file as before).
    bool put(const std::string& key, const void* data, size_t size) {
        if (!ok_ || size > (64u << 20)) return false;
        {
            std::lock_guard<std::mutex> lk(mx_);
            if (idx_.count(key)) return true;
        }
        uLongf cap = compressBound(uLong(size));
        auto stored = std::make_shared<std::vector<uint8_t>>(cap);
        if (compress2(stored->data(), &cap, static_cast<const Bytef*>(data), uLong(size), 1) != Z_OK || cap >= size) {
            stored->assign(static_cast<const uint8_t*>(data), static_cast<const uint8_t*>(data) + size);
        } else {
            stored->resize(cap);
        }
        const uint32_t crc = uint32_t(crc32(0, stored->data(), uInt(stored->size())));
        std::lock_guard<std::mutex> lk(mx_);
        if (idx_.count(key)) return true;
        if (end_ + pend_.size() + kHdr + key.size() + stored->size() > max_) return false;
        const uint32_t h[5] = {kMagic, uint32_t(key.size()), uint32_t(stored->size()), uint32_t(size), crc};
        const size_t rel = pend_.size();
        pend_.insert(pend_.end(), reinterpret_cast<const uint8_t*>(h), reinterpret_cast<const uint8_t*>(h) + kHdr);
        pend_.insert(pend_.end(), key.begin(), key.end());
        pend_.insert(pend_.end(), stored->begin(), stored->end());
        pend_keys_.emplace_back(key, rel + kHdr + key.size());
        idx_[key] = Ent{0, uint32_t(stored->size()), uint32_t(size), crc, stored};
        order_.push_back(key);
        ++g_c.pack_n; g_c.pack_raw += size; g_c.pack_stored += stored->size();
        return true;
    }

    // The raw bytes of an entry. False: not in the pack, or unreadable.
    bool get(const std::string& key, std::vector<uint8_t>& raw) {
        Ent e;
        uint64_t durable;
        {
            std::lock_guard<std::mutex> lk(mx_);
            auto it = idx_.find(key);
            if (it == idx_.end()) return false;
            e = it->second;
            durable = durable_;
        }
        const uint64_t t0 = now_ns();
        std::vector<uint8_t> local;
        const std::vector<uint8_t>* stored = e.mem.get();
        if (!stored) {
            local.resize(e.stored);
            std::lock_guard<std::mutex> io(io_);
            if (e.off >= win_off_ && e.off + e.stored <= win_off_ + win_.size()) {
                memcpy(local.data(), win_.data() + (e.off - win_off_), e.stored);
                ++g_c.read_win;
            } else if (e.off >= next_off_ && e.off - next_off_ <= kHdr + 20 && e.off + e.stored <= durable) {
                // In order after the last read: read ahead, up to what is surely written (appends never touch earlier bytes).
                const size_t n = size_t(std::min<uint64_t>(std::max<uint64_t>(kWindow, e.stored), durable - e.off));
                win_.resize(n);
                if (lseek(fd_, off_t(e.off), SEEK_SET) < 0 || read(fd_, win_.data(), n) != ssize_t(n)) { win_.clear(); return false; }
                win_off_ = e.off;
                memcpy(local.data(), win_.data(), e.stored);
                ++g_c.read_io;
            } else {
                if (lseek(fd_, off_t(e.off), SEEK_SET) < 0 || read(fd_, local.data(), e.stored) != ssize_t(e.stored)) return false;
                ++g_c.read_io;
            }
            next_off_ = e.off + e.stored;
            stored = &local;
        }
        if (uint32_t(crc32(0, stored->data(), uInt(stored->size()))) != e.crc) {
            printf("[SDPACK] %s: bad CRC at %llu, read as a miss\n", tag_, (unsigned long long)e.off);
            return false;
        }
        if (e.stored == e.raw) {
            raw = *stored;
        } else {
            raw.resize(e.raw);
            uLongf n = e.raw;
            if (uncompress(raw.data(), &n, stored->data(), uLong(stored->size())) != Z_OK || n != e.raw) return false;
        }
        ++g_c.read_n; g_c.read_ns += now_ns() - t0;
        return true;
    }

    size_t pending() {
        std::lock_guard<std::mutex> lk(mx_);
        return pend_.size();
    }

    // Appends what is waiting (bg_files thread). Reads wait at most one 64 KB chunk.
    void flush() {
        std::vector<uint8_t> buf;
        std::vector<std::pair<std::string, size_t>> keys;
        uint64_t base;
        {
            std::lock_guard<std::mutex> lk(mx_);
            if (pend_.empty() || !ok_) return;
            buf.swap(pend_);
            keys.swap(pend_keys_);
            base = end_;
            end_ += buf.size();   // reserve: later puts land after this batch
        }
        const uint64_t t0 = now_ns();
        bool good = true;
        for (size_t at = 0; at < buf.size() && good;) {
            const size_t n = std::min(kChunk, buf.size() - at);
            std::lock_guard<std::mutex> io(io_);
            good = lseek(fd_, off_t(base + at), SEEK_SET) >= 0 && write(fd_, buf.data() + at, n) == ssize_t(n);
            at += n;
        }
        const uint64_t took = now_ns() - t0;
        ++g_c.flush_n; g_c.flush_bytes += buf.size(); g_c.flush_ns += took; note_max(g_c.flush_longest, took);
        std::lock_guard<std::mutex> lk(mx_);
        if (!good) {
            // Card full or gone: stop packing this session; what was queued stays in RAM only (compiled again next boot).
            printf("[SDPACK] %s: write failed at %llu (errno %d): no more packing this session\n", tag_, (unsigned long long)base, errno);
            fflush(stdout);
            ok_ = false;
            return;
        }
        for (auto& k : keys) {
            auto it = idx_.find(k.first);
            if (it != idx_.end()) { it->second.off = base + k.second; it->second.mem.reset(); }
        }
        durable_ = base + buf.size();   // flushes run one at a time (g_flush_queued), so everything before is written
    }

private:
    struct Ent { uint64_t off; uint32_t stored, raw, crc; std::shared_ptr<std::vector<uint8_t>> mem; };
    const char* tag_;
    std::mutex mx_;   // index, pending bytes, end
    std::mutex io_;   // the file position and the read-ahead window
    int fd_ = -1;
    bool opened_ = false;
    std::atomic<bool> ok_{false};
    uint64_t end_ = 0, durable_ = 0, max_ = 0;
    std::unordered_map<std::string, Ent> idx_;
    std::vector<std::string> order_;
    std::vector<uint8_t> pend_;
    std::vector<std::pair<std::string, size_t>> pend_keys_;
    std::vector<uint8_t> win_;
    uint64_t win_off_ = 0, next_off_ = ~0ull;
};

Pack g_glsl("lsw_glsl.pack"), g_progs("progs.pack");
std::once_flag g_glsl_once, g_progs_once;
std::string g_progs_path;

// Opened in any mode: with LSWTCS_SDPACK=0 a pack that exists is still read (not created, not written).
Pack& glsl_pack() {
    std::call_once(g_glsl_once, [] {
        const char* dir = getenv("MESA_GLSL_CACHE_DIR");
        if (dir) g_glsl.open(std::string(dir) + "/lsw_glsl.pack", uint64_t(256) << 20, sdpack_mode() != 0);
    });
    return g_glsl;
}
Pack& progs_pack() {
    std::call_once(g_progs_once, [] { if (!g_progs_path.empty()) g_progs.open(g_progs_path, uint64_t(256) << 20, sdpack_mode() != 0); });
    return g_progs;
}
bool writes_to_pack() { return sdpack_mode() && !g_phase_files.load(std::memory_order_relaxed); }

std::string prog_key(uint64_t k) { return std::string(reinterpret_cast<const char*>(&k), 8); }

std::atomic<bool> g_flush_queued{false};
void queue_flush() {
    if (g_flush_queued.exchange(true)) return;
    if (!lsw_bg_submit_other(1, [] { g_glsl.flush(); g_progs.flush(); g_flush_queued.store(false); })) g_flush_queued.store(false);
}

// An entry read from an old file goes into the pack too (LSWTCS_SDPACK_MIGRATE=1).
void migrate(Pack& p, const std::string& key, const void* data, size_t size) {
    // Build 273: in every launch (272p's "launch 1 only" left Mesa's entries out for good, the counter being past 1).
    if (!sdpack_migrate() || !writes_to_pack() || !p.ok()) return;
    const uint64_t n0 = g_c.pack_n.load();
    if (!p.put(key, data, size)) return;
    if (g_c.pack_n.load() != n0) { ++g_c.mig_n; g_c.mig_raw += size; }
    if (p.pending() >= kFlushBytes) queue_flush();
}
}  // namespace

// ── glprogs2 (gl_backend.cpp) ───────────────────────────────────────────────────────────────────────────────────────────────────
void lsw_pack_set_progs_path(const std::string& path) { g_progs_path = path; }
// Build 271: both packs opened (headers read) on the boot's reader thread, before a compile or the render thread needs them.
void lsw_pack_open_all() {
    if (const unsigned n = bootab_launch()) {
        printf("[BOOTAB] launch %u: shader caches read %s (LSWTCS_SDPACK_BOOTAB)\n", n,
               files_first() ? "from the old files first, the packs only for the rest" : "from the packs first");
        fflush(stdout);
    }
    (void)glsl_pack(); (void)progs_pack();
}
// Build 272: this launch reads the old files first (LSWTCS_SDPACK_BOOTAB, odd launches).
bool lsw_pack_files_first() { return files_first(); }
bool lsw_pack_on() { return sdpack_mode() != 0; }
bool lsw_pack_migrate_on() { return sdpack_mode() != 0 && sdpack_migrate(); }
bool lsw_pack_prog_has(uint64_t key) { return progs_pack().has(prog_key(key)); }
bool lsw_pack_prog_get(uint64_t key, std::vector<uint8_t>& raw) { return progs_pack().get(prog_key(key), raw); }
// False: this phase (or a failure) wants the file written as before.
bool lsw_pack_prog_put(uint64_t key, const void* data, size_t size) {
    if (!writes_to_pack()) return false;
    Pack& p = progs_pack();
    if (!p.put(prog_key(key), data, size)) return false;
    if (p.pending() >= kFlushBytes) queue_flush();
    return true;
}
// A record just read from glprogs2/KEY.glsl3 (LSWTCS_SDPACK_MIGRATE=1).
void lsw_pack_prog_migrate(uint64_t key, const void* data, size_t size) { migrate(progs_pack(), prog_key(key), data, size); }
std::vector<uint64_t> lsw_pack_prog_keys() {
    std::vector<uint64_t> out;
    for (const std::string& k : progs_pack().keys()) { uint64_t v; memcpy(&v, k.data(), 8); out.push_back(v); }
    return out;
}
// The old way's cost, for the A/B lines.
void lsw_pack_note_file_write(uint64_t ns) { ++g_c.file_n; g_c.file_ns += ns; note_max(g_c.file_longest, ns); }

// ── Mesa's GLSL disk cache (link wrap: -Wl,--wrap=disk_cache_put,--wrap=disk_cache_get; only shader_cache.cpp calls them) ───
#ifdef LSW_MESA_DISK_CACHE_WRAP
struct disk_cache;
extern "C" void __real_disk_cache_put(disk_cache* cache, const uint8_t* key, const void* data, size_t size, void* metadata);
extern "C" void* __real_disk_cache_get(disk_cache* cache, const uint8_t* key, size_t* size);
extern "C" void __wrap_disk_cache_put(disk_cache* cache, const uint8_t* key, const void* data, size_t size, void* metadata) {
    if (writes_to_pack()) {
        Pack& p = glsl_pack();
        if (p.put(std::string(reinterpret_cast<const char*>(key), 20), data, size)) {
            if (p.pending() >= kFlushBytes) queue_flush();
            return;
        }
    }
    const uint64_t t0 = now_ns();
    __real_disk_cache_put(cache, key, data, size, metadata);
    lsw_pack_note_file_write(now_ns() - t0);
}
extern "C" void* __wrap_disk_cache_get(disk_cache* cache, const uint8_t* key, size_t* size) {
    const std::string k(reinterpret_cast<const char*>(key), 20);
    std::vector<uint8_t> raw;
    if (files_first()) {   // build 272, LSWTCS_SDPACK_BOOTAB odd launch: the old file first
        size_t got = 0;
        if (void* out = __real_disk_cache_get(cache, key, &got)) {
            if (size) *size = got;
            // Build 273: packed here too. 272p's launch 1 (files first) returned before the migration, and launch 2 only migrated
            // in launch 1: Mesa's entries never reached lsw_glsl.pack (0 entries; ~1,600 file opens a minute per compile thread).
            if (got && !glsl_pack().has(k)) migrate(glsl_pack(), k, out, got);
            return out;
        }
    }
    if (glsl_pack().get(k, raw)) {
        void* out = malloc(raw.size() ? raw.size() : 1);
        if (out) {
            memcpy(out, raw.data(), raw.size());
            if (size) *size = raw.size();
            return out;
        }
    }
    size_t got = 0;
    void* out = __real_disk_cache_get(cache, key, &got);
    if (size) *size = got;
    if (out && got) migrate(glsl_pack(), k, out, got);
    return out;
}
#endif

// ── Render thread, once a frame (gl_backend.cpp, beside lsw_sdstress_tick) ──────────────────────────────────────────────────────
extern "C" void lsw_pack_tick() {
    if (!sdpack_mode()) return;
    static uint64_t last_flush = 0, t_start = 0, phase_t0 = 0, n0 = 0, ns0 = 0;
    static bool phase_files = false;
    const uint64_t now = now_ns();
    if (!t_start) {
        t_start = phase_t0 = last_flush = now;
        if (lsw_gpu_kick_long_stats) lsw_gpu_kick_long_stats(&n0, &ns0);
        printf("[SDPACK] on: new shader-cache entries packed%s%s\n", sdpack_ab_ns() ? " in phase A, written as files in phase B (A/B)" : "",
               sdpack_migrate() ? "; entries read from old files packed too (LSWTCS_SDPACK_MIGRATE)" : "");
        fflush(stdout);
    }
    // Every 15 s, or now when the game is left (HOME: the console may close it from there).
    const bool away = appletGetFocusState() != AppletFocusState_InFocus;
    if ((away || now - last_flush > 15000000000ull) && (g_glsl.pending() || g_progs.pending())) {
        queue_flush();
        last_flush = now;
    }
    // A/B: a line per phase. Without it: a line per minute that had any cache traffic.
    const uint64_t period = sdpack_ab_ns() ? sdpack_ab_ns() : 60000000000ull;
    if (now - phase_t0 < period) return;
    uint64_t n = 0, ns = 0;
    if (lsw_gpu_kick_long_stats) lsw_gpu_kick_long_stats(&n, &ns);
    if (!sdpack_ab_ns() && !g_c.pack_n && !g_c.flush_n && !g_c.file_n && !g_c.read_n) { phase_t0 = now; n0 = n; ns0 = ns; return; }
    printf("[SDPACK] %s ended: %.0f to %.0f s | packed %llu (%.1f MB raw, %.1f MB stored), %llu appends %.1f MB in %.2f s (longest %.0f ms) "
           "| files %llu in %.2f s (longest %.0f ms) | pack reads %llu (%.0f ms) | submits of 100 ms+ %llu (%.0f ms) "
           "| card reads %llu, %llu from the read-ahead | migrated %llu (%.1f MB raw)\n",
           !sdpack_ab_ns() ? "minute" : phase_files ? "phase B files" : "phase A pack", (phase_t0 - t_start) / 1e9, (now - t_start) / 1e9,
           (unsigned long long)g_c.pack_n.load(), g_c.pack_raw.load() / 1048576.0, g_c.pack_stored.load() / 1048576.0,
           (unsigned long long)g_c.flush_n.load(), g_c.flush_bytes.load() / 1048576.0, g_c.flush_ns.load() / 1e9, g_c.flush_longest.load() / 1e6,
           (unsigned long long)g_c.file_n.load(), g_c.file_ns.load() / 1e9, g_c.file_longest.load() / 1e6,
           (unsigned long long)g_c.read_n.load(), g_c.read_ns.load() / 1e6, (unsigned long long)(n - n0), (ns - ns0) / 1e6,
           (unsigned long long)g_c.read_io.load(), (unsigned long long)g_c.read_win.load(),
           (unsigned long long)g_c.mig_n.load(), g_c.mig_raw.load() / 1048576.0);
    fflush(stdout);
    g_c.pack_n = 0; g_c.pack_raw = 0; g_c.pack_stored = 0; g_c.flush_n = 0; g_c.flush_bytes = 0; g_c.flush_ns = 0; g_c.flush_longest = 0;
    g_c.file_n = 0; g_c.file_ns = 0; g_c.file_longest = 0; g_c.read_n = 0; g_c.read_ns = 0; g_c.read_win = 0; g_c.read_io = 0;
    g_c.mig_n = 0; g_c.mig_raw = 0;
    if (sdpack_ab_ns()) {
        phase_files = !phase_files;
        g_phase_files.store(phase_files, std::memory_order_relaxed);
    }
    phase_t0 = now; n0 = n; ns0 = ns;
}
