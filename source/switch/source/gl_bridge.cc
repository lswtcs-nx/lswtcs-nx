// Switch counterpart of LSWTCSRuntime/xenos_dxbc/lsw_gpu_bridge.cc: the same lsw_gpu_prepare()
// contract (include/lsw_gpu_bridge.h), but shaders go through Xenia's SpirvShaderTranslator and
// SPIRV-Cross to GLSL, and the constants follow the SPIR-V translator's layout. Ports the parts of
// Xenia's VulkanCommandProcessor::IssueDraw / UpdateSystemConstantValues and
// VulkanPipelineCache::GetCurrent*ShaderModification that apply to host render targets (no
// fragment-shader interlock, no resolution scaling, no tessellation, no memexport).
//
// The vs_dxbc / ps_dxbc / gs_dxbc pointers of LswGpuDraw carry LswGlShader objects
// (include/lsw_gl_shader.h), consumed by the OpenGL replay in gl_backend.cpp.
#include <sys/stat.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <type_traits>
#include <unordered_map>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <vector>

#include "xenia/base/math.h"
#include "xenia/base/string_buffer.h"
#include "xenia/gpu/draw_util.h"
#include "xenia/gpu/register_file.h"
#include "xenia/gpu/registers.h"
#include "xenia/gpu/spirv_shader.h"
#include "xenia/gpu/spirv_shader_translator.h"
#include "xenia/gpu/texture_util.h"
#include "xenia/gpu/xenos.h"

#include "lsw_gl_shader.h"
#include "lsw_glsl_fold.h"
#include "lsw_gpu_bridge.h"
#include "lsw_spirv_glsl.h"
#include "lsw_xlate_cache.h"
#define XXH_INLINE_ALL
#include "third_party/xxhash/xxhash.h"
extern uint64_t g_geom_swaps_pub;   // kernel_stubs.cpp: swaps seen ([SHADERNEW])

using namespace xe;
using namespace xe::gpu;

// Geometry shaders for point / rectangle / quad lists: SPIR-V from Xenia's Vulkan generator
// (gl_geometry.cc).
std::vector<unsigned int> lsw_build_geometry_shader_spirv(uint32_t key);

