#include <atomic>
#include <switch.h>
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <pthread.h>
#include <SDL3/SDL.h>
#include <dolphin/gx.h>


namespace {
struct SwitchCoreTrampArg { void* (*fn)(void*); void* arg; int core; };
std::atomic<int> g_nx_core_rr{0};
} // namespace
extern "C" int switch_anchor_threads_pinned() { return g_nx_core_rr.load(std::memory_order_relaxed); }
extern "C" void* switch_core_trampoline(void* raw) {
    auto* a = static_cast<SwitchCoreTrampArg*>(raw);
    auto fn = a->fn;
    auto arg = a->arg;
    const int core = a->core;
    delete a;
    svcSetThreadCoreMask(CUR_THREAD_HANDLE, core, (1u << core));
    return fn(arg);
}

extern "C" {
int __real_pthread_create(pthread_t* t, const pthread_attr_t* a, void* (*fn)(void*), void* arg);
int __wrap_pthread_create(pthread_t* t, const pthread_attr_t* a, void* (*fn)(void*), void* arg) {
    const int core = 1 + (g_nx_core_rr.fetch_add(1, std::memory_order_relaxed) & 1);
    auto* wrap = new SwitchCoreTrampArg{fn, arg, core};
    if (a != nullptr) {
        int rc = __real_pthread_create(t, a, switch_core_trampoline, wrap);
        if (rc != 0) delete wrap;
        return rc;
    }
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 2 * 1024 * 1024);
    int rc = __real_pthread_create(t, &attr, switch_core_trampoline, wrap);
    pthread_attr_destroy(&attr);
    if (rc != 0) delete wrap;
    return rc;
}
const char* SDL_GetScancodeName(SDL_Scancode) { return ""; }
bool SDL_SetCurrentThreadPriority(SDL_ThreadPriority) { return true; }
SDL_Window* SDL_GetWindowFromEvent(const SDL_Event*) { return nullptr; }
bool SDL_RenamePath(const char* o, const char* n) { return o && n && std::rename(o, n) == 0; }
// HMMMGC_FIX_ABXY_ZLZR: match sdl3_shim_gamepad.c (SOUTH=A, EAST=B, WEST=X, NORTH=Y on Switch)
SDL_GamepadButtonLabel SDL_GetGamepadButtonLabelForType(SDL_GamepadType, SDL_GamepadButton button) {
    switch (button) {
    case SDL_GAMEPAD_BUTTON_SOUTH: return SDL_GAMEPAD_BUTTON_LABEL_A;
    case SDL_GAMEPAD_BUTTON_EAST: return SDL_GAMEPAD_BUTTON_LABEL_B;
    case SDL_GAMEPAD_BUTTON_WEST: return SDL_GAMEPAD_BUTTON_LABEL_X;
    case SDL_GAMEPAD_BUTTON_NORTH: return SDL_GAMEPAD_BUTTON_LABEL_Y;
    default: return SDL_GAMEPAD_BUTTON_LABEL_UNKNOWN;
    }
}
bool SDL_SetError(const char*, ...) { return false; }
Uint32 SDL_rand_bits(void) { return static_cast<Uint32>(std::rand()); }
bool SDL_ReadU8(SDL_IOStream* s, Uint8* v) { return s && v && SDL_ReadIO(s, v, 1) == 1; }
bool SDL_ReadU16LE(SDL_IOStream* s, Uint16* v) { Uint8 b[2]; if (!s || !v || SDL_ReadIO(s, b, 2) != 2) return false; *v = b[0] | (b[1] << 8); return true; }
bool SDL_WriteU16LE(SDL_IOStream* d, Uint16 v) { Uint8 b[2] = {Uint8(v & 0xFF), Uint8(v >> 8)}; return d && SDL_WriteIO(d, b, 2) == 2; }
void PADRestoreDefaultKeyBindings(uint32_t) {}
void PADSetDefaultKeyBindings(uint32_t, const void*) {}
void GXSetMisc(GXMiscToken, u32) {}
}
struct ImGui_ImplWGPU_InitInfo; struct ImDrawData; struct WGPURenderPassEncoderImpl;
enum ImGui_ImplSDL3_GamepadMode : int;
bool ImGui_ImplWGPU_Init(ImGui_ImplWGPU_InitInfo*) { return true; }
void ImGui_ImplWGPU_Shutdown() {}
void ImGui_ImplWGPU_NewFrame() {}
bool ImGui_ImplWGPU_CreateDeviceObjects() { return true; }
void ImGui_ImplWGPU_RenderDrawData(ImDrawData*, WGPURenderPassEncoderImpl*) {}
void ImGui_ImplSDL3_SetGamepadMode(ImGui_ImplSDL3_GamepadMode, SDL_Gamepad**, int) {}


