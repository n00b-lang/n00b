#pragma once

#include "abi_record_layout.h"
#include "ir/ir.h"
#include "ir/layout.h"
#include "lib/target.h"

typedef struct {
    core_string_t name;
    th_type *type;
    uint32_t ordinal;
    bool c_compatible;
    bool packed;
    th_type *inline_element_type;
    uint64_t inline_element_count;
    uint32_t union_group;
} n00bb_abi_record_member_t;

typedef struct {
    core_string_t name;
    th_type *type;
    uint32_t ordinal;
} n00bb_abi_variant_arm_t;

enum { N00BB_PACKED_MAX_BITS = 128 };

static inline bool
n00bb_abi_layout_packable(const ir_final_layout_t *layout)
{
    return layout && !layout->n_members && !layout->has_discriminant
        && layout->n_occupied == 1 && layout->occupied
        && !layout->occupied[0].offset
        && layout->occupied[0].width < layout->intrinsic_bits;
}

static inline uint64_t
n00bb_packed_value_width(ir_module_t *module, th_type *type)
{
    if (!type || th_builtin_kind_of(th_resolve(type)) == TH_BUILTIN_ATOMIC)
        return 0;
    th_type *definition = ir_type_definition(module, type);
    if (!definition) definition = th_resolve(type);
    uint64_t width = 0;
    th_bitint_flavor flavor = TH_BITINT_UNSIGNED;
    if (definition && th_kind_of(definition) == TH_BITINT
        && th_bitint_info(definition, &width, &flavor)
        && flavor == TH_BITINT_BITS)
        return width && width <= N00BB_PACKED_MAX_BITS ? width : 0;
    const ir_final_layout_t *layout = ir_layout_final_visible(module, type,
        ir_module_target(module));
    return n00bb_abi_layout_packable(layout)
        && layout->occupied[0].width <= N00BB_PACKED_MAX_BITS
        ? layout->occupied[0].width : 0;
}

static inline bool
n00bb_union_member_absent(core_string_t list, uint32_t ordinal)
{
    size_t at = 0;
    while (list.data && at < list.u8_bytes) {
        uint64_t value = 0;
        size_t consumed = 0;
        core_string_parse_u64(core_string_slice(list, at,
            list.u8_bytes - at), 10, &value, &consumed);
        if (!consumed) return false;
        if (value == ordinal) return true;
        at += consumed;
        if (at < list.u8_bytes && list.data[at] == ',') at++;
    }
    return false;
}

static inline bool
n00bb_variant_layout(ir_module_t *module, th_type *type,
                     const ir_final_layout_t **out, uint64_t *stride_bytes)
{
    bool variant = false;
    if (!th_named_info(th_resolve(type), nullptr, &variant, nullptr)
        || !variant) return false;
    const ir_final_layout_t *layout = ir_layout_final(module, type,
        ir_module_target(module));
    uint64_t stride_bits = 0;
    if (!layout || !layout->has_discriminant
        || layout->discriminant_is_niche
        || !ir_layout_final_stride_bits(layout, &stride_bits)
        || layout->discriminant.unit_bit_offset % 8
        || !layout->discriminant.unit_width_bits
        || layout->discriminant.unit_width_bits > 64
        || layout->discriminant.unit_width_bits % 8
        || !layout->discriminant.value_width_bits
        || layout->discriminant.value_width_bits > 64
        || layout->discriminant.value_width_bits
            > layout->discriminant.unit_width_bits
        || layout->discriminant.lsb
            > layout->discriminant.unit_width_bits
                - layout->discriminant.value_width_bits
        || layout->discriminant.unit_bit_offset > stride_bits
        || layout->discriminant.unit_width_bits > stride_bits
            - layout->discriminant.unit_bit_offset) return false;
    if (out) *out = layout;
    if (stride_bytes) *stride_bytes = stride_bits / 8;
    return true;
}

static inline const ir_final_member_layout_t *
n00bb_variant_member(const ir_final_layout_t *layout, core_string_t name)
{
    for (size_t i = 0; layout && name.data && i < layout->n_members; i++)
        if (layout->members[i].name.data
            && core_string_eq(layout->members[i].name, name))
            return &layout->members[i];
    return nullptr;
}

static inline bool
n00bb_variant_payload_bytes(const ir_final_layout_t *layout,
                            const ir_final_member_layout_t *member,
                            uint64_t payload_bits, uint64_t stride_bytes,
                            uint64_t *offset)
{
    if (!layout || !member || !offset || member->bit_offset % 8
        || payload_bits % 8) return false;
    uint64_t first = member->bit_offset / 8;
    uint64_t bytes = payload_bits / 8;
    if (first > stride_bytes || bytes > stride_bytes - first)
        return false;
    uint64_t tag_first = layout->discriminant.unit_bit_offset / 8;
    uint64_t tag_end = tag_first
        + layout->discriminant.unit_width_bits / 8;
    if (bytes && first < tag_end && tag_first < first + bytes)
        return false;
    *offset = first;
    return true;
}

bool n00bb_abi_publish_direct_layout(ir_module_t *module, th_type *type,
                                     const core_target_desc_t *target,
                                     bool *handled);
bool n00bb_abi_publish_interned_direct_layouts(
    ir_module_t *module, const core_target_desc_t *target,
    th_type **failed_type);
bool n00bb_abi_publish_integer_like_layout(
    ir_module_t *module, th_type *type, const core_target_desc_t *target,
    uint32_t semantic_bits);
bool n00bb_abi_publish_record_layout(
    ir_module_t *module, th_type *type, const core_target_desc_t *target,
    n00bb_record_policy_t policy, bool structural,
    const n00bb_abi_record_member_t *members, size_t count);
bool n00bb_abi_publish_c_record_layout(
    ir_module_t *module, th_type *type, const core_target_desc_t *target,
    const n00bb_abi_record_member_t *members, size_t count,
    uint32_t alignment_bytes, uint32_t *natural_bytes);
bool n00bb_abi_publish_variant_layout(
    ir_module_t *module, th_type *type, const core_target_desc_t *target,
    const n00bb_abi_variant_arm_t *arms, size_t count);
