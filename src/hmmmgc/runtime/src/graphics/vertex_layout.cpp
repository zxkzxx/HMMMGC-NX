// See vertex_layout.h.

#include "graphics/vertex_layout.h"

#include <algorithm>

namespace vertex_layout {
namespace {

// GXCompCnt values that change a size.
constexpr uint32_t POSITION_XY = 0;  // GX_POS_XY (GX_POS_XYZ = 1)
constexpr uint32_t NORMAL_XYZ = 0;   // GX_NRM_XYZ (GX_NRM_NBT = 1: normal, binormal and tangent at one index)
constexpr uint32_t NORMAL_NBT3 = 2;  // GX_NRM_NBT3: the three of them at three indices
constexpr uint32_t TEXTURE_S = 0;    // GX_TEX_S (GX_TEX_ST = 1)

constexpr uint32_t LAST_MATRIX_INDEX = 8;         // GX_VA_TEX7MTXIDX
constexpr uint32_t LAST_TEXTURE_COORDINATE = 20;  // GX_VA_TEX7

struct State {
    std::array<Presence, VERTEX_ATTRIBUTE_COUNT> presences{};
    std::array<std::array<AttributeFormat, VERTEX_ATTRIBUTE_COUNT>, VERTEX_FORMAT_COUNT> formats{};
    std::array<uint32_t, ARRAY_COUNT> array_addresses{};
    std::array<uint32_t, ARRAY_COUNT> array_strides{};
};
State g_state;
uint64_t g_presence_bits = 0;
uint64_t g_formats_sig = 0;
uint64_t g_strides_sig = 0;
bool g_layout_gen_valid = false;
uint64_t g_cached_layout_gen = 0;
bool g_elem_size_dirty = true;
std::array<bool, VERTEX_FORMAT_COUNT> g_vtx_size_valid{};
std::array<uint32_t, VERTEX_FORMAT_COUNT> g_cached_vtx_size{};
std::array<std::array<uint32_t, ARRAY_COUNT>, VERTEX_FORMAT_COUNT> g_cached_elem_size{};
/* HMMMGC_PERF_VTXPLAN */
struct IndexedOp {
    uint16_t offset;
    uint8_t attribute;
    uint8_t wide;
    uint8_t is_pos;
};
struct VertexScanPlan {
    uint32_t stride = 0;
    uint32_t op_count = 0;
    bool all_wide = false;
    IndexedOp ops[24]{};
};
std::array<VertexScanPlan, VERTEX_FORMAT_COUNT> g_scan_plans{};

inline uint64_t mix_fmt(uint32_t vf, uint32_t attr, const AttributeFormat& f) {
    if (f.component_count == 0 && f.component_type == 0) return 0;
    uint64_t x = (uint64_t{vf + 1u} << 48) ^ (uint64_t{attr + 1u} << 32) ^
                 (uint64_t{f.component_count} << 16) ^ uint64_t{f.component_type};
    x ^= x >> 30;
    x *= 0xBF58476D1CE4E5B9ull;
    x ^= x >> 27;
    x *= 0x94D049BB133111EBull;
    return x ^ (x >> 31);
}

inline uint64_t mix_stride(uint32_t attr, uint32_t stride) {
    uint64_t x = (uint64_t{attr + 1u} << 32) | uint64_t{stride};
    x ^= x >> 30;
    x *= 0xBF58476D1CE4E5B9ull;
    x ^= x >> 27;
    x *= 0x94D049BB133111EBull;
    return x ^ (x >> 31);
}

bool is_color(uint32_t attribute) { return attribute == COLOR0 || attribute == COLOR1; }

// GX_VA_NBT names the normal attribute.
uint32_t attribute_of(uint32_t attribute) { return attribute == NORMAL_BINORMAL_TANGENT ? NORMAL : attribute; }

// Bytes of one component (GXCompType: U8, S8, U16, S16, F32).
uint32_t component_size(uint32_t component_type) {
    static constexpr uint32_t SIZES[] = {1, 1, 2, 2, 4};
    return component_type < std::size(SIZES) ? SIZES[component_type] : 4;
}

// Bytes of one color (GXCompType for colors: RGB565, RGB8, RGBX8, RGBA4, RGBA6, RGBA8).
uint32_t color_size(uint32_t color_type) {
    static constexpr uint32_t SIZES[] = {2, 3, 4, 2, 3, 4};
    return color_type < std::size(SIZES) ? SIZES[color_type] : 4;
}

// Components of one value of an attribute as it is stored, directly or in its array.
uint32_t component_count(uint32_t attribute, const AttributeFormat& format) {
    if (attribute == POSITION) {
        return format.component_count == POSITION_XY ? 2 : 3;
    }
    if (attribute == NORMAL) {
        return format.component_count == NORMAL_XYZ ? 3 : 9;
    }
    return format.component_count == TEXTURE_S ? 1 : 2;  // texture coordinates
}

// Bytes of an attribute written directly in a vertex.
uint32_t direct_size(uint32_t attribute, const AttributeFormat& format) {
    if (attribute <= LAST_MATRIX_INDEX) {
        return 1;
    }
    if (is_color(attribute)) {
        return color_size(format.component_type);
    }
    return component_count(attribute, format) * component_size(format.component_type);
}

// How many indices a vertex holds for an indexed attribute: three for a normal with its
// binormal and tangent at separate indices, one otherwise.
uint32_t index_count(uint32_t attribute, const AttributeFormat& format) {
    return attribute == NORMAL && format.component_count == NORMAL_NBT3 ? 3 : 1;
}

uint32_t read_big_endian16(const uint8_t* bytes) { return (uint32_t{bytes[0]} << 8) | bytes[1]; }

void refresh_elem_size_cache() {
    for (uint32_t vf = 0; vf < VERTEX_FORMAT_COUNT; ++vf) {
        const auto& formats = g_state.formats[vf];
        for (uint32_t a = 0; a < ARRAY_COUNT; ++a) {
            const uint32_t attr = attribute_of(a);
            const AttributeFormat& fmt = formats[attr];
            uint32_t es = 0;
            if (is_color(attr)) es = color_size(fmt.component_type);
            else if (attr == NORMAL && fmt.component_count == NORMAL_NBT3) es = 3 * component_size(fmt.component_type);
            else es = component_count(attr, fmt) * component_size(fmt.component_type);
            g_cached_elem_size[vf][a] = es;
        }
    }
    g_elem_size_dirty = false;
}

}  // namespace

void set_presence(uint32_t attribute, Presence presence) {
    attribute = attribute_of(attribute);
    if (attribute < VERTEX_ATTRIBUTE_COUNT && g_state.presences[attribute] != presence) {
        g_state.presences[attribute] = presence;
        const uint32_t shift = attribute * 2u;
        g_presence_bits = (g_presence_bits & ~(uint64_t{3} << shift)) | (static_cast<uint64_t>(presence) << shift);
        g_vtx_size_valid.fill(false);
        g_layout_gen_valid = false;
    }
}

void clear_presences() {
    if (g_presence_bits != 0) {
        g_state.presences.fill(Presence::NONE);
        g_presence_bits = 0;
        g_vtx_size_valid.fill(false);
        g_layout_gen_valid = false;
    }
}

void set_format(uint32_t vertex_format, uint32_t attribute, uint32_t component_count, uint32_t component_type) {
    attribute = attribute_of(attribute);
    if (vertex_format < VERTEX_FORMAT_COUNT && attribute < VERTEX_ATTRIBUTE_COUNT) {
        auto& dst = g_state.formats[vertex_format][attribute];
        if (dst.component_count != component_count || dst.component_type != component_type) {
            g_formats_sig ^= mix_fmt(vertex_format, attribute, dst);
            dst = {component_count, component_type};
            g_formats_sig ^= mix_fmt(vertex_format, attribute, dst);
            g_vtx_size_valid[vertex_format] = false;
            g_elem_size_dirty = true;
            g_layout_gen_valid = false;
        }
    }
}

void set_array(uint32_t attribute, uint32_t guest_address, uint32_t stride) {
    attribute = attribute_of(attribute);
    if (attribute < ARRAY_COUNT) {
        g_state.array_addresses[attribute] = guest_address;
        const uint32_t old_stride = g_state.array_strides[attribute];
        if (old_stride != stride) {
            if (old_stride != 0) g_strides_sig ^= mix_stride(attribute, old_stride);
            if (stride != 0) g_strides_sig ^= mix_stride(attribute, stride);
            g_state.array_strides[attribute] = stride;
            g_layout_gen_valid = false;
        }
    }
}

uint32_t array_address(uint32_t attribute) { return g_state.array_addresses[attribute_of(attribute)]; }

uint32_t array_stride(uint32_t attribute) { return g_state.array_strides[attribute_of(attribute)]; }

uint64_t layout_generation() {
    if (!g_layout_gen_valid) [[unlikely]] {
        uint64_t h = g_presence_bits ^ (g_formats_sig * 0x9E3779B97F4A7C15ull) ^ g_strides_sig;
        h ^= h >> 33;
        h *= 0xFF51AFD7ED558CCDull;
        g_cached_layout_gen = h ^ (h >> 33);
        g_layout_gen_valid = true;
    }
    return g_cached_layout_gen;
}

bool has_indexed_attributes() { return (g_presence_bits & 0xAAAAAAAAAAAAAAAAull) != 0; }

uint32_t array_element_size(uint32_t vertex_format, uint32_t attribute) {
    if (g_elem_size_dirty) [[unlikely]] refresh_elem_size_cache();
    return g_cached_elem_size[vertex_format % VERTEX_FORMAT_COUNT][attribute < ARRAY_COUNT ? attribute : attribute_of(attribute)];
}

static void build_vtx_plan(uint32_t vf) {
    const auto& formats = g_state.formats[vf];
    VertexScanPlan& plan = g_scan_plans[vf];
    uint32_t off = 0;
    uint32_t n = 0;
    bool all_wide = true;
    uint64_t bits = g_presence_bits;
    while (bits != 0) {
        const uint32_t bit = static_cast<uint32_t>(__builtin_ctzll(bits));
        const uint32_t attribute = bit >> 1;
        const Presence p = static_cast<Presence>((g_presence_bits >> (attribute * 2u)) & 3u);
        bits &= ~(uint64_t{3} << (attribute * 2u));
        if (p == Presence::DIRECT) {
            off += direct_size(attribute, formats[attribute]);
        } else if (p == Presence::INDEX8 || p == Presence::INDEX16) {
            const uint8_t wide = (p == Presence::INDEX16) ? 1u : 0u;
            if (!wide) all_wide = false;
            const uint32_t step = wide ? 2u : 1u;
            const uint32_t cnt = index_count(attribute, formats[attribute]);
            const uint8_t is_pos = (attribute == POSITION) ? 1u : 0u;
            for (uint32_t k = 0; k < cnt; ++k) {
                plan.ops[n++] = IndexedOp{static_cast<uint16_t>(off), static_cast<uint8_t>(attribute), wide, is_pos};
                off += step;
            }
        }
    }
    plan.stride = off;
    plan.op_count = n;
    plan.all_wide = all_wide;
    g_cached_vtx_size[vf] = off;
    g_vtx_size_valid[vf] = true;
}

uint32_t vertex_size(uint32_t vertex_format) {
    const uint32_t vf = vertex_format % VERTEX_FORMAT_COUNT;
    if (!g_vtx_size_valid[vf]) [[unlikely]] build_vtx_plan(vf);
    return g_cached_vtx_size[vf];
}

void find_highest_indices(uint32_t vertex_format, const uint8_t* __restrict vertices, uint32_t vertex_count,
                          HighestIndices& highest) {
    const uint32_t vf = vertex_format % VERTEX_FORMAT_COUNT;
    if (!g_vtx_size_valid[vf]) [[unlikely]] build_vtx_plan(vf);
    const VertexScanPlan& plan = g_scan_plans[vf];
    const uint32_t n = plan.op_count;
    if (n == 0 || vertex_count == 0) return;
    const uint32_t stride = plan.stride;
    const uint8_t* __restrict p = vertices;
    if (plan.all_wide) {
        if (n == 1) {
            const uint32_t o0 = plan.ops[0].offset, a0 = plan.ops[0].attribute;
            const int32_t s0 = plan.ops[0].is_pos ? 0xFFFF : -1;
            int32_t m0 = highest[a0];
            for (uint32_t v = 0; v < vertex_count; ++v, p += stride) {
                const int32_t i0 = static_cast<int32_t>(read_big_endian16(p + o0));
                if (i0 != s0 && i0 > m0) m0 = i0;
            }
            highest[a0] = m0;
            return;
        }
        if (n == 2) {
            const uint32_t o0 = plan.ops[0].offset, a0 = plan.ops[0].attribute;
            const uint32_t o1 = plan.ops[1].offset, a1 = plan.ops[1].attribute;
            const int32_t s0 = plan.ops[0].is_pos ? 0xFFFF : -1;
            const int32_t s1 = plan.ops[1].is_pos ? 0xFFFF : -1;
            int32_t m0 = highest[a0], m1 = highest[a1];
            for (uint32_t v = 0; v < vertex_count; ++v, p += stride) {
                const int32_t i0 = static_cast<int32_t>(read_big_endian16(p + o0));
                const int32_t i1 = static_cast<int32_t>(read_big_endian16(p + o1));
                if (i0 != s0 && i0 > m0) m0 = i0;
                if (i1 != s1 && i1 > m1) m1 = i1;
            }
            if (m0 > highest[a0]) highest[a0] = m0;
            if (m1 > highest[a1]) highest[a1] = m1;
            return;
        }
        if (n == 3) {
            const uint32_t o0 = plan.ops[0].offset, a0 = plan.ops[0].attribute;
            const uint32_t o1 = plan.ops[1].offset, a1 = plan.ops[1].attribute;
            const uint32_t o2 = plan.ops[2].offset, a2 = plan.ops[2].attribute;
            const int32_t s0 = plan.ops[0].is_pos ? 0xFFFF : -1;
            const int32_t s1 = plan.ops[1].is_pos ? 0xFFFF : -1;
            const int32_t s2 = plan.ops[2].is_pos ? 0xFFFF : -1;
            int32_t m0 = highest[a0], m1 = highest[a1], m2 = highest[a2];
            for (uint32_t v = 0; v < vertex_count; ++v, p += stride) {
                const int32_t i0 = static_cast<int32_t>(read_big_endian16(p + o0));
                const int32_t i1 = static_cast<int32_t>(read_big_endian16(p + o1));
                const int32_t i2 = static_cast<int32_t>(read_big_endian16(p + o2));
                if (i0 != s0 && i0 > m0) m0 = i0;
                if (i1 != s1 && i1 > m1) m1 = i1;
                if (i2 != s2 && i2 > m2) m2 = i2;
            }
            if (m0 > highest[a0]) highest[a0] = m0;
            if (m1 > highest[a1]) highest[a1] = m1;
            if (m2 > highest[a2]) highest[a2] = m2;
            return;
        }
        if (n == 4) {
            const uint32_t o0 = plan.ops[0].offset, a0 = plan.ops[0].attribute;
            const uint32_t o1 = plan.ops[1].offset, a1 = plan.ops[1].attribute;
            const uint32_t o2 = plan.ops[2].offset, a2 = plan.ops[2].attribute;
            const uint32_t o3 = plan.ops[3].offset, a3 = plan.ops[3].attribute;
            const int32_t s0 = plan.ops[0].is_pos ? 0xFFFF : -1;
            const int32_t s1 = plan.ops[1].is_pos ? 0xFFFF : -1;
            const int32_t s2 = plan.ops[2].is_pos ? 0xFFFF : -1;
            const int32_t s3 = plan.ops[3].is_pos ? 0xFFFF : -1;
            int32_t m0 = highest[a0], m1 = highest[a1], m2 = highest[a2], m3 = highest[a3];
            for (uint32_t v = 0; v < vertex_count; ++v, p += stride) {
                const int32_t i0 = static_cast<int32_t>(read_big_endian16(p + o0));
                const int32_t i1 = static_cast<int32_t>(read_big_endian16(p + o1));
                const int32_t i2 = static_cast<int32_t>(read_big_endian16(p + o2));
                const int32_t i3 = static_cast<int32_t>(read_big_endian16(p + o3));
                if (i0 != s0 && i0 > m0) m0 = i0;
                if (i1 != s1 && i1 > m1) m1 = i1;
                if (i2 != s2 && i2 > m2) m2 = i2;
                if (i3 != s3 && i3 > m3) m3 = i3;
            }
            if (m0 > highest[a0]) highest[a0] = m0;
            if (m1 > highest[a1]) highest[a1] = m1;
            if (m2 > highest[a2]) highest[a2] = m2;
            if (m3 > highest[a3]) highest[a3] = m3;
            return;
        }
    }
    for (uint32_t v = 0; v < vertex_count; ++v, p += stride) {
        for (uint32_t k = 0; k < n; ++k) {
            const IndexedOp& op = plan.ops[k];
            const uint32_t idx = op.wide ? read_big_endian16(p + op.offset) : p[op.offset];
            if (op.is_pos && idx == (op.wide ? 0xFFFFu : 0xFFu)) continue;
            if (static_cast<int32_t>(idx) > highest[op.attribute]) {
                highest[op.attribute] = static_cast<int32_t>(idx);
            }
        }
    }
}

}  // namespace vertex_layout
