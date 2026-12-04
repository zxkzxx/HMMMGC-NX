#include <atomic>
#include <cstring>
#include <chrono>
extern "C" std::atomic<uint32_t> g_hmmmgc_xprof_phase;
namespace { struct XProfPhaseGuard { uint32_t prev; explicit XProfPhaseGuard(uint32_t p) : prev(g_hmmmgc_xprof_phase.exchange(p, std::memory_order_relaxed)) {} ~XProfPhaseGuard() { g_hmmmgc_xprof_phase.store(prev, std::memory_order_relaxed); } }; }
// See gx_draw.h. Display list commands as YAGCD (section 5.11, "GX FIFO commands") lists
// them.

#include "graphics/gx_draw.h"

#include "graphics/aurora_host.h"
#include "graphics/vertex_layout.h"
#include "hardware/hardware_registers.h"
#include <cstdlib>
#include "guest_memory.h"
#include "runtime_log.h"

#include <dolphin/gx.h>

#include <algorithm>
#include <unordered_map>
#include <utility>
#include <vector>

// Hands a whole primitive (a draw command and its vertices, big-endian as the GPU reads
// them) to aurora's command FIFO. Defined in aurora (lib/dolphin/gx/GXVert.cpp) without
// being in its public headers, as WiiCompiled uses it.
namespace aurora::gx::fifo {
bool submit_raw_draw(GXPrimitive primitive, GXVtxFmt vertex_format, const uint8_t* vertices, uint16_t vertex_count,
                     uint32_t vertex_bytes);
namespace detail {
extern bool sInDisplayList;
extern uint8_t* sDlBuffer;
extern uint32_t sDlSize;
extern uint32_t sDlWritePos;
}  // namespace detail
}