extern "C" void cos_switch_thread_role(int) {}
extern "C" void cos_switch_flush_logs(void) { std::fflush(stdout); std::fflush(stdout); }
void JKRPcBeginHostAlloc() {}

extern "C" int pc_aniso_get(void) { return 1; }
extern "C" float pc_dynres_last_3d_scale(void) { return 1.0f; }

// HMMMGC_PERF_NATIVE_SDK_WRAPS: native ARM64 implementations for hot GameCube SDK math/matrix/memmove
#include <cmath>
#include <cstring>
#include "guest_abi/cpu_context.h"

extern "C" uint8_t* g_hmmmgc_sw_mem1;

namespace {
inline uint8_t* sw_wrap_mem1(uint32_t addr, uint32_t len) {
    const uint32_t off = addr ^ 0x80000000u;
    if ((off & 0xFE000000u) == 0u && len <= (0x02000000u - off)) [[likely]] {
        return g_hmmmgc_sw_mem1 + off;
    }
    return nullptr;
}
inline float sw_load_f32(const uint8_t* p) {
    uint32_t u = 0;
    std::memcpy(&u, p, 4);
    u = __builtin_bswap32(u);
    float f = 0.0f;
    std::memcpy(&f, &u, 4);
    return f;
}
inline void sw_store_f32(uint8_t* p, float f) {
    uint32_t u = 0;
    std::memcpy(&u, &f, 4);
    u = __builtin_bswap32(u);
    std::memcpy(p, &u, 4);
}
inline void sw_load_mtx34(const uint8_t* p, float m[12]) {
    for (int i = 0; i < 12; ++i) m[i] = sw_load_f32(p + i * 4);
}
} // namespace