namespace {

using SysConst = SpirvShaderTranslator::SystemConstants;
using ClipConst = SpirvShaderTranslator::ClipPlaneConstants;
static_assert(sizeof(SysConst) <= kLswGlClipPlaneOffset, "system constants overlap the clip planes");
static_assert(sizeof(ClipConst) == kLswGlClipPlaneSize, "clip plane block size");

struct Bridge {
  std::unique_ptr<SpirvShaderTranslator> translator;
  std::unordered_map<uint64_t, std::unique_ptr<SpirvShader>> shaders;
  std::unordered_map<uint64_t, std::unique_ptr<LswGlShader>> gl;   // per translation; null = failed
  std::unordered_map<uint32_t, std::unique_ptr<LswGlShader>> gs;   // per geometry shader key
  StringBuffer disasm_buffer;
  alignas(16) uint8_t sys_block[kLswGlClipPlaneOffset + kLswGlClipPlaneSize];
  std::vector<float> vs_float, ps_float;
  uint32_t bool_loop[40];
  uint32_t fetch[192];
  alignas(16) float fetch_derived[32 * 4] = {};   // lsw_glsl_fold.h
  uint32_t derived_words[32][4] = {};             // what each slot of it was computed from
  uint32_t sys_token = 0, vs_float_token = 0, ps_float_token = 0, derived_token = 0, next_token = 0;
};

Bridge& bridge() {
  static Bridge* s = [] {
    auto* b = new Bridge();
    std::memset(b->derived_words, 0xFF, sizeof b->derived_words);   // nothing computed yet, whatever the slots hold
    // No Vulkan device: the GL 4.3 core feature set. SPIR-V 1.0 (SPIRV-Cross input), 32-bit indices
    // native, clip distances available.
    SpirvShaderTranslator::Features f(false);
    f.spirv_version = spv::Spv_1_0;
    f.max_storage_buffer_range = 512u << 20;   // one binding: the texel buffer covers all 512 MB
    f.full_draw_index_uint32 = true;
    f.clip_distance = true;
    f.cull_distance = false;
    // Texture swizzles as GL texture state (gl_backend.cpp apply_swizzle), not in the shader;
    // LSWTCS_GLVIEWSWZ=0 turns both off.
    {
      const char* e = getenv("LSWTCS_GLVIEWSWZ");
      f.image_view_format_swizzle = !e || e[0] == '1';
    }
    // Plain multiplications: switch-mesa applies 0 * anything = 0 itself (FMZ, gl_backend.cpp egl_init;
    // LSWTCS_GLFMZ=0 turns both off).
    {
      const char* e = getenv("LSWTCS_GLFMZ");
      f.lsw_host_mul_zero_wins = !e || e[0] == '1';
    }
    // Pixel-shader computed-LOD fetches as implicit LOD + bias instead of explicit gradients
    // (SpirvShaderTranslator::lsw_implicit_lod_bias). LSWTCS_GLTEXBIAS=0 turns it off.
    {
      const char* e = getenv("LSWTCS_GLTEXBIAS");
      SpirvShaderTranslator::lsw_implicit_lod_bias = !e || e[0] == '1';
    }
    // Forward-jump shaders without the switch dispatcher (LSWTCS_GLFWDCF, default on) and, opt-in,
    // guest loops structured too (LSWTCS_GLFWDLOOPS=1).
    {
      const char* e = getenv("LSWTCS_GLFWDCF");
      SpirvShaderTranslator::lsw_forward_jumps = !e || e[0] == '1';
      const char* l = getenv("LSWTCS_GLFWDLOOPS");
      SpirvShaderTranslator::lsw_structured_loops = l && l[0] == '1';
    }
    b->translator = std::make_unique<SpirvShaderTranslator>(f, false, false, false);
    lsw_xlate_cache_open();   // translations saved by earlier sessions (gl_xlate_cache.cc)
    b->vs_float.reserve(512 * 4);
    b->ps_float.reserve(512 * 4);
    return b;
  }();
  return *s;
}

uint64_t hash_ucode(const uint32_t* p, uint32_t n) {
  uint64_t h = 1469598103934665603ull;
  for (uint32_t i = 0; i < n; ++i) { h ^= p[i]; h *= 1099511628211ull; }
  return h ^ n;
}

// Last shader per (ucode pointer, size, type) with a copy of its guest bytes: a draw reusing the shader
// at the same address is checked with one memcmp instead of re-hashing (as the PC bridge).
// Within one memory epoch no guest code has run, so the same address needs no memcmp at all (3 % of the walker in run 8).
struct UcodeMemo { std::vector<uint32_t> be; SpirvShader* shader = nullptr; uint32_t epoch = 0; };
extern "C" uint32_t lsw_gpu_shm_epoch();
// Sizes for the [HEAP] line (log73), written by the walker, read by the render thread.
std::atomic<uint32_t> g_memo_size{0}, g_memo_clears{0}, g_shader_count{0}, g_gl_count{0};
constexpr size_t kMemoMax = 8192;

SpirvShader* get_shader(Bridge& b, xenos::ShaderType type, const uint32_t* ucode_be, uint32_t dwords) {
  static std::unordered_map<uint64_t, UcodeMemo> memo_map;
  // Bounded since log73. The key is the microcode's address, so a shader loaded at a new address (each level's load) or sent
  // inline in the command buffer (IM_LOAD_IMMEDIATE: a new address as the ring moves on) adds an entry for good, each with a copy
  // of the microcode. Run 73 aborted with std::bad_alloc in this map's rehash after 592 s. A clear only costs one hash per address
  // again; the shaders stay in b.shaders. The swap also returns the bucket array.
  if (memo_map.size() >= kMemoMax) {
    std::unordered_map<uint64_t, UcodeMemo>().swap(memo_map);
    g_memo_clears.fetch_add(1, std::memory_order_relaxed);
  }
  const uint64_t mkey = uint64_t(reinterpret_cast<uintptr_t>(ucode_be)) ^ (uint64_t(dwords) << 40) ^
                        (type == xenos::ShaderType::kPixel ? 0x8000000000000000ull : 0);
  UcodeMemo& memo = memo_map[mkey];
  const uint32_t epoch = lsw_gpu_shm_epoch();
  if (memo.shader && memo.be.size() == dwords && (memo.epoch == epoch || std::memcmp(memo.be.data(), ucode_be, dwords * 4u) == 0)) {
    memo.epoch = epoch;
    return memo.shader;
  }
  const uint64_t key = hash_ucode(ucode_be, dwords) ^ (type == xenos::ShaderType::kPixel ? 0x8000000000000000ull : 0);
  SpirvShader* raw;
  auto it = b.shaders.find(key);
  if (it != b.shaders.end()) {
    raw = it->second.get();
  } else {
    // The Shader constructor byte-swaps from guest (big-endian) order.
    const auto t0 = std::chrono::steady_clock::now();
    auto sh = std::make_unique<SpirvShader>(type, key, ucode_be, dwords);
    sh->AnalyzeUcode(b.disasm_buffer);
    {   // DIAG: every new guest shader under Xenia's name for it (pipeline_cache.cc: XXH3_64bits of the guest bytes,
        // dump files shader_<hash>.ucode.*), with the swap it first appeared at: the shaders a room draws in the
        // port and not in Xenia (dump_shaders) belong to effects the port switches on by itself (Episode 2 hub
        // jukebox already lit, 2026-10-10). Since log109 also the time of the analysis, which the translation cache
        // (gl_xlate_cache.cc) does not save.
        printf("[SHADERNEW] swap %llu %s %016llX (%u dwords), analysis %.2f ms\n", (unsigned long long)g_geom_swaps_pub,
               type == xenos::ShaderType::kPixel ? "PS" : "VS",
               (unsigned long long)XXH3_64bits(ucode_be, size_t(dwords) * 4u), dwords,
               std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
    }
    raw = sh.get();
    b.shaders.emplace(key, std::move(sh));
    g_shader_count.store(uint32_t(b.shaders.size()), std::memory_order_relaxed);
  }
  memo.be.assign(ucode_be, ucode_be + dwords);
  memo.shader = raw;
  memo.epoch = epoch;
  g_memo_size.store(uint32_t(memo_map.size()), std::memory_order_relaxed);
  return raw;
}

void log_once(uint64_t key, const char* what, const char* detail) {
  static unsigned n = 0;
  if (n++ < 40) {
    printf("[GLBRIDGE] %016llX: %s%s%s\n", (unsigned long long)key, what, detail ? ": " : "", detail ? detail : "");
    fflush(stdout);
  }
}

// DIAG (LSWTCS_UCODEDUMP=1): every translated (shader, modification) -> sdmc:/lswtcs/ucode/
// <ucode hash>_<modification>.ucode.bin.<vert|frag> (host order, as xenia shdump), the corpus for
// switch/tools/spirv_glsl_test.sh; plus a [GLXLATE] line with the translate / SPIRV-Cross ms and sizes.
bool ucode_dump_on() {
  static int on = -1;
  if (on < 0) { const char* e = getenv("LSWTCS_UCODEDUMP"); on = e ? atoi(e) : 0; if (on) mkdir("sdmc:/lswtcs/ucode", 0777); }
  return on != 0;
}

void ucode_dump(const SpirvShader& shader, uint64_t modification, LswGlStage stage) {
  char path[128];
  snprintf(path, sizeof(path), "sdmc:/lswtcs/ucode/%016llX_%016llX.ucode.bin.%s",
           (unsigned long long)shader.ucode_data_hash(), (unsigned long long)modification,
           stage == kLswGlPixel ? "frag" : "vert");
  if (FILE* f = fopen(path, "wb")) {
    fwrite(shader.ucode_data().data(), 4, shader.ucode_dword_count(), f);
    fclose(f);
  }
}

double ms_since(std::chrono::steady_clock::time_point t0) {
  return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

// The translation cache's identity of (shader, modification): Xenia's name for the guest microcode plus our own hash.
LswXlateId xlate_id(const SpirvShader& shader, uint64_t modification, LswGlStage stage) {
  std::vector<uint32_t> be(shader.ucode_data().begin(), shader.ucode_data().end());   // host order since the constructor
  for (uint32_t& w : be) w = __builtin_bswap32(w);
  LswXlateId id;
  id.ucode_xxh = XXH3_64bits(be.data(), be.size() * 4u);
  id.ucode_hash = shader.ucode_data_hash();
  id.modification = modification;
  id.dwords = uint32_t(shader.ucode_dword_count());
  id.stage = uint32_t(stage);
  return id;
}

// [XLATE]: every translation a session needs, where it came from and what it cost (log109; ~150 lines per session).
void xlate_log(const LswXlateId& id, const char* how, double ms, double spirv_ms) {
  if (spirv_ms >= 0)
    printf("[XLATE] %s %016llX_%016llX %u dw: %s %.2f ms (SPIR-V %.2f)\n", id.stage == kLswGlPixel ? "PS" : "VS",
           (unsigned long long)id.ucode_xxh, (unsigned long long)id.modification, id.dwords, how, ms, spirv_ms);
  else
    printf("[XLATE] %s %016llX_%016llX %u dw: %s %.2f ms\n", id.stage == kLswGlPixel ? "PS" : "VS",
           (unsigned long long)id.ucode_xxh, (unsigned long long)id.modification, id.dwords, how, ms);
}

// log114: the second half of a translation, from SPIR-V to the GLSL the render thread builds programs from. The first half
// (Xenia's SPIR-V translation, about 15 % of the time on the Switch, runs 116-117) stays on the thread that prepares the draw:
// it sets the shader's bindings, which the rest of the preparation reads. SPIRV-Cross and the GLSL clean-up (the other 85 %)
// only make the GLSL and the texture units, which nothing reads before the render thread replays the frame. With
// LSWTCS_GLXLATEASYNC=1 they run on a worker (core 2) and on the render thread while it waits (gl_backend.cpp replay), so a
// burst of new shaders (the hub's first frame: 46 at once, 822-886 ms in runs 111-113) no longer runs one after another on
// the guest's core. The render thread waits for every queued translation before it replays a frame.
struct XlateJob {
  LswXlateId id;
  uint64_t key = 0, modification = 0, ucode_hash = 0;
  uint32_t ucode_dwords = 0;
  LswGlStage stage = kLswGlVertex;
  bool have_saved = false, dump = false, async = false;
  LswXlateEntry saved;
  double first_ms = 0, spirv_ms = 0;   // time on the preparing thread, of which the SPIR-V translation
  std::vector<uint32_t> spirv;
  struct Tex { uint32_t fetch, dimension; bool is_signed; };
  struct Smp { uint32_t fetch, mag, min, mip, aniso; };
  std::vector<Tex> tex;   // the translator's bindings for this translation, taken before the next one changes them
  std::vector<Smp> smp;
  LswGlShader* out = nullptr;
};

bool xlate_async_on() {
  static const bool on = [] { const char* e = getenv("LSWTCS_GLXLATEASYNC"); return e && e[0] == '1'; }();
  return on;
}

// GLSL and units for job `j` into j.out. False if SPIRV-Cross failed (j.out keeps no GLSL).
bool xlate_cross(XlateJob& j) {
  const auto c0 = std::chrono::steady_clock::now();
  std::string glsl, err;
  std::vector<LswGlslSampler> samplers;
  // Pixel shader units from 0, vertex shader units from 16 (one program binds both).
  if (!lsw_spirv_to_glsl(j.spirv.data(), j.spirv.size(), j.stage == kLswGlPixel ? 0 : 16,
                         j.stage == kLswGlPixel ? "_ps" : "_vs", glsl, samplers, err)) {
    log_once(j.key, "SPIRV-Cross failed", err.c_str());
    xlate_log(j.id, "failed", j.first_ms + ms_since(c0), j.spirv_ms);
    return false;
  }
  if (j.dump) {
    printf("[GLXLATE] %016llX_%016llX %s: %u ucode dw, translate %.1f ms -> %zu B SPIR-V, cross %.1f ms -> %zu B GLSL\n",
           (unsigned long long)j.ucode_hash, (unsigned long long)j.modification,
           j.stage == kLswGlPixel ? "ps" : "vs", j.ucode_dwords, j.spirv_ms, j.spirv.size() * 4,
           ms_since(c0), glsl.size());
    fflush(stdout);
  }
  // Pixel shaders without `precise` (LSWTCS_GLPSPRECISE=1 keeps it): Xenia marks every ALU result NoContraction
  // to reproduce the 360's rounding exactly, which stops Mesa fusing mul+add into ffma and reordering, roughly
  // doubling the ALU instruction count of the heavy full-screen passes on the Switch GPU (hardware [GLGPU]: top
  // pixel shaders 1.5-2.9 ms per frame each). Vertex shaders keep it: position invariance across passes.
  if (j.stage == kLswGlPixel) {
    static const bool keep = [] { const char* e = getenv("LSWTCS_GLPSPRECISE"); return e && e[0] == '1'; }();
    if (!keep) {
      std::string o;
      o.reserve(glsl.size());
      for (size_t i = 0; i < glsl.size();) {
        if (glsl.compare(i, 8, "precise ") == 0 && (i == 0 || !(isalnum(uint8_t(glsl[i - 1])) || glsl[i - 1] == '_'))) {
          i += 8;
          continue;
        }
        o += glsl[i++];
      }
      glsl.swap(o);
    }
  }
  // log120: pixel-shader outputs without `invariant` (LSWTCS_GLPSINVARIANT=0; default 1 keeps it). Xenia declares every
  // output invariant, and Mesa's GLSL compiler then marks everything feeding an invariant output precise
  // (propagate_invariance), which keeps nouveau from fusing any multiply-add: the run 119 dumps had no MAD at all, so the
  // `precise` removal above (meant to allow that fusion) never took effect. Invariance only matters where two programs
  // must compute the same position; vertex shaders keep it. Without it Mesa merges a*b+c into TGSI MAD, which nouveau
  // compiles as one FFMA with the 0*x=0 mode (emulator: pixel code per draw -22.7 % in Gungan_B). Letting nouveau also
  // fuse its leftover dnz MUL + ADD pairs (log120 test, LSWTCS_FMZMAD) made the code larger (-14.8 %), so it was dropped.
  if (j.stage == kLswGlPixel) {
    static const bool keep_inv = [] { const char* e = getenv("LSWTCS_GLPSINVARIANT"); return !(e && e[0] == '0'); }();
    if (!keep_inv) {
      for (size_t at = glsl.find(" invariant out "); at != std::string::npos; at = glsl.find(" invariant out ", at))
        glsl.erase(at + 1, 10);   // "invariant "
    }
  }
  // log121 (LSWTCS_GLVSPOSINV=1, off by default): vertex shaders keep invariance only where it is needed, on the position.
  // Xenia marks every vertex-shader value precise and every output invariant; gl_Position itself is not declared invariant.
  // Here `precise` and the outputs' `invariant` go, and gl_Position is declared invariant after its gl_PerVertex block, so
  // Mesa's GLSL compiler marks precise exactly what flows into the position (propagate_invariance) and lets the rest
  // (texture coordinates, colours) be optimised and fused.
  if (j.stage == kLswGlVertex) {
    static const bool pos_only = [] { const char* e = getenv("LSWTCS_GLVSPOSINV"); return e && e[0] == '1'; }();
    const std::string block = "out gl_PerVertex\n{\n    vec4 gl_Position;\n";
    const size_t b = glsl.find(block);
    // The global statement after the block, not a qualifier on its member: Mesa keeps no invariant flag on block members
    // (glsl_struct_field), so a member qualifier would be dropped silently and leave the position unprotected.
    const size_t end = b == std::string::npos ? b : glsl.find("};\n", b);
    if (pos_only && end != std::string::npos) {
      glsl.insert(end + 3, "invariant gl_Position;\n");
      for (size_t at = glsl.find(" invariant out "); at != std::string::npos; at = glsl.find(" invariant out ", at))
        glsl.erase(at + 1, 10);   // "invariant "
      std::string o;
      o.reserve(glsl.size());
      for (size_t i = 0; i < glsl.size();) {
        if (glsl.compare(i, 8, "precise ") == 0 && (i == 0 || !(isalnum(uint8_t(glsl[i - 1])) || glsl[i - 1] == '_'))) {
          i += 8;
          continue;
        }
        o += glsl[i++];
      }
      glsl.swap(o);
    }
  }
  glsl = lsw_glsl_fold_fetch(glsl);
  // This translation's own bindings. The shader's (GetTextureBindingsAfterTranslation) are the first translation's,
  // and kLswTexturesUnsigned changes them: a shader drawn with unsigned and later with signed textures, or the
  // reverse, lost every texture unit in its second translation, and those draws sampled whatever the units last held.
  std::vector<LswGlShaderUnit> units;
  for (const LswGlslSampler& sm : samplers) {
    const uint32_t si = sm.sampler_binding - uint32_t(j.tex.size());
    if (sm.image_binding >= j.tex.size() || si >= j.smp.size()) {
      log_once(j.key, "texture unit with an unknown binding", nullptr);
      continue;
    }
    const XlateJob::Tex& t = j.tex[sm.image_binding];
    const XlateJob::Smp& m = j.smp[si];
    LswGlShaderUnit u;
    u.unit = sm.unit;
    u.fetch_constant = t.fetch;
    u.dimension = t.dimension;
    u.is_signed = t.is_signed ? 1u : 0u;
    u.sampler = {m.fetch, m.mag, m.min, m.mip, m.aniso};
    units.push_back(u);
  }
  // For the SD card: everything the next session needs instead of translating (packed as in lsw_xlate_cache.h).
  LswXlateEntry fresh;
  fresh.glsl = glsl;
  fresh.units = units;
  for (const XlateJob::Tex& t : j.tex)
    fresh.textures.push_back((t.fetch & 31u) | (t.dimension & 3u) << 5 | uint32_t(t.is_signed) << 7);
  for (const XlateJob::Smp& m : j.smp)
    fresh.samplers.push_back((m.fetch & 31u) | (m.mag & 3u) << 5 | (m.min & 3u) << 7 | (m.mip & 3u) << 9 | (m.aniso & 7u) << 11);
  if (j.have_saved) lsw_xlate_cache_checked(j.id, j.saved, fresh);
  else lsw_xlate_cache_put(j.id, fresh);
  j.out->glsl = std::move(glsl);
  j.out->units = std::move(units);
  xlate_log(j.id, j.have_saved ? "checked" : j.async ? "translated off-thread" : "translated", j.first_ms + ms_since(c0),
            j.spirv_ms);
  return true;
}

// The queue (LSWTCS_GLXLATEASYNC=1). Done counts jobs finished; the render thread waits until it reaches what was queued.
std::mutex g_xq_mtx;
std::condition_variable g_xq_cv, g_xq_done_cv;
std::deque<std::shared_ptr<XlateJob>> g_xq;
std::atomic<uint64_t> g_xq_queued{0}, g_xq_done{0};

void xlate_async_submit(std::shared_ptr<XlateJob> j) {
  j->async = true;
  {
    std::lock_guard<std::mutex> lk(g_xq_mtx);
    g_xq.push_back(std::move(j));
    g_xq_queued.fetch_add(1, std::memory_order_relaxed);
  }
  g_xq_cv.notify_one();
}

// One job from the queue, run on this thread; false if the queue was empty.
bool xlate_async_run_one() {
  std::shared_ptr<XlateJob> j;
  {
    std::lock_guard<std::mutex> lk(g_xq_mtx);
    if (g_xq.empty()) return false;
    j = std::move(g_xq.front());
    g_xq.pop_front();
  }
  xlate_cross(*j);   // on failure the shader keeps no GLSL: its programs fail to build and their draws are not drawn
  {
    std::lock_guard<std::mutex> lk(g_xq_mtx);   // also: a waiter between its check and its wait sees the notify
    g_xq_done.fetch_add(1, std::memory_order_release);
  }
  g_xq_done_cv.notify_all();
  return true;
}

// Translation of `shader` with `modification` as GLSL plus its texture units (cached for the session, and on the SD
// card since log109: gl_xlate_cache.cc).
const LswGlShader* get_glsl(Bridge& b, SpirvShader& shader, uint64_t modification, LswGlStage stage) {
  const uint64_t key = shader.ucode_data_hash() ^ (modification * 0x9E3779B97F4A7C15ull);
  auto it = b.gl.find(key);
  if (it != b.gl.end()) return it->second.get();
  const auto t_start = std::chrono::steady_clock::now();
  const LswXlateId id = xlate_id(shader, modification, stage);
  LswXlateEntry saved;
  const bool have_saved = lsw_xlate_cache_find(id, saved);
  if (have_saved && !lsw_xlate_cache_check_next()) {
    // Saved by an earlier session: the GLSL and units as they were, and the bindings the translation would have set
    // on the shader (SpirvShaderTranslator::PostTranslation) if it is the shader's first.
    std::vector<SpirvShader::TextureBinding> textures(saved.textures.size());
    std::vector<SpirvShader::SamplerBinding> samplers(saved.samplers.size());
    for (size_t i = 0; i < textures.size(); ++i) {
      SpirvShader::TextureBinding& tb = textures[i];
      std::memset(&tb, 0, sizeof tb);   // hashed and compared with memcmp (spirv_shader.h)
      const uint32_t v = saved.textures[i];
      tb.fetch_constant = v & 31u;
      tb.dimension = xenos::FetchOpDimension((v >> 5) & 3u);
      tb.is_signed = (v >> 7) & 1u;
    }
    for (size_t i = 0; i < samplers.size(); ++i) {
      SpirvShader::SamplerBinding& sb = samplers[i];
      std::memset(&sb, 0, sizeof sb);
      const uint32_t v = saved.samplers[i];
      sb.fetch_constant = v & 31u;
      sb.mag_filter = xenos::TextureFilter((v >> 5) & 3u);
      sb.min_filter = xenos::TextureFilter((v >> 7) & 3u);
      sb.mip_filter = xenos::TextureFilter((v >> 9) & 3u);
      sb.aniso_filter = xenos::AnisoFilter((v >> 11) & 7u);
    }
    shader.LswSetBindings(textures, samplers);
    auto out = std::make_unique<LswGlShader>();
    out->stage = stage;
    out->key = key;
    out->glsl = std::move(saved.glsl);
    out->units = std::move(saved.units);
    const LswGlShader* raw = out.get();
    b.gl.emplace(key, std::move(out));
    g_gl_count.store(uint32_t(b.gl.size()), std::memory_order_relaxed);
    xlate_log(id, "saved", ms_since(t_start), -1);
    return raw;
  }
  const bool dump = ucode_dump_on();
  if (dump) ucode_dump(shader, modification, stage);
  auto t0 = std::chrono::steady_clock::now();
  auto* t = shader.GetOrCreateTranslation(modification);
  if (!t->is_translated()) b.translator->TranslateAnalyzedShader(*t);
  const double spirv_ms = ms_since(t0);
  if (!t->is_valid()) {
    log_once(key, stage == kLswGlPixel ? "PS SPIR-V translation failed" : "VS SPIR-V translation failed", nullptr);
    xlate_log(id, "failed", ms_since(t_start), spirv_ms);
    b.gl.emplace(key, nullptr);
    g_gl_count.store(uint32_t(b.gl.size()), std::memory_order_relaxed);
    return nullptr;
  }
  auto job = std::make_shared<XlateJob>();
  job->id = id;
  job->key = key;
  job->modification = modification;
  job->ucode_hash = shader.ucode_data_hash();
  job->ucode_dwords = uint32_t(shader.ucode_dword_count());
  job->stage = stage;
  job->have_saved = have_saved;
  if (have_saved) job->saved = std::move(saved);
  job->dump = dump;
  const auto& bin = t->translated_binary();
  const uint32_t* words = reinterpret_cast<const uint32_t*>(bin.data());
  job->spirv.assign(words, words + bin.size() / 4);
  const auto counts = b.translator->LswLastBindingCounts();
  for (size_t i = 0; i < counts.textures; ++i) {
    XlateJob::Tex x{0, 0, false};
    b.translator->LswLastTextureBinding(i, x.fetch, x.dimension, x.is_signed);
    job->tex.push_back(x);
  }
  for (size_t i = 0; i < counts.samplers; ++i) {
    XlateJob::Smp x{0, 0, 0, 0, 0};
    b.translator->LswLastSamplerBinding(i, x.fetch, x.mag, x.min, x.mip, x.aniso);
    job->smp.push_back(x);
  }
  auto out = std::make_unique<LswGlShader>();
  out->stage = stage;
  out->key = key;
  job->out = out.get();
  const LswGlShader* raw = out.get();
  b.gl.emplace(key, std::move(out));
  g_gl_count.store(uint32_t(b.gl.size()), std::memory_order_relaxed);
  job->spirv_ms = spirv_ms;
  job->first_ms = ms_since(t_start);
  // The saved translations checked at boot stay here: a difference must stop the cache before more are used.
  if (xlate_async_on() && !have_saved) {
    xlate_async_submit(std::move(job));
    return raw;
  }
  if (!xlate_cross(*job)) {
    b.gl[key].reset();   // as before log114: the draw is not prepared
    return nullptr;
  }
  return raw;
}

// log140 's' (from lotr360-nx build 231, where pack_floats was 7.8 % of a turn thread's samples): runs of consecutive used registers
// are copied with one memcpy each (a full 256-register map: 4 copies of 1 KB instead of 256 of 16 B). Same bytes. Run 129: 3.2 % of
// the ring walker's heavy-frame samples. Without 's', or with LSWTCS_PACKRUNS=0: one register at a time (as before).
// LSWTCS_PACKCHECK=1: both, compared ([PACKCHECK] every 1,000,000 packs).
std::atomic<int> g_packruns_ab{0};
void pack_floats(const RegisterFile& regs, const Shader::ConstantRegisterMap& map, uint32_t base_reg,
                 std::vector<float>& out) {
  uint32_t n = 0;
  for (uint32_t i = 0; i < 4; ++i) n += xe::bit_count(map.float_bitmap[i]);
  if (!n) { out.assign(4, 0.0f); return; }   // a valid (non-empty) binding is still required
  out.resize(size_t(n) * 4);
  float* dst = out.data();
  static const bool env_old = [] { const char* e = getenv("LSWTCS_PACKRUNS"); return e && e[0] == '0'; }();
  if (!env_old && g_packruns_ab.load(std::memory_order_relaxed)) {
    for (uint32_t i = 0; i < 4; ++i) {
      uint64_t bits = map.float_bitmap[i];
      while (bits) {
        const uint32_t idx = uint32_t(__builtin_ctzll(bits));
        const uint64_t rest = ~(bits >> idx);   // the run ends at the first clear bit at or above idx
        const uint32_t run = rest ? uint32_t(__builtin_ctzll(rest)) : 64u - idx;
        std::memcpy(dst, &regs[base_reg + (i << 8) + (idx << 2)], size_t(run) * 4 * sizeof(float));
        dst += size_t(run) * 4;
        bits = (idx + run >= 64) ? 0 : (bits & ~((uint64_t(1) << (idx + run)) - 1));
      }
    }
    static const bool check = [] { const char* e = getenv("LSWTCS_PACKCHECK"); return e && e[0] == '1'; }();
    if (check) {
      static std::vector<float> ref; ref.resize(out.size()); float* q = ref.data();
      for (uint32_t i = 0; i < 4; ++i) {
        uint64_t bits = map.float_bitmap[i]; uint32_t idx;
        while (xe::bit_scan_forward(bits, &idx)) { bits = xe::clear_lowest_bit(bits); std::memcpy(q, &regs[base_reg + (i << 8) + (idx << 2)], 16); q += 4; }
      }
      static uint64_t packs = 0, bad = 0;
      bad += (q != ref.data() + ref.size()) || (dst != out.data() + out.size()) || std::memcmp(ref.data(), out.data(), out.size() * sizeof(float)) != 0;
      if (++packs % 1000000 == 0) { printf("[PACKCHECK] %llu packs compared, %llu differ\n", (unsigned long long)packs, (unsigned long long)bad); fflush(stdout); }
    }
    return;
  }
  for (uint32_t i = 0; i < 4; ++i) {
    uint64_t bits = map.float_bitmap[i];
    uint32_t idx;
    while (xe::bit_scan_forward(bits, &idx)) {
      bits = xe::clear_lowest_bit(bits);
      std::memcpy(dst, &regs[base_reg + (i << 8) + (idx << 2)], 4 * sizeof(float));
      dst += 4;
    }
  }
}

// DIAG (LSWTCS_PREPPROF=1): time per stage of lsw_gpu_prepare, [PREPPROF] every 20000 draws (steady clock; reading cntvct_el0 directly hung Eden).
inline uint64_t tick() { return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count()); }
bool prepprof_on() { static const bool on = [] { const char* e = getenv("LSWTCS_PREPPROF"); return e && e[0] == '1'; }(); return on; }
enum { PP_SHADERS, PP_MODS, PP_GLSL, PP_VIEW, PP_SYS, PP_FLOAT, PP_REST, PP_N };
uint64_t g_pp[PP_N], g_pp_draws;
const char* const kPpNames[PP_N] = {"shaders", "mods", "glsl", "viewport", "sysconst", "floats", "rest"};
struct PpMark {
  uint64_t t = 0; bool on = prepprof_on();
  PpMark() { if (on) t = tick(); }
  void operator()(int k) { if (!on) return; const uint64_t n = tick(); g_pp[k] += n - t; t = n; }
};
void pp_report() {
  if (!prepprof_on() || ++g_pp_draws % 20000) return;
  char b[400]; int n = snprintf(b, sizeof b, "[PREPPROF] %llu draws, us per draw:", (unsigned long long)g_pp_draws);
  for (int k = 0; k < PP_N; ++k) n += snprintf(b + n, sizeof b - n, " %s %.3f", kPpNames[k], g_pp[k] / 1e3 / 20000.0);
  printf("%s\n", b); fflush(stdout);
  for (auto& x : g_pp) x = 0;
}

// ---- Reuse of the previous draw's preparation (LSWTCS_PREPMEMO=1, or state P of LSWTCS_ABSTATES) ------------------------------
// Consecutive draws mostly share shaders and render state. While no state register has changed (LswRegGens) and the shaders are the same, this
// draw's translations, viewport, scissor and system constants are the previous draw's, which stay in the bridge and in the caller's `out`;
// only what depends on what did change is computed again: texture state and vertex ranges on a fetch constant change, floats on a float change.
// Run 8: this path was about 13 % of the turn in heavy scenes. Every 256th reuse the full path runs as well and the two are compared; the first
// difference prints [PREPMEMO] MISMATCH and turns the reuse off for the session, so a wrong reuse lasts one draw.
struct PrepMemo {
  const LswGpuDraw* out = nullptr;
  const uint32_t* vs_ucode = nullptr; const uint32_t* ps_ucode = nullptr;
  uint32_t vs_dwords = 0, ps_dwords = 0, index_endian = 0, initiator = 0;
  uint32_t state = 0, floats = 0, fetch = 0, epoch = 0;
  SpirvShader* vs = nullptr; SpirvShader* ps_given = nullptr; SpirvShader* ps = nullptr;
  bool vs_unsigned = false, ps_unsigned = false;
};
PrepMemo g_memo;
std::atomic<bool> g_prep_memo_on{[] { const char* e = getenv("LSWTCS_PREPMEMO"); return e && e[0] == '1'; }()};
bool g_prep_memo_broken = false;
uint64_t g_pm_calls = 0, g_pm_reused = 0, g_pm_fetch = 0, g_pm_floats = 0, g_pm_checks = 0;

bool textures_unsigned(const RegisterFile& regs, const Shader& s) {
  for (const auto& tb : s.texture_bindings()) {
    const auto fetch = regs.GetTextureFetch(tb.fetch_constant);
    const uint32_t signs = texture_util::SwizzleSigns(fetch);
    if (!signs) continue;
    // [GLSIGNS]: what reaches the signed translations. The replay binds one texture to both the unsigned and signed
    // units, so a truly signed component (1) would read as unsigned; biased (2) and gamma (3) use the unsigned one.
    static std::unordered_map<uint64_t, bool> seen;
    bool& known = seen[(uint64_t(signs) << 8) | uint64_t(fetch.format)];
    if (!known) {
      known = true;
      printf("[GLSIGNS] format %u signs %02X (2 bits per component: 1 signed, 2 biased, 3 gamma)\n", uint32_t(fetch.format), signs);
      fflush(stdout);
    }
    return false;
  }
  return true;
}
// Texture signs and host swizzles per used fetch constant (no image-view swizzle in GL here).
void fill_texture_state(const RegisterFile& regs, const SpirvShader& vs, const SpirvShader* ps, SysConst& sc) {
  uint32_t used_tex = vs.GetUsedTextureMaskAfterTranslation() | (ps ? ps->GetUsedTextureMaskAfterTranslation() : 0);
  uint32_t ti;
  while (xe::bit_scan_forward(used_tex, &ti)) {
    used_tex = xe::clear_lowest_bit(used_tex);
    const auto fetch = regs.GetTextureFetch(ti);
    const uint32_t sign_shift = 8 * (ti & 3);
    sc.texture_swizzled_signs[ti >> 2] |= uint32_t(texture_util::SwizzleSigns(fetch)) << sign_shift;
    const uint32_t swz_shift = 12 * (ti & 1);
    sc.texture_swizzles[ti >> 1] |=
        (lsw_gpu_texture_mapping(&regs[XE_GPU_REG_SHADER_CONSTANT_FETCH_00_0 + ti * 6]) & 0xFFFu) << swz_shift;
  }
}
// Vertex buffer ranges the VS fetches from shared memory.
void fill_vertex_ranges(const RegisterFile& regs, const SpirvShader& vs, LswGpuDraw* out) {
  out->vfetch_count = 0;
  const auto& cmv = vs.constant_register_map();
  for (uint32_t i = 0; i < xe::countof(cmv.vertex_fetch_bitmap); ++i) {
    uint32_t bits = cmv.vertex_fetch_bitmap[i], j;
    while (xe::bit_scan_forward(bits, &j)) {
      bits = xe::clear_lowest_bit(bits);
      xenos::xe_gpu_vertex_fetch_t vf = regs.GetVertexFetch(i * 32 + j);
      if (vf.type != xenos::FetchConstantType::kVertex) continue;
      if (out->vfetch_count < LSW_GPU_MAX_VFETCH) {
        out->vfetch_addr[out->vfetch_count] = vf.address << 2;
        out->vfetch_size[out->vfetch_count] = vf.size << 2;
        ++out->vfetch_count;
      }
    }
  }
}
// Slots holding vertex fetches stay zero, so a new vertex buffer does not make a new block.
void fill_fetch_derived(Bridge& b, const uint32_t* regs_in) {
  bool changed = false;
  for (uint32_t slot = 0; slot < 32; ++slot) {
    const uint32_t* words = &regs_in[XE_GPU_REG_SHADER_CONSTANT_FETCH_00_0 + slot * 6];
    const uint32_t type = words[0] & 3u;
    uint32_t* seen = b.derived_words[slot];
    if (seen[0] == type && seen[1] == words[2] && seen[2] == words[3] && seen[3] == words[4]) continue;
    const bool was_texture = seen[0] != 3u;
    seen[0] = type; seen[1] = words[2]; seen[2] = words[3]; seen[3] = words[4];
    float* out = &b.fetch_derived[slot * 4];
    if (type == 3u) {   // xenos::FetchConstantType::kVertex
      if (was_texture) { std::memset(out, 0, 4 * sizeof(float)); changed = true; }
      continue;
    }
    lsw_fetch_derived(words, out);
    changed = true;
  }
  if (changed || !b.derived_token) b.derived_token = ++b.next_token;
}
void pack_all_floats(Bridge& b, const RegisterFile& regs, const SpirvShader& vs, const SpirvShader* ps, LswGpuDraw* out) {
  pack_floats(regs, vs.constant_register_map(), XE_GPU_REG_SHADER_CONSTANT_000_X, b.vs_float);
  if (ps) pack_floats(regs, ps->constant_register_map(), XE_GPU_REG_SHADER_CONSTANT_256_X, b.ps_float);
  else b.ps_float.assign(4, 0.0f);
  out->vs_float = b.vs_float.data(); out->vs_float_count = uint32_t(b.vs_float.size() / 4);
  out->ps_float = b.ps_float.data(); out->ps_float_count = uint32_t(b.ps_float.size() / 4);
  b.vs_float_token = ++b.next_token;
  b.ps_float_token = ++b.next_token;
}
void set_tokens(const Bridge& b, LswGpuDraw* out) {
  if (!g_prep_memo_on.load(std::memory_order_relaxed)) { std::memset(out->cb_token, 0, sizeof out->cb_token); return; }
  out->cb_token[0] = b.sys_token;
  out->cb_token[1] = b.vs_float_token;
  out->cb_token[2] = b.ps_float_token;
  out->cb_token[3] = g_lsw_reg_gens.boolloop;
  out->cb_token[4] = g_lsw_reg_gens.fetch;
  out->cb_token[5] = b.derived_token;
}
int prepare_full(Bridge& b, const uint32_t* regs_in, const uint32_t* vs_ucode_be, uint32_t vs_dwords,
                 const uint32_t* ps_ucode_be, uint32_t ps_dwords, uint32_t index_endian, LswGpuDraw* out);
// Where a comparison failed, for the [PREPMEMO] line.
char g_memo_detail[96];
// By bits: a NaN constant differs from itself as a float, and run 10's reuse turned itself off on "vertex floats" after 1,275 clean checks,
// which that would explain. The same bits always make the same draw.
bool floats_differ(const std::vector<float>& now, const std::vector<float>& saved) {
  if (now.size() != saved.size()) {
    snprintf(g_memo_detail, sizeof g_memo_detail, ": %zu values, was %zu", now.size(), saved.size());
    return true;
  }
  if (now.empty() || !std::memcmp(now.data(), saved.data(), now.size() * sizeof(float))) return false;
  size_t i = 0;
  while (!std::memcmp(&now[i], &saved[i], sizeof(float))) ++i;
  uint32_t a, b;
  std::memcpy(&a, &now[i], 4);
  std::memcpy(&b, &saved[i], 4);
  snprintf(g_memo_detail, sizeof g_memo_detail, ": value %zu of %zu is %08X, was %08X", i, now.size(), a, b);
  return true;
}
// Field by field: the arrays are valid only up to their counts. Returns the first field that differs, or null.
const char* memo_differs(const LswGpuDraw& a, const Bridge& b, const LswGpuDraw& saved, const uint8_t* saved_sys,
                         const std::vector<float>& saved_vs, const std::vector<float>& saved_ps, const float* saved_derived) {
  if (a.vs_dxbc != saved.vs_dxbc || a.vs_key != saved.vs_key) return "vertex shader";
  if (a.ps_dxbc != saved.ps_dxbc || a.ps_key != saved.ps_key) return "pixel shader";
  if (a.ps_writes_depth != saved.ps_writes_depth || a.ps_color_targets != saved.ps_color_targets) return "pixel shader outputs";
  if (a.primitive_polygonal != saved.primitive_polygonal || a.gs_key_bits != saved.gs_key_bits) return "primitive";
  if (std::memcmp(a.viewport, saved.viewport, sizeof a.viewport) || std::memcmp(a.scissor, saved.scissor, sizeof a.scissor)) return "viewport";
  if (std::memcmp(b.sys_block, saved_sys, sizeof b.sys_block)) return "system constants";
  if (floats_differ(b.vs_float, saved_vs)) return "vertex floats";
  if (floats_differ(b.ps_float, saved_ps)) return "pixel floats";
  if (a.vfetch_count != saved.vfetch_count || std::memcmp(a.vfetch_addr, saved.vfetch_addr, a.vfetch_count * 4) ||
      std::memcmp(a.vfetch_size, saved.vfetch_size, a.vfetch_count * 4)) return "vertex ranges";
  if (a.vs_tex_count != saved.vs_tex_count || a.ps_tex_count != saved.ps_tex_count || a.vs_smp_count != saved.vs_smp_count || a.ps_smp_count != saved.ps_smp_count) return "binding counts";
  if (std::memcmp(a.vs_tex, saved.vs_tex, a.vs_tex_count * sizeof a.vs_tex[0]) || std::memcmp(a.ps_tex, saved.ps_tex, a.ps_tex_count * sizeof a.ps_tex[0]) ||
      std::memcmp(a.vs_smp, saved.vs_smp, a.vs_smp_count * sizeof a.vs_smp[0]) || std::memcmp(a.ps_smp, saved.ps_smp, a.ps_smp_count * sizeof a.ps_smp[0])) return "bindings";
  if (std::memcmp(b.fetch_derived, saved_derived, sizeof b.fetch_derived)) return "derived fetch values";
  return nullptr;
}

}  // namespace

// [HEAP] (log73): guest shaders known, their GL translations, address memo entries and how often the memo was cleared.
extern "C" void lsw_bridge_counts(uint32_t* shaders, uint32_t* translations, uint32_t* memo, uint32_t* memo_clears) {
  *shaders = g_shader_count.load(std::memory_order_relaxed);
  *translations = g_gl_count.load(std::memory_order_relaxed);
  *memo = g_memo_size.load(std::memory_order_relaxed);
  *memo_clears = g_memo_clears.load(std::memory_order_relaxed);
}

extern "C" uint32_t lsw_gpu_system_constants_size(void) {
  return kLswGlClipPlaneOffset + kLswGlClipPlaneSize;
}

// Viewport and scissor exactly as lsw_gpu_prepare computes them (kernel_stubs.cpp walk-time tile skipping: a
// repeated tile's draw reuses tile 0's record and only needs these for its own window offset).
extern "C" void lsw_gpu_tile_state(const uint32_t* regs_in, uint32_t ps_writes_depth, float viewport[6],
                                   uint32_t scissor_out[4], void* sys);
extern "C" void lsw_gpu_viewport_scissor(const uint32_t* regs_in, uint32_t ps_writes_depth, float viewport[6],
                                         uint32_t scissor_out[4]) {
  lsw_gpu_tile_state(regs_in, ps_writes_depth, viewport, scissor_out, nullptr);
}
// A later tile's draw recorded as a copy of tile 0's (kernel_stubs.cpp walk-time tile skipping): the walk checked that
// every register but the tile's window offset / scissor and resolve destination equals tile 0's, so of the system
// constants only what lsw_gpu_prepare derives from the viewport differs: NDC scale and offset, and the point-sprite
// radius (point lists). Patched here into the copy of tile 0's block, the copy draws this tile exactly as a full
// record would (needed when the replay does not untile the group, gl_backend.cpp).
extern "C" void lsw_gpu_tile_state(const uint32_t* regs_in, uint32_t ps_writes_depth, float viewport[6],
                                   uint32_t scissor_out[4], void* sys) {
  const RegisterFile& regs = *reinterpret_cast<const RegisterFile*>(regs_in);
  draw_util::ViewportInfo viewport_info;
  draw_util::GetViewportInfoArgs gviargs{};
  gviargs.Setup(1, 1, divisors::MagicDiv(1), divisors::MagicDiv(1), true, 16384, 16384, false,
                draw_util::GetNormalizedDepthControl(regs), false, true, ps_writes_depth != 0);
  gviargs.SetupRegisterValues(regs);
  draw_util::GetHostViewportInfo(&gviargs, viewport_info);
  viewport[0] = float(viewport_info.xy_offset[0]);
  viewport[1] = float(viewport_info.xy_offset[1]);
  viewport[2] = float(viewport_info.xy_extent[0]);
  viewport[3] = float(viewport_info.xy_extent[1]);
  viewport[4] = viewport_info.z_min;
  viewport[5] = viewport_info.z_max;
  draw_util::Scissor scissor;
  draw_util::GetScissor(regs, scissor);
  scissor_out[0] = scissor.offset[0]; scissor_out[1] = scissor.offset[1];
  scissor_out[2] = scissor.extent[0]; scissor_out[3] = scissor.extent[1];
  if (sys) {
    SysConst& sc = *static_cast<SysConst*>(sys);
    for (uint32_t i = 0; i < 3; ++i) {
      sc.ndc_scale[i] = viewport_info.ndc_scale[i];
      sc.ndc_offset[i] = viewport_info.ndc_offset[i];
    }
    if (regs.Get<reg::VGT_DRAW_INITIATOR>().prim_type == xenos::PrimitiveType::kPointList) {
      sc.point_screen_diameter_to_ndc_radius[0] = 1.0f / std::max(viewport_info.xy_extent[0], uint32_t(1));
      sc.point_screen_diameter_to_ndc_radius[1] = 1.0f / std::max(viewport_info.xy_extent[1], uint32_t(1));
    }
  }
}

uint64_t lsw_gl_tile_system_key(const void* data, uint32_t size, bool points, uint64_t seed) {
  if (!data || size != kLswGlClipPlaneOffset + kLswGlClipPlaneSize) return 0;
  uint8_t block[kLswGlClipPlaneOffset + kLswGlClipPlaneSize];
  std::memcpy(block, data, sizeof block);
  std::memset(block + offsetof(SysConst, ndc_scale), 0, sizeof(SysConst::ndc_scale));
  std::memset(block + offsetof(SysConst, ndc_offset), 0, sizeof(SysConst::ndc_offset));
  if (points) std::memset(block + offsetof(SysConst, point_screen_diameter_to_ndc_radius), 0,
                          sizeof(SysConst::point_screen_diameter_to_ndc_radius));
  return XXH3_64bits_withSeed(block, sizeof block, seed);
}

namespace {
int prepare_full(Bridge& b, const uint32_t* regs_in, const uint32_t* vs_ucode_be, uint32_t vs_dwords,
                 const uint32_t* ps_ucode_be, uint32_t ps_dwords, uint32_t index_endian, LswGpuDraw* out) {
  static_assert(std::is_standard_layout_v<RegisterFile> &&
                    sizeof(RegisterFile) == sizeof(uint32_t) * RegisterFile::kRegisterCount,
                "RegisterFile must be a plain register array");
  const RegisterFile& regs = *reinterpret_cast<const RegisterFile*>(regs_in);
  PpMark pm;
  // Only the scalar fields are cleared: the arrays (vertex fetch ranges, texture / sampler bindings, ~2.5 KB of the
  // ~2.9 KB struct) are filled up to their counts and read only that far, and clearing them on every draw was a
  // measurable part of the GPU-command thread's record time.
  std::memset(out, 0, offsetof(LswGpuDraw, vfetch_addr));
  out->vs_tex_count = out->ps_tex_count = out->vs_smp_count = out->ps_smp_count = 0;
  std::memset(&out->viewport, 0, sizeof(*out) - offsetof(LswGpuDraw, viewport));

  SpirvShader* vs = get_shader(b, xenos::ShaderType::kVertex, vs_ucode_be, vs_dwords);
  if (!vs || !vs->is_ucode_analyzed()) return 0;
  const bool primitive_polygonal = draw_util::IsPrimitivePolygonal(regs);
  SpirvShader* ps = nullptr;
  SpirvShader* ps_given = nullptr;
  if (ps_ucode_be && ps_dwords && draw_util::IsRasterizationPotentiallyDone(regs, primitive_polygonal)) {
    ps = ps_given = get_shader(b, xenos::ShaderType::kPixel, ps_ucode_be, ps_dwords);
    if (ps && !draw_util::IsPixelShaderNeededWithRasterization(*ps, regs)) ps = nullptr;
  }
  pm(PP_SHADERS);
  const reg::RB_DEPTHCONTROL normalized_depth_control = draw_util::GetNormalizedDepthControl(regs);
  const auto prim_type = regs.Get<reg::VGT_DRAW_INITIATOR>().prim_type;

  // ── Shader modifications (VulkanPipelineCache::GetCurrent*ShaderModification) ──
  uint32_t ps_param_gen_pos = UINT32_MAX;
  const uint32_t interpolator_mask =
      ps ? (vs->writes_interpolators() &
            ps->GetInterpolatorInputMask(regs.Get<reg::SQ_PROGRAM_CNTL>(), regs.Get<reg::SQ_CONTEXT_MISC>(),
                                         ps_param_gen_pos))
         : 0;
  SpirvShaderTranslator::Modification vs_mod(b.translator->GetDefaultVertexShaderModification(
      vs->GetDynamicAddressableRegisterCount(regs.Get<reg::SQ_PROGRAM_CNTL>().vs_num_reg),
      Shader::HostVertexShaderType::kVertex));
  vs_mod.vertex.interpolator_mask = interpolator_mask;
  const auto pa_cl_clip_cntl = regs.Get<reg::PA_CL_CLIP_CNTL>();
  const uint32_t user_clip_planes = pa_cl_clip_cntl.clip_disable ? 0 : pa_cl_clip_cntl.ucp_ena;
  vs_mod.vertex.user_clip_plane_count = xe::bit_count(user_clip_planes);
  vs_mod.vertex.user_clip_plane_cull = uint32_t(user_clip_planes && pa_cl_clip_cntl.ucp_cull_only_ena);
  vs_mod.vertex.output_point_parameters =
      uint32_t((vs->writes_point_size_edge_flag_kill_vertex() & 0b001) && prim_type == xenos::PrimitiveType::kPointList);

  SpirvShaderTranslator::Modification ps_mod(0);
  if (ps) {
    ps_mod = SpirvShaderTranslator::Modification(b.translator->GetDefaultPixelShaderModification(
        ps->GetDynamicAddressableRegisterCount(regs.Get<reg::SQ_PROGRAM_CNTL>().ps_num_reg)));
    ps_mod.pixel.interpolator_mask = interpolator_mask;
    ps_mod.pixel.interpolators_centroid =
        interpolator_mask & ~xenos::GetInterpolatorSamplingPattern(
                                regs.Get<reg::RB_SURFACE_INFO>().msaa_samples,
                                regs.Get<reg::SQ_CONTEXT_MISC>().sc_sample_cntl,
                                regs.Get<reg::SQ_INTERPOLATOR_CNTL>().sampling_pattern);
    if (ps_param_gen_pos < xenos::kMaxInterpolators) {
      ps_mod.pixel.param_gen_enable = 1;
      ps_mod.pixel.param_gen_interpolator = ps_param_gen_pos;
      ps_mod.pixel.param_gen_point = uint32_t(prim_type == xenos::PrimitiveType::kPointList);
    }
    // Early-fragment-tests hint under the Vulkan path's conditions (LSWTCS_GLEARLYZ, default on; =0 = no hint).
    // Without it every translation keeps the runtime alpha test, whose discard marks the program as killing
    // pixels (nvc0_program.c), even in draws with the test off. The price: such a shader can have two programs.
    {
      static const bool early_z = [] { const char* e = getenv("LSWTCS_GLEARLYZ"); return !(e && e[0] == '0'); }();
      const bool hint = early_z && ps->implicit_early_z_write_allowed() &&
                        (!ps->writes_color_target(0) ||
                         !draw_util::DoesCoverageDependOnAlpha(regs.Get<reg::RB_COLORCONTROL>()));
      ps_mod.pixel.depth_stencil_mode = hint ? SpirvShaderTranslator::Modification::DepthStencilMode::kEarlyHint
                                             : SpirvShaderTranslator::Modification::DepthStencilMode::kNoModifiers;
      static uint64_t draws = 0, hinted = 0;
      hinted += hint;
      if ((++draws % 100000) == 0) {
        printf("[GLEARLYZ] %llu of %llu draws with the early hint\n", (unsigned long long)hinted, (unsigned long long)draws);
        fflush(stdout);
      }
    }
    ps_mod.pixel.rt0_blend_rgb_factor_for_premult = xenos::BlendFactor::kOne;
    ps_mod.pixel.rt0_blend_a_factor_for_premult = xenos::BlendFactor::kOne;
    if (ps->writes_color_target(0)) {
      auto bc = regs.Get<reg::RB_BLENDCONTROL>(reg::RB_BLENDCONTROL::rt_register_indices[0]);
      if ((bc.color_comb_fcn == xenos::BlendOp::kMin || bc.color_comb_fcn == xenos::BlendOp::kMax) &&
          bc.color_srcblend == xenos::BlendFactor::kSrcAlpha && bc.color_destblend == xenos::BlendFactor::kOne)
        ps_mod.pixel.rt0_blend_rgb_factor_for_premult = xenos::BlendFactor::kSrcAlpha;
      if ((bc.alpha_comb_fcn == xenos::BlendOp::kMin || bc.alpha_comb_fcn == xenos::BlendOp::kMax) &&
          bc.alpha_srcblend == xenos::BlendFactor::kSrcAlpha && bc.alpha_destblend == xenos::BlendFactor::kOne)
        ps_mod.pixel.rt0_blend_a_factor_for_premult = xenos::BlendFactor::kSrcAlpha;
    }
  }
  // Specialisation: all textures of the shader unsigned in this draw (every texture in the hub) ->
  // fetches without the signed / biased / gamma paths (SpirvShaderTranslator::LswTexturesUnsigned).
  const bool vs_unsigned = textures_unsigned(regs, *vs), ps_unsigned = ps && textures_unsigned(regs, *ps);
  if (vs_unsigned) vs_mod.value |= SpirvShaderTranslator::Modification::kLswTexturesUnsigned;
  if (ps_unsigned) ps_mod.value |= SpirvShaderTranslator::Modification::kLswTexturesUnsigned;

  pm(PP_MODS);
  const LswGlShader* vs_gl = get_glsl(b, *vs, vs_mod.value, kLswGlVertex);
  if (!vs_gl) return 0;
  const LswGlShader* ps_gl = ps ? get_glsl(b, *ps, ps_mod.value, kLswGlPixel) : nullptr;
  if (ps && !ps_gl) ps = nullptr;

  out->vs_dxbc = vs_gl; out->vs_dxbc_size = 1; out->vs_key = vs_gl->key;
  if (ps_gl) {
    out->ps_dxbc = ps_gl; out->ps_dxbc_size = 1; out->ps_key = ps_gl->key;
    out->ps_writes_depth = ps->writes_depth() ? 1 : 0;
    out->ps_color_targets = ps->writes_color_targets();
  }
  out->primitive_polygonal = primitive_polygonal ? 1 : 0;
  // Geometry shader key bits (VulkanPipelineCache::GetGeometryShaderKey without the type, which the
  // recorder passes separately): interpolator count 2-6, user clip planes 7, cull 8, vertex kill 9,
  // point size 10, point coordinates 11.
  out->gs_key_bits = (uint32_t(xe::bit_count(interpolator_mask)) & 31u) << 2 |
                     uint32_t(vs_mod.vertex.user_clip_plane_count > 0) << 7 |
                     uint32_t(vs_mod.vertex.user_clip_plane_cull) << 8 |
                     uint32_t(vs_mod.vertex.output_point_parameters) << 10 |
                     uint32_t(ps ? ps_mod.pixel.param_gen_point : 0) << 11;

  pm(PP_GLSL);
  // ── Viewport / scissor (same arguments as the PC bridge: GL with upper-left clip control behaves
  //    like D3D) ──
  draw_util::ViewportInfo viewport_info;
  draw_util::GetViewportInfoArgs gviargs{};
  gviargs.Setup(1, 1, divisors::MagicDiv(1), divisors::MagicDiv(1), true, 16384, 16384, false,
                normalized_depth_control, false, true, ps && ps->writes_depth());
  gviargs.SetupRegisterValues(regs);
  draw_util::GetHostViewportInfo(&gviargs, viewport_info);
  out->viewport[0] = float(viewport_info.xy_offset[0]);
  out->viewport[1] = float(viewport_info.xy_offset[1]);
  out->viewport[2] = float(viewport_info.xy_extent[0]);
  out->viewport[3] = float(viewport_info.xy_extent[1]);
  out->viewport[4] = viewport_info.z_min;
  out->viewport[5] = viewport_info.z_max;
  draw_util::Scissor scissor;
  draw_util::GetScissor(regs, scissor);
  out->scissor[0] = scissor.offset[0]; out->scissor[1] = scissor.offset[1];
  out->scissor[2] = scissor.extent[0]; out->scissor[3] = scissor.extent[1];

  pm(PP_VIEW);
  // ── System constants (VulkanCommandProcessor::UpdateSystemConstantValues, host RT subset) ──
  std::memset(b.sys_block, 0, sizeof(b.sys_block));
  SysConst& sc = *reinterpret_cast<SysConst*>(b.sys_block);
  ClipConst& cc = *reinterpret_cast<ClipConst*>(b.sys_block + kLswGlClipPlaneOffset);
  const auto pa_cl_vte_cntl = regs.Get<reg::PA_CL_VTE_CNTL>();
  const auto rb_colorcontrol = regs.Get<reg::RB_COLORCONTROL>();
  const auto rb_depth_info = regs.Get<reg::RB_DEPTH_INFO>();
  const auto rb_surface_info = regs.Get<reg::RB_SURFACE_INFO>();
  uint32_t flags = 0;
  if (pa_cl_vte_cntl.vtx_xy_fmt) flags |= SpirvShaderTranslator::kSysFlag_XYDividedByW;
  if (pa_cl_vte_cntl.vtx_z_fmt) flags |= SpirvShaderTranslator::kSysFlag_ZDividedByW;
  if (pa_cl_vte_cntl.vtx_w0_fmt) flags |= SpirvShaderTranslator::kSysFlag_WNotReciprocal;
  if (primitive_polygonal) flags |= SpirvShaderTranslator::kSysFlag_PrimitivePolygonal;
  if (draw_util::IsPrimitiveLine(regs)) flags |= SpirvShaderTranslator::kSysFlag_PrimitiveLine;
  flags |= uint32_t(rb_surface_info.msaa_samples) << SpirvShaderTranslator::kSysFlag_MsaaSamples_Shift;
  if (rb_depth_info.depth_format == xenos::DepthRenderTargetFormat::kD24FS8)
    flags |= SpirvShaderTranslator::kSysFlag_DepthFloat24;
  const xenos::CompareFunction alpha_test_function =
      rb_colorcontrol.alpha_test_enable ? rb_colorcontrol.alpha_func : xenos::CompareFunction::kAlways;
  flags |= uint32_t(alpha_test_function) << SpirvShaderTranslator::kSysFlag_AlphaPassIfLess_Shift;
  for (uint32_t i = 0; i < 4; ++i) {
    auto ci = regs.Get<reg::RB_COLOR_INFO>(reg::RB_COLOR_INFO::rt_register_indices[i]);
    if (ci.color_format == xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA)
      flags |= SpirvShaderTranslator::kSysFlag_ConvertColor0ToGamma << i;
    sc.color_exp_bias[i] = xe::memory::Reinterpret<float>(int32_t(0x3F800000 + (int32_t(ci.color_exp_bias) << 23)));
  }
  sc.flags = flags;
  sc.vertex_index_endian = xenos::Endian(index_endian & 3);
  sc.vertex_base_index = regs.Get<int32_t>(XE_GPU_REG_VGT_INDX_OFFSET);
  for (uint32_t i = 0; i < 3; ++i) {
    sc.ndc_scale[i] = viewport_info.ndc_scale[i];
    sc.ndc_offset[i] = viewport_info.ndc_offset[i];
  }
  if (user_clip_planes) {
    float* wp = cc.user_clip_planes[0];
    uint32_t rem = user_clip_planes, k;
    while (xe::bit_scan_forward(rem, &k)) {
      rem = xe::clear_lowest_bit(rem);
      if (k >= 6) continue;
      std::memcpy(wp, &regs[XE_GPU_REG_PA_CL_UCP_0_X + k * 4], 4 * sizeof(float));
      wp += 4;
    }
  }
  if (prim_type == xenos::PrimitiveType::kPointList) {
    const auto minmax = regs.Get<reg::PA_SU_POINT_MINMAX>();
    const auto size = regs.Get<reg::PA_SU_POINT_SIZE>();
    sc.point_vertex_diameter_min = float(minmax.min_size) * (2.0f / 16.0f);
    sc.point_vertex_diameter_max = float(minmax.max_size) * (2.0f / 16.0f);
    sc.point_constant_diameter[0] = float(size.width) * (2.0f / 16.0f);
    sc.point_constant_diameter[1] = float(size.height) * (2.0f / 16.0f);
    sc.point_screen_diameter_to_ndc_radius[0] = 1.0f / std::max(viewport_info.xy_extent[0], uint32_t(1));
    sc.point_screen_diameter_to_ndc_radius[1] = 1.0f / std::max(viewport_info.xy_extent[1], uint32_t(1));
  }
  fill_texture_state(regs, *vs, ps, sc);
  uint32_t ti;
  if (ucode_dump_on()) {   // DIAG: distinct texture states (signs, host swizzle) per shader pair
    static std::unordered_map<uint64_t, bool> seen;
    char line[512];
    int n = snprintf(line, sizeof line, "[GLTEXSTATE] %016llX %016llX:", (unsigned long long)vs->ucode_data_hash(),
                     (unsigned long long)(ps ? ps->ucode_data_hash() : 0));
    uint64_t h = vs->ucode_data_hash() * 31 + (ps ? ps->ucode_data_hash() : 0);
    uint32_t rem = vs->GetUsedTextureMaskAfterTranslation() | (ps ? ps->GetUsedTextureMaskAfterTranslation() : 0);
    while (xe::bit_scan_forward(rem, &ti)) {
      rem = xe::clear_lowest_bit(rem);
      const uint32_t signs = (sc.texture_swizzled_signs[ti >> 2] >> (8 * (ti & 3))) & 0xFF;
      const uint32_t swz = (sc.texture_swizzles[ti >> 1] >> (12 * (ti & 1))) & 0xFFF;
      h = (h * 1099511628211ull) ^ (uint64_t(ti) << 32 | signs << 12 | swz);
      if (n < int(sizeof line) - 24) n += snprintf(line + n, sizeof line - n, " t%u s%02X w%03X", ti, signs, swz);
    }
    if (!seen[h]) { seen[h] = true; printf("%s\n", line); fflush(stdout); }
  }
  sc.textures_resolved = 0;
  sc.alpha_test_reference = regs.Get<float>(XE_GPU_REG_RB_ALPHA_REF);
  sc.alpha_to_mask = rb_colorcontrol.alpha_to_mask_enable ? (rb_colorcontrol.value >> 24) | (1 << 8) : 0;
  out->system_constants = b.sys_block;
  out->system_constants_size = uint32_t(sizeof(b.sys_block));
  b.sys_token = ++b.next_token;

  pm(PP_SYS);
  // ── Float / bool+loop / fetch constants ──
  pack_all_floats(b, regs, *vs, ps, out);
  // Bool / loop constants straight from the register file (the recorder copies them into the frame right away).
  out->bool_loop = &regs[XE_GPU_REG_SHADER_CONSTANT_BOOL_000_031];
  // Fetch constants straight from the register file too. (Masking the slots the shaders do not read changed nothing,
  // Eden hub 2026-10-11: the previous draw's block was reused 34 % of the time either way, since the slots that change
  // between draws are the used vertex fetches: every mesh has its own vertex buffer.)
  out->fetch = &regs[XE_GPU_REG_SHADER_CONSTANT_FETCH_00_0];
  fill_fetch_derived(b, regs_in);
  out->fetch_derived = b.fetch_derived;

  pm(PP_FLOAT);
  fill_vertex_ranges(regs, *vs, out);

  // ── Texture / sampler bindings (the recorder copies these; the GL replay uses the shader's units) ──
  auto fill = [&](const SpirvShader& s, LswGpuTexBinding* tex, uint32_t& nt, LswGpuSamplerBinding* smp, uint32_t& ns) {
    nt = 0;
    for (const auto& tb : s.GetTextureBindingsAfterTranslation())
      if (nt < LSW_GPU_MAX_TEX) tex[nt++] = {tb.fetch_constant, uint32_t(tb.dimension), tb.is_signed ? 1u : 0u};
    ns = 0;
    for (const auto& sb : s.GetSamplerBindingsAfterTranslation())
      if (ns < LSW_GPU_MAX_TEX)
        smp[ns++] = {sb.fetch_constant, uint32_t(sb.mag_filter), uint32_t(sb.min_filter), uint32_t(sb.mip_filter),
                     uint32_t(sb.aniso_filter)};
  };
  fill(*vs, out->vs_tex, out->vs_tex_count, out->vs_smp, out->vs_smp_count);
  if (ps) fill(*ps, out->ps_tex, out->ps_tex_count, out->ps_smp, out->ps_smp_count);
  pm(PP_REST);
  pp_report();
  set_tokens(b, out);
  PrepMemo& m = g_memo;
  m.out = out; m.vs_ucode = vs_ucode_be; m.ps_ucode = ps_ucode_be; m.vs_dwords = vs_dwords; m.ps_dwords = ps_dwords;
  m.index_endian = index_endian; m.initiator = regs_in[XE_GPU_REG_VGT_DRAW_INITIATOR] & 0xFFFFu;
  m.state = g_lsw_reg_gens.state; m.floats = g_lsw_reg_gens.floats; m.fetch = g_lsw_reg_gens.fetch; m.epoch = lsw_gpu_shm_epoch();
  m.vs = vs; m.ps_given = ps_given; m.ps = ps; m.vs_unsigned = vs_unsigned; m.ps_unsigned = ps_unsigned;
  return 1;
}
}  // namespace

extern "C" void lsw_prep_memo_set(int on) { g_prep_memo_on.store(on != 0 && !g_prep_memo_broken, std::memory_order_relaxed); }
extern "C" void lsw_pbskip_set(int on);   // kernel_stubs.cpp
// log140: the letter 's' turns both constant-path cuts on: run packing here and put_block's skipped compares (lsw_gpu_frame.h).
// LSWTCS_PBSKIP=0 keeps every compare whatever the letter.
extern "C" void lsw_constpath_ab_set(int on) {
  g_packruns_ab.store(on ? 1 : 0, std::memory_order_relaxed);
  static const bool env_off = [] { const char* e = getenv("LSWTCS_PBSKIP"); return e && e[0] == '0'; }();
  lsw_pbskip_set(on && !env_off);
}

extern "C" int lsw_gpu_prepare(const uint32_t* regs_in, const uint32_t* vs_ucode_be, uint32_t vs_dwords,
                               const uint32_t* ps_ucode_be, uint32_t ps_dwords, uint32_t index_endian,
                               uint32_t rt_width, uint32_t rt_height, LswGpuDraw* out) {
  (void)rt_width; (void)rt_height;
  if (!regs_in || !vs_ucode_be || !vs_dwords || !out) return 0;
  Bridge& b = bridge();
  PrepMemo& m = g_memo;
  const bool on = g_prep_memo_on.load(std::memory_order_relaxed);
  bool same = on && m.out == out && m.state == g_lsw_reg_gens.state && m.vs_ucode == vs_ucode_be && m.ps_ucode == ps_ucode_be &&
              m.vs_dwords == vs_dwords && m.ps_dwords == ps_dwords && m.index_endian == index_endian &&
              m.initiator == (regs_in[XE_GPU_REG_VGT_DRAW_INITIATOR] & 0xFFFFu);
  if (same && m.epoch != lsw_gpu_shm_epoch()) {   // guest code has run: the shaders' bytes need looking at
    same = get_shader(b, xenos::ShaderType::kVertex, vs_ucode_be, vs_dwords) == m.vs &&
           (!m.ps_given || get_shader(b, xenos::ShaderType::kPixel, ps_ucode_be, ps_dwords) == m.ps_given);
    if (same) m.epoch = lsw_gpu_shm_epoch();
  }
  const RegisterFile& regs = *reinterpret_cast<const RegisterFile*>(regs_in);
  if (same && m.fetch != g_lsw_reg_gens.fetch &&
      (textures_unsigned(regs, *m.vs) != m.vs_unsigned || (m.ps && textures_unsigned(regs, *m.ps) != m.ps_unsigned))) same = false;
  ++g_pm_calls;
  if (on && !(g_pm_calls % 100000)) {
    printf("[PREPMEMO] %llu calls: %llu reused, %llu with new fetch constants, %llu with new floats, %llu checks (reuse %s)\n",
           (unsigned long long)g_pm_calls, (unsigned long long)g_pm_reused, (unsigned long long)g_pm_fetch, (unsigned long long)g_pm_floats,
           (unsigned long long)g_pm_checks, g_prep_memo_broken ? "turned off by a mismatch" : "on");
    fflush(stdout);
  }
  if (!same) return prepare_full(b, regs_in, vs_ucode_be, vs_dwords, ps_ucode_be, ps_dwords, index_endian, out);
  ++g_pm_reused;
  if (m.fetch != g_lsw_reg_gens.fetch) {
    ++g_pm_fetch;
    SysConst& sc = *reinterpret_cast<SysConst*>(b.sys_block);
    uint32_t signs[sizeof sc.texture_swizzled_signs / 4], swizzles[sizeof sc.texture_swizzles / 4];
    std::memcpy(signs, sc.texture_swizzled_signs, sizeof signs);
    std::memcpy(swizzles, sc.texture_swizzles, sizeof swizzles);
    std::memset(sc.texture_swizzled_signs, 0, sizeof signs);
    std::memset(sc.texture_swizzles, 0, sizeof swizzles);
    fill_texture_state(regs, *m.vs, m.ps, sc);
    if (std::memcmp(signs, sc.texture_swizzled_signs, sizeof signs) || std::memcmp(swizzles, sc.texture_swizzles, sizeof swizzles))
      b.sys_token = ++b.next_token;
    fill_vertex_ranges(regs, *m.vs, out);
    fill_fetch_derived(b, regs_in);
    m.fetch = g_lsw_reg_gens.fetch;
  }
  if (m.floats != g_lsw_reg_gens.floats) {
    ++g_pm_floats;
    pack_all_floats(b, regs, *m.vs, m.ps, out);
    m.floats = g_lsw_reg_gens.floats;
  }
  set_tokens(b, out);
  if (!(g_pm_reused % 256)) {
    ++g_pm_checks;
    static LswGpuDraw saved;
    static uint8_t saved_sys[sizeof b.sys_block];
    static std::vector<float> saved_vs, saved_ps;
    static float saved_derived[32 * 4];
    saved = *out;
    std::memcpy(saved_sys, b.sys_block, sizeof saved_sys);
    saved_vs = b.vs_float; saved_ps = b.ps_float;
    std::memcpy(saved_derived, b.fetch_derived, sizeof saved_derived);
    const int full = prepare_full(b, regs_in, vs_ucode_be, vs_dwords, ps_ucode_be, ps_dwords, index_endian, out);
    if (const char* what = full ? memo_differs(*out, b, saved, saved_sys, saved_vs, saved_ps, saved_derived) : "full path failed") {
      g_prep_memo_broken = true;
      g_prep_memo_on.store(false, std::memory_order_relaxed);
      printf("[PREPMEMO] MISMATCH in %s%s after %llu reuses: reuse turned off for this session (VS %016llX, PS %016llX)\n", what, g_memo_detail,
             (unsigned long long)g_pm_reused, (unsigned long long)out->vs_key, (unsigned long long)out->ps_key);
      fflush(stdout);
    }
    return full;
  }
  return 1;
}

// gs_type: 1 point list, 2 rectangle list, 3 quad list (= Xenia's PipelineGeometryShader values).
extern "C" const void* lsw_gpu_geometry_shader(uint32_t gs_type, uint32_t key_bits, size_t* size_out) {
  if (size_out) *size_out = 0;
  if (gs_type < 1 || gs_type > 3) return nullptr;
  Bridge& b = bridge();
  const uint32_t key = (gs_type & 3u) | (key_bits & ~3u);
  auto it = b.gs.find(key);
  if (it == b.gs.end()) {
    std::unique_ptr<LswGlShader> out;
    const std::vector<unsigned int> spirv = lsw_build_geometry_shader_spirv(key);
    std::string glsl, err;
    std::vector<LswGlslSampler> samplers;
    if (spirv.empty() || !lsw_spirv_to_glsl(spirv.data(), spirv.size(), 0, "_gs", glsl, samplers, err)) {
      log_once(key, "geometry shader failed", err.c_str());
    } else if (!lsw_glsl_gs_remove_returns(glsl)) {
      log_once(key, "geometry shader has loops: early returns not rewritten (hangs Eden)", nullptr);
    } else {
      out = std::make_unique<LswGlShader>();
      out->stage = kLswGlGeometry;
      out->key = key;
      out->glsl = std::move(glsl);
    }
    it = b.gs.emplace(key, std::move(out)).first;
  }
  if (it->second && size_out) *size_out = 1;
  return it->second.get();
}

// log114: the translation worker (gl_backend.cpp starts it on core 2) and the render thread's wait before a replay.
extern "C" bool lsw_xlate_async_on() { return xlate_async_on(); }

extern "C" void lsw_xlate_async_worker() {
  for (;;) {
    {
      std::unique_lock<std::mutex> lk(g_xq_mtx);
      g_xq_cv.wait(lk, [] { return !g_xq.empty(); });
    }
    while (xlate_async_run_one()) {}
  }
}

// The render thread's side (gl_backend.cpp replay): how many were queued, whether that many are done, one job run here, a
// short wait.
extern "C" uint64_t lsw_xlate_queued() { return g_xq_queued.load(std::memory_order_relaxed); }
extern "C" bool lsw_xlate_done_reached(uint64_t target) { return g_xq_done.load(std::memory_order_acquire) >= target; }
extern "C" bool lsw_xlate_run_one() { return xlate_async_run_one(); }
extern "C" void lsw_xlate_wait_done(uint64_t target, int ms) {
  std::unique_lock<std::mutex> lk(g_xq_mtx);
  g_xq_done_cv.wait_for(lk, std::chrono::milliseconds(ms),
                        [target] { return g_xq_done.load(std::memory_order_acquire) >= target; });
}