namespace gx_draw {
namespace {

// Commands of a display list (the first byte of each one).
constexpr uint8_t COMMAND_NOP = 0x00;
constexpr uint8_t COMMAND_LOAD_CP_REGISTER = 0x08;   // + register (1 byte) + value (4)
constexpr uint8_t COMMAND_LOAD_XF_REGISTERS = 0x10;  // + (count - 1) and address (4) + count values (4 each)
constexpr uint8_t COMMAND_LOAD_INDEXED_A = 0x20;     // + index, length and address (4): position matrices
constexpr uint8_t COMMAND_LOAD_INDEXED_D = 0x38;     // ... normal matrices, texture matrices, lights
constexpr uint8_t COMMAND_CALL_DISPLAY_LIST = 0x40;  // + address (4) + size (4)
constexpr uint8_t COMMAND_INVALIDATE_VERTEX_CACHE = 0x48;
constexpr uint8_t COMMAND_LOAD_BP_REGISTER = 0x61;  // + register and value (4)
constexpr uint8_t FIRST_DRAW_COMMAND = 0x80;        // primitive in the high bits, vertex format in the low 3
constexpr uint8_t LAST_DRAW_COMMAND = 0xBF;
constexpr uint8_t VERTEX_FORMAT_MASK = 0x07;
constexpr uint8_t PRIMITIVE_MASK = 0xF8;

// aurora takes array strides of one byte.
constexpr uint32_t LARGEST_ARRAY_STRIDE = 0xFF;

// A primitive whose vertices are still arriving.
struct OpenPrimitive {
    bool open = false;
    uint32_t primitive = 0;
    uint32_t vertex_format = 0;
    uint32_t vertex_count = 0;
    uint32_t expected_bytes = 0;
    uint8_t* vbuf = nullptr;
    uint32_t vsize = 0;
    uint32_t vcap = 0;
    void ensure_cap(uint32_t need) {
        if (need <= vcap) [[likely]] return;
        uint32_t nc = vcap ? (vcap * 2u) : 8192u;
        while (nc < need) nc *= 2u;
        uint8_t* p = static_cast<uint8_t*>(std::realloc(vbuf, nc));
        if (p) { vbuf = p; vcap = nc; }
    }
    inline void append_raw(const void* src, uint32_t n) {
        if (vsize + n > vcap) [[unlikely]] ensure_cap(vsize + n);
        std::memcpy(vbuf + vsize, src, n);
        vsize += n;
    }
};
OpenPrimitive g_primitive;
static double g_prof_gx_ms = 0.0;
static uint32_t g_prof_gx_calls = 0;
static uint32_t g_prof_dl_hits = 0;
static uint32_t g_prof_dl_misses = 0;
static uint32_t g_prof_dl_miss_qsig = 0;
static uint32_t g_prof_dl_miss_new = 0;
static uint32_t g_prof_prim_calls = 0;
struct ScopedGxTimer {
    std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
    ~ScopedGxTimer() {
        g_prof_gx_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        ++g_prof_gx_calls;
    }
};

// A primitive inside a display list that aurora recorded, kept to find the arrays that
// its indices use each time the list runs.
struct RecordedPrimitive {
    uint32_t vertex_format = 0;
    uint32_t vertex_count = 0;
    uint32_t offset = 0;
    uint32_t byte_size = 0;
};

// The display list being recorded (between GXBeginDisplayList and GXEndDisplayList).
struct Recording {
    bool active = false;
    uint32_t guest_address = 0;
    uint32_t prim_dl_start = 0;
    std::vector<RecordedPrimitive> primitives;
};
Recording g_recording;

// A display list that aurora recorded, with what its bytes were when the recording ended.
// The game frees lists and reuses their memory (for a model loaded after a cutscene, say),
// so a list is only taken for the recorded one while its bytes are still the same.
struct RecordedList {
    uint32_t size = 0;
    uint64_t fingerprint = 0;
    std::vector<RecordedPrimitive> primitives;
};

// Every display list that aurora recorded, by the guest address of the list. A list that
// is not here (or no longer matches) comes from the game's files.
std::unordered_map<uint32_t, RecordedList> g_recorded_display_lists;

// FNV-1a: enough to tell whether the bytes of a list changed.
uint64_t fingerprint(const uint8_t* bytes, uint32_t size) {
    uint64_t hash = 0xCBF29CE484222325ull;
    for (uint32_t i = 0; i < size; ++i) {
        hash = (hash ^ bytes[i]) * 0x100000001B3ull;
    }
    return hash;
}

uint32_t read_big_endian16(const uint8_t* bytes) { return (uint32_t{bytes[0]} << 8) | bytes[1]; }

uint32_t read_big_endian32(const uint8_t* bytes) {
    return (uint32_t{bytes[0]} << 24) | (uint32_t{bytes[1]} << 16) | (uint32_t{bytes[2]} << 8) | bytes[3];
}

// How far into each array the draws read: the end of the last element they use.
using ArraySpans = std::array<uint32_t, vertex_layout::ARRAY_COUNT>;

void add_vertex_spans(uint32_t vertex_format, const vertex_layout::HighestIndices& highest, ArraySpans& spans) {
    for (uint32_t attribute = 0; attribute < vertex_layout::ARRAY_COUNT; ++attribute) {
        if (highest[attribute] < 0) {
            continue;
        }
        const uint32_t end = static_cast<uint32_t>(highest[attribute]) * vertex_layout::array_stride(attribute) +
                             vertex_layout::array_element_size(vertex_format, attribute);
        spans[attribute] = std::max(spans[attribute], end);
    }
}

struct PublishedArray {
    uint32_t address = 0;
    uint32_t size = 0;
    uint32_t stride = 0;
};
std::array<PublishedArray, vertex_layout::ARRAY_COUNT> g_published_arrays{};

inline uint32_t compute_used_mask(const ArraySpans& spans) {
    uint32_t mask = 0;
    for (uint32_t a = 0; a < vertex_layout::ARRAY_COUNT; ++a) {
        if (spans[a] != 0) mask |= (1u << a);
    }
    return mask;
}

void publish_arrays_masked(const ArraySpans& spans, uint32_t mask) {
    while (mask != 0) {
        const uint32_t attribute = static_cast<uint32_t>(__builtin_ctz(mask));
        mask &= (mask - 1u);
        const uint32_t need = spans[attribute];
        const uint32_t address = vertex_layout::array_address(attribute);
        const uint32_t stride = vertex_layout::array_stride(attribute);
        PublishedArray& prev = g_published_arrays[attribute];
        if (prev.address == address && prev.stride == stride && prev.size >= need && prev.size != 0) {
            continue;
        }
        const uint8_t* data = guest_memory::host_pointer(address, need);
        if (data == nullptr || stride > LARGEST_ARRAY_STRIDE) [[unlikely]] {
            runtime_log::warning("gx", "array %u at 0x%08X (stride %u, %u bytes) cannot be given to aurora", attribute,
                                 address, stride, need);
            continue;
        }
        prev = {address, need, stride};
        GXSetArray(static_cast<GXAttr>(attribute), data, need, static_cast<u8>(stride), false);
    }
}

void publish_arrays(const ArraySpans& spans) {
    publish_arrays_masked(spans, compute_used_mask(spans));
}

// Walks a display list from the game's files for the arrays its draws and its indexed
// matrix loads read. Returns false when a command is not understood.
bool find_display_list_spans(const uint8_t* list, uint32_t size, ArraySpans& spans) {
    uint32_t offset = 0;
    while (offset < size) {
        const uint8_t command = list[offset++];
        if (command == COMMAND_NOP || command == COMMAND_INVALIDATE_VERTEX_CACHE) {
            continue;
        }
        if (command >= FIRST_DRAW_COMMAND && command <= LAST_DRAW_COMMAND) {
            if (offset + 2 > size) {
                return false;
            }
            const uint32_t vertex_format = command & VERTEX_FORMAT_MASK;
            const uint32_t vertex_count = read_big_endian16(list + offset);
            const uint32_t bytes = vertex_count * vertex_layout::vertex_size(vertex_format);
            offset += 2;
            if (offset + bytes > size) {
                return false;
            }
            if (vertex_layout::has_indexed_attributes()) {
                vertex_layout::HighestIndices highest;
                highest.fill(-1);
                vertex_layout::find_highest_indices(vertex_format, list + offset, vertex_count, highest);
                add_vertex_spans(vertex_format, highest, spans);
            }
            offset += bytes;
            continue;
        }
        switch (command & PRIMITIVE_MASK) {
            case COMMAND_LOAD_CP_REGISTER:
                offset += 5;
                continue;
            case COMMAND_LOAD_XF_REGISTERS: {
                if (offset + 4 > size) {
                    return false;
                }
                const uint32_t count = (read_big_endian32(list + offset) >> 16) + 1;
                offset += 4 + 4 * count;
                continue;
            }
            case COMMAND_CALL_DISPLAY_LIST:
                offset += 8;
                continue;
            default:
                break;
        }
        if (command >= COMMAND_LOAD_INDEXED_A && command <= COMMAND_LOAD_INDEXED_D && (command & 0x07) == 0) {
            if (offset + 4 > size) {
                return false;
            }
            // index (16 bits), length - 1 in words (4 bits), XF address (12 bits)
            const uint32_t value = read_big_endian32(list + offset);
            const uint32_t index = value >> 16;
            const uint32_t length = (((value >> 12) & 0x0Fu) + 1u) * 4u;
            const uint32_t array = vertex_layout::POSITION_MATRIX_ARRAY + (command - COMMAND_LOAD_INDEXED_A) / 8u;
            spans[array] = std::max(spans[array], index * vertex_layout::array_stride(array) + length);
            offset += 4;
            continue;
        }
        if (command == COMMAND_LOAD_BP_REGISTER) {
            offset += 4;
            continue;
        }
        runtime_log::warning("gx", "display list command 0x%02X at offset %u is not understood", command, offset - 1);
        return false;
    }
    return true;
}

// The arrays that the primitives of a recorded display list read, in the vertex layout
// that the list runs with. A primitive whose vertices do not fit that layout is left out
// (aurora reports the list as it reads it).
void add_recorded_spans(const uint8_t* list, uint32_t list_size, const std::vector<RecordedPrimitive>& primitives, ArraySpans& spans) {
    if (!vertex_layout::has_indexed_attributes()) return;
    for (const RecordedPrimitive& primitive : primitives) {
        if (primitive.offset > list_size || primitive.byte_size > list_size - primitive.offset) {
            continue;
        }
        const uint32_t bytes = primitive.vertex_count * vertex_layout::vertex_size(primitive.vertex_format);
        if (bytes != primitive.byte_size) {
            continue;
        }
        vertex_layout::HighestIndices highest;
        highest.fill(-1);
        vertex_layout::find_highest_indices(primitive.vertex_format, list + primitive.offset, primitive.vertex_count,
                                            highest);
        add_vertex_spans(primitive.vertex_format, highest, spans);
    }
}

// Hands bytes that are not vertices of a primitive drawn right away to aurora's command
// FIFO (or to the display list it is recording), as they are.
void write_commands(const uint8_t* bytes, size_t size) {
    for (size_t i = 0; i < size; ++i) {
        GXCmd1u8(bytes[i]);
    }
}


/* HMMMGC_DL_SPAN_CACHE2 */
struct CachedDlSpan {
    uint32_t guest_address = 0;
    uint32_t size = 0;
    uint64_t layout_sig = 0;
    uint64_t quick_sig = 0;
    uint32_t used_mask = 0;
    ArraySpans spans{};
};
constexpr uint32_t DL_FAST_SLOTS = 1024;
std::array<CachedDlSpan, DL_FAST_SLOTS> g_dl_fast_cache{};
std::unordered_map<uint64_t, CachedDlSpan> g_dl_span_cache;
inline uint64_t dl_cache_key(uint32_t addr, uint32_t size, uint64_t lsig) {
    return (uint64_t{addr} * 0x9E3779B97F4A7C15ull) ^ (uint64_t{size} * 0xBF58476D1CE4E5B9ull) ^ lsig;
}
inline uint32_t dl_fast_slot(uint64_t k) {
    return static_cast<uint32_t>((k ^ (k >> 17) ^ (k >> 34)) & (DL_FAST_SLOTS - 1u));
}
inline uint64_t current_dl_layout_sig() { return vertex_layout::layout_generation(); }
inline uint64_t quick_dl_sig(const uint8_t* list, uint32_t size) {
    if (size < 8) {
        uint64_t v = size;
        for (uint32_t i = 0; i < size; ++i) v = (v << 8) ^ list[i];
        return v;
    }
    uint64_t a = 0, b = 0, c = 0;
    std::memcpy(&a, list, 8);
    std::memcpy(&b, list + (size >> 1) - 4, 8);
    std::memcpy(&c, list + size - 8, 8);
    return a ^ (b * 0x9E3779B97F4A7C15ull) ^ (c * 0xBF58476D1CE4E5B9ull) ^ size;
}

}  // namespace

void begin_primitive(uint32_t primitive, uint32_t vertex_format, uint32_t vertex_count) {
    finish_primitive();
    g_primitive.open = true;
    g_primitive.primitive = primitive;
    g_primitive.vertex_format = vertex_format & VERTEX_FORMAT_MASK;
    g_primitive.vertex_count = vertex_count;
    if (g_recording.active) {
        g_primitive.expected_bytes = 0;
        GXBegin(static_cast<GXPrimitive>(primitive), static_cast<GXVtxFmt>(g_primitive.vertex_format),
                static_cast<u16>(vertex_count));
        g_recording.prim_dl_start = aurora::gx::fifo::detail::sDlWritePos;
        return;
    }
    g_primitive.vsize = 0;
    g_primitive.expected_bytes = vertex_count * vertex_layout::vertex_size(g_primitive.vertex_format);
    g_primitive.ensure_cap(g_primitive.expected_bytes ? g_primitive.expected_bytes : 4096u);
}

void write_to_pipe(const uint8_t* bytes, uint32_t size) {
    if (g_recording.active) [[likely]] {
        uint8_t* buf = aurora::gx::fifo::detail::sDlBuffer;
        const uint32_t pos = aurora::gx::fifo::detail::sDlWritePos;
        if (buf != nullptr && size <= aurora::gx::fifo::detail::sDlSize - pos) [[likely]] {
            std::memcpy(buf + pos, bytes, size);
            aurora::gx::fifo::detail::sDlWritePos = pos + size;
        }
        return;
    }
    if (!g_primitive.open) {
        write_commands(bytes, size);
        return;
    }
    g_primitive.append_raw(bytes, size);
    if (g_primitive.expected_bytes != 0 && g_primitive.vsize >= g_primitive.expected_bytes) {
        finish_primitive();
    }
}

void finish_primitive() {
    if (!g_primitive.open) {
        return;
    }
    ++g_prof_gx_calls;
    g_primitive.open = false;
    if (g_recording.active) {
        const uint32_t end_pos = aurora::gx::fifo::detail::sDlWritePos;
        GXEnd();
        const uint32_t byte_size = (end_pos >= g_recording.prim_dl_start) ? (end_pos - g_recording.prim_dl_start) : 0u;
        g_recording.primitives.push_back(
            {g_primitive.vertex_format, g_primitive.vertex_count, g_recording.prim_dl_start, byte_size});
        return;
    }
    if (g_primitive.expected_bytes == 0 || g_primitive.vsize != g_primitive.expected_bytes) {
        runtime_log::warning("gx", "a primitive of %u vertices got %u bytes instead of %u; it is not drawn",
                             g_primitive.vertex_count, g_primitive.vsize, g_primitive.expected_bytes);
        return;
    }
    ++g_prof_prim_calls;
    if (vertex_layout::has_indexed_attributes()) {
        vertex_layout::HighestIndices highest;
        highest.fill(-1);
        vertex_layout::find_highest_indices(g_primitive.vertex_format, g_primitive.vbuf,
                                            g_primitive.vertex_count, highest);
        ArraySpans spans{};
        add_vertex_spans(g_primitive.vertex_format, highest, spans);
        publish_arrays(spans);
    }
    aurora::gx::fifo::submit_raw_draw(static_cast<GXPrimitive>(g_primitive.primitive),
                                      static_cast<GXVtxFmt>(g_primitive.vertex_format), g_primitive.vbuf,
                                      static_cast<uint16_t>(g_primitive.vertex_count), g_primitive.expected_bytes);
}

void begin_display_list(uint32_t guest_address, uint32_t size) {
    finish_primitive();
    g_recording.active = true;
    g_recording.guest_address = guest_address;
    g_recording.primitives.clear();
    GXBeginDisplayList(guest_memory::host_pointer(guest_address, size), size);
}

uint32_t end_display_list() {
    finish_primitive();
    const uint32_t size = GXEndDisplayList();
    g_recording.active = false;
    const uint8_t* list = guest_memory::host_pointer(g_recording.guest_address, size);
    if (list != nullptr) {
        if (g_recorded_display_lists.size() > 2048) g_recorded_display_lists.clear();
        RecordedList& entry = g_recorded_display_lists[g_recording.guest_address];
        entry.size = size;
        entry.fingerprint = quick_dl_sig(list, size);
        entry.primitives.assign(g_recording.primitives.begin(), g_recording.primitives.end());
    }
    g_recording.primitives.clear();
    return size;
}

void call_display_list(uint32_t guest_address, uint32_t size) {
    XProfPhaseGuard _xpg(1u);
    ++g_prof_gx_calls;
    finish_primitive();
    const uint8_t* list = guest_memory::host_pointer(guest_address, size);
    if (list == nullptr) [[unlikely]] {
        runtime_log::warning("gx", "display list at 0x%08X (%u bytes) is not in memory", guest_address, size);
        return;
    }
    const uint64_t lsig = current_dl_layout_sig();
    const uint64_t qsig = quick_dl_sig(list, size);
    const uint64_t ckey = dl_cache_key(guest_address, size, lsig);
    CachedDlSpan& fast = g_dl_fast_cache[dl_fast_slot(ckey)];
    if (fast.guest_address == guest_address && fast.size == size &&
        fast.layout_sig == lsig && fast.quick_sig == qsig) [[likely]] {
        ++g_prof_dl_hits;
        publish_arrays_masked(fast.spans, fast.used_mask);
        GXCallDisplayList(list, size);
        return;
    }
    auto itc = g_dl_span_cache.find(ckey);
    const bool key_matched = (itc != g_dl_span_cache.end() && itc->second.guest_address == guest_address &&
                              itc->second.size == size && itc->second.layout_sig == lsig);
    if (key_matched && itc->second.quick_sig == qsig) {
        ++g_prof_dl_hits;
        fast = itc->second;
        publish_arrays_masked(fast.spans, fast.used_mask);
    } else {
        ++g_prof_dl_misses;
        if (key_matched) ++g_prof_dl_miss_qsig; else ++g_prof_dl_miss_new;
        ArraySpans spans{};
        bool cacheable = true;
        if (!g_recorded_display_lists.empty()) {
            const auto recorded = g_recorded_display_lists.find(guest_address);
            if (recorded != g_recorded_display_lists.end()) {
                if (recorded->second.size != size || recorded->second.fingerprint != qsig) {
                    g_recorded_display_lists.erase(recorded);
                    cacheable = find_display_list_spans(list, size, spans);
                } else {
                    add_recorded_spans(list, size, recorded->second.primitives, spans);
                }
            } else {
                cacheable = find_display_list_spans(list, size, spans);
            }
        } else {
            cacheable = find_display_list_spans(list, size, spans);
        }
        const uint32_t mask = compute_used_mask(spans);
        if (cacheable) {
            CachedDlSpan entry{guest_address, size, lsig, qsig, mask, spans};
            if (key_matched) {
                itc->second = entry;
            } else {
                if (g_dl_span_cache.size() > 4096) g_dl_span_cache.clear();
                g_dl_span_cache.emplace(ckey, entry);
            }
            fast = entry;
        }
        publish_arrays_masked(spans, mask);
    }
    GXCallDisplayList(list, size);
}

void reset_published_arrays() { g_published_arrays.fill({}); }

double take_prof_ms(uint32_t* calls_out) {
    const double v = g_prof_gx_ms; g_prof_gx_ms = 0.0;
    if (calls_out) *calls_out = g_prof_gx_calls; g_prof_gx_calls = 0;
    return v;
}
void take_prof_breakdown(uint32_t* hits, uint32_t* misses, uint32_t* prims) {
    if (hits) *hits = g_prof_dl_hits; g_prof_dl_hits = 0;
    if (misses) *misses = g_prof_dl_misses; g_prof_dl_misses = 0;
    if (prims) *prims = g_prof_prim_calls; g_prof_prim_calls = 0;
}
extern "C" void hmmmgc_take_dl_miss_kind(uint32_t* q_out, uint32_t* n_out) {
    if (q_out) *q_out = g_prof_dl_miss_qsig;
    if (n_out) *n_out = g_prof_dl_miss_new;
    g_prof_dl_miss_qsig = 0;
    g_prof_dl_miss_new = 0;
}
}  // namespace gx_draw