extern "C" {
void __wrap_func_801A757C(CpuContext* ctx) { ctx->fpr[1].d = std::sin(ctx->fpr[1].d); }
void __wrap_func_801A7654(CpuContext* ctx) { ctx->fpr[1].d = std::tan(ctx->fpr[1].d); }
void __wrap_func_801A6C90(CpuContext* ctx) { ctx->fpr[1].d = std::atan(ctx->fpr[1].d); }
void __wrap_func_801A4330(CpuContext* ctx) { ctx->fpr[1].d = std::acos(ctx->fpr[1].d); }
void __wrap_func_801A776C(CpuContext* ctx) { ctx->fpr[1].d = std::sqrt(ctx->fpr[1].d); }
void __real_func_8017580C(CpuContext* ctx);
void __wrap_func_8017580C(CpuContext* ctx) {
    const uint8_t* mp = sw_wrap_mem1(ctx->gpr[3], 48);
    const uint8_t* sp = sw_wrap_mem1(ctx->gpr[4], 12);
    uint8_t* dp = sw_wrap_mem1(ctx->gpr[5], 12);
    if (!mp || !sp || !dp) [[unlikely]] { __real_func_8017580C(ctx); return; }
    float m[12]; sw_load_mtx34(mp, m);
    const float sx = sw_load_f32(sp), sy = sw_load_f32(sp + 4), sz = sw_load_f32(sp + 8);
    sw_store_f32(dp,     m[0]*sx + m[1]*sy + m[2]*sz + m[3]);
    sw_store_f32(dp + 4, m[4]*sx + m[5]*sy + m[6]*sz + m[7]);
    sw_store_f32(dp + 8, m[8]*sx + m[9]*sy + m[10]*sz + m[11]);
}
void __real_func_801758EC(CpuContext* ctx);
void __wrap_func_801758EC(CpuContext* ctx) {
    const uint8_t* mp = sw_wrap_mem1(ctx->gpr[3], 48);
    const uint8_t* sp = sw_wrap_mem1(ctx->gpr[4], 12);
    uint8_t* dp = sw_wrap_mem1(ctx->gpr[5], 12);
    if (!mp || !sp || !dp) [[unlikely]] { __real_func_801758EC(ctx); return; }
    float m[12]; sw_load_mtx34(mp, m);
    const float sx = sw_load_f32(sp), sy = sw_load_f32(sp + 4), sz = sw_load_f32(sp + 8);
    sw_store_f32(dp,     m[0]*sx + m[1]*sy + m[2]*sz);
    sw_store_f32(dp + 4, m[4]*sx + m[5]*sy + m[6]*sz);
    sw_store_f32(dp + 8, m[8]*sx + m[9]*sy + m[10]*sz);
}
void __real_func_80175860(CpuContext* ctx);
void __wrap_func_80175860(CpuContext* ctx) {
    const uint32_t n = ctx->gpr[6];
    if (n == 0) return;
    if (n > 0x00100000u) [[unlikely]] { __real_func_80175860(ctx); return; }
    const uint32_t bytes = n * 12u;
    const uint8_t* mp = sw_wrap_mem1(ctx->gpr[3], 48);
    const uint8_t* sp = sw_wrap_mem1(ctx->gpr[4], bytes);
    uint8_t* dp = sw_wrap_mem1(ctx->gpr[5], bytes);
    if (!mp || !sp || !dp) [[unlikely]] { __real_func_80175860(ctx); return; }
    float m[12]; sw_load_mtx34(mp, m);
    for (uint32_t i = 0; i < n; ++i, sp += 12, dp += 12) {
        const float sx = sw_load_f32(sp), sy = sw_load_f32(sp + 4), sz = sw_load_f32(sp + 8);
        sw_store_f32(dp,     m[0]*sx + m[1]*sy + m[2]*sz + m[3]);
        sw_store_f32(dp + 4, m[4]*sx + m[5]*sy + m[6]*sz + m[7]);
        sw_store_f32(dp + 8, m[8]*sx + m[9]*sy + m[10]*sz + m[11]);
    }
}
void __real_func_80175940(CpuContext* ctx);
void __wrap_func_80175940(CpuContext* ctx) {
    const uint32_t n = ctx->gpr[6];
    if (n == 0) return;
    if (n > 0x00100000u) [[unlikely]] { __real_func_80175940(ctx); return; }
    const uint32_t bytes = n * 12u;
    const uint8_t* mp = sw_wrap_mem1(ctx->gpr[3], 48);
    const uint8_t* sp = sw_wrap_mem1(ctx->gpr[4], bytes);
    uint8_t* dp = sw_wrap_mem1(ctx->gpr[5], bytes);
    if (!mp || !sp || !dp) [[unlikely]] { __real_func_80175940(ctx); return; }
    float m[12]; sw_load_mtx34(mp, m);
    for (uint32_t i = 0; i < n; ++i, sp += 12, dp += 12) {
        const float sx = sw_load_f32(sp), sy = sw_load_f32(sp + 4), sz = sw_load_f32(sp + 8);
        sw_store_f32(dp,     m[0]*sx + m[1]*sy + m[2]*sz);
        sw_store_f32(dp + 4, m[4]*sx + m[5]*sy + m[6]*sz);
        sw_store_f32(dp + 8, m[8]*sx + m[9]*sy + m[10]*sz);
    }
}
void __real_func_801A17FC(CpuContext* ctx);
void __wrap_func_801A17FC(CpuContext* ctx) {
    const uint32_t n = ctx->gpr[5];
    if (n == 0) return;
    uint8_t* dp = sw_wrap_mem1(ctx->gpr[3], n);
    const uint8_t* sp = sw_wrap_mem1(ctx->gpr[4], n);
    if (dp && sp) [[likely]] { std::memmove(dp, sp, n); return; }
    __real_func_801A17FC(ctx);
}
} // extern "C"

