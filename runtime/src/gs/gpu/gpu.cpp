#include "gpu.hpp"
#include "ps2/system.hpp"
#include "ps2/video.hpp"

#ifdef PS2_SDL_GPU
#include <SDL3/SDL.h>
#ifndef SDL_GPU_SHADERFORMAT_WGSL
#error "PS2_SDL_GPU requires SDL3 headers with WebGPU/WGSL support"
#endif
#else
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif
#include <webgpu/webgpu.h>
#ifndef __EMSCRIPTEN__
#include <webgpu/wgpu.h>
#endif
#endif

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <string>
#include <unordered_map>

extern const char kGsShader[];
extern const char kBlitShader[];

namespace ps2::gs {
void swizzle_tables(std::vector<std::uint32_t> &out);
}

namespace ps2::gs::gpu {

namespace {

enum Pipeline { kUpload, kCopyRead, kCopyWrite, kLoadClut, kDisplay, kRaster, kResolve, kSnapshot, kDecode, kPipelines };
const char *const kEntryPoints[kPipelines] = {"upload", "copy_read", "copy_write", "load_clut", "display", "raster", "resolve", "snapshot", "decode"};

constexpr std::uint32_t kParamStride = 256;
#ifdef PS2_SDL_GPU
// Match the three vec4<u32> values emitted by cmake/embed.cmake.
// SDL still aligns each pushed uniform to a 256-byte driver slot.
constexpr std::uint32_t kParamWords = 12;
#else
constexpr std::uint32_t kParamWords = kParamStride / 4;
#endif
constexpr std::uint32_t kClutSlots = 2048;
constexpr std::uint32_t kClutEntries = 512;
constexpr std::uint32_t kPrimWords = 28;
constexpr std::uint32_t kSetupWords = 25;
constexpr std::uint32_t kDecodedWords = 4u << 20;
constexpr std::uint32_t kDecodePrims = 64;
constexpr std::uint32_t kUpscaledDecode = 0x80000000u;
constexpr std::uint32_t kUpscaleSourceWords = 65536u;

Mode g_mode = Mode::off;
std::uint64_t g_dispatches[kPipelines] = {}, g_submits = 0;

#ifndef PS2_SDL_GPU
WGPUInstance g_instance = nullptr;
WGPUAdapter g_adapter = nullptr;
WGPUSurface g_surface = nullptr;
WGPUTextureFormat g_surface_format = WGPUTextureFormat_Undefined;
WGPUPresentMode g_present_mode = WGPUPresentMode_Fifo;
std::uint32_t g_surface_width = 0, g_surface_height = 0;
WGPURenderPipeline g_blit = nullptr;
WGPUBindGroup g_blit_group = nullptr;
WGPUBuffer g_blit_params = nullptr;
#endif
std::uint32_t g_field = 0, g_last_width = 0, g_last_height = 0;
bool g_have_previous = false;
DisplaySource g_shown{};

// Matches Blit in blit.wgsl.
struct BlitParams {
    std::uint32_t width, height, current, previous, blend, out_width, out_height, options;
    std::uint32_t overlay_width, overlay_height, overlay_scale, unused;
    std::uint32_t overlay[kOverlayWidth / 32 * kOverlayHeight];
};
static_assert(sizeof(BlitParams) % 16 == 0);
BlitParams g_blit_values{};

// The overlay's bits are only read when it has a height.
std::uint32_t blit_bytes() { return g_blit_values.overlay_height ? sizeof(BlitParams) : offsetof(BlitParams, overlay); }
std::uint32_t g_scale = 1, g_copy_words = 1u << 20, g_field_words = 1u << 19;

std::uint32_t field_base(std::uint32_t field) { return g_copy_words + (field & 1u) * g_field_words; }

#ifndef PS2_SDL_GPU
bool g_timestamps = false;
WGPUQuerySet g_queries = nullptr;
WGPUBuffer g_query_resolve = nullptr, g_query_read = nullptr;
bool g_query_pending = false, g_query_ready = false;
std::uint64_t g_measured_ns = 0, g_measured = 0, g_total_passes = 0;
WGPUDevice g_device = nullptr;
WGPUQueue g_queue = nullptr;
WGPUBuffer g_vram = nullptr, g_tables = nullptr, g_params = nullptr, g_data = nullptr, g_clut = nullptr, g_scratch = nullptr, g_readback = nullptr, g_decoded = nullptr;
#endif
std::uint32_t g_decoded_used = 0;
bool g_rendered[512] = {};
bool g_decode = true;
bool g_texture_upscale = false;
bool g_sprite_clamp = false;
#ifndef PS2_SDL_GPU
std::uint64_t g_params_size = 0, g_data_size = 0;
WGPUBindGroupLayout g_layout = nullptr;
WGPUPipelineLayout g_pipeline_layout = nullptr;
WGPUBindGroup g_group = nullptr;
WGPUComputePipeline g_pipelines[kPipelines] = {};
#endif

struct Command {
    Pipeline pipeline;
    std::uint32_t x, y;
    std::uint32_t param;
#ifdef PS2_SDL_GPU
    std::uint32_t z = 1;
#endif
};

struct CommandInfo {
    std::size_t index;
    std::uint32_t values[8];
};
std::vector<CommandInfo> g_command_info;
std::FILE *g_profile_out = nullptr;
#ifndef PS2_SDL_GPU
std::uint64_t g_profile_from = 0, g_profile_to = 0;
WGPUQuerySet g_profile_queries = nullptr;
WGPUBuffer g_profile_resolve = nullptr, g_profile_read = nullptr;
#endif

std::vector<Command> g_commands;
std::vector<std::array<std::uint32_t, kParamWords>> g_param_records;
struct Arena {
    std::unique_ptr<std::uint32_t[]> words;
    std::size_t used = 0, capacity = 0;