// HMMMGC_PERF_DLFAST: zero-copy direct write-gather pipe entry points
extern "C" void GX_HLE_FIFO_Write8(uint8_t value) {
    if (gx_draw::g_recording.active) [[likely]] {
        uint8_t* buf = aurora::gx::fifo::detail::sDlBuffer;
        const uint32_t pos = aurora::gx::fifo::detail::sDlWritePos;
        if (buf != nullptr && pos < aurora::gx::fifo::detail::sDlSize) [[likely]] {
            buf[pos] = value;
            aurora::gx::fifo::detail::sDlWritePos = pos + 1u;
        }
        return;
    }
    if (gx_draw::g_primitive.open) [[likely]] {
        gx_draw::g_primitive.append_raw(&value, 1u);
        if (gx_draw::g_primitive.expected_bytes != 0 && gx_draw::g_primitive.vsize >= gx_draw::g_primitive.expected_bytes) {
            gx_draw::finish_primitive();
        }
        return;
    }
    if (!aurora_host::is_initialized()) [[unlikely]] { hardware_registers::write_to_gather_pipe(&value, 1u); return; }
    GXCmd1u8(value);
}

extern "C" void GX_HLE_FIFO_Write16(uint16_t value) {
    const uint16_t be = __builtin_bswap16(value);
    if (gx_draw::g_recording.active) [[likely]] {
        uint8_t* buf = aurora::gx::fifo::detail::sDlBuffer;
        const uint32_t pos = aurora::gx::fifo::detail::sDlWritePos;
        if (buf != nullptr && 2u <= aurora::gx::fifo::detail::sDlSize - pos) [[likely]] {
            std::memcpy(buf + pos, &be, 2u);
            aurora::gx::fifo::detail::sDlWritePos = pos + 2u;
        }
        return;
    }
    if (gx_draw::g_primitive.open) [[likely]] {
        gx_draw::g_primitive.append_raw(&be, 2u);
        if (gx_draw::g_primitive.expected_bytes != 0 && gx_draw::g_primitive.vsize >= gx_draw::g_primitive.expected_bytes) {
            gx_draw::finish_primitive();
        }
        return;
    }
    const uint8_t* p = reinterpret_cast<const uint8_t*>(&be);
    if (!aurora_host::is_initialized()) [[unlikely]] { hardware_registers::write_to_gather_pipe(p, 2u); return; }
    gx_draw::write_commands(p, 2u);
}

