// Native PSMTXConcat, PSMTXConcatArray and PSMTXMultVec (RVL SDK mtx.c), the hottest leaf calls of a
// race. Each keeps the original's order of guest accesses, operations and operands, so values,
// FPCR.FZ flushing, NaNs and every register left behind are the translated body's; what it saves is
// that body's per-access address checks and its work on one pair at a time.
#include "isa/ppc_isa_context.h"
#include "memory_access.h"
#include <arm_neon.h>
#include <atomic>
#include <cstring>

extern "C" int kartpad_opt(const char*, int) __attribute__((weak));

namespace {
using MemoryInline::FlatWriteNeedsPolicy;
using Row = float32x4_t;

// A perf.cfg switch, default 1; 0 runs the translated body. Only "on" is remembered, so that the
// usual case costs one load and one branch (a function-local static costs an acquire load too).
struct Switch {
    const char* key;
    std::atomic<bool> on{false};
    bool operator()() { return on.load(std::memory_order_relaxed) || Read(); }
    [[gnu::noinline, gnu::cold]] bool Read() {
        const bool value = !kartpad_opt || kartpad_opt(key, 1) != 0;
        on.store(value, std::memory_order_relaxed);
        return value;
    }
};
constinit Switch g_concat{"native_mtx_concat"}, g_vector{"native_mtx_vec"};

// A guest store that must reach the MMIO policy path; the translated body handles it.
bool NeedsPolicy(uint32_t address, uint32_t size) {
    return FlatWriteNeedsPolicy(address | (address + size - 1));
}

Row LoadRow(const uint8_t* p) { return vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(p))); }

// The bytes a float psq_st stores: a denormal becomes a signed zero.
uint8x16_t StoreForm(Row v) {
    const uint32x4_t bits = vreinterpretq_u32_f32(v), normal = vtstq_u32(bits, vdupq_n_u32(0x7f800000u));
    return vrev32q_u8(vreinterpretq_u8_u32(vandq_u32(bits, vorrq_u32(normal, vdupq_n_u32(0x80000000u)))));
}

struct Matrix { Row r[3]; };
Matrix Load(const uint8_t* p) { return {{LoadRow(p), LoadRow(p + 16), LoadRow(p + 32)}}; }
void Store(uint8_t* p, const Matrix& m) {
    for (int i = 0; i < 3; ++i) vst1q_u8(p + 16 * i, StoreForm(m.r[i]));
}

// Four lanes as the register pairs f[n], f[n + 1] (ps0 is the high word of an FPR).
void SetPairs(CpuContext* ctx, int n, Row v) {
    vst1q_u8(reinterpret_cast<uint8_t*>(&ctx->fpr[n]), vreinterpretq_u8_f32(vrev64q_f32(v)));
}
Row Halves(float32x2_t low, float32x2_t high) { return vcombine_f32(low, high); }

// a * b, with `unit` = (0, 1) for the translation column. The single routine multiplies both lanes of
// `unit` by a[i][3], the array one multiplies them by a[i][2] and a[i][3].
template <bool Array>
Matrix Concat(const Matrix& a, const Matrix& b, float32x2_t unit) {
    Matrix out;
    for (int i = 0; i < 3; ++i) {
        const Row k = a.r[i];
        Row v = vmulq_laneq_f32(b.r[0], k, 0);
        v = vfmaq_laneq_f32(v, b.r[1], k, 1);
        v = vfmaq_laneq_f32(v, b.r[2], k, 2);
        const float32x2_t high = Array ? vfma_f32(vget_high_f32(v), unit, vget_high_f32(k))
                                       : vfma_laneq_f32(vget_high_f32(v), unit, k, 3);
        out.r[i] = Halves(vget_low_f32(v), high);
    }
    return out;
}
float32x2_t LoadUnit(const uint8_t* p) { return vreinterpret_f32_u8(vrev32_u8(vld1_u8(p))); }

void WriteWord(uint8_t* p, uint32_t v) {
    v = __builtin_bswap32(v);
    std::memcpy(p, &v, 4);
}
} // namespace