    std::uint32_t *grow(std::size_t count) {
        if (used + count > capacity) {
            std::size_t next = std::max<std::size_t>(capacity * 2, 1u << 20);
            while (next < used + count) next *= 2;
            auto bigger = std::make_unique_for_overwrite<std::uint32_t[]>(next);
            if (used) std::memcpy(bigger.get(), words.get(), used * 4);
            words = std::move(bigger);
            capacity = next;
        }
        std::uint32_t *at = words.get() + used;
        used += count;
        return at;
    }
    std::size_t size() const { return used; }
    bool empty() const { return !used; }
    void clear() { used = 0; }
    std::uint32_t *data() { return words.get(); }
    std::uint32_t &operator[](std::size_t i) { return words[i]; }
} g_arena;
std::uint32_t g_clut_slot = 0, g_clut_loads = 0, g_texflushes = 0;

struct Image {
    bool active = false;
    std::uint32_t dbp = 0, dbw = 0, dpsm = 0, dsax = 0, dsay = 0, rrw = 0, total = 0, done = 0, bpp = 32, lead_bits = 0, id = 0;
    std::vector<std::uint8_t> pending;
} g_image;
std::uint32_t g_image_ids = 0;

struct Range {
    std::uint64_t lo = ~0ull, hi = 0;
    bool overlaps(std::uint64_t a, std::uint64_t b) const { return lo < b && a < hi; }
    void add(std::uint64_t a, std::uint64_t b) {
        lo = std::min(lo, a);
        hi = std::max(hi, b);
    }
};

struct Batch {
    std::vector<std::uint32_t> prims;
    std::vector<std::uint32_t> setups;
    std::vector<std::uint32_t> boxes;
    std::uint64_t key = ~0ull;
    int minx = 1 << 30, miny = 1 << 30, maxx = -1, maxy = -1;
    std::uint32_t fbp = 0, fbw = 0, fpsm = 0, zbp = 0, zpsm = 0;
    bool zte = false, zwrite = false;
    std::uint32_t texflushes = 0;
    int rx0 = 0, ry0 = 0, rx1 = -2, ry1 = -2;
    Range fb_range, z_range;
} g_batch;

struct SetupCache {
    std::uint32_t generation = ~0u, clut = ~0u;
    std::uint64_t attr = ~0ull;
    std::uint32_t setup[kSetupWords] = {};
    std::uint32_t flags = 0;
    std::uint64_t key = 0;
    Range tex;
} g_setup_cache;

struct PreOp {
    bool clut = false;
    std::uint32_t rec[12] = {};
    Range range;
    std::uint32_t x0 = 0, y0 = 0, x1 = 0, y1 = 0, image = 0;
};

bool uploads_overlap(const PreOp &a, const PreOp &b) {
    if (a.image && a.image == b.image) return false;
    if (!a.range.overlaps(b.range.lo, b.range.hi)) return false;
    if (a.rec[0] != b.rec[0] || a.rec[1] != b.rec[1] || a.rec[2] != b.rec[2]) return true;
    return a.x0 <= b.x1 && b.x0 <= a.x1 && a.y0 <= b.y1 && b.y0 <= a.y1;
}

// Uploads and CLUT loads run before the pending primitive batch unless they touch memory it reads or writes.
std::vector<PreOp> g_pre;
std::vector<Range> g_batch_reads;
#ifdef PS2_SDL_GPU
bool g_reorder_pre = true;
std::uint64_t g_reordered_pre_ops = 0;
#endif

int g_tiles_per_row = 128;
std::vector<std::uint32_t> g_tile_count(128 * 128), g_tile_fill(128 * 128);
std::vector<std::uint32_t> g_touched;

#ifndef PS2_SDL_GPU
WGPUStringView view(const char *s) { return WGPUStringView{s, WGPU_STRLEN}; }
#endif

std::uint32_t bits_per_pixel(std::uint32_t psm) {
    switch (psm) {
    case PSMCT24: case PSMZ24: return 24;
    case PSMCT16: case PSMCT16S: case PSMZ16: case PSMZ16S: return 16;
    case PSMT8: case PSMT8H: return 8;
    case PSMT4: case PSMT4HL: case PSMT4HH: return 4;
    default: return 32;
    }
}

void page_size(std::uint32_t psm, std::uint32_t &pw, std::uint32_t &ph) {
    switch (psm) {
    case PSMCT16: case PSMCT16S: case PSMZ16: case PSMZ16S: pw = 64; ph = 64; break;
    case PSMT8: pw = 128; ph = 64; break;
    case PSMT4: pw = 128; ph = 128; break;
    default: pw = 64; ph = 32; break;
    }
}

Range region(std::uint32_t bp, std::uint32_t bw, std::uint32_t psm, int x0, int y0, int x1, int y1) {
    std::uint32_t pw, ph;
    page_size(psm, pw, ph);
    const std::uint64_t per_row = std::max<std::uint32_t>(1, bw * 64 / pw);
    const auto page = [&](int x, int y) {
        return static_cast<std::uint64_t>(bp) * 256 + (static_cast<std::uint64_t>(std::max(x, 0)) / pw + static_cast<std::uint64_t>(std::max(y, 0)) / ph * per_row) * 8192;
    };
    Range r;
    r.add(std::min(page(x0, y0), static_cast<std::uint64_t>(bp) * 256), page(x1, y1) + 8192);
    return r;
}

std::uint32_t z_max(std::uint32_t psm) {
    switch (psm) {
    case PSMZ24: return 0xFFFFFFu;
    case PSMZ16: case PSMZ16S: return 0xFFFFu;
    default: return 0xFFFFFFFFu;
    }
}

std::uint32_t f2u(float f) {
    std::uint32_t v;
    std::memcpy(&v, &f, 4);
    return v;
}

std::uint32_t push_params(const std::initializer_list<std::uint32_t> values) {
    std::array<std::uint32_t, kParamWords> record{};
#ifdef PS2_SDL_GPU
    if (values.size() > record.size())
    {
        std::fprintf(stderr, "[gpu] SDL_GPU parameter record overflow\n");
        std::abort();
    }
#endif
    std::size_t i = 0;
    for (std::uint32_t v : values) record[i++] = v;
    g_param_records.push_back(record);
    return static_cast<std::uint32_t>(g_param_records.size() - 1);
}

void dispatch_linear(Pipeline p, std::uint32_t items, std::uint32_t param) {
    const std::uint32_t groups = (items + 63) / 64;
    if (!groups) return;
    g_commands.push_back({p, std::min(groups, 1024u), (groups + 1023) / 1024, param});
}

constexpr std::uint32_t kCacheWords = 4u << 20;
constexpr std::size_t kCacheMinBytes = 256;

struct CacheEntry {
    std::uint64_t key;
    std::uint32_t offset, words;
    std::size_t bytes;
    std::uint64_t used;
};

#ifdef PS2_SDL_GPU
SDL_GPUBuffer *g_cache = nullptr;
void write_buffer(SDL_GPUBuffer *, Uint32, const void *, Uint32);
#else
WGPUBuffer g_cache = nullptr;
void write_buffer(WGPUBuffer buffer, std::uint64_t offset, const void *data, std::size_t bytes)
{
    wgpuQueueWriteBuffer(g_queue, buffer, offset, data, bytes);
}
#endif
std::vector<std::uint32_t> g_cache_copy;
std::deque<CacheEntry> g_cache_ring;
std::unordered_multimap<std::uint64_t, CacheEntry *> g_cache_index;
std::unordered_map<std::uint64_t, std::uint32_t> g_cache_seen;
std::uint32_t g_cache_head = 0;
std::uint64_t g_serial = 1;

std::uint64_t content_key(const std::uint8_t *p, std::size_t n) {
    std::uint64_t h = static_cast<std::uint64_t>(n) * 0x9E3779B97F4A7C15ull;
    const auto mix = [&h](std::uint64_t v) {
        h ^= v + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
        h *= 0xBF58476D1CE4E5B9ull;
    };
    const std::size_t step = std::max<std::size_t>(8, (n / 64) & ~static_cast<std::size_t>(7));
    std::uint64_t v;
    for (std::size_t i = 0; i + 8 <= n; i += step) {
        std::memcpy(&v, p + i, 8);
        mix(v);
    }
    v = 0;
    std::memcpy(&v, p + n - std::min<std::size_t>(n, 8), std::min<std::size_t>(n, 8));
    mix(v);
    return h;
}

bool cache_find(std::uint64_t key, const std::uint8_t *bytes, std::size_t n, std::uint32_t &offset) {
    const auto [first, last] = g_cache_index.equal_range(key);
    for (auto it = first; it != last; ++it) {
        CacheEntry &e = *it->second;
        if (e.bytes != n || std::memcmp(g_cache_copy.data() + e.offset, bytes, n) != 0) continue;
        e.used = g_serial;
        offset = e.offset;
        return true;
    }
    return false;
}

bool cache_insert(std::uint64_t key, const std::uint8_t *bytes, std::size_t n, std::uint32_t &offset) {
    const auto words = static_cast<std::uint32_t>((n + 3) / 4 + 1);
    if (words > kCacheWords / 4) return false;
    const auto evict_front = [] {
        CacheEntry &front = g_cache_ring.front();
        if (front.used == g_serial) return false;
        const auto [first, last] = g_cache_index.equal_range(front.key);
        for (auto it = first; it != last; ++it)
            if (it->second == &front) {
                g_cache_index.erase(it);
                break;
            }
        g_cache_ring.pop_front();
        return true;
    };
    if (g_cache_head + words > kCacheWords) {
        while (!g_cache_ring.empty() && g_cache_ring.front().offset >= g_cache_head)
            if (!evict_front()) return false;
        g_cache_head = 0;
    }
    // Before the ring wraps, the oldest entry is behind the write head.
    // Only evict entries whose storage intersects the new allocation.
    while (!g_cache_ring.empty())
    {
        const auto &front = g_cache_ring.front();
        if (front.offset >= g_cache_head + words || front.offset + front.words <= g_cache_head)
        {
            break;
        }
        if (!evict_front())
        {
            return false;
        }
    }
    offset = g_cache_head;
    std::uint32_t *to = g_cache_copy.data() + offset;
    to[words - 1] = 0;
    to[words - 2] = 0;
    std::memcpy(to, bytes, n);
    write_buffer(g_cache, static_cast<std::uint64_t>(offset) * 4, to, static_cast<std::uint64_t>(words) * 4);
    g_cache_ring.push_back({key, offset, words, n, g_serial});
    g_cache_index.emplace(key, &g_cache_ring.back());
    g_cache_head += words;
    return true;
}

std::uint32_t arena_append(const void *bytes, std::size_t size) {
    const std::uint32_t offset = static_cast<std::uint32_t>(g_arena.size());
    const std::size_t words = (size + 3) / 4 + 1;
    std::uint32_t *to = g_arena.grow(words);
    to[words - 2] = 0;
    to[words - 1] = 0;
    std::memcpy(to, bytes, size);
    return offset;
}

float u2f(std::uint32_t u) {
    float f;
    std::memcpy(&f, &u, 4);
    return f;
}

struct Span {
    std::int16_t ty, tx0, tx1;
};
std::vector<Span> g_spans;
std::vector<std::uint32_t> g_span_start;

void add_spans(const std::uint32_t *rec, std::uint32_t lo, std::uint32_t hi) {
    const int sc = static_cast<int>(g_scale);
    const int tx0 = static_cast<int>(lo & 0xFFFFu) * sc / 16, ty0 = static_cast<int>(lo >> 16) * sc / 16;
    const int tx1 = (static_cast<int>(hi & 0xFFFFu) * sc + sc - 1) / 16, ty1 = (static_cast<int>(hi >> 16) * sc + sc - 1) / 16;
    const auto whole = [&] {
        for (int ty = ty0; ty <= ty1; ++ty) g_spans.push_back({static_cast<std::int16_t>(ty), static_cast<std::int16_t>(tx0), static_cast<std::int16_t>(tx1)});
    };
    if (rec[1] != 0 || tx1 - tx0 < 2) {
        whole();
        return;
    }
    const double x[3] = {u2f(rec[4]), u2f(rec[6]), u2f(rec[8])}, y[3] = {u2f(rec[5]), u2f(rec[7]), u2f(rec[9])};
    const double inv = u2f(rec[10]);
    static const int kEdges[3][2] = {{1, 2}, {2, 0}, {0, 1}};
    double m[3], q[3];
    int kind[3];
    for (int e = 0; e < 3; ++e) {
        const int a = kEdges[e][0], b = kEdges[e][1];
        const double ca = (y[a] - y[b]) * inv, cb = (x[b] - x[a]) * inv, cc = (x[a] * y[b] - x[b] * y[a]) * inv;
        if (!std::isfinite(ca) || !std::isfinite(cb) || !std::isfinite(cc)) {
            whole();
            return;
        }
        kind[e] = ca > 0.0 ? 1 : ca < 0.0 ? -1 : 0;
        m[e] = kind[e] ? -cb / ca : cb;
        q[e] = kind[e] ? -cc / ca : cc;
    }
    const double span = 16.0 / static_cast<double>(sc);
    for (int ty = ty0; ty <= ty1; ++ty) {
        const double y0 = ty * span - 1.0, y1 = (ty + 1) * span + 1.0;
        double left = -1e30, right = 1e30;
        bool empty = false;
        for (int e = 0; e < 3; ++e) {
            const double a0 = m[e] * y0, a1 = m[e] * y1;
            if (kind[e] == 0) empty = empty || std::max(a0, a1) + q[e] < 0.0;
            else if (kind[e] > 0) left = std::max(left, std::min(a0, a1) + q[e]);
            else right = std::min(right, std::max(a0, a1) + q[e]);
        }
        left -= 1.0;
        right += 1.0;
        if (empty || left > right) continue;
        const int rx0 = std::max(tx0, static_cast<int>(std::floor(std::max(left, -1.0) / span)));
        const int rx1 = std::min(tx1, static_cast<int>(std::floor(std::min(right, 4096.0) / span)));
        if (rx0 <= rx1) g_spans.push_back({static_cast<std::int16_t>(ty), static_cast<std::int16_t>(rx0), static_cast<std::int16_t>(rx1)});
    }
}

bool reads_own_word(const std::uint32_t *rec, const std::uint32_t *setup) {
    const std::uint32_t fpsm = setup[3], tpsm = setup[14];
    if (rec[1] != 1 || (setup[0] & (16u | 16384u)) != 16u || setup[12] != setup[1] || setup[13] != setup[2]) return false;
    float f[6], uv[6];
    std::memcpy(f, rec + 4, sizeof f);
    std::memcpy(uv, rec + 15, sizeof uv);
    const float du = (uv[3] - uv[0]) / 16.0f, dv = (uv[4] - uv[1]) / 16.0f;
    if (f[2] == 0.0f || f[3] == 0.0f || std::fabs(du - f[2]) > 0.0005f * std::fabs(f[2]) || std::fabs(dv - f[3]) > 0.0005f * std::fabs(f[3])) return false;
    const int x0 = static_cast<int>(rec[2] & 0xFFFFu), y0 = static_cast<int>(rec[2] >> 16), x1 = static_cast<int>(rec[3] & 0xFFFFu), y1 = static_cast<int>(rec[3] >> 16);
    const auto texel = [](float a, float b, float origin, float span, int p) {
        return static_cast<int>(std::floor((a + (b - a) * ((static_cast<float>(p) - origin) / span)) / 16.0f));
    };
    for (const int y : {y0, y1})
        if (texel(uv[1], uv[4], f[1], f[3], y) != y) return false;
    const int ox = texel(uv[0], uv[3], f[0], f[2], x0) - x0;
    if (texel(uv[0], uv[3], f[0], f[2], x1) - x1 != ox) return false;
    const auto wide = [](std::uint32_t psm) { return psm == PSMCT32 || psm == PSMCT24 || psm == PSMT8H || psm == PSMT4HL || psm == PSMT4HH; };
    // A 16-bit sprite reading the other half of its word (x ^ 8, a channel shuffle) reads the copy like any other: nothing
    // makes the pixel holding that half read before this one writes, and PCSX2 too reads a draw's texture as it was before it.
    return ox == 0 && (tpsm == fpsm || (wide(fpsm) && wide(tpsm)));
}

bool read_rect(const std::uint32_t *rec, const std::uint32_t *setup, int &u0, int &v0, int &u1, int &v1) {
    const int tw = std::max(1 << (setup[15] & 0xFFu), static_cast<int>(setup[18] >> 16) + 1), th = std::max(1 << (setup[15] >> 8), static_cast<int>(setup[19] >> 16) + 1);
    u0 = v0 = 0;
    u1 = tw - 1;
    v1 = th - 1;
    if (rec[1] != 1 || !(setup[0] & 16u)) return false;
    float uv[6];
    std::memcpy(uv, rec + 15, sizeof uv);
    int a0 = static_cast<int>(std::floor(std::min(uv[0], uv[3]) / 16.0f)) - 1, a1 = static_cast<int>(std::ceil(std::max(uv[0], uv[3]) / 16.0f)) + 1;
    int b0 = static_cast<int>(std::floor(std::min(uv[1], uv[4]) / 16.0f)) - 1, b1 = static_cast<int>(std::ceil(std::max(uv[1], uv[4]) / 16.0f)) + 1;
    const auto clamped = [](std::uint32_t mode, int &lo, int &hi, int size) {
        if (lo >= 0 && hi < size) return true;
        if (mode != 1 || lo + 1 < 0 || hi - 1 >= size) return false;
        lo = std::max(lo, 0);
        hi = std::min(hi, size - 1);
        return true;
    };
    if (!clamped((setup[7] >> 24) & 3u, a0, a1, tw) || !clamped((setup[7] >> 26) & 3u, b0, b1, th)) return false;
    u0 = a0;
    v0 = b0;
    u1 = a1;
    v1 = b1;
    return true;
}

Range pages(std::uint32_t bp, std::uint32_t bw, std::uint32_t psm, int x0, int y0, int x1, int y1) {
    std::uint32_t pw, ph;
    page_size(psm, pw, ph);
    const std::uint64_t per_row = std::max<std::uint32_t>(1, bw * 64 / pw);
    const auto page = [&](int x, int y) {
        return static_cast<std::uint64_t>(bp) * 256 + (static_cast<std::uint64_t>(std::max(x, 0)) / pw + static_cast<std::uint64_t>(std::max(y, 0)) / ph * per_row) * 8192;
    };
    Range r;
    r.add(page(x0, y0), page(x1, y1) + 8192);
    return r;
}

void mark_rendered(const Range &r) {
    const auto start = g_texture_upscale ? r.lo & ~8191ull : r.lo;
    for (std::uint64_t at = start; at < r.hi; at += 8192) g_rendered[(at >> 13) & 511u] = true;
}

bool rendered(const Range &r) {
    const auto start = g_texture_upscale ? r.lo & ~8191ull : r.lo;
    for (std::uint64_t at = start; at < r.hi; at += 8192)
        if (g_rendered[(at >> 13) & 511u]) return true;
    return false;
}

struct Decode {
    std::uint32_t setup, offset, words;
};
std::vector<Decode> g_decodes;
#ifdef PS2_SDL_GPU
bool g_batch_decodes = true;
std::uint64_t g_batched_decode_jobs = 0;
#endif

void queue_texture_decodes(const std::vector<Decode> &decodes, std::uint32_t setup_offset)
{
    for (std::size_t first = 0; first < decodes.size();)
    {
        const auto &d = decodes[first];
        std::size_t count = 1;
#ifdef PS2_SDL_GPU
        // Each decode reads VRAM/CLUT and writes its own decoded arena range.
        // Equal-sized jobs have identical dispatch geometry; use Z to select
        // the job without padding workgroups for differently sized textures.
        // Check expanded Scale2x destinations, not just source texel counts.
        const auto end_of = [&](const Decode &job)
        {
            const auto flags = g_arena[setup_offset + job.setup * kSetupWords + 24];
            return std::uint64_t(job.offset) + std::uint64_t(job.words) *
                   ((flags & kUpscaledDecode) ? 4u : 1u);
        };
        if (g_batch_decodes && d.words && end_of(d) <= kDecodedWords)
        {
            auto end = end_of(d);
            for (; count < 64 && first + count < decodes.size(); ++count)
            {
                const auto &next = decodes[first + count];
                if (next.words != d.words || next.offset < end || end_of(next) > kDecodedWords)
                {
                    break;
                }
                end = end_of(next);
            }
        }
        if (count > 1)
        {
            const auto jobs = static_cast<std::uint32_t>(g_arena.size());
            auto *records = g_arena.grow(count * 3);
            for (std::size_t i = 0; i < count; ++i)
            {
                const auto &job = decodes[first + i];
                records[i * 3] = setup_offset + job.setup * kSetupWords;
                records[i * 3 + 1] = job.offset;
                records[i * 3 + 2] = job.words;
            }
            const auto groups = (d.words + 63) / 64;
            g_commands.push_back({kDecode, std::min(groups, 1024u), (groups + 1023) / 1024,
                                  push_params({jobs, 0, d.words, 1}), static_cast<std::uint32_t>(count)});
            g_batched_decode_jobs += count - 1;
        }
        else
#endif
        {
            dispatch_linear(kDecode, d.words, push_params({setup_offset + d.setup * kSetupWords, d.offset, d.words}));
        }
        first += count;
    }
}

bool plan_texture_upscale(Batch& b, std::uint32_t* w, std::uint32_t setup)
{
    if (!g_texture_upscale || w[13] == 0u)
    {
        return false;
    }
    switch (w[14])
    {
    case PSMCT32: case PSMCT24: case PSMCT16: case PSMCT16S:
    case PSMT8: case PSMT4:
        break;
    default:
        return false;
    }
    const auto tw = w[15] & 0xffu, th = w[15] >> 8u;
    const auto width = 1u << tw, height = 1u << th;
    const auto words = width * height;
    if (words > kUpscaleSourceWords)
    {
        return false;
    }
    const auto valid_axis = [](std::uint32_t mode, std::uint32_t region, std::uint32_t size)
    {
        const auto lo = region & 0x3ffu, hi = region >> 16u;
        return mode < 2u || (mode == 2u && lo <= hi && hi < size);
    };
    if (!valid_axis((w[7] >> 24u) & 3u, w[18], width) ||
        !valid_axis((w[7] >> 26u) & 3u, w[19], height))
    {
        return false;
    }
    // Do not reconstruct render targets, depth textures, or any
    // texture that might alias this batch's destination. Refuse
    // wrapped VRAM ranges rather than assuming disjointness.
    const auto tex = pages(w[12], w[13], w[14], 0, 0,
        static_cast<int>(width) - 1, static_cast<int>(height) - 1);
    const auto fb = pages(b.fbp, b.fbw, b.fpsm, b.minx, b.miny, b.maxx, b.maxy);
    const auto z = pages(b.zbp, b.fbw, b.zpsm, b.minx, b.miny, b.maxx, b.maxy);
    if (tex.hi > kMemorySize || fb.hi > kMemorySize ||
        tex.overlaps(fb.lo, fb.hi) ||
        (b.zwrite && (z.hi > kMemorySize || tex.overlaps(z.lo, z.hi))) ||
        rendered(tex))
    {
        return false;
    }
    // Reuse identical decoded images only when palette, alpha and
    // wrapping are identical. Clamp boundaries affect Scale2x edges.
    constexpr int keys[] = {12, 13, 14, 15, 16, 17, 18, 19, 20, 22};
    for (const auto& d : g_decodes)
    {
        const auto* other = b.setups.data() + d.setup * kSetupWords;
        if ((other[24] & kUpscaledDecode) == 0u)
        {
            continue;
        }
        bool same = (other[0] & 32768u) == (w[0] & 32768u) &&
            (other[7] & 0x0f000000u) == (w[7] & 0x0f000000u);
        for (const auto key : keys)
        {
            same = same && other[key] == w[key];
        }
        if (same)
        {
            w[24] = other[24];
            return true;
        }
    }
    // Reconstruct four output texels per source texel on the GPU.
    // Share the existing fixed per-submit decode arena; never grow it.
    if (g_decoded_used + words * 4u > kDecodedWords)
    {
        return false;
    }
    w[24] = g_decoded_used | kUpscaledDecode;
    g_decodes.push_back({setup, g_decoded_used, words});
    g_decoded_used += words * 4u;
    return true;
}

void plan_decodes(std::uint32_t prims) {
    Batch &b = g_batch;
    g_decodes.clear();
    if (!g_decode || (prims <= kDecodePrims && !g_texture_upscale)) return;
    const std::uint32_t setups = static_cast<std::uint32_t>(b.setups.size() / kSetupWords);
    static const int kKey[] = {12, 13, 14, 15, 16, 17, 20, 22};
    for (std::uint32_t i = 0; i < setups; ++i) {
        std::uint32_t *w = b.setups.data() + i * kSetupWords;
        if (!(w[0] & 2u)) continue;
        if (plan_texture_upscale(b, w, i) || prims <= kDecodePrims)
        {
            continue;
        }
        bool shared = false;
        for (const Decode &d : g_decodes) {
            const std::uint32_t *o = b.setups.data() + d.setup * kSetupWords;
            if ((o[24] & kUpscaledDecode) != 0u)
            {
                continue;
            }
            bool same = (o[0] & 32768u) == (w[0] & 32768u);
            for (int k : kKey) same = same && o[k] == w[k];
            if (same) {
                w[24] = d.offset;
                shared = true;
                break;
            }
        }
        if (shared) continue;
        const std::uint32_t tw = w[15] & 0xFFu, th = w[15] >> 8;
        const std::uint32_t mu = (w[7] >> 24) & 3u, mv = (w[7] >> 26) & 3u;
        const auto inside = [](std::uint32_t mode, std::uint32_t region, std::uint32_t size) { return mode < 2 || ((region & 0x3FFu) < (1u << size) && (region >> 16) < (1u << size)); };
        if (!inside(mu, w[18], tw) || !inside(mv, w[19], th)) continue;
        const std::uint32_t words = 1u << (tw + th);
        if (g_decoded_used + words > kDecodedWords) continue;
        if (g_scale > 1 && rendered(pages(w[12], w[13], w[14], 0, 0, (1 << tw) - 1, (1 << th) - 1))) continue;
        w[24] = g_decoded_used;
        g_decodes.push_back({i, g_decoded_used, words});
        g_decoded_used += words;
    }
}

std::uint32_t snapshot_batch(std::uint32_t prims, std::uint32_t &lo, std::uint32_t &hi, std::uint32_t &stride, std::uint32_t &run) {
    Batch &b = g_batch;
    lo = hi = stride = run = 0;
    if (g_batch_reads.empty()) return 0;
    const Range fb = pages(b.fbp, b.fbw, b.fpsm, b.minx, b.miny, b.maxx, b.maxy);
    const Range z = pages(b.zbp, b.fbw, b.zpsm, b.minx, b.miny, b.maxx, b.maxy);
    const auto written = [&](const Range &t) { return t.overlaps(fb.lo, fb.hi) || (b.zwrite && t.overlaps(z.lo, z.hi)); };
    bool any = false;
    for (const Range &t : g_batch_reads) any = any || written(t);
    if (!any) return 0;
    std::uint32_t pw, ph;
    page_size(b.fpsm, pw, ph);
    const int per_row = static_cast<int>(std::max<std::uint32_t>(1, b.fbw * 64 / pw));
    const int fx0 = std::max(b.minx, 0) / static_cast<int>(pw), fy0 = std::max(b.miny, 0) / static_cast<int>(ph);
    const int fx1 = b.maxx / static_cast<int>(pw), fy1 = b.maxy / static_cast<int>(ph);
    int px0 = 1 << 30, py0 = 1 << 30, px1 = -1, py1 = -1;
    bool rect = fx1 < per_row;
    Range shared;
    for (std::uint32_t i = 0; i < prims; ++i) {
        const std::uint32_t *rec = b.prims.data() + i * kPrimWords;
        const std::uint32_t *setup = b.setups.data() + rec[0] * kSetupWords;
        if (!(setup[0] & 2u) || reads_own_word(rec, setup)) continue;
        int u0, v0, u1, v1;
        read_rect(rec, setup, u0, v0, u1, v1);
        const Range t = region(setup[12], setup[13], setup[14], u0, v0, u1, v1);
        if (b.zwrite && t.overlaps(z.lo, z.hi)) {
            shared.add(std::max(t.lo, z.lo), std::min(t.hi, z.hi));
            rect = false;
        }
        if (!t.overlaps(fb.lo, fb.hi)) continue;
        shared.add(std::max(t.lo, fb.lo), std::min(t.hi, fb.hi));
        std::uint32_t tpw, tph;
        page_size(setup[14], tpw, tph);
        if (setup[12] != b.fbp || setup[13] != b.fbw || tpw != pw || tph != ph || u1 / static_cast<int>(pw) >= per_row) {
            rect = false;
            continue;
        }
        const int x0 = std::max(u0 / static_cast<int>(pw), fx0), y0 = std::max(v0 / static_cast<int>(ph), fy0);
        const int x1 = std::min(u1 / static_cast<int>(pw), fx1), y1 = std::min(v1 / static_cast<int>(ph), fy1);
        if (x0 > x1 || y0 > y1) continue;
        px0 = std::min(px0, x0);
        py0 = std::min(py0, y0);
        px1 = std::max(px1, x1);
        py1 = std::max(py1, y1);
    }
    if (shared.lo >= shared.hi) return 0;
    if (rect && px1 >= 0) {
        const std::uint64_t base = static_cast<std::uint64_t>(b.fbp) * 256 + (static_cast<std::uint64_t>(px0) + static_cast<std::uint64_t>(py0) * per_row) * 8192;
        if (base + static_cast<std::uint64_t>(py1 - py0 + 1) * per_row * 8192 <= kMemorySize) {
            lo = static_cast<std::uint32_t>(base / 4);
            run = static_cast<std::uint32_t>(px1 - px0 + 1) * 2048u;
            stride = static_cast<std::uint32_t>(per_row) * 2048u;
            const std::uint32_t rows = static_cast<std::uint32_t>(py1 - py0 + 1);
            hi = lo + (rows - 1) * stride + run;
            const std::uint32_t words = rows * run * g_scale * g_scale;
            dispatch_linear(kSnapshot, words, push_params({lo, words, stride, run}));
            return words;
        }
    }
    lo = static_cast<std::uint32_t>(std::min<std::uint64_t>(shared.lo, kMemorySize) / 4);
    hi = static_cast<std::uint32_t>(std::min<std::uint64_t>(shared.hi, kMemorySize) / 4);
    if (hi <= lo) return 0;
    stride = run = hi - lo;
    const std::uint32_t words = (hi - lo) * g_scale * g_scale;
    dispatch_linear(kSnapshot, words, push_params({lo, words, stride, run}));
    return words;
}

void note_raster(std::uint32_t prims, std::uint32_t tiles, std::uint32_t entries, std::uint32_t snapshot) {
    if (!g_profile_out) return;
    const Batch &b = g_batch;
    const std::uint32_t *first = b.setups.data();
    std::uint32_t textured = 0;
    for (std::uint32_t i = 0; i < prims; ++i) textured += (b.setups[b.prims[i * kPrimWords] * kSetupWords] & 2u) ? 1u : 0u;
    g_command_info.push_back({g_commands.size(), {prims, tiles, entries, snapshot, b.prims[1], first[3] | (first[14] << 8) | (first[6] << 16), first[0], textured}});
}

void flush_batch() {
    Batch &b = g_batch;
    if (b.prims.empty()) {
        b.key = ~0ull;
        return;
    }
    const std::uint32_t prims = static_cast<std::uint32_t>(b.prims.size() / kPrimWords);
    g_touched.clear();
    g_spans.clear();
    g_span_start.resize(prims + 1);
    for (std::uint32_t i = 0; i < prims; ++i) {
        g_span_start[i] = static_cast<std::uint32_t>(g_spans.size());
        add_spans(b.prims.data() + i * kPrimWords, b.boxes[i * 2], b.boxes[i * 2 + 1]);
        for (std::size_t k = g_span_start[i]; k < g_spans.size(); ++k) {
            const Span &sp = g_spans[k];
            std::uint32_t t = static_cast<std::uint32_t>(sp.ty * g_tiles_per_row + sp.tx0);
            for (int tx = sp.tx0; tx <= sp.tx1; ++tx, ++t)
                if (!g_tile_count[t]++) g_touched.push_back(t);
        }
    }
    g_span_start[prims] = static_cast<std::uint32_t>(g_spans.size());
    plan_decodes(prims);
    const std::uint32_t prim_offset = arena_append(b.prims.data(), b.prims.size() * 4);
    const std::uint32_t setup_offset = arena_append(b.setups.data(), b.setups.size() * 4);
    queue_texture_decodes(g_decodes, setup_offset);
    std::uint32_t total = 0;
    for (std::uint32_t t : g_touched) total += g_tile_count[t];
    const std::uint32_t tiles = static_cast<std::uint32_t>(g_touched.size());
    const std::uint32_t tile_offset = static_cast<std::uint32_t>(g_arena.size());
    const std::uint32_t list_offset = tile_offset + tiles * 2 + 2;
    const std::uint32_t list_words = (total + 1) / 2;
    std::uint32_t *grown = g_arena.grow(tiles * 2 + 2 + list_words);
    if (list_words) grown[tiles * 2 + 2 + list_words - 1] = 0;
    std::uint32_t cursor = 0;
    for (std::uint32_t i = 0; i < tiles; ++i) {
        const std::uint32_t t = g_touched[i];
        grown[i * 2] = (t % static_cast<std::uint32_t>(g_tiles_per_row)) | ((t / static_cast<std::uint32_t>(g_tiles_per_row)) << 16);
        grown[i * 2 + 1] = cursor;
        g_tile_fill[t] = cursor;
        cursor += g_tile_count[t];
    }
    grown[tiles * 2] = 0;
    grown[tiles * 2 + 1] = cursor;
    auto *halves = reinterpret_cast<unsigned char *>(grown + tiles * 2 + 2);
    for (std::uint32_t i = 0; i < prims; ++i) {
        const auto index = static_cast<std::uint16_t>(i);
        for (std::uint32_t k = g_span_start[i]; k < g_span_start[i + 1]; ++k) {
            const Span &sp = g_spans[k];
            std::uint32_t t = static_cast<std::uint32_t>(sp.ty * g_tiles_per_row + sp.tx0);
            for (int tx = sp.tx0; tx <= sp.tx1; ++tx, ++t) std::memcpy(halves + 2u * g_tile_fill[t]++, &index, 2);
        }
    }
    for (std::uint32_t t : g_touched) g_tile_count[t] = 0;
    std::uint32_t snapshot_lo, snapshot_hi, snapshot_stride, snapshot_run;
    const std::uint32_t snapshot = snapshot_batch(prims, snapshot_lo, snapshot_hi, snapshot_stride, snapshot_run);
    const std::uint32_t param = push_params({tile_offset, prim_offset, setup_offset, tiles, list_offset, snapshot_lo, snapshot_hi, snapshot_stride, snapshot_run});
    note_raster(prims, tiles, total, snapshot);
    g_commands.push_back({kRaster, std::min(tiles, 1024u), (tiles + 1023) / 1024, param});
    mark_rendered(pages(b.fbp, b.fbw, b.fpsm, b.minx, b.miny, b.maxx, b.maxy));
    if (b.zwrite) mark_rendered(pages(b.zbp, b.fbw, b.zpsm, b.minx, b.miny, b.maxx, b.maxy));
    b.prims.clear();
    b.setups.clear();
    b.boxes.clear();
    g_batch_reads.clear();
    b.key = ~0ull;
    b.minx = b.miny = 1 << 30;
    b.maxx = b.maxy = -1;
}

void batch_ranges() {
    Batch &b = g_batch;
    if (b.rx0 == b.minx && b.ry0 == b.miny && b.rx1 == b.maxx && b.ry1 == b.maxy) return;
    b.rx0 = b.minx;
    b.ry0 = b.miny;
    b.rx1 = b.maxx;
    b.ry1 = b.maxy;
    b.fb_range = region(b.fbp, b.fbw, b.fpsm, b.minx, b.miny, b.maxx, b.maxy);
    b.z_range = region(b.zbp, b.fbw, b.zpsm, b.minx, b.miny, b.maxx, b.maxy);
}

bool batch_conflict(const Range &r, bool clut) {
    Batch &b = g_batch;
    if (b.prims.empty()) return false;
    batch_ranges();
    if (b.fb_range.overlaps(r.lo, r.hi)) return true;
    if (b.zte && b.z_range.overlaps(r.lo, r.hi)) return true;
    if (!clut)
        for (const Range &t : g_batch_reads)
            if (t.overlaps(r.lo, r.hi)) return true;
    return false;
}

// The exact pairwise predicate still decides every possible conflict.
// A disjoint aggregate range or a contiguous suffix of the same image
// cannot contain a conflict, so neither requires a pairwise scan.
template<bool Measure = false>
std::size_t pre_group_end(const std::vector<PreOp> &ops, std::size_t first,
                          std::uint64_t *checks = nullptr)
{
    const bool clut = ops[first].clut;
    std::size_t next = first + 1, suffix = first;
    Range combined = ops[first].range;
    for (; next < ops.size() && ops[next].clut == clut; ++next)
    {
        if (clut)
        {
            continue;
        }
        const auto &op = ops[next];
        const bool same_image = op.image && op.image == ops[next - 1].image;
        if (combined.overlaps(op.range.lo, op.range.hi))
        {
            const auto limit = same_image ? suffix : next;
            bool overlap = false;
            for (std::size_t k = first; k < limit && !overlap; ++k)
            {
                if constexpr (Measure)
                {
                    ++*checks;
                }
                overlap = uploads_overlap(ops[k], op);
            }
            if (overlap)
            {
                break;
            }
        }
        if (!same_image)
        {
            suffix = next;
        }
        combined.add(op.range.lo, op.range.hi);
    }
    return next;
}

#ifdef PS2_SDL_GPU
bool pre_can_cross(const PreOp &a, const PreOp &b)
{
    if (a.clut == b.clut)
    {
        return false;
    }
    const auto valid = [](const PreOp &op)
    {
        // The region is a conservative byte interval covering whole GS
        // pages. Do not use it to prove independence across VRAM wrap.
        return op.range.lo < op.range.hi && op.range.hi <= kMemorySize &&
               (op.clut || (op.x1 < 2048 && op.y1 < 2048));
    };
    return valid(a) && valid(b) && !a.range.overlaps(b.range.lo, b.range.hi);
}

std::uint64_t reorder_pre_ops(std::vector<PreOp> &ops)
{
    constexpr std::size_t lookahead = 8;
    std::uint64_t moved = 0;
    for (std::size_t i = 0; i + 1 < ops.size(); ++i)
    {
        if (ops[i].clut == ops[i + 1].clut)
        {
            continue;
        }
        const std::size_t limit = std::min(ops.size(), i + 2 + lookahead);
        std::size_t j = i + 2;
        while (j < limit && ops[j].clut != ops[i].clut)
        {
            ++j;
        }
        if (j == limit)
        {
            continue;
        }
        bool independent = true;
        for (std::size_t k = i + 1; k < j; ++k)
        {
            if (!pre_can_cross(ops[j], ops[k]))
            {
                independent = false;
                break;
            }
        }
        if (independent)
        {
            // Move only across the other operation type. The relative
            // order of uploads and of CLUT slot chains is unchanged.
            std::rotate(ops.begin() + i + 1, ops.begin() + j, ops.begin() + j + 1);
            ++moved;
        }
    }
    return moved;
}
#endif

void emit_pre() {
#ifdef PS2_SDL_GPU
    if (g_reorder_pre)
    {
        g_reordered_pre_ops += reorder_pre_ops(g_pre);
    }
#endif
    std::size_t i = 0;
    while (i < g_pre.size()) {
        const bool clut = g_pre[i].clut;
        const std::size_t j = pre_group_end(g_pre, i);
        const std::uint32_t count = static_cast<std::uint32_t>(j - i);
        std::uint32_t *records = g_arena.grow(count * 12u);
        const std::uint32_t offset = static_cast<std::uint32_t>(records - g_arena.data());
        std::uint32_t total = 0;
        for (std::size_t k = i; k < j; ++k) {
            std::memcpy(records + (k - i) * 12, g_pre[k].rec, sizeof g_pre[k].rec);
            if (!clut) {
                records[(k - i) * 12 + 11] = total;
                total += g_pre[k].rec[7];
            }
        }
        if (clut) g_commands.push_back({kLoadClut, 1, 1, push_params({offset, count})});
        else dispatch_linear(kUpload, total, push_params({offset, count, total}));
        i = j;
    }
    g_pre.clear();
}

void emit_all() {
    emit_pre();
    flush_batch();
}

void queue_pre(const PreOp &op) {
    if (batch_conflict(op.range, op.clut)) emit_all();
    g_pre.push_back(op);
}

#ifdef PS2_SDL_GPU
void submit();
#else
void submit(WGPUTextureView present_view = nullptr);
#endif

std::uint64_t queue_upload(const std::uint8_t *bytes, std::size_t size, std::uint32_t lead_bits) {
    Image &im = g_image;
    const std::uint64_t bits = static_cast<std::uint64_t>(size) * 8;
    if (bits <= lead_bits) return 0;
    const std::uint32_t pixels = static_cast<std::uint32_t>(std::min<std::uint64_t>((bits - lead_bits) / im.bpp, im.total - im.done));
    if (!pixels) return 0;
    const std::uint64_t used = lead_bits + static_cast<std::uint64_t>(pixels) * im.bpp;
    PreOp op;
    const auto n = static_cast<std::size_t>((used + 7) / 8);
    std::uint32_t offset = 0, source = 0;
    if (n >= kCacheMinBytes) {
        const std::uint64_t key = content_key(bytes, n);
        bool cached = cache_find(key, bytes, n, offset);
        if (!cached && ++g_cache_seen[key] >= 2) {
            cached = cache_insert(key, bytes, n, offset);
            // The ring cannot evict its oldest entry while the pending submit reads it. A texture drawn every frame
            // is read again before the next insert, so without a submit here the cache would take nothing new
            // once it wraps, and every upload from then on goes through the per-submit buffer.
            if (!cached && !g_cache_ring.empty() && g_cache_ring.front().used == g_serial) {
                emit_all();
                submit();
                cached = cache_insert(key, bytes, n, offset);
            }
        }
        if (cached) source = 0x80000000u;
        if (g_cache_seen.size() > 65536) g_cache_seen.clear();
    }
    if (!source) offset = arena_append(bytes, n);
    const std::uint32_t rec[11] = {im.dbp, im.dbw, im.dpsm, im.dsax, im.dsay, im.rrw, im.done, pixels, offset, lead_bits, im.bpp | source};
    std::memcpy(op.rec, rec, sizeof rec);
    const std::uint32_t first = im.done / im.rrw, last = (im.done + pixels - 1) / im.rrw;
    op.range = region(im.dbp, im.dbw, im.dpsm, static_cast<int>(im.dsax), static_cast<int>(im.dsay + first), static_cast<int>(im.dsax + im.rrw - 1),
                      static_cast<int>(im.dsay + last));
    op.x0 = im.dsax;
    op.x1 = im.dsax + im.rrw - 1;
    op.y0 = im.dsay + first;
    op.y1 = im.dsay + last;
    op.image = im.id;
    queue_pre(op);
    im.done += pixels;
    return used;
}

void finish_image_if_done() {
    Image &im = g_image;
    if (im.done < im.total) return;
    im.active = false;
    im.pending.clear();
    const std::uint32_t psm = im.dpsm;
    if (g_texture_upscale && (im.dbp & 31u) != 0u)
    {
        return;
    }
    if (psm != PSMCT32 && psm != PSMCT16 && psm != PSMCT16S && psm != PSMT8 && psm != PSMT4 && psm != PSMZ32 && psm != PSMZ16 && psm != PSMZ16S) return;
    std::uint32_t pw, ph;
    page_size(psm, pw, ph);
    const std::uint32_t per_row = std::max<std::uint32_t>(1, im.dbw * 64 / pw), rows = im.rrw ? im.total / im.rrw : 0;
    for (std::uint32_t py = (im.dsay + ph - 1) / ph; py < (im.dsay + rows) / ph; ++py)
        for (std::uint32_t px = (im.dsax + pw - 1) / pw; px < (im.dsax + im.rrw) / pw; ++px)
            g_rendered[((im.dbp * 256 + (px + py * per_row) * 8192) >> 13) & 511u] = false;
}

void flush_image() {
    Image &im = g_image;
    if (!im.active || im.pending.empty()) return;
    const std::uint64_t used = queue_upload(im.pending.data(), im.pending.size(), im.lead_bits);
    if (!used) return;
    im.pending.erase(im.pending.begin(), im.pending.begin() + static_cast<std::ptrdiff_t>(used / 8));
    im.lead_bits = static_cast<std::uint32_t>(used % 8);
    finish_image_if_done();
}

void flush_all() {
    flush_image();
    emit_all();
}

void queue_scanout(const DisplaySource &src)
{
    // Large progressive modes can use the whole scratch buffer after GS work.
    const bool paired = static_cast<std::uint64_t>(src.width) * src.height * g_scale * g_scale <= g_field_words;
    const std::uint32_t current = paired ? field_base(g_field) : 0;
    const std::uint32_t previous = paired ? field_base(g_field + 1) : 0;
    static const bool weave_off = std::getenv("PS2_NO_DEINTERLACE") != nullptr;
    const bool blend = paired && src.halved && g_have_previous && g_last_width == src.width && g_last_height == src.height && !weave_off;
    const std::uint32_t param = push_params({src.fbp, src.fbw, src.psm, src.dbx, src.dby, src.width, src.height, src.halved ? 1u : 0u, current});
    g_commands.push_back({kDisplay, (src.width * g_scale + 7) / 8, (src.height * g_scale + 7) / 8, param});
    g_blit_values.width = src.width * g_scale;
    g_blit_values.height = src.height * g_scale;
    g_blit_values.current = current;
    g_blit_values.previous = previous;
    g_blit_values.blend = blend ? 1u : 0u;
    ++g_field;
    g_have_previous = paired;
    g_last_width = src.width;
    g_last_height = src.height;
}

void queue_display(const DisplaySource &src, std::uint32_t width, std::uint32_t height, bool again)
{
    flush_all();
    // The fields of the last frame are still in place, unless it was too large to keep.
    if (!again || !g_have_previous) queue_scanout(src);
    const float sw = static_cast<float>(width), sh = static_cast<float>(height);
    const float aspect = g_options.display_aspect();
    const float vw = std::min(sw, sh * aspect), vh = vw / aspect;
    BlitParams &blit = g_blit_values;
    blit.out_width = static_cast<std::uint32_t>(vw);
    blit.out_height = static_cast<std::uint32_t>(vh);
    blit.options = ps2::video_options();
    const Overlay &over = ps2::overlay();
    blit.overlay_width = over.width;
    blit.overlay_height = over.height;
    // 16 pixel letters in a 720 pixel high picture, 24 in a 1080 pixel one
    blit.overlay_scale = std::max(1u, (blit.out_height + 200u) / 360u);
    if (over.height) std::copy(over.bits.begin(), over.bits.end(), blit.overlay);
}

#ifdef PS2_SDL_GPU
#include "sdl_gpu.inc"
#else
void on_error(WGPUDevice const *, WGPUErrorType type, WGPUStringView message, void *, void *) {
    std::fprintf(stderr, "[gpu] error %d: %.*s\n", static_cast<int>(type), static_cast<int>(message.length == WGPU_STRLEN ? std::strlen(message.data) : message.length), message.data);
}

void pump() {
#ifdef __EMSCRIPTEN__
    browser_yield();
    wgpuInstanceProcessEvents(g_instance);
#else
    if (g_device) wgpuDevicePoll(g_device, true, nullptr);
    else wgpuInstanceProcessEvents(g_instance);
#endif
}

void wait_until(const bool &flag) {
    while (!flag) pump();
}

WGPUBuffer make_buffer(std::uint64_t size, WGPUBufferUsage usage) {
    WGPUBufferDescriptor d = WGPU_BUFFER_DESCRIPTOR_INIT;
    d.size = size;
    d.usage = usage;
    return wgpuDeviceCreateBuffer(g_device, &d);
}

void rebuild_group() {
    if (g_group) wgpuBindGroupRelease(g_group);
    WGPUBindGroupEntry e[8] = {};
    WGPUBuffer buffers[8] = {g_vram, g_tables, g_params, g_data, g_clut, g_scratch, g_cache, g_decoded};
    for (int i = 0; i < 8; ++i) {
        e[i] = WGPU_BIND_GROUP_ENTRY_INIT;
        e[i].binding = static_cast<std::uint32_t>(i);
        e[i].buffer = buffers[i];
        e[i].size = i == 2 ? kParamStride : WGPU_WHOLE_SIZE;
    }
    WGPUBindGroupDescriptor d = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
    d.layout = g_layout;
    d.entryCount = 8;
    d.entries = e;
    g_group = wgpuDeviceCreateBindGroup(g_device, &d);
}

void ensure_capacity() {
    bool changed = false;
    const std::uint64_t data_bytes = std::max<std::uint64_t>(g_arena.size() * 4, 16);
    if (data_bytes > g_data_size) {
        if (g_data) wgpuBufferRelease(g_data);
        g_data_size = std::max<std::uint64_t>(g_data_size * 2, (data_bytes + (4u << 20) - 1) & ~((4ull << 20) - 1));
        g_data = make_buffer(g_data_size, WGPUBufferUsage_Storage | WGPUBufferUsage_CopyDst);
        changed = true;
    }
    const std::uint64_t param_bytes = std::max<std::uint64_t>(g_param_records.size(), 1) * kParamStride;
    if (param_bytes > g_params_size) {
        if (g_params) wgpuBufferRelease(g_params);
        g_params_size = std::max<std::uint64_t>(g_params_size * 2, std::max<std::uint64_t>(param_bytes, 64 * 1024));
        g_params = make_buffer(g_params_size, WGPUBufferUsage_Uniform | WGPUBufferUsage_CopyDst);
        changed = true;
    }
    if (changed || !g_group) rebuild_group();
}

void profile_submit() {
    constexpr std::uint32_t kMax = 2048;
    if (!g_profile_queries) {
        WGPUQuerySetDescriptor qd = WGPU_QUERY_SET_DESCRIPTOR_INIT;
        qd.type = WGPUQueryType_Timestamp;
        qd.count = kMax * 2;
        g_profile_queries = wgpuDeviceCreateQuerySet(g_device, &qd);
        g_profile_resolve = make_buffer(kMax * 16, WGPUBufferUsage_QueryResolve | WGPUBufferUsage_CopySrc);
        g_profile_read = make_buffer(kMax * 16, WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst);
    }
    ensure_capacity();
    wgpuQueueWriteBuffer(g_queue, g_data, 0, g_arena.data(), g_arena.size() * 4);
    wgpuQueueWriteBuffer(g_queue, g_params, 0, g_param_records.data(), g_param_records.size() * kParamStride);
    WGPUCommandEncoder enc = wgpuDeviceCreateCommandEncoder(g_device, nullptr);
    const std::uint32_t n = static_cast<std::uint32_t>(std::min<std::size_t>(g_commands.size(), kMax));
    for (std::uint32_t i = 0; i < g_commands.size(); ++i) {
        const Command &c = g_commands[i];
        WGPUPassTimestampWrites writes = WGPU_PASS_TIMESTAMP_WRITES_INIT;
        writes.querySet = g_profile_queries;
        writes.beginningOfPassWriteIndex = i * 2;
        writes.endOfPassWriteIndex = i * 2 + 1;
        WGPUComputePassDescriptor cd = WGPU_COMPUTE_PASS_DESCRIPTOR_INIT;
        if (i < n) cd.timestampWrites = &writes;
        WGPUComputePassEncoder pass = wgpuCommandEncoderBeginComputePass(enc, &cd);
        wgpuComputePassEncoderSetPipeline(pass, g_pipelines[c.pipeline]);
        const std::uint32_t offset = c.param * kParamStride;
        wgpuComputePassEncoderSetBindGroup(pass, 0, g_group, 1, &offset);
        wgpuComputePassEncoderDispatchWorkgroups(pass, c.x, c.y, 1);
        wgpuComputePassEncoderEnd(pass);
        wgpuComputePassEncoderRelease(pass);
    }
    if (n) {
        wgpuCommandEncoderResolveQuerySet(enc, g_profile_queries, 0, n * 2, g_profile_resolve, 0);
        wgpuCommandEncoderCopyBufferToBuffer(enc, g_profile_resolve, 0, g_profile_read, 0, n * 16);
    }
    WGPUCommandBuffer cmd = wgpuCommandEncoderFinish(enc, nullptr);
    wgpuQueueSubmit(g_queue, 1, &cmd);
    wgpuCommandBufferRelease(cmd);
    wgpuCommandEncoderRelease(enc);
    if (n) {
        bool done = false;
        WGPUBufferMapCallbackInfo cb = WGPU_BUFFER_MAP_CALLBACK_INFO_INIT;
        cb.mode = WGPUCallbackMode_AllowProcessEvents;
        cb.callback = [](WGPUMapAsyncStatus, WGPUStringView, void *flag, void *) { *static_cast<bool *>(flag) = true; };
        cb.userdata1 = &done;
        wgpuBufferMapAsync(g_profile_read, WGPUMapMode_Read, 0, n * 16, cb);
        wait_until(done);
        const auto *t = static_cast<const std::uint64_t *>(wgpuBufferGetConstMappedRange(g_profile_read, 0, n * 16));
        std::size_t info = 0;
        for (std::uint32_t i = 0; t && i < n; ++i) {
            while (info < g_command_info.size() && g_command_info[info].index < i) ++info;
            std::fprintf(g_profile_out, "%llu %u %s %llu %u %u", static_cast<unsigned long long>(frame_count()), i, kEntryPoints[g_commands[i].pipeline],
                         static_cast<unsigned long long>(t[i * 2 + 1] > t[i * 2] ? t[i * 2 + 1] - t[i * 2] : 0), g_commands[i].x, g_commands[i].y);
            if (info < g_command_info.size() && g_command_info[info].index == i)
                for (std::uint32_t v : g_command_info[info].values) std::fprintf(g_profile_out, " %u", v);
            std::fprintf(g_profile_out, "\n");
        }
        wgpuBufferUnmap(g_profile_read);
    }
    g_commands.clear();
    g_command_info.clear();
    ++g_serial;
    g_param_records.clear();
    g_arena.clear();
    g_decoded_used = 0;
    g_clut_loads = 0;
}

// Browsers copy writes above about 1 MiB through a slower path, so large uploads go in pieces.
void submit(WGPUTextureView present_view) {
    if (g_commands.empty() && !present_view) return;
    if (g_profile_out && !present_view && g_timestamps && frame_count() >= g_profile_from && frame_count() < g_profile_to) {
        profile_submit();
        return;
    }
    ensure_capacity();
    wgpuQueueWriteBuffer(g_queue, g_data, 0, g_arena.data(), g_arena.size() * 4);
    wgpuQueueWriteBuffer(g_queue, g_params, 0, g_param_records.data(), g_param_records.size() * kParamStride);
    if (g_query_ready) {
        const void *mapped = wgpuBufferGetConstMappedRange(g_query_read, 0, 16);
        if (mapped) {
            std::uint64_t t[2];
            std::memcpy(t, mapped, sizeof t);
            if (t[1] > t[0]) {
                g_measured_ns += t[1] - t[0];
                ++g_measured;
            }
        }
        wgpuBufferUnmap(g_query_read);
        g_query_ready = g_query_pending = false;
    }
    const bool measure = g_timestamps && !g_query_pending;
    WGPUCommandEncoder enc = wgpuDeviceCreateCommandEncoder(g_device, nullptr);
    WGPUPassTimestampWrites writes = WGPU_PASS_TIMESTAMP_WRITES_INIT;
    writes.querySet = g_queries;
    writes.beginningOfPassWriteIndex = 0;
    writes.endOfPassWriteIndex = 1;
    WGPUComputePassDescriptor cd = WGPU_COMPUTE_PASS_DESCRIPTOR_INIT;
    if (measure) cd.timestampWrites = &writes;
    WGPUComputePassEncoder pass = wgpuCommandEncoderBeginComputePass(enc, &cd);
    Pipeline current = kPipelines;
    ++g_submits;
    ++g_total_passes;
    for (const Command &c : g_commands) {
        ++g_dispatches[c.pipeline];
        if (c.pipeline != current) {
            wgpuComputePassEncoderSetPipeline(pass, g_pipelines[c.pipeline]);
            current = c.pipeline;
        }
        const std::uint32_t offset = c.param * kParamStride;
        wgpuComputePassEncoderSetBindGroup(pass, 0, g_group, 1, &offset);
        wgpuComputePassEncoderDispatchWorkgroups(pass, c.x, c.y, 1);
    }
    wgpuComputePassEncoderEnd(pass);
    wgpuComputePassEncoderRelease(pass);
    if (measure) {
        wgpuCommandEncoderResolveQuerySet(enc, g_queries, 0, 2, g_query_resolve, 0);
        wgpuCommandEncoderCopyBufferToBuffer(enc, g_query_resolve, 0, g_query_read, 0, 16);
    }
    if (present_view) {
        WGPURenderPassColorAttachment color = WGPU_RENDER_PASS_COLOR_ATTACHMENT_INIT;
        color.view = present_view;
        color.loadOp = WGPULoadOp_Clear;
        color.storeOp = WGPUStoreOp_Store;
        color.clearValue = WGPUColor{0.0, 0.0, 0.0, 1.0};
        WGPURenderPassDescriptor rd = WGPU_RENDER_PASS_DESCRIPTOR_INIT;
        rd.colorAttachmentCount = 1;
        rd.colorAttachments = &color;
        WGPURenderPassEncoder rp = wgpuCommandEncoderBeginRenderPass(enc, &rd);
        const float w = static_cast<float>(g_surface_width), h = static_cast<float>(g_surface_height);
        const float aspect = g_options.display_aspect();
        const float vw = std::min(w, h * aspect), vh = vw / aspect;
        wgpuRenderPassEncoderSetViewport(rp, (w - vw) * 0.5f, (h - vh) * 0.5f, vw, vh, 0.0f, 1.0f);
        wgpuRenderPassEncoderSetPipeline(rp, g_blit);
        wgpuRenderPassEncoderSetBindGroup(rp, 0, g_blit_group, 0, nullptr);
        wgpuRenderPassEncoderDraw(rp, 3, 1, 0, 0);
        wgpuRenderPassEncoderEnd(rp);
        wgpuRenderPassEncoderRelease(rp);
    }
    WGPUCommandBuffer cmd = wgpuCommandEncoderFinish(enc, nullptr);
    wgpuQueueSubmit(g_queue, 1, &cmd);
    wgpuCommandBufferRelease(cmd);
    wgpuCommandEncoderRelease(enc);
    if (measure) {
        g_query_pending = true;
        WGPUBufferMapCallbackInfo cb = WGPU_BUFFER_MAP_CALLBACK_INFO_INIT;
        cb.mode = WGPUCallbackMode_AllowProcessEvents;
        cb.callback = [](WGPUMapAsyncStatus status, WGPUStringView, void *, void *) {
            if (status == WGPUMapAsyncStatus_Success) g_query_ready = true;
            else g_query_pending = false;
        };
        wgpuBufferMapAsync(g_query_read, WGPUMapMode_Read, 0, 16, cb);
    }
#ifdef __EMSCRIPTEN__
    wgpuInstanceProcessEvents(g_instance);
#else
    wgpuDevicePoll(g_device, false, nullptr);
#endif
    g_commands.clear();
    g_command_info.clear();
    ++g_serial;
    g_param_records.clear();
    g_arena.clear();
    g_decoded_used = 0;
    g_clut_loads = 0;
}

void read_back(WGPUBuffer source, std::uint64_t bytes, void *out, std::uint64_t offset = 0) {
    WGPUCommandEncoder enc = wgpuDeviceCreateCommandEncoder(g_device, nullptr);
    wgpuCommandEncoderCopyBufferToBuffer(enc, source, offset, g_readback, 0, bytes);
    WGPUCommandBuffer cmd = wgpuCommandEncoderFinish(enc, nullptr);
    wgpuQueueSubmit(g_queue, 1, &cmd);
    wgpuCommandBufferRelease(cmd);
    wgpuCommandEncoderRelease(enc);
    bool done = false;
    WGPUBufferMapCallbackInfo cb = WGPU_BUFFER_MAP_CALLBACK_INFO_INIT;
    cb.mode = WGPUCallbackMode_AllowProcessEvents;
    cb.callback = [](WGPUMapAsyncStatus status, WGPUStringView, void *flag, void *) {
        if (status != WGPUMapAsyncStatus_Success) std::fprintf(stderr, "[gpu] map failed %d\n", static_cast<int>(status));
        *static_cast<bool *>(flag) = true;
    };
    cb.userdata1 = &done;
    wgpuBufferMapAsync(g_readback, WGPUMapMode_Read, 0, bytes, cb);
    wait_until(done);
    const void *mapped = wgpuBufferGetConstMappedRange(g_readback, 0, bytes);
    if (mapped) std::memcpy(out, mapped, bytes);
    wgpuBufferUnmap(g_readback);
}

#endif
std::uint32_t make_setup(const State &st, std::uint64_t attr, std::uint32_t *w) {
    const Context &c = st.ctx[(attr >> 9) & 1u];
    std::uint32_t flags = 0;
    if (attr & 0x8u) flags |= 1u;
    if (attr & 0x10u) flags |= 2u;
    if (attr & 0x20u) flags |= 4u;
    if (attr & 0x40u) flags |= 8u;
    if (attr & 0x100u) flags |= 16u;
    if ((c.zbuf >> 32) & 1u) flags |= 32u;
    if (c.test & 1u) flags |= 64u;
    if ((c.test >> 14) & 1u) flags |= 128u;
    if ((c.test >> 15) & 1u) flags |= 256u;
    if ((c.test >> 16) & 1u) flags |= 512u;
    if (st.pabe & 1u) flags |= 1024u;
    if (st.colclamp & 1u) flags |= 2048u;
    if (c.fba & 1u) flags |= 4096u;
    if ((c.tex0 >> 34) & 1u) flags |= 8192u;
    if ((c.tex1 >> 5) & 1u) flags |= 16384u;
    if ((st.texa >> 15) & 1u) flags |= 32768u;
    if (g_sprite_clamp && (attr & 7u) == 6u && (flags & 2u))
    {
        flags |= 65536u;
    }
    const std::uint32_t zpsm = 0x30u | (static_cast<std::uint32_t>(c.zbuf >> 24) & 0xFu);
    w[0] = flags;
    w[1] = (static_cast<std::uint32_t>(c.frame) & 0x1FFu) * 32u;
    w[2] = static_cast<std::uint32_t>(c.frame >> 16) & 0x3Fu;
    w[3] = static_cast<std::uint32_t>(c.frame >> 24) & 0x3Fu;
    w[4] = static_cast<std::uint32_t>(c.frame >> 32);
    w[5] = (static_cast<std::uint32_t>(c.zbuf) & 0x1FFu) * 32u;
    w[6] = zpsm;
    w[7] = (static_cast<std::uint32_t>(c.test >> 1) & 7u) | ((static_cast<std::uint32_t>(c.test >> 12) & 3u) << 4) |
           ((static_cast<std::uint32_t>(c.test >> 17) & 3u) << 8) | ((static_cast<std::uint32_t>(c.alpha) & 0xFFu) << 12) |
           ((static_cast<std::uint32_t>(c.tex0 >> 35) & 3u) << 20) | ((static_cast<std::uint32_t>(c.clamp) & 0xFu) << 24) |
           ((static_cast<std::uint32_t>(st.scanmsk) & 3u) << 28);
    w[8] = static_cast<std::uint32_t>(c.test >> 4) & 0xFFu;
    w[9] = static_cast<std::uint32_t>(c.alpha >> 32) & 0xFFu;
    w[10] = (static_cast<std::uint32_t>(c.scissor) & 0x7FFu) | ((static_cast<std::uint32_t>(c.scissor >> 16) & 0x7FFu) << 16);
    w[11] = (static_cast<std::uint32_t>(c.scissor >> 32) & 0x7FFu) | ((static_cast<std::uint32_t>(c.scissor >> 48) & 0x7FFu) << 16);
    w[12] = static_cast<std::uint32_t>(c.tex0) & 0x3FFFu;
    w[13] = static_cast<std::uint32_t>(c.tex0 >> 14) & 0x3Fu;
    w[14] = static_cast<std::uint32_t>(c.tex0 >> 20) & 0x3Fu;
    w[15] = std::min<std::uint32_t>(static_cast<std::uint32_t>(c.tex0 >> 26) & 0xFu, 10u) | (std::min<std::uint32_t>(static_cast<std::uint32_t>(c.tex0 >> 30) & 0xFu, 10u) << 8);
    w[16] = static_cast<std::uint32_t>(c.tex0 >> 51) & 0xFu;
    w[17] = static_cast<std::uint32_t>(c.tex0 >> 56) & 0x1Fu;
    w[18] = (static_cast<std::uint32_t>(c.clamp >> 4) & 0x3FFu) | ((static_cast<std::uint32_t>(c.clamp >> 14) & 0x3FFu) << 16);
    w[19] = (static_cast<std::uint32_t>(c.clamp >> 24) & 0x3FFu) | ((static_cast<std::uint32_t>(c.clamp >> 34) & 0x3FFu) << 16);
    w[20] = (static_cast<std::uint32_t>(st.texa) & 0xFFu) | ((static_cast<std::uint32_t>(st.texa >> 32) & 0xFFu) << 8);
    w[21] = static_cast<std::uint32_t>(st.fogcol) & 0xFFFFFFu;
    w[22] = g_clut_slot;
    w[23] = z_max(zpsm);
    w[24] = 0xFFFFFFFFu;
    return flags;
}

bool texel_rect(const std::uint32_t *setup, const Vertex *v, int count, std::uint32_t prim, bool fst, int rect[4]) {
    const int tw = 1 << (setup[15] & 0xFFu), th = 1 << (setup[15] >> 8);
    float u0 = 1e30f, v0 = 1e30f, u1 = -1e30f, v1 = -1e30f;
    for (int i = 0; i < count; ++i) {
        float u, t;
        if (fst) {
            u = static_cast<float>(v[i].u) / 16.0f;
            t = static_cast<float>(v[i].v) / 16.0f;
        } else {
            const float q = prim == 6 ? v[count - 1].q : v[i].q;
            if (!(q > 0.0f) || !(v[0].q > 0.0f) || !(v[count - 1].q > 0.0f)) return false;
            u = v[i].s / q * static_cast<float>(tw);
            t = v[i].t / q * static_cast<float>(th);
        }
        if (!std::isfinite(u) || !std::isfinite(t)) return false;
        u0 = std::min(u0, u);
        u1 = std::max(u1, u);
        v0 = std::min(v0, t);
        v1 = std::max(v1, t);
    }
    const auto axis = [](std::uint32_t mode, float lo, float hi, int size, std::uint32_t clamp, int &a, int &b) {
        a = static_cast<int>(std::floor(lo)) - 1;
        b = static_cast<int>(std::ceil(hi)) + 1;
        switch (mode) {
        case 0:
            if (a < 0 || b >= size) {
                a = 0;
                b = size - 1;
            }
            return true;
        case 1:
            a = std::clamp(a, 0, size - 1);
            b = std::clamp(b, 0, size - 1);
            return true;
        case 2: {
            const int minv = static_cast<int>(clamp & 0x3FFu), maxv = static_cast<int>(clamp >> 16);
            a = std::clamp(a, minv, std::max(minv, maxv));
            b = std::clamp(b, minv, std::max(minv, maxv));
            return true;
        }
        default: return false;
        }
    };
    int ua, ub, va, vb;
    if (!axis((setup[7] >> 24) & 3u, u0, u1, tw, setup[18], ua, ub) || !axis((setup[7] >> 26) & 3u, v0, v1, th, setup[19], va, vb)) return false;
    rect[0] = std::max(ua, 0);
    rect[1] = std::max(va, 0);
    rect[2] = std::max(ub, 0);
    rect[3] = std::max(vb, 0);
    return true;
}

bool shares_frame(const std::uint32_t *setup, const Batch &b) {
    const auto wide = [](std::uint32_t psm) { return psm == PSMCT32 || psm == PSMCT24 || psm == PSMT8H || psm == PSMT4HL || psm == PSMT4HH; };
    return setup[12] == b.fbp && setup[13] == b.fbw && (setup[14] == b.fpsm || (wide(setup[14]) && wide(b.fpsm)));
}

bool drawn_under(const Batch &b, const int rect[4]) {
    const auto hits = [&](int x0, int y0, int x1, int y1) { return rect[0] <= x1 && x0 <= rect[2] && rect[1] <= y1 && y0 <= rect[3]; };
    const std::size_t prims = b.boxes.size() / 2;
    if (prims > 64) return hits(b.minx, b.miny, b.maxx, b.maxy);
    for (std::size_t i = 0; i < prims; ++i) {
        const std::uint32_t lo = b.boxes[i * 2], hi = b.boxes[i * 2 + 1];
        if (hits(static_cast<int>(lo & 0xFFFFu), static_cast<int>(lo >> 16), static_cast<int>(hi & 0xFFFFu), static_cast<int>(hi >> 16))) return true;
    }
    return false;
}

void attrs(std::uint32_t *rec, int n, const Vertex &v, bool fst, const Vertex *color) {
    const Vertex &c = color ? *color : v;
    rec[12 + n] = c.r | (static_cast<std::uint32_t>(c.g) << 8) | (static_cast<std::uint32_t>(c.b) << 16) | (static_cast<std::uint32_t>(c.a) << 24);
    rec[15 + n * 3] = f2u(fst ? static_cast<float>(v.u) : v.s);
    rec[16 + n * 3] = f2u(fst ? static_cast<float>(v.v) : v.t);
    rec[17 + n * 3] = f2u(fst ? 1.0f : v.q);
    rec[11] |= static_cast<std::uint32_t>(v.f) << (8 * n);
}

}

#ifdef PS2_SDL_GPU
void shutdown_sdl_gpu()
{
    if (g_device)
    {
        wait_idle();
        release_sdl_gpu();
        g_mode = Mode::off;
    }
}
#endif

Mode mode() { return g_mode; }

bool init(Mode m) {
    if (m == Mode::off) return false;
    if (const char *scale = std::getenv("PS2_SCALE")) g_scale = std::clamp<std::uint32_t>(static_cast<std::uint32_t>(std::atoi(scale)), 1u, 3u);
    g_texture_upscale = false;
    if (const char *upscale = std::getenv("PS2_TEXTURE_UPSCALE")) {
        g_texture_upscale = std::strcmp(upscale, "2") == 0;
        if (!g_texture_upscale && std::strcmp(upscale, "0") != 0) {
            std::fprintf(stderr, "[gpu] invalid PS2_TEXTURE_UPSCALE (expected 0 or 2)\n");
            return false;
        }
    }
    std::fprintf(stderr, "[gpu] texture upscale=%u (Scale2x)\n", g_texture_upscale ? 2u : 0u);
    const char* sprite_clamp = std::getenv("PS2_SPRITE_CLAMP");
    g_sprite_clamp = sprite_clamp && std::strcmp(sprite_clamp, "1") == 0;
    if (g_sprite_clamp)
    {
        std::fprintf(stderr, "[gpu] sprite UV clamp enabled at %ux\n", g_scale);
    }
    g_copy_words = (1u << 20) * g_scale * g_scale;
    g_tiles_per_row = (2048 * static_cast<int>(g_scale) + 15) / 16;
    g_tile_count.assign(static_cast<std::size_t>(g_tiles_per_row) * g_tiles_per_row, 0);
    g_tile_fill.assign(static_cast<std::size_t>(g_tiles_per_row) * g_tiles_per_row, 0);
    g_field_words = (1u << 19) * g_scale * g_scale;
    if (const char *decode = std::getenv("PS2_DECODE")) g_decode = std::atoi(decode) != 0;
#ifdef PS2_SDL_GPU
    return init_sdl_gpu(m);
#else
#ifdef __EMSCRIPTEN__
    g_instance = wgpuCreateInstance(nullptr);
#else
    WGPUInstanceExtras extras = {};
    extras.chain.sType = static_cast<WGPUSType>(WGPUSType_InstanceExtras);
    extras.backends = WGPUInstanceBackend_Primary;
    WGPUInstanceDescriptor id = WGPU_INSTANCE_DESCRIPTOR_INIT;
    id.nextInChain = &extras.chain;
    g_instance = wgpuCreateInstance(&id);
#endif
    if (!g_instance) return false;
    WGPUAdapter adapter = nullptr;
    bool adapter_done = false;
    WGPURequestAdapterOptions options = WGPU_REQUEST_ADAPTER_OPTIONS_INIT;
    options.powerPreference = std::getenv("PS2_GPU_LOW_POWER") ? WGPUPowerPreference_LowPower : WGPUPowerPreference_HighPerformance;
    options.forceFallbackAdapter = std::getenv("PS2_GPU_FALLBACK") != nullptr;
    WGPURequestAdapterCallbackInfo acb = WGPU_REQUEST_ADAPTER_CALLBACK_INFO_INIT;
    acb.mode = WGPUCallbackMode_AllowSpontaneous;
    acb.callback = [](WGPURequestAdapterStatus status, WGPUAdapter a, WGPUStringView, void *out, void *done) {
        if (status == WGPURequestAdapterStatus_Success) *static_cast<WGPUAdapter *>(out) = a;
        *static_cast<bool *>(done) = true;
    };
    acb.userdata1 = &adapter;
    acb.userdata2 = &adapter_done;
    wgpuInstanceRequestAdapter(g_instance, &options, acb);
    while (!adapter_done) pump();
    if (!adapter) {
        std::fprintf(stderr, "[gpu] no adapter\n");
        return false;
    }
    WGPUAdapterInfo info = WGPU_ADAPTER_INFO_INIT;
    if (wgpuAdapterGetInfo(adapter, &info) == WGPUStatus_Success) {
        std::fprintf(stderr, "[gpu] %.*s (%.*s)\n", static_cast<int>(info.device.length), info.device.data, static_cast<int>(info.description.length), info.description.data);
        wgpuAdapterInfoFreeMembers(info);
    }
    WGPULimits supported = WGPU_LIMITS_INIT;
    wgpuAdapterGetLimits(adapter, &supported);
    WGPULimits limits = WGPU_LIMITS_INIT;
    limits.maxStorageBufferBindingSize = supported.maxStorageBufferBindingSize;
    limits.maxBufferSize = supported.maxBufferSize;
    WGPUDeviceDescriptor dd = WGPU_DEVICE_DESCRIPTOR_INIT;
    dd.requiredLimits = &limits;
    const WGPUFeatureName timestamp_feature = WGPUFeatureName_TimestampQuery;
    g_timestamps = wgpuAdapterHasFeature(adapter, WGPUFeatureName_TimestampQuery);
    if (g_timestamps) {
        dd.requiredFeatureCount = 1;
        dd.requiredFeatures = &timestamp_feature;
    }
    dd.uncapturedErrorCallbackInfo.callback = on_error;
    bool device_done = false;
    WGPURequestDeviceCallbackInfo dcb = WGPU_REQUEST_DEVICE_CALLBACK_INFO_INIT;
    dcb.mode = WGPUCallbackMode_AllowSpontaneous;
    dcb.callback = [](WGPURequestDeviceStatus status, WGPUDevice d, WGPUStringView message, void *out, void *done) {
        if (status == WGPURequestDeviceStatus_Success) *static_cast<WGPUDevice *>(out) = d;
        else std::fprintf(stderr, "[gpu] device: %.*s\n", static_cast<int>(message.length), message.data);
        *static_cast<bool *>(done) = true;
    };
    dcb.userdata1 = &g_device;
    dcb.userdata2 = &device_done;
    wgpuAdapterRequestDevice(adapter, &dd, dcb);
    while (!device_done) pump();
    g_adapter = adapter;
    if (!g_device) return false;
    g_queue = wgpuDeviceGetQueue(g_device);

    if (const char *spec = std::getenv("PS2_GPU_PROFILE")) {
        char path[512] = {};
        unsigned long long a = 0, z = 0;
        if (std::sscanf(spec, "%llu,%llu,%511s", &a, &z, path) == 3) {
            g_profile_out = std::fopen(path, "w");
            g_profile_from = a;
            g_profile_to = z;
        }
    }
    g_vram = make_buffer(static_cast<std::uint64_t>(kMemorySize) * g_scale * g_scale, WGPUBufferUsage_Storage | WGPUBufferUsage_CopySrc | WGPUBufferUsage_CopyDst);
    std::vector<std::uint32_t> tables;
    swizzle_tables(tables);
    g_tables = make_buffer(tables.size() * 4, WGPUBufferUsage_Storage | WGPUBufferUsage_CopyDst);
    wgpuQueueWriteBuffer(g_queue, g_tables, 0, tables.data(), tables.size() * 4);
    g_clut = make_buffer(static_cast<std::uint64_t>(kClutSlots) * kClutEntries * 4, WGPUBufferUsage_Storage | WGPUBufferUsage_CopySrc | WGPUBufferUsage_CopyDst);
    g_scratch = make_buffer((static_cast<std::uint64_t>(g_copy_words) + 2ull * g_field_words) * 4, WGPUBufferUsage_Storage | WGPUBufferUsage_CopySrc);
    g_cache = make_buffer(static_cast<std::uint64_t>(kCacheWords) * 4, WGPUBufferUsage_Storage | WGPUBufferUsage_CopyDst);
    g_cache_copy.assign(kCacheWords, 0);
    g_decoded = make_buffer(static_cast<std::uint64_t>(kDecodedWords) * 4, WGPUBufferUsage_Storage);
    g_readback = make_buffer(static_cast<std::uint64_t>(g_copy_words) * 4, WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst);
    if (g_timestamps) {
        WGPUQuerySetDescriptor qd = WGPU_QUERY_SET_DESCRIPTOR_INIT;
        qd.type = WGPUQueryType_Timestamp;
        qd.count = 2;
        g_queries = wgpuDeviceCreateQuerySet(g_device, &qd);
        g_query_resolve = make_buffer(16, WGPUBufferUsage_QueryResolve | WGPUBufferUsage_CopySrc);
        g_query_read = make_buffer(16, WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst);
    }

    WGPUBindGroupLayoutEntry le[8] = {};
    const WGPUBufferBindingType types[8] = {WGPUBufferBindingType_Storage, WGPUBufferBindingType_ReadOnlyStorage, WGPUBufferBindingType_Uniform,
                                            WGPUBufferBindingType_ReadOnlyStorage, WGPUBufferBindingType_Storage, WGPUBufferBindingType_Storage,
                                            WGPUBufferBindingType_ReadOnlyStorage, WGPUBufferBindingType_Storage};
    for (int i = 0; i < 8; ++i) {
        le[i] = WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT;
        le[i].binding = static_cast<std::uint32_t>(i);
        le[i].visibility = WGPUShaderStage_Compute;
        le[i].buffer.type = types[i];
        le[i].buffer.hasDynamicOffset = i == 2;
        le[i].buffer.minBindingSize = i == 2 ? kParamStride : 0;
    }
    WGPUBindGroupLayoutDescriptor ld = WGPU_BIND_GROUP_LAYOUT_DESCRIPTOR_INIT;
    ld.entryCount = 8;
    ld.entries = le;
    g_layout = wgpuDeviceCreateBindGroupLayout(g_device, &ld);
    WGPUPipelineLayoutDescriptor pld = WGPU_PIPELINE_LAYOUT_DESCRIPTOR_INIT;
    pld.bindGroupLayoutCount = 1;
    pld.bindGroupLayouts = &g_layout;
    g_pipeline_layout = wgpuDeviceCreatePipelineLayout(g_device, &pld);

    WGPUShaderSourceWGSL source = WGPU_SHADER_SOURCE_WGSL_INIT;
    source.code = view(kGsShader);
    WGPUShaderModuleDescriptor md = WGPU_SHADER_MODULE_DESCRIPTOR_INIT;
    md.nextInChain = &source.chain;
    WGPUShaderModule module = wgpuDeviceCreateShaderModule(g_device, &md);
    for (int i = 0; i < kPipelines; ++i) {
        WGPUComputePipelineDescriptor cd = WGPU_COMPUTE_PIPELINE_DESCRIPTOR_INIT;
        cd.layout = g_pipeline_layout;
        cd.compute.module = module;
        cd.compute.entryPoint = view(kEntryPoints[i]);
        WGPUConstantEntry constant = WGPU_CONSTANT_ENTRY_INIT;
        constant.key = view("SCALE");
        constant.value = static_cast<double>(g_scale);
        cd.compute.constantCount = 1;
        cd.compute.constants = &constant;
        g_pipelines[i] = wgpuDeviceCreateComputePipeline(g_device, &cd);
        if (!g_pipelines[i]) return false;
    }
    wgpuShaderModuleRelease(module);
    ensure_capacity();
    g_mode = m;
    return true;
#endif
}

void draw(const State &st, const Vertex *v, int count) {
    if (g_image.active && !g_image.pending.empty()) flush_image();
    std::uint64_t attr = st.prim;
    if (!(st.prmodecont & 1u)) attr = (st.prim & 7u) | (st.prmode & ~7ull);
    const std::uint32_t prim = static_cast<std::uint32_t>(st.prim) & 7u;
    const Context &c = st.ctx[(attr >> 9) & 1u];
    SetupCache &cache = g_setup_cache;
    if (cache.generation != g_setup_generation || cache.attr != attr || cache.clut != g_clut_slot) {
        cache.generation = g_setup_generation;
        cache.attr = attr;
        cache.clut = g_clut_slot;
        const std::uint32_t *w = cache.setup;
        cache.flags = make_setup(st, attr, cache.setup);
        cache.key = static_cast<std::uint64_t>(w[1]) | (static_cast<std::uint64_t>(w[2]) << 14) | (static_cast<std::uint64_t>(w[3]) << 20) |
                    (static_cast<std::uint64_t>(w[5]) << 26) | (static_cast<std::uint64_t>(w[6]) << 40);
        if (cache.flags & 2u) {
            const std::uint32_t tw = w[15] & 0xFFu, th = w[15] >> 8;
            const int tex_w = std::max(1 << tw, static_cast<int>(w[18] >> 16) + 1), tex_h = std::max(1 << th, static_cast<int>(w[19] >> 16) + 1);
            cache.tex = region(w[12], w[13], w[14], 0, 0, tex_w - 1, tex_h - 1);
        }
    }
    const std::uint32_t *setup = cache.setup;
    const std::uint32_t flags = cache.flags;
    const bool fst = flags & 16u, iip = flags & 1u;
    const int ofx = static_cast<int>(c.xyoffset & 0xFFFFu), ofy = static_cast<int>((c.xyoffset >> 32) & 0xFFFFu);
    const int scax0 = static_cast<int>(setup[10] & 0xFFFFu), scax1 = static_cast<int>(setup[10] >> 16);
    const int scay0 = static_cast<int>(setup[11] & 0xFFFFu), scay1 = static_cast<int>(setup[11] >> 16);
    const auto sx = [&](const Vertex &p) { return (static_cast<float>(p.x) - static_cast<float>(ofx)) / 16.0f; };
    const auto sy = [&](const Vertex &p) { return (static_cast<float>(p.y) - static_cast<float>(ofy)) / 16.0f; };
    const float samples = static_cast<float>(g_scale);
    const auto first = [&](float lo) { return static_cast<int>(std::floor(std::ceil(lo * samples) / samples)); };

    std::uint32_t rec[kPrimWords] = {};
    int minx, miny, maxx, maxy;
    switch (prim) {
    case 3: case 4: case 5: {
        if (count < 3) return;
        const float x0 = sx(v[0]), y0 = sy(v[0]), x1 = sx(v[1]), y1 = sy(v[1]), x2 = sx(v[2]), y2 = sy(v[2]);
        const float area = (x1 - x0) * (y2 - y0) - (x2 - x0) * (y1 - y0);
        if (area == 0.0f) return;
        minx = std::max(scax0, first(std::min({x0, x1, x2})));
        maxx = std::min(scax1, static_cast<int>(std::ceil(std::max({x0, x1, x2}))) - 1);
        miny = std::max(scay0, first(std::min({y0, y1, y2})));
        maxy = std::min(scay1, static_cast<int>(std::ceil(std::max({y0, y1, y2}))) - 1);
        rec[1] = 0;
        const float xy[6] = {x0, y0, x1, y1, x2, y2};
        for (int i = 0; i < 6; ++i) rec[4 + i] = f2u(xy[i]);
        rec[10] = f2u(1.0f / area);
        const float sg = area > 0.0f ? 1.0f : -1.0f;
        const auto inclusive = [&](float ax, float ay, float bx, float by) {
            const float gx = (ay - by) * sg, gy = (bx - ax) * sg;
            return gx > 0.0f || (gx == 0.0f && gy > 0.0f);
        };
        rec[27] = (inclusive(x1, y1, x2, y2) ? 1u : 0u) | (inclusive(x2, y2, x0, y0) ? 2u : 0u) | (inclusive(x0, y0, x1, y1) ? 4u : 0u);
        for (int i = 0; i < 3; ++i) attrs(rec, i, v[i], fst, iip ? nullptr : &v[2]);
        rec[24] = v[0].z;
        rec[25] = f2u(static_cast<float>(static_cast<std::int64_t>(v[1].z) - static_cast<std::int64_t>(v[0].z)));
        rec[26] = f2u(static_cast<float>(static_cast<std::int64_t>(v[2].z) - static_cast<std::int64_t>(v[0].z)));
        break;
    }
    case 6: {
        const float x0 = sx(v[0]), y0 = sy(v[0]), x1 = sx(v[1]), y1 = sy(v[1]);
        // At higher scales, textured sprites can cover a leading fractional
        // pixel. Bin conservatively and let the shader clip each sample.
        const bool fractional = g_scale > 1u && (flags & 2u);
        minx = std::max(scax0, fractional ? first(std::min(x0, x1)) :
            static_cast<int>(std::ceil(std::min(x0, x1))));
        maxx = std::min(scax1, static_cast<int>(std::ceil(std::max(x0, x1))) - 1);
        miny = std::max(scay0, fractional ? first(std::min(y0, y1)) :
            static_cast<int>(std::ceil(std::min(y0, y1))));
        maxy = std::min(scay1, static_cast<int>(std::ceil(std::max(y0, y1))) - 1);
        rec[1] = 1;
        rec[4] = f2u(x0);
        rec[5] = f2u(y0);
        rec[6] = f2u(x1 - x0);
        rec[7] = f2u(y1 - y0);
        attrs(rec, 0, v[0], fst, nullptr);
        attrs(rec, 1, v[1], fst, nullptr);
        rec[24] = v[1].z;
        break;
    }
    case 1: case 2: {
        const float x0 = sx(v[0]), y0 = sy(v[0]), x1 = sx(v[1]), y1 = sy(v[1]);
        const int steps = static_cast<int>(std::max(std::fabs(x1 - x0), std::fabs(y1 - y0)));
        minx = std::max(scax0, static_cast<int>(std::floor(std::min(x0, x1))) - 1);
        maxx = std::min(scax1, static_cast<int>(std::ceil(std::max(x0, x1))) + 1);
        miny = std::max(scay0, static_cast<int>(std::floor(std::min(y0, y1))) - 1);
        maxy = std::min(scay1, static_cast<int>(std::ceil(std::max(y0, y1))) + 1);
        rec[1] = 2;
        rec[4] = f2u(x0);
        rec[5] = f2u(y0);
        rec[6] = f2u(x1);
        rec[7] = f2u(y1);
        rec[8] = static_cast<std::uint32_t>(steps);
        attrs(rec, 0, v[0], fst, iip ? nullptr : &v[1]);
        attrs(rec, 1, v[1], fst, nullptr);
        rec[24] = v[0].z;
        rec[25] = f2u(static_cast<float>(static_cast<std::int64_t>(v[1].z) - static_cast<std::int64_t>(v[0].z)));
        break;
    }
    case 0: {
        const int x = static_cast<int>(sx(v[0])), y = static_cast<int>(sy(v[0]));
        minx = maxx = x;
        miny = maxy = y;
        if (x < scax0 || x > scax1 || y < scay0 || y > scay1) return;
        rec[1] = 3;
        rec[4] = static_cast<std::uint32_t>(x);
        rec[5] = static_cast<std::uint32_t>(y);
        attrs(rec, 0, v[0], fst, nullptr);
        rec[24] = v[0].z;
        break;
    }
    default:
        return;
    }
    minx = std::max(minx, 0);
    miny = std::max(miny, 0);
    maxx = std::min(maxx, 2047);
    maxy = std::min(maxy, 2047);
    if (minx > maxx || miny > maxy) return;

    Batch &b = g_batch;
    const bool zte = flags & 512u;
    const std::uint64_t key = cache.key;
    if (b.key != ~0ull && b.key != key) emit_all();
    const Range &tex = cache.tex;
    if (flags & 2u) {
        if (!b.prims.empty()) {
            batch_ranges();
            const auto written = [&](const Range &t) { return t.overlaps(b.fb_range.lo, b.fb_range.hi) || (b.zwrite && t.overlaps(b.z_range.lo, b.z_range.hi)); };
            int rect[4];
            if (written(tex)) {
                if (!texel_rect(setup, v, count, prim, fst, rect)) {
                    emit_all();
                } else {
                    const Range used = region(setup[12], setup[13], setup[14], rect[0], rect[1], rect[2], rect[3]);
                    const bool small = rect[2] - rect[0] < 64 && rect[3] - rect[1] < 64;
                    const bool cached = b.texflushes == g_texflushes && small && shares_frame(setup, b);
                    const bool frame = !cached && (shares_frame(setup, b) ? drawn_under(b, rect) : used.overlaps(b.fb_range.lo, b.fb_range.hi));
                    if (frame || (b.zwrite && used.overlaps(b.z_range.lo, b.z_range.hi))) emit_all();
                }
            }
        }
    }
    if (b.prims.empty()) {
        b.texflushes = g_texflushes;
        b.key = key;
        b.fbp = setup[1];
        b.fbw = setup[2];
        b.fpsm = setup[3];
        b.zbp = setup[5];
        b.zpsm = setup[6];
        b.zte = false;
        b.zwrite = false;
        b.rx1 = -2;
    }
    b.zte = b.zte || zte;
    b.zwrite = b.zwrite || (zte && !(flags & 32u));
    const std::size_t setups = b.setups.size() / kSetupWords;
    std::uint32_t setup_index;
    if (setups && std::memcmp(b.setups.data() + (setups - 1) * kSetupWords, setup, kSetupWords * 4) == 0) {
        setup_index = static_cast<std::uint32_t>(setups - 1);
    } else {
        setup_index = static_cast<std::uint32_t>(setups);
        b.setups.insert(b.setups.end(), setup, setup + kSetupWords);
    }
    if (flags & 2u) {
        if (g_batch_reads.empty() || g_batch_reads.back().lo != tex.lo || g_batch_reads.back().hi != tex.hi) {
            bool known = false;
            for (const Range &t : g_batch_reads) known = known || (t.lo <= tex.lo && tex.hi <= t.hi);
            if (!known) g_batch_reads.push_back(tex);
        }
    }
    rec[0] = setup_index;
    rec[2] = static_cast<std::uint32_t>(minx) | (static_cast<std::uint32_t>(miny) << 16);
    rec[3] = static_cast<std::uint32_t>(maxx) | (static_cast<std::uint32_t>(maxy) << 16);
    b.prims.insert(b.prims.end(), rec, rec + kPrimWords);
    b.boxes.push_back(rec[2]);
    b.boxes.push_back(rec[3]);
    b.minx = std::min(b.minx, minx);
    b.miny = std::min(b.miny, miny);
    b.maxx = std::max(b.maxx, maxx);
    b.maxy = std::max(b.maxy, maxy);
    if (b.prims.size() >= kPrimWords * 65536) emit_all();
}

void image_begin(const State &s) {
    flush_image();
    Image &im = g_image;
    const std::uint64_t buf = s.bitbltbuf, pos = s.trxpos, reg = s.trxreg;
    im = Image{};
    im.dbp = static_cast<std::uint32_t>(buf >> 32) & 0x3FFFu;
    im.dbw = static_cast<std::uint32_t>(buf >> 48) & 0x3Fu;
    im.dpsm = static_cast<std::uint32_t>(buf >> 56) & 0x3Fu;
    im.dsax = static_cast<std::uint32_t>(pos >> 32) & 0x7FFu;
    im.dsay = static_cast<std::uint32_t>(pos >> 48) & 0x7FFu;
    im.rrw = static_cast<std::uint32_t>(reg) & 0xFFFu;
    im.total = im.rrw * (static_cast<std::uint32_t>(reg >> 32) & 0xFFFu);
    im.bpp = bits_per_pixel(im.dpsm);
    im.id = ++g_image_ids ? g_image_ids : ++g_image_ids;
    im.active = im.total != 0;
}

void image_data(const std::uint8_t *data, std::size_t bytes) {
    Image &im = g_image;
    if (!im.active) return;
    if (im.pending.empty() && !im.lead_bits) {
        const std::uint64_t used = queue_upload(data, bytes, 0);
        const std::size_t whole = static_cast<std::size_t>(used / 8);
        if (im.done < im.total && whole < bytes) im.pending.assign(data + whole, data + bytes);
        im.lead_bits = static_cast<std::uint32_t>(used % 8);
        finish_image_if_done();
        return;
    }
    im.pending.insert(im.pending.end(), data, data + bytes);
}

void local_copy(const State &s) {
    flush_all();
    const std::uint64_t buf = s.bitbltbuf, pos = s.trxpos, reg = s.trxreg;
    const std::uint32_t w = static_cast<std::uint32_t>(reg) & 0xFFFu, h = static_cast<std::uint32_t>(reg >> 32) & 0xFFFu;
    if (!w || !h) return;
    mark_rendered(pages(static_cast<std::uint32_t>(buf >> 32) & 0x3FFFu, static_cast<std::uint32_t>(buf >> 48) & 0x3Fu, static_cast<std::uint32_t>(buf >> 56) & 0x3Fu,
                        static_cast<int>(pos >> 32) & 0x7FF, static_cast<int>(pos >> 48) & 0x7FF, (static_cast<int>(pos >> 32) & 0x7FF) + static_cast<int>(w) - 1,
                        (static_cast<int>(pos >> 48) & 0x7FF) + static_cast<int>(h) - 1));
    const std::uint32_t read = push_params({static_cast<std::uint32_t>(buf) & 0x3FFFu, static_cast<std::uint32_t>(buf >> 16) & 0x3Fu, static_cast<std::uint32_t>(buf >> 24) & 0x3Fu,
                                            static_cast<std::uint32_t>(pos) & 0x7FFu, static_cast<std::uint32_t>(pos >> 16) & 0x7FFu, w, h});
    const std::uint32_t write = push_params({static_cast<std::uint32_t>(buf >> 32) & 0x3FFFu, static_cast<std::uint32_t>(buf >> 48) & 0x3Fu, static_cast<std::uint32_t>(buf >> 56) & 0x3Fu,
                                             static_cast<std::uint32_t>(pos >> 32) & 0x7FFu, static_cast<std::uint32_t>(pos >> 48) & 0x7FFu, w, h,
                                             static_cast<std::uint32_t>(pos >> 59) & 3u});
    dispatch_linear(kCopyRead, w * h * g_scale * g_scale, read);
    dispatch_linear(kCopyWrite, w * h * g_scale * g_scale, write);
}

void load_clut(std::uint64_t tex0, std::uint64_t texclut) {
    flush_image();
    if (g_clut_loads + 2 >= kClutSlots) {
        emit_all();
        submit();
    }
    const std::uint32_t psm = static_cast<std::uint32_t>(tex0 >> 20) & 0x3Fu;
    const std::uint32_t cpsm = (static_cast<std::uint32_t>(tex0 >> 51) & 0xFu) == 0 ? PSMCT32 : static_cast<std::uint32_t>(tex0 >> 51) & 0xFu;
    const std::uint32_t next = (g_clut_slot + 1) % kClutSlots;
    const std::uint32_t tc = static_cast<std::uint32_t>(texclut);
    const std::uint32_t cbp = static_cast<std::uint32_t>(tex0 >> 37) & 0x3FFFu, csm = static_cast<std::uint32_t>(tex0 >> 55) & 1u;
    const std::uint32_t cbw = tc & 0x3Fu, cou = (tc >> 6) & 0x3Fu, cov = (tc >> 12) & 0x3FFu;
    PreOp op;
    op.clut = true;
    const std::uint32_t rec[10] = {g_clut_slot, next, cbp, cpsm, csm, static_cast<std::uint32_t>(tex0 >> 56) & 0x1Fu, (psm == PSMT8 || psm == PSMT8H) ? 1u : 0u, cbw, cou, cov};
    std::memcpy(op.rec, rec, sizeof rec);
    op.range = csm ? region(cbp, cbw, cpsm, static_cast<int>(cou * 16), static_cast<int>(cov), static_cast<int>(cou * 16 + 255), static_cast<int>(cov))
                   : region(cbp, 1, cpsm, 0, 0, 15, 15);
    queue_pre(op);
    g_clut_slot = next;
    ++g_clut_loads;
}

void texflush() { ++g_texflushes; }

void flush() {
    if (g_mode == Mode::off) return;
    flush_all();
    submit();
}

#ifdef PS2_SDL_GPU
void wait_idle()
{
    flush();
    if (g_device)
    {
        check_gpu(SDL_WaitForGPUIdle(g_device));
    }
}

bool download_async(std::uint8_t *memory, std::uint32_t offset, std::uint32_t bytes, std::uint32_t serial)
{
    if (!bytes || offset >= kMemorySize || bytes > kMemorySize - offset)
    {
        return false;
    }
    flush_all();
    if (g_scale != 1)
    {
        dispatch_linear(kResolve, bytes / 4, push_params({offset / 4}));
    }
    auto *cmd = acquire_readback_commands();
    start_readback(g_vram_readback, cmd, g_scale == 1 ? g_vram : g_scratch,
                   offset, bytes, memory + offset, serial);
    return true;
}

bool finish_download(std::uint32_t serial)
{
    if (!g_vram_readback.fence || g_vram_readback.serial != serial)
    {
        return false;
    }
    complete_readback(g_vram_readback);
    return true;
}

void discard_download()
{
    if (g_vram_readback.fence)
    {
        release_readback(g_vram_readback);
    }
    discard_display_readbacks();
}
#else
void wait_idle() {
    flush_all();
    submit();
    bool done = false;
    WGPUQueueWorkDoneCallbackInfo cb = WGPU_QUEUE_WORK_DONE_CALLBACK_INFO_INIT;
    cb.mode = WGPUCallbackMode_AllowProcessEvents;
    cb.callback = [](WGPUQueueWorkDoneStatus, WGPUStringView, void *flag, void *) { *static_cast<bool *>(flag) = true; };
    cb.userdata1 = &done;
    wgpuQueueOnSubmittedWorkDone(g_queue, cb);
    wait_until(done);
}

struct PendingDownload {
    WGPUBuffer buffer = nullptr;
    std::uint64_t capacity = 0;
    std::uint8_t *memory = nullptr;
    std::uint32_t offset = 0, bytes = 0, serial = 0;
    bool busy = false, ready = false;
} g_pending;

void collect_download() {
    if (!g_pending.busy || !g_pending.ready) return;
    const void *mapped = wgpuBufferGetConstMappedRange(g_pending.buffer, 0, g_pending.bytes);
    if (mapped) std::memcpy(g_pending.memory + g_pending.offset, mapped, g_pending.bytes);
    wgpuBufferUnmap(g_pending.buffer);
    g_pending.busy = g_pending.ready = false;
}

bool download_async(std::uint8_t *memory, std::uint32_t offset, std::uint32_t bytes, std::uint32_t serial) {
    collect_download();
    if (g_pending.busy) return false;
    if (g_pending.capacity < bytes) {
        if (g_pending.buffer) wgpuBufferRelease(g_pending.buffer);
        g_pending.capacity = bytes;
        g_pending.buffer = make_buffer(bytes, WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst);
    }
    flush_all();
    if (g_scale != 1) dispatch_linear(kResolve, bytes / 4, push_params({offset / 4}));
    submit();
    WGPUCommandEncoder enc = wgpuDeviceCreateCommandEncoder(g_device, nullptr);
    wgpuCommandEncoderCopyBufferToBuffer(enc, g_scale == 1 ? g_vram : g_scratch, offset, g_pending.buffer, 0, bytes);
    WGPUCommandBuffer cmd = wgpuCommandEncoderFinish(enc, nullptr);
    wgpuQueueSubmit(g_queue, 1, &cmd);
    wgpuCommandBufferRelease(cmd);
    wgpuCommandEncoderRelease(enc);
    g_pending.memory = memory;
    g_pending.offset = offset;
    g_pending.bytes = bytes;
    g_pending.serial = serial;
    g_pending.busy = true;
    WGPUBufferMapCallbackInfo cb = WGPU_BUFFER_MAP_CALLBACK_INFO_INIT;
    cb.mode = WGPUCallbackMode_AllowProcessEvents;
    cb.callback = [](WGPUMapAsyncStatus status, WGPUStringView, void *, void *) {
        if (status == WGPUMapAsyncStatus_Success) g_pending.ready = true;
        else g_pending.busy = false;
    };
    wgpuBufferMapAsync(g_pending.buffer, WGPUMapMode_Read, 0, bytes, cb);
    return true;
}

bool finish_download(std::uint32_t serial) {
    if (!g_pending.busy || g_pending.serial != serial) return false;
    while (g_pending.busy && !g_pending.ready) pump();
    const bool done = g_pending.ready;
    collect_download();
    return done;
}

#endif
void download(std::uint8_t *memory, std::uint32_t offset, std::uint32_t bytes) {
    flush_all();
#ifdef PS2_SDL_GPU
    if (!bytes)
    {
        submit();
        return;
    }
    if (g_scale != 1)
    {
        dispatch_linear(kResolve, bytes / 4, push_params({offset / 4}));
    }
    read_back(g_scale == 1 ? g_vram : g_scratch, bytes, memory + offset, offset);
#else
    if (g_scale == 1) {
        submit();
        read_back(g_vram, bytes, memory + offset, offset);
        return;
    }
    dispatch_linear(kResolve, bytes / 4, push_params({offset / 4}));
    submit();
    read_back(g_scratch, bytes, memory + offset, offset);
#endif
}

void read_state(std::vector<std::uint32_t> &vram, std::uint32_t &scale, std::vector<std::uint32_t> &clut) {
    flush_all();
#ifdef PS2_SDL_GPU
    scale = g_scale;
    vram.resize(static_cast<std::size_t>(kMemorySize / 4) * g_scale * g_scale);
    clut.resize(kClutEntries);
    read_state_buffers(vram, clut);
#else
    submit();
    scale = g_scale;
    vram.resize(static_cast<std::size_t>(kMemorySize / 4) * g_scale * g_scale);
    read_back(g_vram, vram.size() * 4, vram.data());
    clut.resize(kClutEntries);
    read_back(g_clut, kClutEntries * 4, clut.data(), static_cast<std::uint64_t>(g_clut_slot) * kClutEntries * 4);
#endif
}

void write_state(const std::vector<std::uint32_t> &vram, std::uint32_t scale, const std::vector<std::uint32_t> &clut) {
#ifdef PS2_SDL_GPU
    discard_download();
#endif
    wait_idle();
    const std::size_t words = kMemorySize / 4;
    const std::uint32_t from = scale * scale, to = g_scale * g_scale;
    std::fill(std::begin(g_rendered), std::end(g_rendered), g_texture_upscale || (from == to && to > 1));
    if (from == to && vram.size() == words * to) {
        write_buffer(g_vram, 0, vram.data(), vram.size() * 4);
    } else {
        std::vector<std::uint32_t> layers(words * to);
        for (std::size_t w = 0; w < words; ++w)
            for (std::uint32_t k = 0; k < to; ++k) layers[w * to + k] = vram[w * from];
        write_buffer(g_vram, 0, layers.data(), layers.size() * 4);
    }
    if (clut.size() >= kClutEntries) write_buffer(g_clut, static_cast<std::uint64_t>(g_clut_slot) * kClutEntries * 4, clut.data(), kClutEntries * 4);
    wait_idle();
}

void stats() {
    if (g_mode == Mode::off) return;
    std::fprintf(stderr, "[gpu] %llu submits, dispatches:", static_cast<unsigned long long>(g_submits));
    for (int i = 0; i < kPipelines; ++i) std::fprintf(stderr, " %s %llu", kEntryPoints[i], static_cast<unsigned long long>(g_dispatches[i]));
    std::fprintf(stderr, "\n");
}

#ifdef PS2_SDL_GPU
#ifdef PS2_SDL_GPU_TEST
bool test_present_mode_policy()
{
    const auto all = [](SDL_GPUPresentMode) { return true; };
    const auto immediate = [](SDL_GPUPresentMode mode) { return mode == SDL_GPU_PRESENTMODE_IMMEDIATE; };
    const auto none = [](SDL_GPUPresentMode) { return false; };
    return select_present_mode(nullptr, all) == SDL_GPU_PRESENTMODE_MAILBOX &&
           select_present_mode("auto", immediate) == SDL_GPU_PRESENTMODE_IMMEDIATE &&
           select_present_mode("auto", none) == SDL_GPU_PRESENTMODE_VSYNC &&
           select_present_mode("vsync", all) == SDL_GPU_PRESENTMODE_VSYNC &&
           select_present_mode("immediate", all) == SDL_GPU_PRESENTMODE_IMMEDIATE &&
           select_present_mode("mailbox", immediate) == SDL_GPU_PRESENTMODE_VSYNC &&
           select_present_mode("immediate", none) == SDL_GPU_PRESENTMODE_VSYNC;
}

const char *test_present_mode_name()
{
    return present_mode_name(g_present_mode);
}

void test_start_cache_near_wrap()
{
    // Start the empty ring 64 KiB from the end so a small fixture spans both sides.
    if (g_cache_ring.empty())
    {
        g_cache_head = kCacheWords - 16384;
    }
}

std::uint32_t test_cache_entries()
{
    return static_cast<std::uint32_t>(g_cache_ring.size());
}

std::uint64_t test_upload_batches()
{
    return g_upload_batches;
}

bool test_upload_staging_reuse()
{
    // Exercise repeated uploads to the same address with a snapshot between
    // them. Each snapshot must retain its own contents, even before a wait.
    constexpr Uint32 words = 64;
    std::array<Uint32, words> first{}, second{}, first_copy{}, second_copy{};
    first.fill(0x12345678u);
    second.fill(0xabcdef01u);
    const auto allocations = g_upload_allocations;
    const auto reuses = g_upload_reuses;
    s_readback first_request, second_request;

    write_buffer(g_scratch, 0, first.data(), sizeof first);
    auto *cmd = SDL_AcquireGPUCommandBuffer(g_device);
    check_gpu(cmd != nullptr);
    start_readback(first_request, cmd, g_scratch, 0, sizeof first, first_copy.data(), 0);
    write_buffer(g_scratch, 0, second.data(), sizeof second);
    cmd = SDL_AcquireGPUCommandBuffer(g_device);
    check_gpu(cmd != nullptr);
    start_readback(second_request, cmd, g_scratch, 0, sizeof second, second_copy.data(), 0);
    complete_readback(first_request);
    complete_readback(second_request);
    release_readback(first_request);
    release_readback(second_request);

    if (first_copy != first || second_copy != second ||
        g_upload_allocations != allocations || g_upload_reuses != reuses + 2)
    {
        return false;
    }

    // Force geometric growth (unless already at the limit) and then verify
    // a larger one-off upload does not replace or resize the retained buffer.
    if (g_upload_capacity < kRetainedUploadLimit)
    {
        const auto previous_capacity = g_upload_capacity;
        std::vector<Uint32> grown(previous_capacity / 4 + 1, 0x31415926u);
        write_buffer(g_scratch, 0, grown.data(), grown.size() * 4);
        Uint32 tail = 0;
        read_back(g_scratch, sizeof tail, &tail, (grown.size() - 1) * 4);
        if (tail != grown.back() || g_upload_capacity != previous_capacity * 2 ||
            g_upload_allocations != allocations + 1)
        {
            return false;
        }
    }

    const auto retained = g_upload_staging;
    const auto capacity = g_upload_capacity;
    const auto transients = g_upload_transients;
    std::vector<Uint32> large(kRetainedUploadLimit / 4 + 1, 0x76543210u);
    large.back() = 0x2468ace0u;
    write_buffer(g_scratch, 0, large.data(), large.size() * 4);
    Uint32 head = 0, tail = 0;
    read_back(g_scratch, sizeof head, &head);
    read_back(g_scratch, sizeof tail, &tail, (large.size() - 1) * 4);
    return head == large.front() && tail == large.back() &&
           g_upload_staging == retained && g_upload_capacity == capacity &&
           g_upload_transients == transients + 1;
}

std::uint64_t test_presented_frames()
{
    return g_presented_frames;
}

std::uint64_t test_backpressure_idle_fallbacks()
{
    return g_backpressure_idle_fallbacks;
}

std::size_t test_tracked_submissions()
{
    return g_submission_fences.size();
}

bool test_pre_dispatch_reordering()
{
    // Check wrap guards independently of the GPU fixture.
    PreOp upload{}, palette{};
    upload.range = {0, 8192};
    palette.clut = true;
    palette.range = {8192, 16384};
    if (!pre_can_cross(upload, palette)) return false;
    upload.x1 = 2048;
    if (pre_can_cross(upload, palette)) return false;
    upload.x1 = 0;
    upload.range = {kMemorySize - 256, kMemorySize + 7936};
    if (pre_can_cross(upload, palette)) return false;
    upload.range = {8192, 16384};
    if (pre_can_cross(upload, palette)) return false;

    const bool saved = g_reorder_pre;
    constexpr Uint32 old_color = 0x80102030u, new_color = 0x80405060u;
    std::vector<Uint32> base(kMemorySize / 4, old_color);
    std::vector<Uint32> initial_clut(kClutEntries, 0x12345678u);
    std::vector<Uint32> reference_vram, reference_clut;
    bool ok = true;
    for (unsigned enabled = 0; enabled < 2; ++enabled)
    {
        g_reorder_pre = enabled != 0;
        write_state(base, 1, initial_clut);
        const auto uploads = g_dispatches[kUpload], palettes = g_dispatches[kLoadClut];
        const auto moved = g_reordered_pre_ops;
        const auto put = [&](Uint32 bp)
        {
            State state{};
            state.bitbltbuf = (std::uint64_t(bp) << 32) | (1ull << 48);
            state.trxreg = (32ull << 32) | 64;
            std::vector<Uint32> page(64 * 32, new_color);
            image_begin(state);
            image_data(reinterpret_cast<const Uint8 *>(page.data()), page.size() * 4);
        };
        const auto load = [&](Uint32 csa)
        {
            load_clut((std::uint64_t(PSMT4) << 20) | (32ull << 37) |
                      (std::uint64_t(csa) << 56), 0);
        };
        put(0);
        load(0);
        put(64);
        load(1);
        put(96);
        // This upload changes the palette source. The following CLUT
        // load must not be moved ahead of it (nor the upload ahead of
        // earlier CLUT reads).
        put(32);
        load(2);
        std::vector<Uint32> vram, clut;
        Uint32 scale = 0;
        read_state(vram, scale, clut);
        ok = ok && scale == g_scale && g_dispatches[kUpload] - uploads == (enabled ? 2 : 3) &&
             g_dispatches[kLoadClut] - palettes == (enabled ? 2 : 3);
        if (!enabled)
        {
            reference_vram = std::move(vram);
            reference_clut = std::move(clut);
        }
        else
        {
            ok = ok && vram == reference_vram && clut == reference_clut &&
                 g_reordered_pre_ops - moved == 2;
        }
    }
    g_reorder_pre = saved;
    for (Uint32 i = 0; i < kClutEntries; ++i)
    {
        const auto expected = i < 32 ? old_color : i < 48 ? new_color : initial_clut[i];
        ok = ok && reference_clut[i] == expected;
    }
    return ok;
}

bool test_upload_group_planner()
{
    const auto baseline = [](const std::vector<PreOp> &ops, std::size_t first, std::uint64_t &checks)
    {
        const bool clut = ops[first].clut;
        std::size_t next = first + 1;
        for (; next < ops.size() && ops[next].clut == clut; ++next)
        {
            bool overlap = false;
            if (!clut)
            {
                for (std::size_t k = first; k < next && !overlap; ++k)
                {
                    ++checks;
                    overlap = uploads_overlap(ops[k], ops[next]);
                }
            }
            if (overlap) break;
        }
        return next;
    };
    const auto compare = [&](const std::vector<PreOp> &ops, std::uint64_t &old_checks, std::uint64_t &new_checks)
    {
        for (std::size_t i = 0; i < ops.size();)
        {
            const auto expected = baseline(ops, i, old_checks);
            const auto actual = pre_group_end<true>(ops, i, &new_checks);
            if (actual != expected) return false;
            i = actual;
        }
        return true;
    };

    // One image split across thousands of GIF fragments: the old path
    // compares every pair despite the same-image exemption.
    std::vector<PreOp> fragments(4096);
    for (auto &op : fragments)
    {
        op.image = 1;
        op.range = {0, 8192};
    }
    std::uint64_t old_checks = 0, new_checks = 0;
    if (!compare(fragments, old_checks, new_checks) ||
        old_checks != 4096ull * 4095 / 2 || new_checks != 0)
    {
        return false;
    }

    // Disjoint address ranges must also avoid the quadratic scan.
    for (std::size_t i = 0; i < fragments.size(); ++i)
    {
        fragments[i].image = 0;
        fragments[i].range = {i * 256, (i + 1) * 256};
    }
    if (!compare(fragments, old_checks, new_checks) || new_checks != 0)
    {
        return false;
    }

    // Differentially exercise mixed image IDs, aliased formats, rectangles,
    // CLUT boundaries and non-monotonic ranges.
    std::uint32_t random = 0x8f321b59u;
    const auto next = [&]()
    {
        random = random * 1664525u + 1013904223u;
        return random >> 8;
    };
    for (unsigned trial = 0; trial < 256; ++trial)
    {
        std::vector<PreOp> ops(128);
        for (auto &op : ops)
        {
            op.clut = next() % 13 == 0;
            op.image = next() % 7;
            const auto lo = std::uint64_t(next() % 64) * 256;
            op.range = {lo, lo + 256 * (1 + next() % 8)};
            op.rec[0] = next() % 4;
            op.rec[1] = next() % 2 + 1;
            op.rec[2] = next() % 2;
            op.x0 = next() % 64;
            op.y0 = next() % 64;
            op.x1 = op.x0 + next() % 16;
            op.y1 = op.y0 + next() % 16;
        }
        if (!compare(ops, old_checks, new_checks)) return false;
    }
    return new_checks <= old_checks;
}

bool test_decode_coalescing()
{
    // Two solid PSMCT32 pages; the third decode overlaps both previous
    // destinations and must execute in a new pass.
    constexpr Uint32 first = 0x12345678u, second = 0x89abcdefu;
    std::vector<Uint32> vram(4096u * g_scale * g_scale, first);
    std::fill(vram.begin() + vram.size() / 2, vram.end(), second);
    write_buffer(g_vram, 0, vram.data(), vram.size() * 4);

    std::array<Uint32, 2 * kSetupWords> setups{};
    for (Uint32 i = 0; i < 2; ++i)
    {
        auto *setup = setups.data() + i * kSetupWords;
        setup[2] = 1;
        setup[12] = i * 32;
        setup[13] = 1;
        setup[15] = 3 | (3 << 8);
    }

    const bool saved = g_coalesce_decodes, saved_batch = g_batch_decodes;
    std::array<Uint32, 128> reference{}, combined{}, batched{};
    bool ok = true;
    for (Uint32 enabled = 0; enabled < 2; ++enabled)
    {
        g_coalesce_decodes = enabled != 0;
        const auto passes = g_compute_passes;
        const auto merged = g_coalesced_dispatches;
        const auto offset = arena_append(setups.data(), sizeof setups);
        dispatch_linear(kDecode, 64, push_params({offset, 0, 64}));
        dispatch_linear(kDecode, 64, push_params({offset, 64, 64}));
        dispatch_linear(kDecode, 64, push_params({offset + kSetupWords, 32, 64}));
        submit();
        auto &result = enabled ? combined : reference;
        read_back(g_decoded, sizeof result, result.data());
        ok = ok && g_compute_passes - passes == (enabled ? 2 : 3) &&
             g_coalesced_dispatches - merged == enabled;
    }
    // Exercise the production batching path with an overlapping third job.
    // It must retain the original order and emit two physical dispatches.
    g_batch_decodes = true;
    g_coalesce_decodes = false;
    const auto passes = g_compute_passes, jobs = g_batched_decode_jobs;
    const auto dispatches = g_dispatches[kDecode];
    const auto offset = arena_append(setups.data(), sizeof setups);
    queue_texture_decodes({{0, 0, 64}, {0, 64, 64}, {1, 32, 64}}, offset);
    submit();
    read_back(g_decoded, sizeof batched, batched.data());
    ok = ok && g_compute_passes - passes == 2 && g_batched_decode_jobs - jobs == 1 &&
         g_dispatches[kDecode] - dispatches == 2;
    g_coalesce_decodes = saved;
    g_batch_decodes = saved_batch;

    for (Uint32 i = 0; i < reference.size(); ++i)
    {
        const Uint32 expected = i >= 32 && i < 96 ? second : first;
        ok = ok && reference[i] == expected && combined[i] == expected && batched[i] == expected;
    }
    return ok;
}

bool test_scale2x_decode()
{
    constexpr Uint32 size = 8, doubled = size * 2;
    constexpr Uint32 dark = 0x80102030u, light = 0x80e0d0c0u;
    std::array<Uint32, size * size> source{};
    for (Uint32 y = 0; y < size; ++y)
    {
        for (Uint32 x = 0; x < size; ++x)
        {
            source[y * size + x] = x >= y ? light : dark;
        }
    }
    const Uint32 samples = g_scale * g_scale;
    std::vector<Uint32> vram(2048u * samples, dark);
    for (Uint32 y = 0; y < size; ++y)
    {
        for (Uint32 x = 0; x < size; ++x)
        {
            const auto word = address32(0, 1, x, y) / 4;
            for (Uint32 k = 0; k < samples; ++k)
            {
                vram[word * samples + k] = source[y * size + x];
            }
        }
    }
    write_buffer(g_vram, 0, vram.data(), vram.size() * 4);
    std::array<Uint32, kSetupWords> setup{};
    setup[2] = setup[13] = 1;
    setup[15] = 3 | (3 << 8);
    setup[7] = (1u << 24) | (1u << 26); // Clamp at the texture boundary.
    setup[24] = kUpscaledDecode;
    const bool saved_upscale = g_texture_upscale, saved_coalesce = g_coalesce_decodes;
    g_texture_upscale = g_coalesce_decodes = true;
    const auto passes = g_compute_passes;
    const auto merged = g_coalesced_dispatches;
    const auto offset = arena_append(setup.data(), sizeof setup);
    dispatch_linear(kDecode, size * size, push_params({offset, 0, size * size}));
    dispatch_linear(kDecode, size * size, push_params({offset, doubled * doubled, size * size}));
    submit();
    std::array<Uint32, 2 * doubled * doubled> actual{};
    read_back(g_decoded, sizeof actual, actual.data());
    const bool separate = g_compute_passes - passes == 2 && g_coalesced_dispatches == merged;
    const bool saved_batch = g_batch_decodes;
    g_batch_decodes = true;
    const auto batch_passes = g_compute_passes, batch_jobs = g_batched_decode_jobs;
    const auto batch_dispatches = g_dispatches[kDecode];
    const auto batch_offset = arena_append(setup.data(), sizeof setup);
    queue_texture_decodes({{0, 0, size * size}, {0, doubled * doubled, size * size}}, batch_offset);
    submit();
    std::array<Uint32, 2 * doubled * doubled> batched{};
    read_back(g_decoded, sizeof batched, batched.data());
    const bool batch_ok = actual == batched && g_compute_passes - batch_passes == 1 &&
                          g_batched_decode_jobs - batch_jobs == 1 &&
                          g_dispatches[kDecode] - batch_dispatches == 1;
    g_batch_decodes = saved_batch;
    g_texture_upscale = saved_upscale;
    g_coalesce_decodes = saved_coalesce;
    const auto pixel = [&](int x, int y)
    {
        return source[std::clamp(y, 0, int(size) - 1) * size + std::clamp(x, 0, int(size) - 1)];
    };
    bool changed = false, ok = separate && batch_ok;
    for (int y = 0; y < int(size); ++y)
    {
        for (int x = 0; x < int(size); ++x)
        {
            const auto e = pixel(x, y), n = pixel(x, y - 1), w = pixel(x - 1, y);
            const auto r = pixel(x + 1, y), s = pixel(x, y + 1);
            const bool edge = n != s && w != r;
            const Uint32 expected[] = {edge && w == n ? w : e, edge && n == r ? r : e,
                                      edge && w == s ? w : e, edge && s == r ? r : e};
            for (Uint32 k = 0; k < 4; ++k)
            {
                const auto at = (y * 2 + k / 2) * doubled + x * 2 + k % 2;
                changed |= expected[k] != e;
                ok = ok && actual[at] == expected[k] && actual[at + doubled * doubled] == expected[k];
            }
        }
    }
    return ok && changed;
}

bool test_fused_readbacks()
{
    constexpr Uint32 base_color = 0x80102030u, uploaded_color = 0x80405060u;
    std::vector<Uint32> base(kMemorySize / 4, base_color);
    std::vector<Uint32> clut(kClutEntries);
    for (Uint32 i = 0; i < clut.size(); ++i)
    {
        clut[i] = 0x80000000u | i;
    }
    write_state(base, 1, clut);

    State state{};
    state.bitbltbuf = 1ull << 48;
    state.trxreg = (32ull << 32) | 64;
    std::vector<Uint32> page(64 * 32, uploaded_color);
    image_begin(state);
    image_data(reinterpret_cast<const Uint8 *>(page.data()), page.size() * 4);

    const auto submissions = g_readback_submits;
    const auto fused = g_fused_readbacks;
    std::vector<Uint32> snapshot, snapshot_clut;
    Uint32 scale = 0;
    read_state(snapshot, scale, snapshot_clut);
    const auto page_words = page.size() * g_scale * g_scale;
    if (scale != g_scale || snapshot.size() != base.size() * scale * scale ||
        snapshot_clut != clut || g_readback_submits != submissions + 1 ||
        g_fused_readbacks != fused + 1 ||
        !std::all_of(snapshot.begin(), snapshot.begin() + page_words,
                     [=](Uint32 word) { return word == uploaded_color; }) ||
        !std::all_of(snapshot.begin() + page_words, snapshot.end(),
                     [=](Uint32 word) { return word == base_color; }))
    {
        return false;
    }

    std::fill(page.begin(), page.end(), base_color);
    image_begin(state);
    image_data(reinterpret_cast<const Uint8 *>(page.data()), page.size() * 4);
    std::array<Uint32, 66> partial{};
    partial.fill(0xfeedfaceu);
    download(reinterpret_cast<Uint8 *>(partial.data()), 4, 256);
    if (partial.front() != 0xfeedfaceu || partial.back() != 0xfeedfaceu ||
        !std::all_of(partial.begin() + 1, partial.end() - 1,
                     [=](Uint32 word) { return word == base_color; }) ||
        g_readback_submits != submissions + 2 || g_fused_readbacks != fused + 2)
    {
        return false;
    }

    std::vector<Uint32> pixels;
    Uint32 width = 0, height = 0;
    return display({0, 1, 0, 0, 0, 16, 12, false}, pixels, width, height) &&
           width == 16 * scale && height == 12 * scale &&
           std::all_of(pixels.begin(), pixels.end(),
                       [=](Uint32 word) { return word == (base_color | 0xff000000u); }) &&
           g_readback_submits == submissions + 3 && g_fused_readbacks == fused + 3;
}

bool test_uniform_batch_payloads()
{
    // Distinct parameters cross the initial 4 KiB packing capacity, and a
    // second command buffer starts from offset zero without stale payloads.
    constexpr Uint32 records = 257;
    const Uint32 samples = g_scale * g_scale;
    std::vector<Uint32> vram(2048u * samples);
    for (Uint32 x = 0; x < 64; ++x)
    {
        const auto word = address32(0, 1, x, 0) / 4;
        for (Uint32 k = 0; k < samples; ++k)
        {
            vram[word * samples + k] = 0x80000000u | (x + 1);
        }
    }
    write_buffer(g_vram, 0, vram.data(), vram.size() * 4);
    std::vector<Uint32> actual(records * samples);
    for (Uint32 round = 0; round < 2; ++round)
    {
        for (Uint32 i = 0; i < records; ++i)
        {
            const auto x = (i * 7 + round * 13) & 63u;
            const auto param = push_params({0, 1, 0, x, 0, 1, 1, 0, i * samples});
            g_commands.push_back({kDisplay, 1, 1, param});
        }
        // The readback is encoded after all queued display work, so it
        // observes every record and the final submit's uniform lifetime.
        read_back(g_scratch, static_cast<Uint32>(actual.size() * 4), actual.data());
        for (Uint32 i = 0; i < records; ++i)
        {
            const auto expected = 0xff000000u | (((i * 7 + round * 13) & 63u) + 1);
            for (Uint32 k = 0; k < samples; ++k)
            {
                if (actual[i * samples + k] != expected) return false;
            }
        }
    }
    return true;
}

bool test_compact_uniforms_and_data_growth()
{
    static_assert(sizeof(g_param_records[0]) == 48);
    if (next_data_capacity(0, 4) != kInitialDataSize ||
        next_data_capacity(kInitialDataSize, kInitialDataSize + 4) != 2 * kInitialDataSize ||
        next_data_capacity(kGeometricDataLimit, kGeometricDataLimit + 4) != kGeometricDataLimit + 4 ||
        next_data_capacity(kInitialDataSize, 4) != kInitialDataSize)
    {
        return false;
    }

    // Capture the end of two successively larger arena uploads. A display
    // dispatch is fused with each readback, using the compact uniform record.
    const Uint32 initial = g_data_size;
    if (initial >= kGeometricDataLimit)
    {
        return false;
    }
    const auto growths = g_data_growths;
    const auto uniforms = g_uniform_bytes;
    for (Uint32 i = 1; i <= 2; ++i)
    {
        const Uint32 bytes = initial + i * 4;
        const Uint32 words = bytes / 4;
        const Uint32 marker = 0x12345670u + i;
        auto *data = g_arena.grow(words);
        std::fill_n(data, words, marker);
        const auto param = push_params({0, 1, 0, 0, 0, 1, 1, 0, 16});
        g_commands.push_back({kDisplay, 1, 1, param});

        // Ensure capacity before taking the buffer handle, since encode_compute
        // can otherwise replace it. The second upload must reuse that handle.
        ensure_data_capacity(bytes);
        auto *buffer = g_data;
        Uint32 tail = 0;
        read_back(buffer, sizeof tail, &tail, bytes - sizeof tail);
        if (tail != marker || g_data != buffer || g_data_size != initial * 2 ||
            g_data_growths != growths + 1 || g_uniform_bytes != uniforms + i * 48)
        {
            return false;
        }
    }
    return true;
}

// A 64-pixel RGBA row meets WebGPU's 256-byte texture-copy alignment.
bool test_blit(const DisplaySource &src, Uint32 height, std::vector<Uint32> &pixels)
{
    SDL_GPUTextureCreateInfo info{};
    info.type = SDL_GPU_TEXTURETYPE_2D;
    info.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    info.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET;
    info.width = 64;
    info.height = height;
    info.layer_count_or_depth = 1;
    info.num_levels = 1;
    auto *texture = SDL_CreateGPUTexture(g_device, &info);
    auto *pipeline = create_blit_pipeline(info.format);
    SDL_GPUTransferBufferCreateInfo staging{};
    staging.usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD;
    staging.size = 256 * height;
    auto *buffer = SDL_CreateGPUTransferBuffer(g_device, &staging);
    check_gpu(texture && pipeline && buffer);
    auto *cmd = SDL_AcquireGPUCommandBuffer(g_device);
    check_gpu(cmd != nullptr);
    encode_blit(cmd, pipeline, texture, info.width, height, src, false);
    auto *copy = SDL_BeginGPUCopyPass(cmd);
    check_gpu(copy != nullptr);
    SDL_GPUTextureRegion region{};
    region.texture = texture;
    region.w = info.width;
    region.h = height;
    region.d = 1;
    SDL_GPUTextureTransferInfo dst{buffer, 0, info.width, height};
    SDL_DownloadFromGPUTexture(copy, &region, &dst);
    SDL_EndGPUCopyPass(copy);
    auto *fence = SDL_SubmitGPUCommandBufferAndAcquireFence(cmd);
    check_gpu(fence && SDL_WaitForGPUFences(g_device, true, &fence, 1));
    SDL_ReleaseGPUFence(g_device, fence);
    const auto *data = static_cast<const Uint32 *>(SDL_MapGPUTransferBuffer(g_device, buffer, false));
    if (data)
    {
        pixels.assign(data, data + info.width * height);
        SDL_UnmapGPUTransferBuffer(g_device, buffer);
    }
    SDL_ReleaseGPUTransferBuffer(g_device, buffer);
    SDL_ReleaseGPUGraphicsPipeline(g_device, pipeline);
    SDL_ReleaseGPUTexture(g_device, texture);
    return data != nullptr;
}
#endif

bool attach_sdl_window(SDL_Window *window)
{
    if (g_mode != Mode::primary || !window || g_window)
    {
        return false;
    }
    if (!claim_window(window))
    {
        std::fprintf(stderr, "[gpu] SDL swapchain unavailable: %s, using readback\n", SDL_GetError());
        return false;
    }
    return true;
}

// SDL manages pixel-size changes and the platform-specific surface.
bool attach_surface(const SurfaceTarget &) { return false; }
void resize_surface(std::uint32_t, std::uint32_t) {}
bool has_surface() { return g_window != nullptr; }
bool present(const DisplaySource &src)
{
    g_shown = src;
    return g_window && present_sdl(src, false);
}
bool present_again()
{
    return g_window && g_shown.width && present_sdl(g_shown, true);
}
double busy_ms() { return 0; }
double host_api_ms()
{
    if (!g_device || !g_host_profile)
    {
        return -1.0;
    }
    return (g_upload_time.elapsed_ns + g_readback_time.elapsed_ns +
            g_acquire_time.elapsed_ns + g_present_time.elapsed_ns) / 1e6;
}

std::uint64_t backpressure_waits()
{
    return g_backpressure_waits;
}

bool display_async(const DisplaySource &src, std::vector<std::uint32_t> &rgba, std::uint32_t &width, std::uint32_t &height)
{
    s_display_readback *newest = nullptr;
    for (auto &slot : g_display_readbacks)
    {
        if (slot.request.fence && SDL_QueryGPUFence(g_device, slot.request.fence) &&
            (!newest || slot.order > newest->order))
        {
            newest = &slot;
        }
    }

    if (newest)
    {
        const Uint64 order = newest->order;
        width = newest->width;
        height = newest->height;
        rgba.resize(static_cast<std::size_t>(width) * height);
        newest->request.destination = rgba.data();
        consume_readback(newest->request, host_start());

        // Do not present older snapshots after publishing a newer one.
        // Retain completed staging buffers for reuse; retire unfinished ones.
        for (auto &slot : g_display_readbacks)
        {
            if (slot.request.fence && slot.order <= order)
            {
                if (SDL_QueryGPUFence(g_device, slot.request.fence))
                {
                    SDL_ReleaseGPUFence(g_device, slot.request.fence);
                    slot.request.fence = nullptr;
                }
                else
                {
                    release_readback(slot.request);
                }
            }
        }
    }

    const Uint64 words = static_cast<Uint64>(src.width) * src.height * g_scale * g_scale;
    if (words && words <= static_cast<Uint64>(g_copy_words) + 2ull * g_field_words)
    {
        for (auto &slot : g_display_readbacks)
        {
            if (!slot.request.fence)
            {
                flush_all();
                const auto param = push_params({src.fbp, src.fbw, src.psm, src.dbx, src.dby,
                                                src.width, src.height, src.halved ? 1u : 0u});
                g_commands.push_back({kDisplay, (src.width * g_scale + 7) / 8,
                                       (src.height * g_scale + 7) / 8, param});
                auto *cmd = acquire_readback_commands();
                slot.width = src.width * g_scale;
                slot.height = src.height * g_scale;
                slot.order = ++g_display_order;
                start_readback(slot.request, cmd, g_scratch, 0, static_cast<Uint32>(words * 4), nullptr, 0);
                break;
            }
        }
    }

    return newest != nullptr;
}
#else
void configure_surface() {
    WGPUSurfaceConfiguration config = WGPU_SURFACE_CONFIGURATION_INIT;
    config.device = g_device;
    config.format = g_surface_format;
    config.usage = WGPUTextureUsage_RenderAttachment;
    config.width = std::max(g_surface_width, 1u);
    config.height = std::max(g_surface_height, 1u);
    config.presentMode = g_present_mode;
    config.alphaMode = WGPUCompositeAlphaMode_Auto;
    wgpuSurfaceConfigure(g_surface, &config);
}

bool attach_surface(const SurfaceTarget &target) {
    if (g_mode != Mode::primary || !g_device) return false;
    WGPUSurfaceDescriptor sd = WGPU_SURFACE_DESCRIPTOR_INIT;
#ifdef __EMSCRIPTEN__
    WGPUEmscriptenSurfaceSourceCanvasHTMLSelector canvas = WGPU_EMSCRIPTEN_SURFACE_SOURCE_CANVAS_HTML_SELECTOR_INIT;
    canvas.selector = view(target.selector ? target.selector : "#canvas");
    sd.nextInChain = &canvas.chain;
#else
    WGPUSurfaceSourceXlibWindow xlib = WGPU_SURFACE_SOURCE_XLIB_WINDOW_INIT;
    WGPUSurfaceSourceWaylandSurface wayland = WGPU_SURFACE_SOURCE_WAYLAND_SURFACE_INIT;
    WGPUSurfaceSourceMetalLayer metal = WGPU_SURFACE_SOURCE_METAL_LAYER_INIT;
#ifdef _WIN32
    WGPUSurfaceSourceWindowsHWND win32 = WGPU_SURFACE_SOURCE_WINDOWS_HWND_INIT;
#endif
    if (target.kind == SurfaceTarget::Metal) {
        metal.layer = target.surface;
        sd.nextInChain = &metal.chain;
    } else if (target.kind == SurfaceTarget::X11) {
        xlib.display = target.display;
        xlib.window = target.window;
        sd.nextInChain = &xlib.chain;
    } else if (target.kind == SurfaceTarget::Wayland) {
        wayland.display = target.display;
        wayland.surface = target.surface;
        sd.nextInChain = &wayland.chain;
#ifdef _WIN32
    } else if (target.kind == SurfaceTarget::Win32) {
        win32.hinstance = target.display;
        win32.hwnd = reinterpret_cast<HWND>(target.window);
        sd.nextInChain = &win32.chain;
#endif
    } else {
        return false;
    }
#endif
    g_surface = wgpuInstanceCreateSurface(g_instance, &sd);
    if (!g_surface) return false;
    WGPUSurfaceCapabilities caps = WGPU_SURFACE_CAPABILITIES_INIT;
    if (wgpuSurfaceGetCapabilities(g_surface, g_adapter, &caps) != WGPUStatus_Success || !caps.formatCount) {
        wgpuSurfaceRelease(g_surface);
        g_surface = nullptr;
        return false;
    }
    g_surface_format = caps.formats[0];
    for (std::size_t i = 0; i < caps.formatCount; ++i)
        if (caps.formats[i] == WGPUTextureFormat_BGRA8Unorm || caps.formats[i] == WGPUTextureFormat_RGBA8Unorm) {
            g_surface_format = caps.formats[i];
            break;
        }
    g_present_mode = WGPUPresentMode_Fifo;
    for (const WGPUPresentMode wanted : {WGPUPresentMode_Immediate, WGPUPresentMode_Mailbox})
        for (std::size_t i = 0; i < caps.presentModeCount; ++i)
            if (caps.presentModes[i] == wanted) g_present_mode = wanted;
    wgpuSurfaceCapabilitiesFreeMembers(caps);
    g_surface_width = target.width;
    g_surface_height = target.height;
    configure_surface();

    WGPUShaderSourceWGSL source = WGPU_SHADER_SOURCE_WGSL_INIT;
    source.code = view(kBlitShader);
    WGPUShaderModuleDescriptor md = WGPU_SHADER_MODULE_DESCRIPTOR_INIT;
    md.nextInChain = &source.chain;
    WGPUShaderModule module = wgpuDeviceCreateShaderModule(g_device, &md);
    WGPUBindGroupLayoutEntry le[2] = {WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT, WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT};
    le[0].binding = 0;
    le[0].visibility = WGPUShaderStage_Fragment;
    le[0].buffer.type = WGPUBufferBindingType_ReadOnlyStorage;
    le[1].binding = 1;
    le[1].visibility = WGPUShaderStage_Fragment;
    le[1].buffer.type = WGPUBufferBindingType_Uniform;
    WGPUBindGroupLayoutDescriptor ld = WGPU_BIND_GROUP_LAYOUT_DESCRIPTOR_INIT;
    ld.entryCount = 2;
    ld.entries = le;
    WGPUBindGroupLayout layout = wgpuDeviceCreateBindGroupLayout(g_device, &ld);
    WGPUPipelineLayoutDescriptor pld = WGPU_PIPELINE_LAYOUT_DESCRIPTOR_INIT;
    pld.bindGroupLayoutCount = 1;
    pld.bindGroupLayouts = &layout;
    WGPUPipelineLayout pipeline_layout = wgpuDeviceCreatePipelineLayout(g_device, &pld);
    WGPUColorTargetState color = WGPU_COLOR_TARGET_STATE_INIT;
    color.format = g_surface_format;
    WGPUFragmentState fragment = WGPU_FRAGMENT_STATE_INIT;
    fragment.module = module;
    fragment.entryPoint = view("fs");
    fragment.targetCount = 1;
    fragment.targets = &color;
    WGPURenderPipelineDescriptor rd = WGPU_RENDER_PIPELINE_DESCRIPTOR_INIT;
    rd.layout = pipeline_layout;
    rd.vertex.module = module;
    rd.vertex.entryPoint = view("vs");
    rd.fragment = &fragment;
    g_blit = wgpuDeviceCreateRenderPipeline(g_device, &rd);
    wgpuShaderModuleRelease(module);
    wgpuPipelineLayoutRelease(pipeline_layout);
    g_blit_params = make_buffer(sizeof(BlitParams), WGPUBufferUsage_Uniform | WGPUBufferUsage_CopyDst);
    WGPUBindGroupEntry be[2] = {WGPU_BIND_GROUP_ENTRY_INIT, WGPU_BIND_GROUP_ENTRY_INIT};
    be[0].binding = 0;
    be[0].buffer = g_scratch;
    be[0].size = WGPU_WHOLE_SIZE;
    be[1].binding = 1;
    be[1].buffer = g_blit_params;
    be[1].size = sizeof(BlitParams);
    WGPUBindGroupDescriptor bd = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
    bd.layout = layout;
    bd.entryCount = 2;
    bd.entries = be;
    g_blit_group = wgpuDeviceCreateBindGroup(g_device, &bd);
    wgpuBindGroupLayoutRelease(layout);
    return g_blit != nullptr;
}

void resize_surface(std::uint32_t width, std::uint32_t height) {
    if (!g_surface || (width == g_surface_width && height == g_surface_height)) return;
    g_surface_width = width;
    g_surface_height = height;
    configure_surface();
}

bool has_surface() { return g_surface != nullptr; }

bool present_surface(const DisplaySource &src, bool again) {
    if (!g_surface) return false;
    queue_display(src, g_surface_width, g_surface_height, again);
    wgpuQueueWriteBuffer(g_queue, g_blit_params, 0, &g_blit_values, blit_bytes());
    WGPUSurfaceTexture st = WGPU_SURFACE_TEXTURE_INIT;
    wgpuSurfaceGetCurrentTexture(g_surface, &st);
    if (st.status != WGPUSurfaceGetCurrentTextureStatus_SuccessOptimal && st.status != WGPUSurfaceGetCurrentTextureStatus_SuccessSuboptimal) {
        if (st.texture) wgpuTextureRelease(st.texture);
        submit();
        configure_surface();
        return true;
    }
    WGPUTextureView target = wgpuTextureCreateView(st.texture, nullptr);
    submit(target);
#ifndef __EMSCRIPTEN__
    wgpuSurfacePresent(g_surface);
#endif
    wgpuTextureViewRelease(target);
    wgpuTextureRelease(st.texture);
    return true;
}

bool present(const DisplaySource &src) {
    g_shown = src;
    return present_surface(src, false);
}

bool present_again() { return g_shown.width && present_surface(g_shown, true); }

double busy_ms() {
    if (!g_measured) return 0.0;
    return static_cast<double>(g_measured_ns) / static_cast<double>(g_measured) * static_cast<double>(g_total_passes) / 1e6;
}

struct Copy {
    WGPUBuffer buffer = nullptr;
    std::uint64_t size = 0, order = 0;
    std::uint32_t width = 0, height = 0;
    bool busy = false, ready = false;
};
Copy g_copies[3];
std::uint64_t g_copy_order = 0;

bool display_async(const DisplaySource &src, std::vector<std::uint32_t> &rgba, std::uint32_t &width, std::uint32_t &height) {
#ifdef __EMSCRIPTEN__
    wgpuInstanceProcessEvents(g_instance);
#else
    wgpuDevicePoll(g_device, false, nullptr);
#endif
    Copy *newest = nullptr;
    for (Copy &c : g_copies)
        if (c.ready && (!newest || c.order > newest->order)) newest = &c;
    if (newest) {
        const std::uint64_t bytes = static_cast<std::uint64_t>(newest->width) * newest->height * 4;
        const void *mapped = wgpuBufferGetConstMappedRange(newest->buffer, 0, bytes);
        if (mapped) {
            rgba.resize(static_cast<std::size_t>(newest->width) * newest->height);
            std::memcpy(rgba.data(), mapped, bytes);
            width = newest->width;
            height = newest->height;
        }
        for (Copy &c : g_copies)
            if (c.ready && c.order <= newest->order) {
                wgpuBufferUnmap(c.buffer);
                c.ready = c.busy = false;
            }
        if (!mapped) newest = nullptr;
    }
    Copy *slot = nullptr;
    for (Copy &c : g_copies)
        if (!c.busy) slot = &c;
    if (slot) {
        const std::uint64_t bytes = static_cast<std::uint64_t>(src.width) * src.height * g_scale * g_scale * 4;
        if (slot->size < bytes) {
            if (slot->buffer) wgpuBufferRelease(slot->buffer);
            slot->size = bytes;
            slot->buffer = make_buffer(bytes, WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst);
        }
        flush_all();
        const std::uint32_t param = push_params({src.fbp, src.fbw, src.psm, src.dbx, src.dby, src.width, src.height, src.halved ? 1u : 0u});
        g_commands.push_back({kDisplay, (src.width * g_scale + 7) / 8, (src.height * g_scale + 7) / 8, param});
        submit();
        WGPUCommandEncoder enc = wgpuDeviceCreateCommandEncoder(g_device, nullptr);
        wgpuCommandEncoderCopyBufferToBuffer(enc, g_scratch, 0, slot->buffer, 0, bytes);
        WGPUCommandBuffer cmd = wgpuCommandEncoderFinish(enc, nullptr);
        wgpuQueueSubmit(g_queue, 1, &cmd);
        wgpuCommandBufferRelease(cmd);
        wgpuCommandEncoderRelease(enc);
        slot->busy = true;
        slot->order = ++g_copy_order;
        slot->width = src.width * g_scale;
        slot->height = src.height * g_scale;
        WGPUBufferMapCallbackInfo cb = WGPU_BUFFER_MAP_CALLBACK_INFO_INIT;
        cb.mode = WGPUCallbackMode_AllowProcessEvents;
        cb.callback = [](WGPUMapAsyncStatus status, WGPUStringView, void *copy, void *) {
            Copy &c = *static_cast<Copy *>(copy);
            if (status == WGPUMapAsyncStatus_Success) c.ready = true;
            else c.busy = false;
        };
        cb.userdata1 = slot;
        wgpuBufferMapAsync(slot->buffer, WGPUMapMode_Read, 0, bytes, cb);
    }
    return newest != nullptr;
}

#endif
bool display(const DisplaySource &src, std::vector<std::uint32_t> &rgba, std::uint32_t &width, std::uint32_t &height) {
    flush_all();
    const std::uint32_t param = push_params({src.fbp, src.fbw, src.psm, src.dbx, src.dby, src.width, src.height, src.halved ? 1u : 0u});
    g_commands.push_back({kDisplay, (src.width * g_scale + 7) / 8, (src.height * g_scale + 7) / 8, param});
#ifndef PS2_SDL_GPU
    submit();
#endif
    width = src.width * g_scale;
    height = src.height * g_scale;
    rgba.resize(static_cast<std::size_t>(width) * height);
    read_back(g_scratch, rgba.size() * 4, rgba.data());
    return true;
}

bool capture(std::vector<std::uint32_t> &rgba, std::uint32_t &width, std::uint32_t &height) {
    if (!g_shown.width) return false;
    if (!g_have_previous) return display(g_shown, rgba, width, height);
    width = g_blit_values.width;
    height = g_blit_values.height;
    rgba.resize(static_cast<std::size_t>(width) * height);
    const std::uint32_t bytes = width * height * 4;
    read_back(g_scratch, bytes, rgba.data(), g_blit_values.current * 4);
    if (!g_blit_values.blend) return true;
    std::vector<std::uint32_t> previous(rgba.size());
    read_back(g_scratch, bytes, previous.data(), g_blit_values.previous * 4);
    for (std::size_t i = 0; i < rgba.size(); ++i) rgba[i] = (rgba[i] & previous[i]) + (((rgba[i] ^ previous[i]) & 0xFEFEFEFEu) >> 1);
    return true;
}

}