// HMMMGC_PERF_NATIVE_SDK_WRAPS_V2: cos, atan2, pow, fmod, ceil, floor, strlen, strcpy, memcmp
extern "C" {
void __wrap_func_801A7014(CpuContext* ctx) { ctx->fpr[1].d = std::cos(ctx->fpr[1].d); }
void __wrap_func_801A774C(CpuContext* ctx) { ctx->fpr[1].d = std::pow(ctx->fpr[1].d, ctx->fpr[2].d); }
void __wrap_func_801A4EC4(CpuContext* ctx) { ctx->fpr[1].d = std::pow(ctx->fpr[1].d, ctx->fpr[2].d); }
void __wrap_func_801A47FC(CpuContext* ctx) { ctx->fpr[1].d = std::fmod(ctx->fpr[1].d, ctx->fpr[2].d); }
void __wrap_func_801A6EA8(CpuContext* ctx) { ctx->fpr[1].d = std::ceil(ctx->fpr[1].d); }
void __wrap_func_801A70E8(CpuContext* ctx) { ctx->fpr[1].d = std::floor(ctx->fpr[1].d); }
void __wrap_func_801A76EC(CpuContext* ctx) { ctx->fpr[1].d = std::atan2(ctx->fpr[1].d, ctx->fpr[2].d); }
void __wrap_func_801A456C(CpuContext* ctx) { ctx->fpr[1].d = std::atan2(ctx->fpr[1].d, ctx->fpr[2].d); }
void __real_func_801A41BC(CpuContext* ctx);
void __wrap_func_801A41BC(CpuContext* ctx) {
    const uint32_t off = ctx->gpr[3] ^ 0x80000000u;
    if ((off & 0xFE000000u) == 0u) [[likely]] {
        const char* s = reinterpret_cast<const char*>(g_hmmmgc_sw_mem1 + off);
        ctx->gpr[3] = static_cast<uint32_t>(std::strlen(s));
        return;
    }
    __real_func_801A41BC(ctx);
}
void __real_func_801A4104(CpuContext* ctx);
void __wrap_func_801A4104(CpuContext* ctx) {
    const uint32_t doff = ctx->gpr[3] ^ 0x80000000u;
    const uint32_t soff = ctx->gpr[4] ^ 0x80000000u;
    if (((doff | soff) & 0xFE000000u) == 0u) [[likely]] {
        std::strcpy(reinterpret_cast<char*>(g_hmmmgc_sw_mem1 + doff),
                    reinterpret_cast<const char*>(g_hmmmgc_sw_mem1 + soff));
        return;
    }
    __real_func_801A4104(ctx);
}
void __real_func_801A1758(CpuContext* ctx);
void __wrap_func_801A1758(CpuContext* ctx) {
    const uint32_t n = ctx->gpr[5];
    if (n == 0) { ctx->gpr[3] = 0; return; }
    const uint8_t* p1 = sw_wrap_mem1(ctx->gpr[3], n);
    const uint8_t* p2 = sw_wrap_mem1(ctx->gpr[4], n);
    if (p1 && p2) [[likely]] {
        const int r = std::memcmp(p1, p2, n);
        ctx->gpr[3] = (r < 0) ? 0xFFFFFFFFu : (r > 0 ? 1u : 0u);
        return;
    }
    __real_func_801A1758(ctx);
}
} // extern "C"