extern "C" {
void __real_func_80199D64(CpuContext*);
void __real_func_80199E30(CpuContext*);
void __real_func_8019A91C(CpuContext*);

// PSMTXConcat(a r3, b r4, ab r5)
void __wrap_func_80199D64(CpuContext* ctx) {
    constexpr uint32_t kUnit = 0x80385a08u;
    const uint32_t out = ctx->gpr[5], sp = ctx->gpr[1], frame = sp - 64;
    if (!g_concat() || NeedsPolicy(out, 48) || FlatWriteNeedsPolicy(frame)) [[unlikely]]
        return __real_func_80199D64(ctx);
    uint8_t* const ram = MKW_FLAT_GUEST_BASE;
    WriteWord(ram + frame, sp);  // stwu comes before the loads, which all come before the stores
    const Matrix a = Load(ram + ctx->gpr[3]), b = Load(ram + ctx->gpr[4]);
    const Matrix m = Concat<false>(a, b, LoadUnit(ram + kUnit));
    Store(ram + out, m);
    SetPairs(ctx, 0, Halves(vget_high_f32(m.r[2]), vget_high_f32(a.r[0])));
    SetPairs(ctx, 2, Halves(vget_low_f32(m.r[2]), vget_high_f32(a.r[1])));
    SetPairs(ctx, 4, a.r[2]);
    for (int i = 0; i < 3; ++i) SetPairs(ctx, 6 + 2 * i, b.r[i]);
    SetPairs(ctx, 12, m.r[0]);
    ctx->gpr[6] = kUnit;
}

// PSMTXConcatArray(a r3, src r4, dst r5, count r6)
void __wrap_func_80199E30(CpuContext* ctx) {
    const uint32_t src = ctx->gpr[4], dst = ctx->gpr[5], count = ctx->gpr[6], sp = ctx->gpr[1],
                   frame = sp - 96, unit = ctx->gpr[13] - 29176, bytes = count * 48, gap = dst - src;
    // The original loads matrix i + 1 between the stores of matrix i, so only the same array or a
    // separate one gives the result of whole matrices in turn. Its loop needs a count of two.
    if (!g_concat() || count < 2 || count > 4096 || (gap != 0 && (gap < bytes || 0u - gap < bytes)) ||
        NeedsPolicy(dst, bytes) || FlatWriteNeedsPolicy(frame)) [[unlikely]]
        return __real_func_80199E30(ctx);
    uint8_t* const ram = MKW_FLAT_GUEST_BASE;
    WriteWord(ram + frame, sp);
    const Matrix a = Load(ram + ctx->gpr[3]);
    const float32x2_t one = LoadUnit(ram + unit);
    Matrix b, m;
    for (uint32_t at = 0; at != bytes; at += 48) {
        b = Load(ram + src + at);
        m = Concat<true>(a, b, one);
        Store(ram + dst + at, m);
    }
    for (int i = 0; i < 3; ++i) {
        SetPairs(ctx, 2 * i, a.r[i]);
        SetPairs(ctx, 6 + 2 * i, b.r[i]);
    }
    SetPairs(ctx, 12, m.r[0]);
    ctx->gpr[0] = count - 1;
    ctx->gpr[4] = src + bytes - 48;
    ctx->gpr[5] = dst + bytes - 48;
    ctx->gpr[6] = unit;
    ctx->ctr = 0;
}

// PSMTXMultVec(m r3, src r4, dst r5)
void __wrap_func_8019A91C(CpuContext* ctx) {
    const uint32_t matrix = ctx->gpr[3], out = ctx->gpr[5];
    // The original stores dst.x before it loads the last matrix row: a dst.x inside that row (compared
    // without the bits that select a mirror of the same memory) is left to the translated body.
    if (!g_vector() || NeedsPolicy(out, 12) || ((out - matrix - 29) & 0x3fffffffu) < 19) [[unlikely]]
        return __real_func_8019A91C(ctx);
    uint8_t* const ram = MKW_FLAT_GUEST_BASE;
    const uint8_t* const vec = ram + ctx->gpr[4];
    const Matrix m = Load(ram + matrix);
    const float32x2_t xy = LoadUnit(vec);
    // psq_l with W = 1: (z, 1.0f), the 1.0f already in guest byte order.
    const float32x2_t z1 = vreinterpret_f32_u8(vrev32_u8(vreinterpret_u8_u32(
        vld1_lane_u32(reinterpret_cast<const uint32_t*>(vec + 8), vdup_n_u32(0x0000803fu), 0))));
    // Rows 0 and 1 together, row 2 on its own: (m0 * x + m2 * z, m1 * y + m3 * 1), then their sum.
    const Row low = vreinterpretq_f32_f64(vzip1q_f64(vreinterpretq_f64_f32(m.r[0]), vreinterpretq_f64_f32(m.r[1])));
    const Row high = vreinterpretq_f32_f64(vzip2q_f64(vreinterpretq_f64_f32(m.r[0]), vreinterpretq_f64_f32(m.r[1])));
    const Row p01 = vmulq_f32(low, Halves(xy, xy));
    const Row r01 = vfmaq_f32(p01, high, Halves(z1, z1));
    const float32x2_t p2 = vmul_f32(vget_low_f32(m.r[2]), xy);
    const float32x2_t r2 = vfma_f32(p2, vget_high_f32(m.r[2]), z1);
    const Row sums = vpaddq_f32(r01, Halves(r2, r2));
    const uint8x16_t stored = StoreForm(sums);
    vst1_u8(ram + out, vget_low_u8(stored));
    vst1q_lane_u32(reinterpret_cast<uint32_t*>(ram + out + 8), vreinterpretq_u32_u8(stored), 2);

    // f6 and f12 keep their old value, as a single, in ps1.
    const float old6 = static_cast<float>(ctx->fpr[6].d), old12 = static_cast<float>(ctx->fpr[12].d);
    SetPairs(ctx, 0, Halves(xy, z1));
    SetPairs(ctx, 2, m.r[2]);
    SetPairs(ctx, 4, Halves(p2, r2));
    SetPairs(ctx, 8, m.r[1]);
    SetPairs(ctx, 10, Halves(vget_high_f32(p01), vget_high_f32(r01)));
    ctx->fpr[6].paired = {old6, vgetq_lane_f32(sums, 2)};
    ctx->fpr[12].paired = {old12, vgetq_lane_f32(sums, 1)};
}
}