extern "C" void GX_HLE_FIFO_Write32(uint32_t value) {
    const uint32_t be = __builtin_bswap32(value);
    if (gx_draw::g_recording.active) [[likely]] {
        uint8_t* buf = aurora::gx::fifo::detail::sDlBuffer;
        const uint32_t pos = aurora::gx::fifo::detail::sDlWritePos;
        if (buf != nullptr && 4u <= aurora::gx::fifo::detail::sDlSize - pos) [[likely]] {
            std::memcpy(buf + pos, &be, 4u);
            aurora::gx::fifo::detail::sDlWritePos = pos + 4u;
        }
        return;
    }
    if (gx_draw::g_primitive.open) [[likely]] {
        gx_draw::g_primitive.append_raw(&be, 4u);
        if (gx_draw::g_primitive.expected_bytes != 0 && gx_draw::g_primitive.vsize >= gx_draw::g_primitive.expected_bytes) {
            gx_draw::finish_primitive();
        }
        return;
    }
    const uint8_t* p = reinterpret_cast<const uint8_t*>(&be);
    if (!aurora_host::is_initialized()) [[unlikely]] { hardware_registers::write_to_gather_pipe(p, 4u); return; }
    gx_draw::write_commands(p, 4u);
}

extern "C" void GX_HLE_FIFO_WriteFloat(float value) {
    uint32_t bits = 0;
    std::memcpy(&bits, &value, 4u);
    const uint32_t be = __builtin_bswap32(bits);
    if (gx_draw::g_recording.active) [[likely]] {
        uint8_t* buf = aurora::gx::fifo::detail::sDlBuffer;
        const uint32_t pos = aurora::gx::fifo::detail::sDlWritePos;
        if (buf != nullptr && 4u <= aurora::gx::fifo::detail::sDlSize - pos) [[likely]] {
            std::memcpy(buf + pos, &be, 4u);
            aurora::gx::fifo::detail::sDlWritePos = pos + 4u;
        }
        return;
    }
    if (gx_draw::g_primitive.open) [[likely]] {
        gx_draw::g_primitive.append_raw(&be, 4u);
        if (gx_draw::g_primitive.expected_bytes != 0 && gx_draw::g_primitive.vsize >= gx_draw::g_primitive.expected_bytes) {
            gx_draw::finish_primitive();
        }
        return;
    }
    const uint8_t* p = reinterpret_cast<const uint8_t*>(&be);
    if (!aurora_host::is_initialized()) [[unlikely]] { hardware_registers::write_to_gather_pipe(p, 4u); return; }
    gx_draw::write_commands(p, 4u);
}

extern "C" void GX_HLE_FIFO_WriteBurst(const uint8_t* data, uint32_t size_bytes) {
    if (gx_draw::g_recording.active) [[likely]] {
        uint8_t* buf = aurora::gx::fifo::detail::sDlBuffer;
        const uint32_t pos = aurora::gx::fifo::detail::sDlWritePos;
        if (buf != nullptr && size_bytes <= aurora::gx::fifo::detail::sDlSize - pos) [[likely]] {
            std::memcpy(buf + pos, data, size_bytes);
            aurora::gx::fifo::detail::sDlWritePos = pos + size_bytes;
        }
        return;
    }
    if (gx_draw::g_primitive.open) [[likely]] {
        gx_draw::g_primitive.append_raw(data, size_bytes);
        if (gx_draw::g_primitive.expected_bytes != 0 && gx_draw::g_primitive.vsize >= gx_draw::g_primitive.expected_bytes) {
            gx_draw::finish_primitive();
        }
        return;
    }
    if (!aurora_host::is_initialized()) [[unlikely]] { hardware_registers::write_to_gather_pipe(data, size_bytes); return; }
    gx_draw::write_commands(data, size_bytes);
}