// HMMMGC_XPROF1_CORE2_SAMPLER: extra SDK wraps + zero-overhead Core-2 LR & phase profiler
extern "C" {
void __real_func_801A3F6C(CpuContext* ctx);
void __wrap_func_801A3F6C(CpuContext* ctx) {
    const uint32_t o1 = ctx->gpr[3] ^ 0x80000000u;
    const uint32_t o2 = ctx->gpr[4] ^ 0x80000000u;
    if (((o1 | o2) & 0xFE000000u) == 0u) [[likely]] {
        const int r = std::strcmp(reinterpret_cast<const char*>(g_hmmmgc_sw_mem1 + o1),
                                  reinterpret_cast<const char*>(g_hmmmgc_sw_mem1 + o2));
        ctx->gpr[3] = (r < 0) ? 0xFFFFFFFFu : (r > 0 ? 1u : 0u);
        return;
    }
    __real_func_801A3F6C(ctx);
}
void __wrap_func_801A72BC(CpuContext* ctx) { ctx->fpr[1].d = std::ldexp(ctx->fpr[1].d, static_cast<int32_t>(ctx->gpr[3])); }
void __real_func_801A7230(CpuContext* ctx);
void __wrap_func_801A7230(CpuContext* ctx) {
    uint8_t* ep = sw_wrap_mem1(ctx->gpr[3], 4);
    if (!ep) [[unlikely]] { __real_func_801A7230(ctx); return; }
    int e = 0;
    ctx->fpr[1].d = std::frexp(ctx->fpr[1].d, &e);
    const uint32_t be = __builtin_bswap32(static_cast<uint32_t>(e));
    std::memcpy(ep, &be, 4);
}
void __real_func_801A7480(CpuContext* ctx);
void __wrap_func_801A7480(CpuContext* ctx) {
    uint8_t* ip = sw_wrap_mem1(ctx->gpr[3], 8);
    if (!ip) [[unlikely]] { __real_func_801A7480(ctx); return; }
    double iv = 0.0;
    ctx->fpr[1].d = std::modf(ctx->fpr[1].d, &iv);
    uint64_t u = 0;
    std::memcpy(&u, &iv, 8);
    u = __builtin_bswap64(u);
    std::memcpy(ip, &u, 8);
}

std::atomic<uint32_t> g_hmmmgc_xprof_phase{0};
} // extern "C"

namespace {
constexpr uint32_t XPROF_PHASES = 8;
constexpr uint32_t XPROF_SLOTS = 4096;
struct XProfEntry { uint32_t lr; uint32_t count; };
std::atomic<const CpuContext*> g_xprof_cpu{nullptr};
std::atomic_flag g_xprof_lock = ATOMIC_FLAG_INIT;
uint32_t g_xprof_phase_hits[XPROF_PHASES]{};
XProfEntry g_xprof_lr_tab[XPROF_SLOTS]{};
uint32_t g_xprof_total = 0;
Thread g_xprof_thread{};
std::atomic<bool> g_xprof_running{false};

void xprof_record_lr(uint32_t lr) {
    if (lr == 0) return;
    uint32_t idx = ((lr >> 2) * 2654435761u) & (XPROF_SLOTS - 1u);
    for (uint32_t probe = 0; probe < 32; ++probe) {
        XProfEntry& e = g_xprof_lr_tab[(idx + probe) & (XPROF_SLOTS - 1u)];
        if (e.lr == lr) { ++e.count; return; }
        if (e.lr == 0) { e.lr = lr; e.count = 1; return; }
    }
}

void xprof_worker_fn(void*) {
    while (g_xprof_running.load(std::memory_order_relaxed)) {
        svcSleepThread(1000000ULL);  // 1 ms
        const CpuContext* cpu = g_xprof_cpu.load(std::memory_order_acquire);
        if (!cpu) continue;
        const uint32_t ph = g_hmmmgc_xprof_phase.load(std::memory_order_relaxed);
        const uint32_t lr = __atomic_load_n(&cpu->lr, __ATOMIC_RELAXED);
        if (!g_xprof_lock.test_and_set(std::memory_order_acquire)) {
            ++g_xprof_total;
            g_xprof_phase_hits[ph < XPROF_PHASES ? ph : 0u]++;
            if (ph == 0u || ph == 7u) xprof_record_lr(lr);
            g_xprof_lock.clear(std::memory_order_release);
        }
    }
}
} // namespace

extern "C" void hmmmgc_xprof_register_cpu(const void* cpu) {
    if (g_xprof_cpu.load(std::memory_order_relaxed) != nullptr) return;
    g_xprof_cpu.store(static_cast<const CpuContext*>(cpu), std::memory_order_release);
    if (!g_xprof_running.exchange(true, std::memory_order_acq_rel)) {
        if (R_SUCCEEDED(threadCreate(&g_xprof_thread, xprof_worker_fn, nullptr, nullptr, 64 * 1024, 0x3B, 2))) {
            threadStart(&g_xprof_thread);
        } else {
            g_xprof_running.store(false, std::memory_order_relaxed);
        }
    }
}

extern "C" void hmmmgc_xprof_dump(uint32_t frame) {
    if (!g_xprof_running.load(std::memory_order_relaxed)) return;
    uint32_t total = 0;
    uint32_t ph[XPROF_PHASES]{};
    XProfEntry top[12]{};
    while (g_xprof_lock.test_and_set(std::memory_order_acquire)) {}
    total = g_xprof_total;
    g_xprof_total = 0;
    for (uint32_t i = 0; i < XPROF_PHASES; ++i) { ph[i] = g_xprof_phase_hits[i]; g_xprof_phase_hits[i] = 0; }
    for (uint32_t i = 0; i < XPROF_SLOTS; ++i) {
        const XProfEntry e = g_xprof_lr_tab[i];
        g_xprof_lr_tab[i] = {0, 0};
        if (e.count == 0) continue;
        if (e.count > top[11].count) {
            int pos = 11;
            while (pos > 0 && e.count > top[pos - 1].count) { top[pos] = top[pos - 1]; --pos; }
            top[pos] = e;
        }
    }
    g_xprof_lock.clear(std::memory_order_release);
    if (total == 0) return;
    const double inv = 100.0 / static_cast<double>(total);
    std::fprintf(stderr,
        "[info] xprof: f=%u n=%u | ppc=%.1f%% dl=%.1f%% dd=%.1f%% cd=%.1f%% ct=%.1f%% end=%.1f%% post=%.1f%% irq=%.1f%% | topLR:",
        frame, total,
        ph[0]*inv, ph[1]*inv, ph[2]*inv, ph[3]*inv, ph[4]*inv, ph[5]*inv, ph[6]*inv, ph[7]*inv);
    for (int i = 0; i < 12 && top[i].count > 0; ++i) {
        std::fprintf(stderr, " %08X:%.1f%%", top[i].lr, top[i].count * inv);
    }
    std::fprintf(stderr, "\n");
}

// HMMMGC_SWITCH_MENU_V2: direct libnx touchscreen reader for ImGui Options Menu
extern "C" bool hmmmgc_switch_read_touch(float* out_x, float* out_y) {
    static bool s_touch_init = false;
    if (!s_touch_init) {
        hidInitializeTouchScreen();
        s_touch_init = true;
    }
    HidTouchScreenState state{};
    if (hidGetTouchScreenStates(&state, 1) > 0 && state.count > 0) {
        if (out_x) *out_x = static_cast<float>(state.touches[0].x);
        if (out_y) *out_y = static_cast<float>(state.touches[0].y);
        return true;
    }
    return false;
}
