#ifdef N00BB_HAVE_JIT

#include "mir_lower.h"

#include "abi_string.h"
#include "jit_bridge.h"
#include "n00b-abi-v1.h"
#include "abi_layout.h"
#include "compiler_buffer_slices.h"
#include "compiler_lower.h"
#include "frame_roots.h"
#include "inline_globals.h"
#include "sequence_transfer.h"
#include "static_branches.h"
#include "runtime_panic.h"

#include "ir/layout.h"
#include "ir/doms.h"
#include "ir/liveness.h"
#include "ir/shape.h"
#include "lib/alloc.h"
#include "lib/buffer.h"
#include "lib/dict.h"
#include "lib/list.h"
#include "th/typehash.h"

#include <setjmp.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

typedef enum {
    KIND_VOID,
    KIND_INT,
    KIND_F32,
    KIND_F64,
    KIND_PTR,
    KIND_MEMORY,
} kind_t;

typedef struct {
    kind_t kind;
    uint32_t size;
    uint32_t align;
    uint32_t width;
    bool is_signed;
    bool is_bool;
    bool is_box;
    bool is_bitptr;
    bool is_char;
    bool is_string;
    bool is_wide;
    bool is_outcome;
    uint32_t outcome_tag;
    uint32_t machine_width;
    ir_class_t machine_class;
} mtype_t;

typedef struct {
    mtype_t type;
    MIR_reg_t reg;
    MIR_reg_t incoming;
    MIR_reg_t address;
    bool addressed;
} slot_t;

typedef struct {
    mtype_t result;
    uint32_t count;
    mtype_t *params;
    bool *by_reference;
    bool *boxed_reference;
    bool *optional;
    th_type **formals;
    uint32_t optional_count;
    bool fallible;
    bool result_box;
    mtype_t success;
    mtype_t error;
} signature_t;

typedef struct {
    size_t offset;
    MIR_item_t item;
} blob_ref_t;

core_list_decl(blob_ref_t);

typedef struct {
    core_buffer_t bytes;
    core_list_t(blob_ref_t) refs;
} blob_t;

typedef char *cstring_t;
core_list_decl(cstring_t);

typedef enum {
    HELPER_MEMCPY,
    HELPER_MEMMOVE,
    HELPER_FAILED,
    HELPER_BITS_LOAD,
    HELPER_BITS_STORE,
    HELPER_ATOMIC_LOAD,
    HELPER_ATOMIC_STORE,
    HELPER_ATOMIC_RMW,
    HELPER_ATOMIC_CAS,
    HELPER_FENCE,
    HELPER_CPU_RELAX,
    HELPER_STACK_POINTER,
    HELPER_WIDE,
    HELPER_WIDE_COMPARE,
    HELPER_WIDE_CAST,
    HELPER_MEMSET,
    HELPER_ALLOCATE,
    HELPER_COUNT_BITS,
    HELPER_TLS_BLOCK,
    HELPER_SYSCALL,
    HELPER_TRAIT_METHOD,
    HELPER_FUNCTION_ADDRESS,
    HELPER_FUNCTION_INDEX,
    HELPER_ABI_TYPE,
    HELPER_ATOMIC_LOAD_BYTES,
    HELPER_ATOMIC_STORE_BYTES,
    HELPER_ATOMIC_CAS_BYTES,
    HELPER_COUNT,
} helper_t;

static const struct {
    const char *name;
    MIR_type_t result;
    uint32_t count;
    MIR_type_t args[7];
} helpers[HELPER_COUNT] = {
    [HELPER_MEMCPY] = {"memcpy", MIR_T_P, 3,
                       {MIR_T_P, MIR_T_P, MIR_T_U64}},
    [HELPER_MEMMOVE] = {"memmove", MIR_T_P, 3,
                        {MIR_T_P, MIR_T_P, MIR_T_U64}},
    [HELPER_FAILED] = {"n00bb_runtime_check_failed", MIR_T_UNDEF, 2,
                       {MIR_T_P, MIR_T_P}},
    [HELPER_BITS_LOAD] = {"n00b_jit_bits_load", MIR_T_U64, 3,
                          {MIR_T_P, MIR_T_U32, MIR_T_U32}},
    [HELPER_BITS_STORE] = {"n00b_jit_bits_store", MIR_T_UNDEF, 4,
                           {MIR_T_P, MIR_T_U32, MIR_T_U32, MIR_T_U64}},
    [HELPER_ATOMIC_LOAD] = {"n00b_jit_atomic_load", MIR_T_U64, 3,
                            {MIR_T_P, MIR_T_U32, MIR_T_U32}},
    [HELPER_ATOMIC_STORE] = {"n00b_jit_atomic_store", MIR_T_UNDEF, 4,
                             {MIR_T_P, MIR_T_U32, MIR_T_U64, MIR_T_U32}},
    [HELPER_ATOMIC_RMW] = {"n00b_jit_atomic_rmw", MIR_T_U64, 5,
                           {MIR_T_P, MIR_T_U32, MIR_T_U32, MIR_T_U64,
                            MIR_T_U32}},
    [HELPER_ATOMIC_CAS] = {"n00b_jit_atomic_cas", MIR_T_U32, 4,
                           {MIR_T_P, MIR_T_U32, MIR_T_U64, MIR_T_U64}},
    [HELPER_FENCE] = {"n00b_jit_fence", MIR_T_UNDEF, 1, {MIR_T_U32}},
    [HELPER_CPU_RELAX] = {"n00b_jit_cpu_relax", MIR_T_UNDEF, 0, {0}},
    [HELPER_STACK_POINTER] = {"n00b_jit_stack_pointer", MIR_T_P, 0, {0}},
    [HELPER_TLS_BLOCK] = {"n00b_jit_tls_block", MIR_T_P, 0, {0}},
    [HELPER_TRAIT_METHOD] = {"n00b_abi_v1_runtime_trait_method_address",
                             MIR_T_P, 3, {MIR_T_U32, MIR_T_U32, MIR_T_U32}},
    [HELPER_FUNCTION_ADDRESS] = {"n00b_abi_v1_runtime_function_address",
                                 MIR_T_P, 1, {MIR_T_U32}},
    [HELPER_FUNCTION_INDEX] = {"n00b_abi_v1_runtime_function_index",
                               MIR_T_U32, 1, {MIR_T_P}},
    [HELPER_ABI_TYPE] = {"n00b_builtin_abi_type", MIR_T_P, 1, {MIR_T_U32}},
    [HELPER_ATOMIC_LOAD_BYTES] = {"n00b_jit_atomic_load_bytes", MIR_T_UNDEF,
                                  4, {MIR_T_P, MIR_T_U32, MIR_T_P,
                                      MIR_T_U32}},
    [HELPER_ATOMIC_CAS_BYTES] = {"n00b_jit_atomic_cas_bytes", MIR_T_U32, 4,
                                 {MIR_T_P, MIR_T_U32, MIR_T_P, MIR_T_P}},
    [HELPER_ATOMIC_STORE_BYTES] = {"n00b_jit_atomic_store_bytes",
                                   MIR_T_UNDEF, 4, {MIR_T_P, MIR_T_U32,
                                                    MIR_T_P, MIR_T_U32}},
    [HELPER_SYSCALL] = {"n00b_jit_syscall", MIR_T_I64, 7,
                        {MIR_T_U64, MIR_T_U64, MIR_T_U64, MIR_T_U64,
                         MIR_T_U64, MIR_T_U64, MIR_T_U64}},
    [HELPER_MEMSET] = {"memset", MIR_T_P, 3, {MIR_T_P, MIR_T_I32, MIR_T_U64}},
    [HELPER_COUNT_BITS] = {"n00b_jit_count_bits", MIR_T_U32, 3,
                           {MIR_T_U32, MIR_T_U64, MIR_T_U32}},
    [HELPER_ALLOCATE] = {"n00b_allocate", MIR_T_P, 5,
                         {MIR_T_U32, MIR_T_U32, MIR_T_U64, MIR_T_U32,
                          MIR_T_P}},
    [HELPER_WIDE] = {"n00b_jit_wide", MIR_T_U32, 7,
                     {MIR_T_U32, MIR_T_P, MIR_T_P, MIR_T_P, MIR_T_U32,
                      MIR_T_U32, MIR_T_U32}},
    [HELPER_WIDE_COMPARE] = {"n00b_jit_wide_compare", MIR_T_I32, 3,
                             {MIR_T_P, MIR_T_P, MIR_T_U32}},
    [HELPER_WIDE_CAST] = {"n00b_jit_wide_cast", MIR_T_U32, 6,
                          {MIR_T_P, MIR_T_P, MIR_T_U32, MIR_T_U32, MIR_T_U32,
                           MIR_T_U32}},
};

enum {
    ORDER_RELAXED = 0,
    ORDER_ACQUIRE = 2,
    ORDER_RELEASE = 3,
    ORDER_SEQ_CST = 5,
};

static const char *const arg_names[] = {
    "a0", "a1", "a2", "a3", "a4", "a5", "a6", "a7", "a8", "a9", "a10", "a11",
    "a12", "a13", "a14", "a15", "a16", "a17", "a18", "a19", "a20", "a21",
    "a22", "a23", "a24", "a25", "a26", "a27", "a28", "a29", "a30", "a31",
};

struct n00bb_mir_lower_t {
    MIR_context_t ctx;
    n00bb_mir_hooks_t hooks;
    core_dict_t items;
    core_list_t(cstring_t) names;
    uint64_t next_name;
    MIR_item_t open_item;
    MIR_item_t helper_protos[HELPER_COUNT];
    MIR_item_t helper_imports[HELPER_COUNT];
    core_buffer_t reason;
};

typedef struct {
    n00bb_mir_lower_t *lower;
    MIR_context_t ctx;
    ir_func_t *function;
    ir_module_t *module;
    bool emit;
    MIR_item_t item;
    MIR_func_t func;
    MIR_insn_t anchor;
    MIR_label_t *labels;
    core_dict_t values;
    slot_t **owned;
    size_t owned_count;
    slot_t *locals;
    signature_t signature;
    MIR_reg_t ret;
    MIR_reg_t result_box;
    MIR_reg_t omissions;
    ir_live_t *live;
    uint32_t next_reg;
    const ir_instr_t *current;
    bool failed;
} fn_t;

static bool make_bitptr(fn_t *s, const slot_t *result, MIR_reg_t data,
                        th_type *element);
static bool make_bitptr_at(fn_t *s, const slot_t *result, MIR_reg_t data,
                           th_type *element, uint32_t start);
static void load_bits(fn_t *s, slot_t *into, MIR_reg_t bitptr);
static MIR_item_t callee_item(fn_t *s, ir_func_t *callee);
static uint64_t packed_element_width(fn_t *s, th_type *element);
static bool type_index_of(fn_t *s, th_type *type, uint32_t *index);
static MIR_reg_t allocate(fn_t *s, uint32_t index, MIR_op_t bytes,
                          uint32_t alignment, MIR_op_t descriptor);
static void store_bits(fn_t *s, MIR_reg_t bitptr, const slot_t *value);

static const char *
keep_name(n00bb_mir_lower_t *lower, core_string_t text)
{
    char *name = core_string_to_cstr(text);
    core_list_push(lower->names, name);
    return name;
}

static const char *
fresh_name(n00bb_mir_lower_t *lower, const char *stem)
{
    core_buffer_t name = {0};
    core_buffer_printf(&name, "n00bb.mir.%s.%llu", stem,
                       (unsigned long long)lower->next_name++);
    const char *kept = keep_name(lower, core_buffer_string(&name));
    core_buffer_release(&name);
    return kept;
}

static bool
reject(fn_t *s, const char *format, ...)
{
    if (s->failed) return false;
    s->failed = true;
    core_buffer_t *reason = &s->lower->reason;
    reason->byte_len = 0;
    core_string_t module = ir_module_name(s->module);
    core_buffer_printf(reason, "%.*s.%.*s", (int)module.u8_bytes, module.data,
                       (int)s->function->name.u8_bytes,
                       s->function->name.data);
    if (s->current) {
        core_string_t op = ir_op_spelling(s->current->op);
        core_buffer_printf(reason, ": `%.*s`", (int)op.u8_bytes, op.data);
    }
    core_buffer_puts(reason, ": ");
    va_list args;
    va_start(args, format);
    char text[256];
    vsnprintf(text, sizeof text, format, args);
    va_end(args);
    core_buffer_append(reason, text, strlen(text));
    return false;
}

static bool
reject_type(fn_t *s, ir_module_t *module, const char *what, th_type *type)
{
    core_string_t printed = type ? th_print(ir_module_types(module), type)
                                 : CORE_STRING_STATIC("(none)");
    return reject(s, "%s %.*s has no MIR representation", what,
                  (int)printed.u8_bytes, printed.data);
}

static bool
is_string_type(th_type *type)
{
    return th_builtin_applied(type, TH_BUILTIN_STRING, 0) != nullptr;
}

static const n00bb_mir_hooks_t *layout_hooks;

static const ir_final_layout_t *
final_layout(ir_module_t *module, th_type *type)
{
    const ir_final_layout_t *layout = ir_layout_final(module, type,
        ir_module_target(module));
    if (!layout && layout_hooks && layout_hooks->layout)
        layout = layout_hooks->layout(layout_hooks->context, type);
    return layout;
}

static bool
layout_size(ir_module_t *module, th_type *type, mtype_t *out)
{
    const ir_final_layout_t *layout = final_layout(module, type);
    uint64_t stride = 0;
    if (!layout || !ir_layout_final_stride_bits(layout, &stride)
        || stride % 8 || !stride || stride / 8 > UINT32_MAX) return false;
    out->size = (uint32_t)(stride / 8);
    out->align = layout->alignment_bytes ? layout->alignment_bytes : 1;
    return true;
}

static bool
sixteen_bytes(mtype_t *out, bool box)
{
    out->kind = KIND_MEMORY;
    out->size = 16;
    out->align = 8;
    out->is_box = box;
    out->is_bitptr = !box;
    return true;
}

static bool
boxed_type(ir_module_t *module, th_type *type)
{
    th_ctx *types = ir_module_types(module);
    th_kind kind = th_kind_of(type);
    if (kind == TH_VAR || kind == TH_TRAIT || kind == TH_SUM) return true;
    bool closed = th_is_closed(types, type);
    if ((kind == TH_SEQUENCE || kind == TH_INDIRECTION) && !closed)
        return true;
    bool variant = false;
    size_t arguments = 0;
    bool named = th_named_info(type, nullptr, &variant, &arguments);
    if (named && variant && !closed) return true;
    if (th_builtin_kind_of(type) == TH_BUILTIN_TUPLE && !closed) return true;
    th_type *definition = ir_type_definition(module, type);
    if (!definition && kind == TH_RECORD) definition = type;
    if ((kind == TH_NAMED || kind == TH_RECORD) && definition
        && th_kind_of(definition) == TH_RECORD && !closed) return true;
    return th_builtin_kind_of(type) == TH_BUILTIN_ANY && !arguments;
}

static bool
bit_reference(ir_module_t *module, th_type *type)
{
    if (th_kind_of(type) != TH_INDIRECTION) return false;
    th_type *referent = th_ind_referent(type);
    if (referent && ir_machine_of(module, referent).class == IR_CLASS_BOOL)
        return true;
    const ir_final_layout_t *layout = final_layout(module, type);
    return layout && layout->intrinsic_bits == 128;
}

static bool
outcome_type(const mtype_t *success, const mtype_t *error, mtype_t *out)
{
    uint32_t success_bytes = success->kind == KIND_VOID ? 0 : success->size;
    uint32_t success_align = success->kind == KIND_VOID ? 1 : success->align;
    uint32_t bytes = success_bytes > error->size ? success_bytes
                                                 : error->size;
    uint32_t align = success_align > error->align ? success_align
                                                  : error->align;
    if (error->kind == KIND_VOID || !align || align > 16) return false;
    uint32_t payload = (bytes + align - 1) / align * align;
    if (!payload) return false;
    *out = (mtype_t){
        .kind = KIND_MEMORY, .align = align, .is_outcome = true,
        .outcome_tag = payload,
        .size = (payload + 1 + align - 1) / align * align,
        .machine_class = IR_CLASS_AGGREGATE,
    };
    return true;
}

static bool type_info(ir_module_t *module, th_type *type, mtype_t *out);

static bool
tuple_type(ir_module_t *module, th_type *tuple, mtype_t *out)
{
    uint32_t at = 0, align = 1;
    for (size_t i = 0; i < th_named_nargs(tuple); i++) {
        const th_arg *argument = th_named_arg(tuple, i);
        mtype_t field;
        if (!argument || argument->kind != TH_ARG_TYPE
            || !type_info(module, argument->type, &field)) return false;
        uint32_t field_align = field.align ? field.align : 1;
        at = (at + field_align - 1) / field_align * field_align + field.size;
        if (field_align > align) align = field_align;
    }
    *out = (mtype_t){.kind = at ? KIND_MEMORY : KIND_VOID,
                     .size = (at + align - 1) / align * align,
                     .align = align, .machine_class = IR_CLASS_AGGREGATE};
    return true;
}

static bool
type_info(ir_module_t *module, th_type *type, mtype_t *out)
{
    *out = (mtype_t){0};
    if (!type) return false;
    th_type *resolved = th_resolve(type);
    if (th_kind_of(resolved) == TH_FUNCTION) {
        *out = (mtype_t){.kind = KIND_PTR, .size = 8, .align = 8,
                         .machine_class = IR_CLASS_PTR};
        return true;
    }
    ir_machine_t machine = ir_machine_of(module, type);
    out->machine_class = machine.class;
    out->machine_width = machine.width;
    if (machine.class == IR_CLASS_VOID) return true;
    out->is_char = machine.role == IR_ROLE_CHAR;
    out->is_string = is_string_type(resolved);
    if (ir_type_is_call_outcome(resolved)) {
        const th_arg *success = th_named_arg(resolved, 0);
        const th_arg *failure = th_named_arg(resolved, 1);
        mtype_t ok_type, error_type;
        return success && failure && success->kind == TH_ARG_TYPE
            && failure->kind == TH_ARG_TYPE
            && type_info(module, success->type, &ok_type)
            && type_info(module, failure->type, &error_type)
            && outcome_type(&ok_type, &error_type, out);
    }
    if (boxed_type(module, resolved)) return sixteen_bytes(out, true);
    if (bit_reference(module, resolved)) return sixteen_bytes(out, false);
    th_type *definition = ir_type_definition(module, type);
    uint64_t bits = 0;
    th_bitint_flavor flavor = TH_BITINT_UNSIGNED;
    if (definition && th_kind_of(definition) == TH_BITINT
        && th_bitint_info(definition, &bits, &flavor)) {
        if (!layout_size(module, type, out) || out->size > 16
            || bits > out->size * 8u) return false;
        if (out->size > 8 || (out->size != 1 && out->size != 2
                && out->size != 4 && out->size != 8)) {
            out->kind = KIND_MEMORY;
            out->is_wide = out->size == 16;
            out->is_signed = flavor == TH_BITINT_SIGNED;
            out->width = (uint32_t)bits;
            out->machine_class = out->is_signed ? IR_CLASS_SINT
                                                : IR_CLASS_UINT;
            out->machine_width = out->width;
            return true;
        }
        out->kind = KIND_INT;
        out->is_signed = flavor == TH_BITINT_SIGNED;
        out->width = bits ? (uint32_t)bits : out->size * 8;
        out->machine_class = out->is_signed ? IR_CLASS_SINT : IR_CLASS_UINT;
        out->machine_width = out->width;
        return true;
    }
    if (definition && definition != resolved
        && th_kind_of(definition) != TH_RECORD
        && th_kind_of(definition) != TH_SUM)
        return type_info(module, definition, out);
    if (machine.class == IR_CLASS_PTR && th_kind_of(resolved) == TH_INDIRECTION
        && th_is_closed(ir_module_types(module), type)
        && !final_layout(module, type)) {
        out->kind = KIND_PTR;
        out->size = 8;
        out->align = 8;
        return true;
    }
    bool unpublished = !final_layout(module, type);
    if (!th_is_closed(ir_module_types(module), type)
        || (unpublished
            && th_builtin_applied(resolved, TH_BUILTIN_OPTION, 1))) {
        th_type *option = th_builtin_applied(resolved, TH_BUILTIN_OPTION, 1);
        const th_arg *argument = option ? th_named_arg(option, 0) : nullptr;
        mtype_t payload;
        if (!argument || argument->kind != TH_ARG_TYPE
            || !type_info(module, argument->type, &payload)
            || payload.kind == KIND_VOID) return false;
        out->kind = KIND_MEMORY;
        out->align = payload.align < 8 ? 8 : payload.align;
        out->size = (payload.size + 1 + out->align - 1) / out->align
            * out->align;
        return true;
    }
    if (th_builtin_kind_of(resolved) == TH_BUILTIN_TUPLE
        && !final_layout(module, type))
        return tuple_type(module, resolved, out);
    const ir_final_layout_t *sized = final_layout(module, type);
    uint64_t stride = 0;
    if (sized && ir_layout_final_stride_bits(sized, &stride) && !stride) {
        *out = (mtype_t){.kind = KIND_VOID};
        return true;
    }
    if (!layout_size(module, type, out)) return false;
    switch (machine.class) {
    case IR_CLASS_BOOL:
        if (out->size != 1) return false;
        out->kind = KIND_INT;
        out->width = 1;
        out->is_bool = true;
        return true;
    case IR_CLASS_SINT:
    case IR_CLASS_UINT:
        if (machine.width > 64 || (out->size != 1 && out->size != 2
                && out->size != 4 && out->size != 8)) {
            out->kind = KIND_MEMORY;
            out->is_wide = out->size == 16;
            out->is_signed = machine.class == IR_CLASS_SINT;
            out->width = machine.width;
            return machine.width <= 128;
        }
        out->kind = KIND_INT;
        out->is_signed = machine.class == IR_CLASS_SINT;
        out->width = machine.width && machine.width < out->size * 8
            ? machine.width : out->size * 8;
        return true;
    case IR_CLASS_FLOAT:
        out->kind = machine.width == 32 ? KIND_F32 : KIND_F64;
        return machine.width == 32 || machine.width == 64;
    case IR_CLASS_PTR:
        out->kind = KIND_PTR;
        return out->size == 8;
    default: {
        out->kind = KIND_MEMORY;
        th_type *option = th_builtin_applied(resolved, TH_BUILTIN_OPTION, 1);
        const th_arg *argument = option ? th_named_arg(option, 0) : nullptr;
        mtype_t payload;
        if (argument && argument->kind == TH_ARG_TYPE && out->size == 8
            && type_info(module, argument->type, &payload)
            && payload.kind == KIND_PTR)
            out->kind = KIND_PTR;
        return true;
    }
    }
}

static MIR_type_t
reg_type(const mtype_t *type)
{
    return type->kind == KIND_F32 ? MIR_T_F
        : type->kind == KIND_F64 ? MIR_T_D : MIR_T_I64;
}

static MIR_type_t
memory_type(const mtype_t *type)
{
    switch (type->kind) {
    case KIND_F32: return MIR_T_F;
    case KIND_F64: return MIR_T_D;
    case KIND_PTR: return MIR_T_P;
    case KIND_INT:
        switch (type->size) {
        case 1: return type->is_signed ? MIR_T_I8 : MIR_T_U8;
        case 2: return type->is_signed ? MIR_T_I16 : MIR_T_U16;
        case 4: return type->is_signed ? MIR_T_I32 : MIR_T_U32;
        default: return MIR_T_I64;
        }
    default: return MIR_T_I64;
    }
}

static ir_func_t *
definition_of(n00bb_mir_lower_t *lower, ir_func_t *function)
{
    ir_func_t *defined = lower->hooks.definition
        ? lower->hooks.definition(lower->hooks.context, function) : function;
    return defined ? defined : function;
}

static ir_annot_t *
native_annotation(ir_func_t *function)
{
    ir_annot_t *native = ir_annot_get(&function->annots,
        CORE_STRING_STATIC("n00bb.abi.native"));
    return native && native->kind == IR_ANNOT_STR && native->s.data
        ? native : nullptr;
}

static bool
signature_of_type(fn_t *s, ir_module_t *module, th_type *type,
                  ir_func_t *function, signature_t *out)
{
    *out = (signature_t){0};
    if (!type || th_kind_of(th_resolve(type)) != TH_FUNCTION)
        return reject(s, "the callee has no function type");
    if (th_func_nkw(type) || th_func_rest(type))
        return reject(s, "keyword and rest parameters are not supported yet");
    bool native = function && native_annotation(function);
    th_type *error = th_func_error(type);
    if (!type_info(module, th_func_ret(type), &out->success))
        return reject_type(s, module, "the result type", th_func_ret(type));
    out->fallible = error
        && ir_machine_of(module, error).class != IR_CLASS_VOID;
    if (out->fallible) {
        if (!type_info(module, error, &out->error))
            return reject_type(s, module, "the error type", error);
        if (!outcome_type(&out->success, &out->error, &out->result))
            return reject(s, "the call outcome has no MIR representation");
    }
    else out->result = out->success;
    out->result_box = !native && out->success.is_box
        && !th_is_closed(ir_module_types(module), th_func_ret(type));
    out->count = (uint32_t)th_func_nparams(type);
    size_t room = out->count ? out->count : 1;
    out->params = core_alloc_array(mtype_t, room);
    out->by_reference = core_alloc_array(bool, room);
    out->boxed_reference = core_alloc_array(bool, room);
    out->optional = core_alloc_array(bool, room);
    out->formals = core_alloc_array(th_type *, room);
    for (uint32_t i = 0; i < out->count; i++) {
        const th_param *formal = th_func_param(type, i);
        if (!formal) return reject(s, "a parameter has no type");
        out->formals[i] = formal->type;
        out->optional[i] = function
            && ir_func_parameter_is_optional(function, i);
        if (out->optional[i]) {
            out->optional_count++;
            if (!th_mode_is_input_only(formal->mode))
                return reject(s, "optional reference parameters are not "
                                 "supported");
        }
        out->by_reference[i] = th_mode_by_reference(formal->mode);
        th_type *passed = out->by_reference[i]
            ? th_ind(ir_module_types(module), 0, formal->type)
            : formal->type;
        if (native && !out->by_reference[i]
            && th_kind_of(th_resolve(formal->type)) == TH_INDIRECTION
            && !th_is_closed(ir_module_types(module), formal->type)) {
            out->params[i] = (mtype_t){.kind = KIND_PTR, .size = 8,
                                       .align = 8,
                                       .machine_class = IR_CLASS_PTR};
            continue;
        }
        if (!type_info(module, passed, &out->params[i]))
            return reject_type(s, module, "the parameter type", passed);
        out->boxed_reference[i] = out->by_reference[i]
            && out->params[i].is_box;
        if (out->boxed_reference[i])
            out->params[i] = (mtype_t){.kind = KIND_PTR, .size = 8,
                                       .align = 8,
                                       .machine_class = IR_CLASS_PTR};
        if (out->params[i].kind == KIND_VOID
            && (out->by_reference[i] || native))
            return reject(s, "nil reference or native parameters are not "
                             "supported");
    }
    return true;
}

static bool
signature_of(fn_t *s, ir_func_t *function, signature_t *out)
{
    return signature_of_type(s, function->owner, function->type, function,
                             out);
}

static void
signature_release(signature_t *signature)
{
    core_free(signature->params);
    core_free(signature->by_reference);
    core_free(signature->boxed_reference);
    core_free(signature->optional);
    core_free(signature->formals);
    *signature = (signature_t){0};
}

static MIR_reg_t
new_reg(fn_t *s, MIR_type_t type)
{
    char name[32];
    snprintf(name, sizeof name, "t%u", s->next_reg++);
    return MIR_new_func_reg(s->ctx, s->func, type, name);
}

static void
append(fn_t *s, MIR_insn_t insn)
{
    MIR_append_insn(s->ctx, s->item, insn);
}

static MIR_op_t
R(fn_t *s, MIR_reg_t reg)
{
    return MIR_new_reg_op(s->ctx, reg);
}

static MIR_op_t
I(fn_t *s, int64_t value)
{
    return MIR_new_int_op(s->ctx, value);
}

static MIR_op_t
M(fn_t *s, MIR_type_t type, int64_t displacement, MIR_reg_t base)
{
    return MIR_new_mem_op(s->ctx, type, displacement, base, 0, 1);
}

static MIR_op_t
L(fn_t *s, MIR_label_t label)
{
    return MIR_new_label_op(s->ctx, label);
}

static MIR_reg_t
stack_slot(fn_t *s, uint32_t size)
{
    MIR_reg_t reg = new_reg(s, MIR_T_I64);
    uint32_t rounded = (size + 15) & ~15u;
    MIR_insert_insn_before(s->ctx, s->item, s->anchor,
        MIR_new_insn(s->ctx, MIR_ALLOCA, R(s, reg),
                     I(s, rounded ? rounded : 16)));
    return reg;
}

static void
call_helper(fn_t *s, helper_t id, MIR_reg_t result, const MIR_op_t *args)
{
    n00bb_mir_lower_t *lower = s->lower;
    bool returns = helpers[id].result != MIR_T_UNDEF;
    if (!lower->helper_imports[id]) {
        MIR_var_t vars[8] = {0};
        for (uint32_t i = 0; i < helpers[id].count; i++)
            vars[i] = (MIR_var_t){.type = helpers[id].args[i],
                                  .name = arg_names[i]};
        MIR_type_t result_type = helpers[id].result;
        lower->helper_protos[id] = MIR_new_proto_arr(s->ctx,
            fresh_name(lower, "helper"), returns ? 1 : 0, &result_type,
            helpers[id].count, vars);
        lower->helper_imports[id] = MIR_new_import(s->ctx,
                                                   helpers[id].name);
    }
    MIR_op_t ops[12];
    size_t count = 0;
    ops[count++] = MIR_new_ref_op(s->ctx, lower->helper_protos[id]);
    ops[count++] = MIR_new_ref_op(s->ctx, lower->helper_imports[id]);
    if (returns)
        ops[count++] = R(s, result ? result : new_reg(s, MIR_T_I64));
    for (uint32_t i = 0; i < helpers[id].count; i++) ops[count++] = args[i];
    append(s, MIR_new_insn_arr(s->ctx, MIR_CALL, count, ops));
}

static void
copy_bytes(fn_t *s, MIR_reg_t to, int64_t to_offset, MIR_reg_t from,
           int64_t from_offset, uint32_t size)
{
    if (size > 256) {
        MIR_reg_t target = new_reg(s, MIR_T_I64);
        MIR_reg_t source = new_reg(s, MIR_T_I64);
        append(s, MIR_new_insn(s->ctx, MIR_ADD, R(s, target), R(s, to),
                               I(s, to_offset)));
        append(s, MIR_new_insn(s->ctx, MIR_ADD, R(s, source), R(s, from),
                               I(s, from_offset)));
        MIR_op_t args[] = {R(s, target), R(s, source), I(s, size)};
        call_helper(s, HELPER_MEMCPY, 0, args);
        return;
    }
    MIR_reg_t temporary = new_reg(s, MIR_T_I64);
    uint32_t done = 0;
    static const struct {
        uint32_t width;
        MIR_type_t type;
    } chunks[] = {{8, MIR_T_I64}, {4, MIR_T_U32}, {2, MIR_T_U16},
                  {1, MIR_T_U8}};
    for (size_t c = 0; c < sizeof(chunks) / sizeof(chunks[0]); c++)
        while (size - done >= chunks[c].width) {
            append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, temporary),
                M(s, chunks[c].type, from_offset + done, from)));
            append(s, MIR_new_insn(s->ctx, MIR_MOV,
                M(s, chunks[c].type, to_offset + done, to),
                R(s, temporary)));
            done += chunks[c].width;
        }
}

static void
zero_bytes(fn_t *s, MIR_reg_t to, uint32_t size)
{
    uint32_t done = 0;
    for (; size - done >= 8; done += 8)
        append(s, MIR_new_insn(s->ctx, MIR_MOV, M(s, MIR_T_I64, done, to),
                               I(s, 0)));
    for (; done < size; done++)
        append(s, MIR_new_insn(s->ctx, MIR_MOV, M(s, MIR_T_U8, done, to),
                               I(s, 0)));
}

static void
canonicalize(fn_t *s, MIR_reg_t reg, const mtype_t *type)
{
    if (type->kind != KIND_INT || type->width >= 64) return;
    if (type->is_signed) {
        int64_t shift = 64 - type->width;
        append(s, MIR_new_insn(s->ctx, MIR_LSH, R(s, reg), R(s, reg),
                               I(s, shift)));
        append(s, MIR_new_insn(s->ctx, MIR_RSH, R(s, reg), R(s, reg),
                               I(s, shift)));
        return;
    }
    append(s, MIR_new_insn(s->ctx, MIR_AND, R(s, reg), R(s, reg),
        I(s, (int64_t)((UINT64_C(1) << type->width) - 1))));
}

static void
store_value(fn_t *s, MIR_reg_t address, int64_t offset, const slot_t *value)
{
    if (value->type.kind == KIND_MEMORY) {
        copy_bytes(s, address, offset, value->reg, 0, value->type.size);
        return;
    }
    append(s, MIR_new_insn(s->ctx,
        value->type.kind == KIND_F32 ? MIR_FMOV
            : value->type.kind == KIND_F64 ? MIR_DMOV : MIR_MOV,
        M(s, memory_type(&value->type), offset, address), R(s, value->reg)));
}

static void
load_value(fn_t *s, slot_t *into, MIR_reg_t address, int64_t offset)
{
    if (into->type.kind == KIND_MEMORY) {
        copy_bytes(s, into->reg, 0, address, offset, into->type.size);
        return;
    }
    append(s, MIR_new_insn(s->ctx,
        into->type.kind == KIND_F32 ? MIR_FMOV
            : into->type.kind == KIND_F64 ? MIR_DMOV : MIR_MOV,
        R(s, into->reg), M(s, memory_type(&into->type), offset, address)));
    if (into->type.is_bool)
        append(s, MIR_new_insn(s->ctx, MIR_AND, R(s, into->reg),
                               R(s, into->reg), I(s, 1)));
}

static void
move_value(fn_t *s, MIR_reg_t to, const slot_t *from)
{
    if (from->type.kind == KIND_MEMORY) {
        copy_bytes(s, to, 0, from->reg, 0, from->type.size);
        return;
    }
    append(s, MIR_new_insn(s->ctx,
        from->type.kind == KIND_F32 ? MIR_FMOV
            : from->type.kind == KIND_F64 ? MIR_DMOV : MIR_MOV,
        R(s, to), R(s, from->reg)));
}

static slot_t *
new_slot(fn_t *s, const mtype_t *type, bool with_storage)
{
    slot_t *slot = core_alloc(slot_t);
    *slot = (slot_t){.type = *type};
    s->owned = core_realloc(s->owned, (s->owned_count + 1) * sizeof(*s->owned));
    s->owned[s->owned_count++] = slot;
    if (!s->emit || type->kind == KIND_VOID) return slot;
    slot->reg = with_storage && type->kind == KIND_MEMORY
        ? stack_slot(s, type->size) : new_reg(s, reg_type(type));
    return slot;
}

static void
root_pointer(fn_t *s, const slot_t *slot)
{
    if (!s->emit || slot->type.kind != KIND_PTR) return;
    MIR_reg_t home = stack_slot(s, 8);
    append(s, MIR_new_insn(s->ctx, MIR_MOV, M(s, MIR_T_P, 0, home),
                           R(s, slot->reg)));
}

static bool
global_address(fn_t *s, ir_global_t *global, MIR_reg_t *address)
{
    if (ir_global_storage_duration(global) == IR_STORAGE_DURATION_THREAD) {
        ir_global_t *identity = ir_global_identity(global);
        uint64_t offset = 0;
        if (!s->lower->hooks.thread_offset
            || !s->lower->hooks.thread_offset(s->lower->hooks.context,
                   identity ? identity : global, &offset))
            return reject(s, "the thread-local global has no slot");
        if (!s->emit) return true;
        *address = new_reg(s, MIR_T_I64);
        call_helper(s, HELPER_TLS_BLOCK, *address, nullptr);
        append(s, MIR_new_insn(s->ctx, MIR_ADD, R(s, *address),
                               R(s, *address), I(s, (int64_t)offset)));
        return true;
    }
    MIR_item_t item = s->lower->hooks.global
        ? s->lower->hooks.global(s->lower->hooks.context, global) : nullptr;
    if (!item) return reject(s, "the global has no MIR storage");
    if (!s->emit) return true;
    *address = new_reg(s, MIR_T_I64);
    append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, *address),
                           MIR_new_ref_op(s->ctx, item)));
    return true;
}

static bool
function_value(fn_t *s, ir_value_t *value, slot_t *out)
{
    ir_func_t *function = definition_of(s->lower, value->owner);
    ir_annot_t *native = function ? native_annotation(function) : nullptr;
    if (!function || (!native && !function->n_blocks))
        return reject(s, "the function value has no body");
    *out = (slot_t){.type = {.kind = KIND_PTR, .size = 8, .align = 8,
                             .machine_class = IR_CLASS_PTR}};
    if (!s->emit) return true;
    MIR_item_t item = native
        ? MIR_new_import(s->ctx, keep_name(s->lower, native->s))
        : callee_item(s, function);
    out->reg = new_reg(s, MIR_T_I64);
    append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, out->reg),
                           MIR_new_ref_op(s->ctx, item)));
    return true;
}

static bool
value_of(fn_t *s, ir_value_t *value, slot_t *out)
{
    if (!value) return reject(s, "an operand has no value");
    bool found = false;
    slot_t *known = core_dict_get(&s->values, value, &found);
    if (found) {
        *out = *known;
        return true;
    }
    mtype_t type;
    if (!type_info(s->module, value->type, &type))
        return reject_type(s, s->module, "the operand type", value->type);
    if (value->kind == IR_VAL_LOCAL && value->local) {
        slot_t *local = &s->locals[value->local->index];
        *out = (slot_t){.type = type};
        if (!s->emit || type.kind == KIND_VOID) return true;
        slot_t *loaded = new_slot(s, &type, true);
        load_value(s, loaded, local->reg, 0);
        *out = *loaded;
        return true;
    }
    if (value->kind == IR_VAL_GLOBAL && value->global) {
        MIR_reg_t address = 0;
        if (!global_address(s, value->global, &address)) return false;
        *out = (slot_t){.type = type};
        if (!s->emit || type.kind == KIND_VOID) return true;
        slot_t *loaded = new_slot(s, &type, true);
        load_value(s, loaded, address, 0);
        root_pointer(s, loaded);
        *out = *loaded;
        return true;
    }
    if (value->kind == IR_VAL_FUNC)
        return function_value(s, value, out);
    return reject(s, "an operand is not defined before its use");
}

static bool
operand_value(fn_t *s, const ir_instr_t *instruction, uint32_t index,
              slot_t *out)
{
    if (index >= instruction->n_operands
        || instruction->operands[index].kind != IR_OPD_VALUE)
        return reject(s, "operand %u is not a value", index);
    return value_of(s, instruction->operands[index].value, out);
}

static th_type *
dest_type(const ir_instr_t *instruction)
{
    return instruction->dest ? instruction->dest->type
        : instruction->dest_kind == IR_DEST_LOCAL && instruction->dest_local
            ? instruction->dest_local->type : nullptr;
}

static const void *
result_key(const ir_instr_t *instruction)
{
    return instruction->dest ? (const void *)instruction->dest
                             : (const void *)instruction;
}

static slot_t *
result_of(fn_t *s, const ir_instr_t *instruction)
{
    if (!dest_type(instruction)) return nullptr;
    bool found = false;
    slot_t *slot = core_dict_get(&s->values, result_key(instruction), &found);
    return found ? slot : nullptr;
}

static bool
finish_result(fn_t *s, const ir_instr_t *instruction, slot_t *result)
{
    if (!s->emit || !result) return true;
    if (instruction->dest_kind == IR_DEST_LOCAL && instruction->dest_local) {
        slot_t *local = &s->locals[instruction->dest_local->index];
        store_value(s, local->reg, 0, result);
    }
    root_pointer(s, result);
    return true;
}

static void
blob_string(n00bb_mir_lower_t *lower, blob_t *blob, core_string_t text,
            uint64_t encoding)
{
    n00b_abi_string_v1 value = {0};
    if (text.u8_bytes <= N00BB_ABI_STRING_SHORT_CAPACITY) {
        if (text.u8_bytes) memcpy(value.short_value.bytes, text.data,
                                  text.u8_bytes);
        value.short_value.selector = (uint8_t)(text.u8_bytes
            | (encoding << 4) | (N00B_ABI_STRING_SHORT << 6));
        core_buffer_append(&blob->bytes, (const char *)&value, sizeof value);
        return;
    }
    MIR_item_t bytes = MIR_new_data(lower->ctx, fresh_name(lower, "bytes"),
        MIR_T_U8, text.u8_bytes, text.data);
    core_list_push(blob->refs, ((blob_ref_t){blob->bytes.byte_len, bytes}));
    uint64_t words[2] = {0, text.u8_bytes
        | (encoding << N00B_ABI_STRING_ENCODING_SHIFT)
        | ((uint64_t)N00B_ABI_STRING_LONG << N00B_ABI_STRING_TAG_SHIFT)};
    core_buffer_append(&blob->bytes, (const char *)words, sizeof words);
}

static uint64_t
text_encoding(core_string_t text)
{
    for (size_t i = 0; i < text.u8_bytes; i++)
        if ((unsigned char)text.data[i] & 0x80) return N00B_ABI_STRING_UTF8;
    return N00B_ABI_STRING_ASCII;
}

static void
blob_align(blob_t *blob, size_t alignment)
{
    while (blob->bytes.byte_len % alignment) core_buffer_putc(&blob->bytes, 0);
}

static MIR_item_t
blob_emit(n00bb_mir_lower_t *lower, blob_t *blob, const char *stem)
{
    const char *name = fresh_name(lower, stem);
    MIR_item_t first = nullptr;
    size_t at = 0;
    size_t total = blob->bytes.byte_len;
    for (size_t r = 0; r <= blob->refs.len; r++) {
        size_t until = r < blob->refs.len ? blob->refs.data[r].offset : total;
        if (until > at) {
            MIR_item_t item = MIR_new_data(lower->ctx, first ? nullptr : name,
                MIR_T_U8, until - at, blob->bytes.data + at);
            if (!first) first = item;
        }
        if (r == blob->refs.len) break;
        MIR_item_t item = MIR_new_ref_data(lower->ctx,
            first ? nullptr : name, blob->refs.data[r].item, 0);
        if (!first) first = item;
        at = until + 8;
    }
    if (!first)
        first = MIR_new_data(lower->ctx, name, MIR_T_U8, 1, "");
    core_buffer_release(&blob->bytes);
    core_list_free(blob->refs);
    return first;
}

enum { MAX_FAILURE_OPERANDS = 16 };

typedef struct {
    n00bb_failure_kind_t kind;
    core_string_t text;
    core_string_t detail;
    th_type *detail_type;
    uint32_t operand_count;
    slot_t operands[MAX_FAILURE_OPERANDS];
    core_string_t texts[MAX_FAILURE_OPERANDS];
} failure_t;

static core_string_t
operator_text(ir_op_t op)
{
    switch (op) {
    case IR_OP_ADD: return CORE_STRING_STATIC("+");
    case IR_OP_SUB:
    case IR_OP_NEG: return CORE_STRING_STATIC("-");
    case IR_OP_MUL: return CORE_STRING_STATIC("*");
    case IR_OP_DIV: return CORE_STRING_STATIC("/");
    case IR_OP_REM: return CORE_STRING_STATIC("%");
    case IR_OP_SHL: return CORE_STRING_STATIC("<<");
    case IR_OP_SHR: return CORE_STRING_STATIC(">>");
    default: return (core_string_t){0};
    }
}

static n00bb_operand_format_t
operand_format(const mtype_t *type)
{
    return type->is_string ? N00BB_OPERAND_STRING
        : type->is_char ? N00BB_OPERAND_CHAR
        : type->is_bool ? N00BB_OPERAND_BOOL
        : type->kind == KIND_F32 || type->kind == KIND_F64
            ? N00BB_OPERAND_FLOAT
        : type->is_signed ? N00BB_OPERAND_SIGNED : N00BB_OPERAND_UNSIGNED;
}

static uint32_t
operand_width(const mtype_t *type)
{
    if (type->kind == KIND_F32 || type->kind == KIND_F64) return 64;
    if (type->is_string) return 128;
    if (type->is_char) return 32;
    if (type->kind == KIND_MEMORY) return type->size * 8;
    uint32_t storage = type->is_bool ? 1 : type->size * 8;
    return type->machine_width && type->machine_width <= storage
        ? type->machine_width : storage;
}

static MIR_item_t
failure_site(fn_t *s, const failure_t *failure)
{
    n00bb_mir_lower_t *lower = s->lower;
    const ir_span_t *span = s->current ? &s->current->span : nullptr;
    core_string_t path = span && span->file >= 0
        ? ir_file_path(s->module, span->file) : (core_string_t){0};
    bool located = path.data && span->start_line > 0;
    th_print_options_t spelling = {
        .sequence = CORE_STRING_STATIC("Array"),
        .reference = CORE_STRING_STATIC("Ref"),
        .option_suffix = CORE_STRING_STATIC("?"),
        .omit_nil_failure = true,
    };
    core_string_t detail = failure->detail.data || !failure->detail_type
        ? failure->detail
        : th_print_with_options(ir_module_types(s->module),
                                failure->detail_type, &spelling);
    MIR_item_t operands = nullptr;
    if (failure->operand_count) {
        blob_t rows = {.refs = core_list_new(blob_ref_t)};
        for (uint32_t i = 0; i < failure->operand_count; i++) {
            blob_string(lower, &rows, failure->texts[i],
                        text_encoding(failure->texts[i]));
            uint32_t fields[2] = {
                operand_format(&failure->operands[i].type),
                operand_width(&failure->operands[i].type),
            };
            core_buffer_append(&rows.bytes, (const char *)fields,
                               sizeof fields);
        }
        operands = blob_emit(lower, &rows, "operands");
    }
    blob_t site = {.refs = core_list_new(blob_ref_t)};
    core_string_t texts[] = {
        located ? path : (core_string_t){0}, failure->text, detail,
    };
    for (size_t i = 0; i < 3; i++)
        blob_string(lower, &site, texts[i], text_encoding(texts[i]));
    uint32_t fields[4] = {
        failure->kind,
        located ? span->start_line : 0,
        located ? span->start_col : 0,
        failure->operand_count,
    };
    core_buffer_append(&site.bytes, (const char *)fields, sizeof fields);
    blob_align(&site, 8);
    if (operands)
        core_list_push(site.refs, ((blob_ref_t){site.bytes.byte_len,
                                                operands}));
    uint64_t none = 0;
    core_buffer_append(&site.bytes, (const char *)&none, sizeof none);
    return blob_emit(lower, &site, "site");
}

static void
emit_failure(fn_t *s, const failure_t *failure)
{
    MIR_item_t site = failure_site(s, failure);
    MIR_reg_t site_address = new_reg(s, MIR_T_I64);
    append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, site_address),
                           MIR_new_ref_op(s->ctx, site)));
    MIR_reg_t values = new_reg(s, MIR_T_I64);
    append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, values), I(s, 0)));
    if (failure->operand_count) {
        MIR_reg_t table = stack_slot(s, 16 * failure->operand_count);
        append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, values), R(s, table)));
        for (uint32_t i = 0; i < failure->operand_count; i++) {
            const slot_t *operand = &failure->operands[i];
            int64_t at = 16 * i;
            if (operand->type.kind == KIND_F32) {
                MIR_reg_t wide = new_reg(s, MIR_T_D);
                append(s, MIR_new_insn(s->ctx, MIR_F2D, R(s, wide),
                                       R(s, operand->reg)));
                append(s, MIR_new_insn(s->ctx, MIR_DMOV,
                    M(s, MIR_T_D, at, table), R(s, wide)));
                continue;
            }
            if (operand->type.kind == KIND_F64) {
                append(s, MIR_new_insn(s->ctx, MIR_DMOV,
                    M(s, MIR_T_D, at, table), R(s, operand->reg)));
                continue;
            }
            if (operand->type.kind == KIND_MEMORY) {
                copy_bytes(s, table, at, operand->reg, 0,
                           operand->type.size < 16 ? operand->type.size : 16);
                continue;
            }
            MIR_reg_t high = new_reg(s, MIR_T_I64);
            if (operand->type.is_signed)
                append(s, MIR_new_insn(s->ctx, MIR_RSH, R(s, high),
                                       R(s, operand->reg), I(s, 63)));
            else
                append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, high),
                                       I(s, 0)));
            append(s, MIR_new_insn(s->ctx, MIR_MOV,
                M(s, MIR_T_I64, at, table), R(s, operand->reg)));
            append(s, MIR_new_insn(s->ctx, MIR_MOV,
                M(s, MIR_T_I64, at + 8, table), R(s, high)));
        }
    }
    MIR_op_t args[] = {R(s, site_address), R(s, values)};
    call_helper(s, HELPER_FAILED, 0, args);
}

static void
failure_unless(fn_t *s, MIR_label_t ok, const failure_t *failure)
{
    emit_failure(s, failure);
    append(s, ok);
}

static bool
semantic_check(fn_t *s, MIR_reg_t value, const mtype_t *type,
               const failure_t *failure)
{
    if (type->kind != KIND_INT || type->width >= 64) return true;
    MIR_reg_t canonical = new_reg(s, MIR_T_I64);
    append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, canonical), R(s, value)));
    canonicalize(s, canonical, type);
    MIR_label_t ok = MIR_new_label(s->ctx);
    append(s, MIR_new_insn(s->ctx, MIR_BEQ, L(s, ok), R(s, canonical),
                           R(s, value)));
    failure_unless(s, ok, failure);
    return true;
}

static core_string_t
borrowed(const char *text)
{
    return core_string_borrow(text, strlen(text));
}

static bool
has_mod(const ir_instr_t *instruction, const char *mod)
{
    return ir_instr_has_mod(instruction, borrowed(mod));
}

static bool
mods_within(const ir_instr_t *instruction, const char *const *allowed,
            size_t count)
{
    for (uint32_t i = 0; i < instruction->n_mods; i++) {
        bool ok = false;
        for (size_t a = 0; a < count && !ok; a++)
            ok = core_string_eq(instruction->mods[i],
                                borrowed(allowed[a]));
        if (!ok) return false;
    }
    return true;
}

static bool
pointer_result(fn_t *s, const slot_t *result, MIR_reg_t pointer)
{
    if (s->emit)
        append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, result->reg),
                               R(s, pointer)));
    return true;
}

static bool
reject_pair(fn_t *s, const char *what, th_type *from, const mtype_t *a,
            th_type *to, const mtype_t *b)
{
    th_ctx *types = ir_module_types(s->module);
    core_string_t left = from ? th_print(types, from) : CORE_STRING_STATIC("?");
    core_string_t right = to ? th_print(types, to) : CORE_STRING_STATIC("?");
    return reject(s, "%s: %.*s (%d/%u%s) vs %.*s (%d/%u%s)", what,
                  (int)left.u8_bytes, left.data, a->kind, a->size,
                  a->is_box ? " box" : a->is_bitptr ? " bitptr" : "",
                  (int)right.u8_bytes, right.data, b->kind, b->size,
                  b->is_box ? " box" : b->is_bitptr ? " bitptr" : "");
}

static bool
lower_const(fn_t *s, ir_instr_t *instruction, slot_t *result)
{
    size_t length = 0;
    const uint8_t *bytes = ir_instr_const_bytes(instruction, &length);
    if (bytes) {
        if (!is_string_type(dest_type(instruction))
            || ir_annot_get(&instruction->annots,
                            CORE_STRING_STATIC("n00bb.rich.metadata")))
            return reject(s, "only plain string constants are supported");
        if (!s->emit) return true;
        ir_annot_t *modifier = ir_annot_get(&instruction->annots,
            CORE_STRING_STATIC("n00bb.literal.modifier"));
        core_string_t text = core_string_borrow((const char *)bytes, length);
        uint64_t encoding = modifier && modifier->kind == IR_ANNOT_STR
            && modifier->s.data
            && core_string_eq(modifier->s, CORE_STRING_STATIC("binary"))
            ? N00B_ABI_STRING_BINARY : text_encoding(text);
        blob_t blob = {.refs = core_list_new(blob_ref_t)};
        blob_string(s->lower, &blob, text, encoding);
        MIR_item_t item = blob_emit(s->lower, &blob, "string");
        MIR_reg_t address = new_reg(s, MIR_T_I64);
        append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, address),
                               MIR_new_ref_op(s->ctx, item)));
        copy_bytes(s, result->reg, 0, address, 0, 16);
        return true;
    }
    if (instruction->n_operands != 1
        || instruction->operands[0].kind != IR_OPD_CONST)
        return reject(s, "malformed constant");
    const ir_operand_t *literal = &instruction->operands[0];
    if (literal->lit.is_float) {
        if (result->type.kind != KIND_F32 && result->type.kind != KIND_F64)
            return reject(s, "float literal for a non-float type");
        if (!s->emit) return true;
        append(s, result->type.kind == KIND_F32
            ? MIR_new_insn(s->ctx, MIR_FMOV, R(s, result->reg),
                           MIR_new_float_op(s->ctx, (float)literal->lit.f))
            : MIR_new_insn(s->ctx, MIR_DMOV, R(s, result->reg),
                           MIR_new_double_op(s->ctx, literal->lit.f)));
        return true;
    }
    bool wide = result->type.kind == KIND_MEMORY && result->type.size == 16
        && !result->type.is_box && !result->type.is_bitptr
        && (result->type.machine_class == IR_CLASS_SINT
            || result->type.machine_class == IR_CLASS_UINT);
    if (result->type.kind != KIND_INT && result->type.kind != KIND_PTR
        && !wide)
        return reject_type(s, s->module, "the integer literal type",
                           dest_type(instruction));
    if (!s->emit) return true;
    if (wide) {
        ir_uint_t magnitude = literal->lit.i.mag;
        ir_uint_t value = literal->lit.i.neg ? 0 - magnitude : magnitude;
        append(s, MIR_new_insn(s->ctx, MIR_MOV, M(s, MIR_T_I64, 0,
                                                  result->reg),
                               I(s, (int64_t)(uint64_t)value)));
        append(s, MIR_new_insn(s->ctx, MIR_MOV, M(s, MIR_T_I64, 8,
                                                  result->reg),
                               I(s, (int64_t)(uint64_t)(value >> 64))));
        return true;
    }
    uint64_t magnitude = (uint64_t)literal->lit.i.mag;
    uint64_t value = literal->lit.i.neg ? 0 - magnitude : magnitude;
    append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, result->reg),
                           I(s, (int64_t)value)));
    canonicalize(s, result->reg, &result->type);
    return true;
}

static bool
lower_enum_const(fn_t *s, ir_instr_t *instruction, slot_t *result)
{
    if (instruction->n_operands != 2
        || instruction->operands[1].kind != IR_OPD_CONST
        || instruction->operands[1].lit.is_float
        || result->type.kind != KIND_INT)
        return result ? reject_type(s, s->module, "the enum constant type",
                                    dest_type(instruction))
                      : reject(s, "malformed enum constant");
    if (!s->emit) return true;
    const ir_lit_t *literal = &instruction->operands[1].lit.i;
    uint64_t magnitude = (uint64_t)literal->mag;
    append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, result->reg),
        I(s, (int64_t)(literal->neg ? 0 - magnitude : magnitude))));
    canonicalize(s, result->reg, &result->type);
    return true;
}

static bool
same_representation(const mtype_t *a, const mtype_t *b)
{
    return a->kind == b->kind && a->size == b->size
        && a->is_box == b->is_box && a->is_bitptr == b->is_bitptr
        && a->is_wide == b->is_wide
        && ((a->kind != KIND_INT && !a->is_wide)
            || (a->width == b->width && a->is_signed == b->is_signed));
}

static bool
matching_operands(fn_t *s, const ir_instr_t *instruction, uint32_t first,
                  slot_t *left, slot_t *right, const slot_t *result,
                  const char *why)
{
    if (!operand_value(s, instruction, first, left)
        || !operand_value(s, instruction, first + 1, right)) return false;
    if (!result || !same_representation(&left->type, &right->type)
        || !same_representation(&left->type, &result->type))
        return reject(s, "%s", why);
    return true;
}

static void
invariant_unless(fn_t *s, MIR_label_t ok, const char *text)
{
    failure_unless(s, ok, &(failure_t){
        .kind = N00BB_FAILURE_INVARIANT, .text = borrowed(text),
    });
}

static bool runtime_payload(fn_t *s, bool frame, MIR_reg_t index,
                            MIR_reg_t bits);
static bool call_runtime(fn_t *s, const char *qualified, const MIR_op_t *args,
                         uint32_t count);

static bool
copy_boxed_array(fn_t *s, const slot_t *value, slot_t *out)
{
    MIR_reg_t index = s->emit ? new_reg(s, MIR_T_I64) : 0;
    MIR_reg_t bits = s->emit ? new_reg(s, MIR_T_I64) : 0;
    if (s->emit) {
        append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, index),
                               M(s, MIR_T_U32, 4, value->reg)));
        append(s, MIR_new_insn(s->ctx, MIR_AND, R(s, index), R(s, index),
                               I(s, 0x7fffffff)));
    }
    if (!runtime_payload(s, false, index, bits)) return false;
    MIR_reg_t result = s->emit ? stack_slot(s, 16) : 0;
    if (s->emit) {
        zero_bytes(s, result, 16);
        append(s, MIR_new_insn(s->ctx, MIR_MOV, M(s, MIR_T_U32, 4, result),
                               R(s, index)));
        append(s, MIR_new_insn(s->ctx, MIR_MOV, M(s, MIR_T_I64, 8, result),
                               R(s, bits)));
    }
    MIR_op_t args[] = {R(s, value->reg), R(s, result)};
    if (!call_runtime(s, "sys.internal.gc.box_store.copy_array", args, 2))
        return false;
    *out = (slot_t){.type = value->type, .reg = result};
    return true;
}

static bool
copy_array(fn_t *s, const slot_t *value, th_type *type, slot_t *out)
{
    if (value->type.is_box) return copy_boxed_array(s, value, out);
    th_type *sequence = th_resolve(type);
    th_type *element = th_kind_of(sequence) == TH_SEQUENCE
        ? th_resolve(th_seq_elem(sequence)) : nullptr;
    mtype_t element_type;
    uint32_t index = 0;
    if (!element || value->type.kind != KIND_MEMORY
        || value->type.size != 16 || value->type.is_box
        || !type_info(s->module, element, &element_type)
        || element_type.is_box)
        return reject(s, "copying boxed arrays this way is not supported");
    if (!type_index_of(s, type, &index))
        return reject(s, "the array type has no type index");
    uint64_t packed = packed_element_width(s, element);
    if (packed > 64) return reject(s, "packed elements are too wide");
    if (!s->emit) return true;
    uint64_t alignment = element_type.align > 8 ? element_type.align : 8;
    MIR_reg_t result = stack_slot(s, 16);
    copy_bytes(s, result, 0, value->reg, 0, 16);
    MIR_reg_t descriptor = new_reg(s, MIR_T_I64);
    MIR_label_t done = MIR_new_label(s->ctx);
    append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, descriptor),
                           M(s, MIR_T_P, 8, value->reg)));
    append(s, MIR_new_insn(s->ctx, MIR_BF, L(s, done), R(s, descriptor)));
    MIR_reg_t count = new_reg(s, MIR_T_I64);
    MIR_reg_t rank = new_reg(s, MIR_T_I64);
    MIR_reg_t flat = new_reg(s, MIR_T_I64);
    append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, count),
                           M(s, MIR_T_I64, 0, descriptor)));
    append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, rank),
                           M(s, MIR_T_U32, 8, descriptor)));
    append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, flat),
                           M(s, MIR_T_U32, 12, descriptor)));
    MIR_label_t matched = MIR_new_label(s->ctx);
    append(s, MIR_new_insn(s->ctx, MIR_BEQ, L(s, matched), R(s, flat),
                           I(s, 1)));
    invariant_unless(s, matched,
                     "an array descriptor has an invalid flat rank");
    MIR_reg_t descriptor_bytes = new_reg(s, MIR_T_I64);
    MIR_reg_t data_offset = new_reg(s, MIR_T_I64);
    append(s, MIR_new_insn(s->ctx, MIR_MUL, R(s, descriptor_bytes),
                           R(s, rank), I(s, 8)));
    append(s, MIR_new_insn(s->ctx, MIR_ADD, R(s, descriptor_bytes),
        R(s, descriptor_bytes),
        I(s, sizeof(n00b_abi_array_descriptor_header_v1))));
    append(s, MIR_new_insn(s->ctx, MIR_ADD, R(s, data_offset),
        R(s, descriptor_bytes), I(s, (int64_t)alignment - 1)));
    append(s, MIR_new_insn(s->ctx, MIR_AND, R(s, data_offset),
        R(s, data_offset), I(s, ~((int64_t)alignment - 1))));
    MIR_reg_t data_bytes = new_reg(s, MIR_T_I64);
    MIR_label_t fits = MIR_new_label(s->ctx);
    if (packed) {
        MIR_reg_t flags = new_reg(s, MIR_T_I64);
        append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, flags),
                               M(s, MIR_T_U32, 16, descriptor)));
        MIR_label_t clean = MIR_new_label(s->ctx);
        MIR_reg_t invalid = new_reg(s, MIR_T_I64);
        append(s, MIR_new_insn(s->ctx, MIR_AND, R(s, invalid), R(s, flags),
            I(s, ~(int64_t)N00B_ABI_ARRAY_ORIGIN_BIT_MASK & 0xffffffff)));
        append(s, MIR_new_insn(s->ctx, MIR_BF, L(s, clean), R(s, invalid)));
        invariant_unless(s, clean,
                         "a packed array descriptor has invalid flags");
        append(s, MIR_new_insn(s->ctx, MIR_MUL, R(s, data_bytes),
                               R(s, count), I(s, (int64_t)packed)));
        append(s, MIR_new_insn(s->ctx, MIR_ADD, R(s, data_bytes),
                               R(s, data_bytes), R(s, flags)));
        append(s, MIR_new_insn(s->ctx, MIR_ADD, R(s, data_bytes),
                               R(s, data_bytes), I(s, 7)));
        append(s, MIR_new_insn(s->ctx, MIR_URSH, R(s, data_bytes),
                               R(s, data_bytes), I(s, 3)));
        append(s, MIR_new_insn(s->ctx, MIR_UBLE, L(s, fits), R(s, count),
            I(s, (int64_t)((UINT64_MAX >> 4) / packed))));
    }
    else {
        uint64_t stride = element_type.size ? element_type.size : 1;
        append(s, MIR_new_insn(s->ctx, MIR_MUL, R(s, data_bytes),
                               R(s, count), I(s, element_type.size)));
        append(s, MIR_new_insn(s->ctx, MIR_UBLE, L(s, fits), R(s, count),
            I(s, (int64_t)((UINT64_MAX >> 1) / stride))));
    }
    slot_t counted = {.type = {.kind = KIND_INT, .size = 8, .width = 64,
                               .machine_width = 64},
                      .reg = count};
    failure_unless(s, fits, &(failure_t){
        .kind = N00BB_FAILURE_ALLOCATION_SIZE, .detail_type = type,
        .operand_count = 1, .operands = {counted},
    });
    MIR_reg_t extent = new_reg(s, MIR_T_I64);
    MIR_label_t sized = MIR_new_label(s->ctx);
    append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, extent), R(s, data_bytes)));
    append(s, MIR_new_insn(s->ctx, MIR_BNE, L(s, sized), R(s, count),
                           I(s, 0)));
    append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, extent), I(s, 1)));
    append(s, sized);
    append(s, MIR_new_insn(s->ctx, MIR_ADD, R(s, extent), R(s, extent),
                           R(s, data_offset)));
    MIR_reg_t storage = allocate(s, index, R(s, extent), (uint32_t)alignment,
                                 R(s, descriptor));
    MIR_op_t header[] = {R(s, storage), R(s, descriptor),
                         R(s, descriptor_bytes)};
    call_helper(s, HELPER_MEMCPY, 0, header);
    MIR_reg_t data = new_reg(s, MIR_T_I64);
    MIR_reg_t source = new_reg(s, MIR_T_I64);
    append(s, MIR_new_insn(s->ctx, MIR_ADD, R(s, data), R(s, storage),
                           R(s, data_offset)));
    append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, source),
                           M(s, MIR_T_P, 0, value->reg)));
    MIR_op_t body[] = {R(s, data), R(s, source), R(s, data_bytes)};
    call_helper(s, HELPER_MEMCPY, 0, body);
    append(s, MIR_new_insn(s->ctx, MIR_MOV, M(s, MIR_T_P, 0, result),
                           R(s, data)));
    append(s, MIR_new_insn(s->ctx, MIR_MOV, M(s, MIR_T_P, 8, result),
                           R(s, storage)));
    append(s, done);
    *out = *value;
    out->reg = result;
    return true;
}

static bool
lower_copy(fn_t *s, ir_instr_t *instruction, slot_t *result)
{
    uint32_t count = instruction->n_operands;
    if (instruction->op == IR_OP_CONSUME ? count != 1 && count != 2
                                         : count != 1)
        return reject(s, "malformed copy");
    slot_t source;
    if (!operand_value(s, instruction, 0, &source)) return false;
    if (source.type.kind == KIND_VOID) return true;
    if (!result) return reject(s, "copy has no result");
    if (!same_representation(&source.type, &result->type))
        return reject(s, "copy between different representations");
    if (instruction->op == IR_OP_COPY && ir_instr_is_fresh(instruction)
        && source.type.kind == KIND_MEMORY) {
        uint32_t index = 0;
        if (!type_index_of(s, dest_type(instruction), &index))
            return reject(s, "the literal's type has no type index");
        MIR_reg_t copy = s->emit ? stack_slot(s, source.type.size) : 0;
        MIR_op_t args[] = {R(s, source.reg), R(s, copy), I(s, index)};
        if (!call_runtime(s, "sys.internal.marshal.copy_literal", args, 3))
            return false;
        source.reg = copy;
    }
    ir_annot_t *promoted = ir_annot_get(&instruction->annots,
        CORE_STRING_STATIC("ir.promoted_local_write"));
    bool copies = instruction->op == IR_OP_COPY
        && (instruction->dest_kind == IR_DEST_LOCAL
            || (promoted && promoted->kind == IR_ANNOT_BOOL && promoted->b));
    if (copies && th_kind_of(th_resolve(dest_type(instruction)))
            == TH_SEQUENCE
        && !n00bb_sequence_transfers_storage(instruction->operands[0].value)
        && !copy_array(s, &source, dest_type(instruction), &source))
        return false;
    ir_value_t *cleared = instruction->op == IR_OP_CONSUME && count == 2
        && instruction->operands[1].kind == IR_OPD_VALUE
        ? instruction->operands[1].value : nullptr;
    if (cleared && cleared->kind != IR_VAL_LOCAL) cleared = nullptr;
    if (!s->emit) return true;
    move_value(s, result->reg, &source);
    if (cleared) {
        slot_t *local = &s->locals[cleared->local->index];
        if (local->type.kind == KIND_MEMORY)
            zero_bytes(s, local->reg, local->type.size);
        else
            append(s, MIR_new_insn(s->ctx, MIR_MOV,
                M(s, MIR_T_I64, 0, local->reg), I(s, 0)));
    }
    return true;
}

static bool
is_wide_int(const mtype_t *type)
{
    return type->is_wide || (type->kind == KIND_INT && !type->is_bool);
}

static MIR_reg_t
wide_operand(fn_t *s, const slot_t *value)
{
    if (value->type.kind == KIND_MEMORY) return value->reg;
    MIR_reg_t slot = stack_slot(s, 16);
    MIR_reg_t high = new_reg(s, MIR_T_I64);
    if (value->type.is_signed)
        append(s, MIR_new_insn(s->ctx, MIR_RSH, R(s, high),
                               R(s, value->reg), I(s, 63)));
    else
        append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, high), I(s, 0)));
    append(s, MIR_new_insn(s->ctx, MIR_MOV, M(s, MIR_T_I64, 0, slot),
                           R(s, value->reg)));
    append(s, MIR_new_insn(s->ctx, MIR_MOV, M(s, MIR_T_I64, 8, slot),
                           R(s, high)));
    return slot;
}

static MIR_reg_t
wide_target(fn_t *s, const slot_t *result)
{
    return result->type.kind == KIND_MEMORY ? result->reg : stack_slot(s, 16);
}

static void
wide_finish(fn_t *s, const slot_t *result, MIR_reg_t target)
{
    if (result->type.kind == KIND_MEMORY) return;
    append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, result->reg),
                           M(s, MIR_T_I64, 0, target)));
    canonicalize(s, result->reg, &result->type);
}

static void
wide_status(fn_t *s, MIR_reg_t status, int64_t code, const failure_t *failure)
{
    if (!failure) return;
    MIR_label_t skip = MIR_new_label(s->ctx);
    append(s, MIR_new_insn(s->ctx, MIR_BNE, L(s, skip), R(s, status),
                           I(s, code)));
    failure_unless(s, skip, failure);
}

static void
wide_call(fn_t *s, int64_t operation, const slot_t *result,
          const slot_t *left, const slot_t *right, const mtype_t *type,
          int64_t checked, const failure_t *overflow, const failure_t *zero,
          const failure_t *shift)
{
    MIR_reg_t target = wide_target(s, result);
    MIR_reg_t status = new_reg(s, MIR_T_I64);
    MIR_op_t args[] = {
        I(s, operation), R(s, target), R(s, wide_operand(s, left)),
        right ? R(s, wide_operand(s, right)) : I(s, 0),
        I(s, type->width ? type->width : type->size * 8),
        I(s, type->is_signed), I(s, checked),
    };
    call_helper(s, HELPER_WIDE, status, args);
    wide_status(s, status, N00B_JIT_WIDE_OVERFLOW, overflow);
    wide_status(s, status, N00B_JIT_WIDE_ZERO, zero);
    wide_status(s, status, N00B_JIT_WIDE_SHIFT, shift);
    wide_finish(s, result, target);
}

static bool
lower_wide_arithmetic(fn_t *s, ir_instr_t *instruction, slot_t *result,
                      const slot_t *left, const slot_t *right)
{
    if (!s->emit) return true;
    ir_op_t op = instruction->op;
    th_type *detail = instruction->operands[0].value->type;
    failure_t overflow = {
        .kind = N00BB_FAILURE_OVERFLOW, .text = operator_text(op),
        .detail_type = detail, .operand_count = right ? 2 : 1,
        .operands = {*left},
    };
    if (right) overflow.operands[1] = *right;
    failure_t zero = {
        .kind = op == IR_OP_DIV ? N00BB_FAILURE_DIVIDE_BY_ZERO
                                : N00BB_FAILURE_REMAINDER_BY_ZERO,
        .detail_type = detail, .operand_count = 1, .operands = {*left},
    };
    bool division = op == IR_OP_DIV || op == IR_OP_REM;
    int64_t operation = op == IR_OP_ADD ? N00B_JIT_WIDE_ADD
        : op == IR_OP_SUB ? N00B_JIT_WIDE_SUB
        : op == IR_OP_MUL ? N00B_JIT_WIDE_MUL
        : op == IR_OP_DIV ? N00B_JIT_WIDE_DIV
        : op == IR_OP_REM ? N00B_JIT_WIDE_REM : N00B_JIT_WIDE_NEG;
    bool checked = division ? instruction->n_mods != 0
                            : has_mod(instruction, "trap");
    wide_call(s, operation, result, left, right, &left->type, checked,
              checked || division ? &overflow : nullptr,
              division ? &zero : nullptr, nullptr);
    return true;
}

static bool
lower_arithmetic(fn_t *s, ir_instr_t *instruction, slot_t *result)
{
    static const char *const allowed[] = {"trap", "wrap"};
    if (!mods_within(instruction, allowed, 2)
        || (has_mod(instruction, "trap") && has_mod(instruction, "wrap")))
        return reject(s, "unsupported modifiers");
    slot_t left, right;
    if (!matching_operands(s, instruction, 0, &left, &right, result,
                           "operands differ in representation"))
        return false;
    ir_op_t op = instruction->op;
    bool floating = left.type.kind == KIND_F32 || left.type.kind == KIND_F64;
    if (floating) {
        if (instruction->n_mods || op == IR_OP_REM)
            return reject(s, "unsupported float arithmetic");
        if (!s->emit) return true;
        bool single = left.type.kind == KIND_F32;
        MIR_insn_code_t code = op == IR_OP_ADD ? (single ? MIR_FADD : MIR_DADD)
            : op == IR_OP_SUB ? (single ? MIR_FSUB : MIR_DSUB)
            : op == IR_OP_MUL ? (single ? MIR_FMUL : MIR_DMUL)
            : (single ? MIR_FDIV : MIR_DDIV);
        append(s, MIR_new_insn(s->ctx, code, R(s, result->reg),
                               R(s, left.reg), R(s, right.reg)));
        return true;
    }
    if (left.type.is_wide)
        return lower_wide_arithmetic(s, instruction, result, &left, &right);
    if (left.type.kind != KIND_INT || left.type.is_bool)
        return reject(s, "arithmetic on a non-integer");
    if (!s->emit) return true;
    bool trap = has_mod(instruction, "trap");
    bool is_signed = left.type.is_signed;
    failure_t overflow = {
        .kind = N00BB_FAILURE_OVERFLOW, .text = operator_text(op),
        .detail_type = instruction->operands[0].value->type,
        .operand_count = 2, .operands = {left, right},
    };
    if (op == IR_OP_DIV || op == IR_OP_REM) {
        MIR_label_t nonzero = MIR_new_label(s->ctx);
        append(s, MIR_new_insn(s->ctx, MIR_BNE, L(s, nonzero),
                               R(s, right.reg), I(s, 0)));
        failure_unless(s, nonzero, &(failure_t){
            .kind = op == IR_OP_DIV ? N00BB_FAILURE_DIVIDE_BY_ZERO
                                    : N00BB_FAILURE_REMAINDER_BY_ZERO,
            .detail_type = overflow.detail_type,
            .operand_count = 1, .operands = {left},
        });
        if (is_signed && left.type.width == 64) {
            MIR_label_t ok = MIR_new_label(s->ctx);
            append(s, MIR_new_insn(s->ctx, MIR_BNE, L(s, ok),
                                   R(s, right.reg), I(s, -1)));
            append(s, MIR_new_insn(s->ctx, MIR_BNE, L(s, ok),
                                   R(s, left.reg), I(s, INT64_MIN)));
            failure_unless(s, ok, &overflow);
        }
        MIR_insn_code_t code = op == IR_OP_DIV
            ? (is_signed ? MIR_DIV : MIR_UDIV)
            : (is_signed ? MIR_MOD : MIR_UMOD);
        append(s, MIR_new_insn(s->ctx, code, R(s, result->reg),
                               R(s, left.reg), R(s, right.reg)));
        if (is_signed && left.type.size < 8) {
            mtype_t storage = left.type;
            storage.width = storage.size * 8;
            semantic_check(s, result->reg, &storage, &overflow);
        }
        if (instruction->n_mods)
            semantic_check(s, result->reg, &result->type, &overflow);
        canonicalize(s, result->reg, &result->type);
        return true;
    }
    MIR_insn_code_t code = op == IR_OP_ADD ? MIR_ADD
        : op == IR_OP_SUB ? MIR_SUB : MIR_MUL;
    if (!trap) {
        append(s, MIR_new_insn(s->ctx, code, R(s, result->reg),
                               R(s, left.reg), R(s, right.reg)));
        canonicalize(s, result->reg, &result->type);
        return true;
    }
    MIR_label_t ok = MIR_new_label(s->ctx);
    if (is_signed) {
        MIR_insn_code_t checked = op == IR_OP_ADD ? MIR_ADDO
            : op == IR_OP_SUB ? MIR_SUBO : MIR_MULO;
        append(s, MIR_new_insn(s->ctx, checked, R(s, result->reg),
                               R(s, left.reg), R(s, right.reg)));
        append(s, MIR_new_insn(s->ctx, MIR_BNO, L(s, ok)));
    } else if (op == IR_OP_MUL) {
        append(s, MIR_new_insn(s->ctx, MIR_UMULO, R(s, result->reg),
                               R(s, left.reg), R(s, right.reg)));
        append(s, MIR_new_insn(s->ctx, MIR_UBNO, L(s, ok)));
    } else {
        append(s, MIR_new_insn(s->ctx, code, R(s, result->reg),
                               R(s, left.reg), R(s, right.reg)));
        append(s, op == IR_OP_ADD
            ? MIR_new_insn(s->ctx, MIR_UBGE, L(s, ok), R(s, result->reg),
                           R(s, left.reg))
            : MIR_new_insn(s->ctx, MIR_UBGE, L(s, ok), R(s, left.reg),
                           R(s, right.reg)));
    }
    failure_unless(s, ok, &overflow);
    semantic_check(s, result->reg, &result->type, &overflow);
    return true;
}

static bool
lower_negate(fn_t *s, ir_instr_t *instruction, slot_t *result)
{
    static const char *const allowed[] = {"trap"};
    if (!mods_within(instruction, allowed, 1))
        return reject(s, "unsupported modifiers");
    slot_t value;
    if (!operand_value(s, instruction, 0, &value)) return false;
    if (!result || !same_representation(&value.type, &result->type))
        return reject(s, "operand differs in representation");
    if (value.type.kind == KIND_F32 || value.type.kind == KIND_F64) {
        if (instruction->n_mods) return reject(s, "checked float negation");
        if (!s->emit) return true;
        append(s, MIR_new_insn(s->ctx,
            value.type.kind == KIND_F32 ? MIR_FNEG : MIR_DNEG,
            R(s, result->reg), R(s, value.reg)));
        return true;
    }
    if (value.type.is_wide)
        return lower_wide_arithmetic(s, instruction, result, &value,
                                     nullptr);
    if (value.type.kind != KIND_INT || value.type.is_bool)
        return reject(s, "negation of a non-integer");
    if (!s->emit) return true;
    failure_t overflow = {
        .kind = N00BB_FAILURE_OVERFLOW, .text = operator_text(IR_OP_NEG),
        .detail_type = instruction->operands[0].value->type,
        .operand_count = 1, .operands = {value},
    };
    if (!instruction->n_mods) {
        append(s, MIR_new_insn(s->ctx, MIR_NEG, R(s, result->reg),
                               R(s, value.reg)));
        canonicalize(s, result->reg, &result->type);
        return true;
    }
    MIR_label_t ok = MIR_new_label(s->ctx);
    if (value.type.is_signed) {
        MIR_reg_t zero = new_reg(s, MIR_T_I64);
        append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, zero), I(s, 0)));
        append(s, MIR_new_insn(s->ctx, MIR_SUBO, R(s, result->reg),
                               R(s, zero), R(s, value.reg)));
        append(s, MIR_new_insn(s->ctx, MIR_BNO, L(s, ok)));
    } else {
        append(s, MIR_new_insn(s->ctx, MIR_NEG, R(s, result->reg),
                               R(s, value.reg)));
        append(s, MIR_new_insn(s->ctx, MIR_BEQ, L(s, ok), R(s, value.reg),
                               I(s, 0)));
    }
    failure_unless(s, ok, &overflow);
    semantic_check(s, result->reg, &result->type, &overflow);
    return true;
}

static bool
lower_bitwise(fn_t *s, ir_instr_t *instruction, slot_t *result)
{
    if (instruction->n_mods) return reject(s, "unsupported modifiers");
    slot_t left, right;
    if (!matching_operands(s, instruction, 0, &left, &right, result,
                           "bitwise operands must be matching integers"))
        return false;
    if (left.type.is_wide) {
        if (s->emit)
            wide_call(s, instruction->op == IR_OP_AND ? N00B_JIT_WIDE_AND
                : instruction->op == IR_OP_OR ? N00B_JIT_WIDE_OR
                : N00B_JIT_WIDE_XOR, result, &left, &right, &left.type, 0,
                nullptr, nullptr, nullptr);
        return true;
    }
    if (left.type.kind != KIND_INT)
        return reject(s, "bitwise operands must be matching integers");
    if (!s->emit) return true;
    MIR_insn_code_t code = instruction->op == IR_OP_AND ? MIR_AND
        : instruction->op == IR_OP_OR ? MIR_OR : MIR_XOR;
    append(s, MIR_new_insn(s->ctx, code, R(s, result->reg), R(s, left.reg),
                           R(s, right.reg)));
    canonicalize(s, result->reg, &result->type);
    return true;
}

static bool
lower_not(fn_t *s, ir_instr_t *instruction, slot_t *result)
{
    if (instruction->n_mods) return reject(s, "unsupported modifiers");
    slot_t value;
    if (!operand_value(s, instruction, 0, &value)) return false;
    if (result && value.type.is_wide
        && same_representation(&value.type, &result->type)) {
        if (s->emit)
            wide_call(s, N00B_JIT_WIDE_NOT, result, &value, nullptr,
                      &value.type, 0, nullptr, nullptr, nullptr);
        return true;
    }
    if (!result || value.type.kind != KIND_INT
        || !same_representation(&value.type, &result->type))
        return reject(s, "not of a non-integer");
    if (!s->emit) return true;
    append(s, MIR_new_insn(s->ctx, MIR_XOR, R(s, result->reg),
                           R(s, value.reg), I(s, -1)));
    canonicalize(s, result->reg, &result->type);
    return true;
}

static bool
lower_compare(fn_t *s, ir_instr_t *instruction, slot_t *result)
{
    slot_t left, right;
    if (!operand_value(s, instruction, 0, &left)
        || !operand_value(s, instruction, 1, &right)) return false;
    if (!result || result->type.kind != KIND_INT
        || !same_representation(&left.type, &right.type))
        return reject(s, "compared operands differ in representation");
    ir_op_t op = instruction->op;
    bool equality = op == IR_OP_EQ || op == IR_OP_NE;
    if (left.type.is_wide) {
        if (!s->emit) return true;
        MIR_reg_t order = new_reg(s, MIR_T_I64);
        MIR_op_t args[] = {R(s, left.reg), R(s, right.reg),
                           I(s, left.type.is_signed)};
        call_helper(s, HELPER_WIDE_COMPARE, order, args);
        MIR_insn_code_t code = op == IR_OP_EQ ? MIR_EQS
            : op == IR_OP_NE ? MIR_NES : op == IR_OP_LT ? MIR_LTS
            : op == IR_OP_LE ? MIR_LES : op == IR_OP_GT ? MIR_GTS : MIR_GES;
        append(s, MIR_new_insn(s->ctx, code, R(s, result->reg),
                               R(s, order), I(s, 0)));
        return true;
    }
    if (left.type.kind == KIND_MEMORY || left.type.kind == KIND_VOID
        || (left.type.kind == KIND_PTR && !equality))
        return reject(s, "unsupported comparison operands");
    if (!s->emit) return true;
    MIR_insn_code_t code;
    if (left.type.kind == KIND_F32 || left.type.kind == KIND_F64) {
        bool single = left.type.kind == KIND_F32;
        code = op == IR_OP_EQ ? (single ? MIR_FEQ : MIR_DEQ)
            : op == IR_OP_NE ? (single ? MIR_FNE : MIR_DNE)
            : op == IR_OP_LT ? (single ? MIR_FLT : MIR_DLT)
            : op == IR_OP_LE ? (single ? MIR_FLE : MIR_DLE)
            : op == IR_OP_GT ? (single ? MIR_FGT : MIR_DGT)
            : (single ? MIR_FGE : MIR_DGE);
    } else {
        bool is_signed = left.type.is_signed;
        code = op == IR_OP_EQ ? MIR_EQ : op == IR_OP_NE ? MIR_NE
            : op == IR_OP_LT ? (is_signed ? MIR_LT : MIR_ULT)
            : op == IR_OP_LE ? (is_signed ? MIR_LE : MIR_ULE)
            : op == IR_OP_GT ? (is_signed ? MIR_GT : MIR_UGT)
            : (is_signed ? MIR_GE : MIR_UGE);
    }
    append(s, MIR_new_insn(s->ctx, code, R(s, result->reg), R(s, left.reg),
                           R(s, right.reg)));
    return true;
}

static bool
lower_select(fn_t *s, ir_instr_t *instruction, slot_t *result)
{
    slot_t condition, yes, no;
    if (!operand_value(s, instruction, 0, &condition)
        || !matching_operands(s, instruction, 1, &yes, &no, result,
                              "select arms differ in representation"))
        return false;
    if (condition.type.kind != KIND_INT)
        return reject(s, "select on a non-boolean");
    if (!s->emit) return true;
    MIR_label_t take_no = MIR_new_label(s->ctx);
    MIR_label_t done = MIR_new_label(s->ctx);
    append(s, MIR_new_insn(s->ctx, MIR_BF, L(s, take_no),
                           R(s, condition.reg)));
    move_value(s, result->reg, &yes);
    append(s, MIR_new_insn(s->ctx, MIR_JMP, L(s, done)));
    append(s, take_no);
    move_value(s, result->reg, &no);
    append(s, done);
    return true;
}

static bool
lower_cast(fn_t *s, ir_instr_t *instruction, slot_t *result)
{
    slot_t source;
    if (!operand_value(s, instruction, 0, &source)) return false;
    if (!result) return reject(s, "cast has no result");
    const mtype_t *from = &source.type;
    const mtype_t *to = &result->type;
    bool from_float = from->kind == KIND_F32 || from->kind == KIND_F64;
    bool to_float = to->kind == KIND_F32 || to->kind == KIND_F64;
    bool from_int = from->kind == KIND_INT && !from->is_bool;
    bool to_int = to->kind == KIND_INT && !to->is_bool;
    if (from_int && to_float) {
        static const char *const allowed[] = {"nearest"};
        if (instruction->n_mods != 1 || !mods_within(instruction, allowed, 1))
            return reject(s, "integer to float needs `nearest`");
        if (!s->emit) return true;
        MIR_insn_code_t code = to->kind == KIND_F32
            ? (from->is_signed ? MIR_I2F : MIR_UI2F)
            : (from->is_signed ? MIR_I2D : MIR_UI2D);
        append(s, MIR_new_insn(s->ctx, code, R(s, result->reg),
                               R(s, source.reg)));
        return true;
    }
    if (from_float && to_float) {
        if (!s->emit) return true;
        if (from->kind == to->kind)
            move_value(s, result->reg, &source);
        else
            append(s, MIR_new_insn(s->ctx,
                from->kind == KIND_F32 ? MIR_F2D : MIR_D2F,
                R(s, result->reg), R(s, source.reg)));
        return true;
    }
    if (from_float && to_int) {
        static const char *const allowed[] = {"trap", "to_zero"};
        if (instruction->n_mods != 2 || !mods_within(instruction, allowed, 2))
            return reject(s, "float to integer needs `trap to_zero`");
        if (!s->emit) return true;
        double upper = 1.0;
        for (uint32_t bit = to->is_signed ? 1 : 0; bit < to->size * 8; bit++)
            upper *= 2.0;
        double lower = to->is_signed ? -upper : 0.0;
        bool single = from->kind == KIND_F32;
        MIR_reg_t wide = source.reg;
        if (single) {
            wide = new_reg(s, MIR_T_D);
            append(s, MIR_new_insn(s->ctx, MIR_F2D, R(s, wide),
                                   R(s, source.reg)));
        }
        MIR_label_t bad = MIR_new_label(s->ctx);
        MIR_label_t ok = MIR_new_label(s->ctx);
        double below = lower - 1.0;
        bool open_lower = below != lower;
        append(s, MIR_new_insn(s->ctx, open_lower ? MIR_DBLE : MIR_DBLT,
            L(s, bad), R(s, wide),
            MIR_new_double_op(s->ctx, open_lower ? below : lower)));
        append(s, MIR_new_insn(s->ctx, MIR_DBLT, L(s, ok), R(s, wide),
                               MIR_new_double_op(s->ctx, upper)));
        append(s, bad);
        slot_t floating = {.type = {.kind = KIND_F64}, .reg = wide};
        failure_unless(s, ok, &(failure_t){
            .kind = N00BB_FAILURE_CAST,
            .detail_type = dest_type(instruction),
            .operand_count = 1, .operands = {floating},
        });
        if (to->is_signed || to->size != 8) {
            append(s, MIR_new_insn(s->ctx, MIR_D2I,
                                   R(s, result->reg), R(s, wide)));
            canonicalize(s, result->reg, to);
            return true;
        }
        double half = 9223372036854775808.0;
        MIR_label_t high = MIR_new_label(s->ctx);
        MIR_label_t done = MIR_new_label(s->ctx);
        append(s, MIR_new_insn(s->ctx, MIR_DBGE, L(s, high), R(s, wide),
                               MIR_new_double_op(s->ctx, half)));
        append(s, MIR_new_insn(s->ctx, MIR_D2I, R(s, result->reg),
                               R(s, wide)));
        append(s, MIR_new_insn(s->ctx, MIR_JMP, L(s, done)));
        append(s, high);
        MIR_reg_t reduced = new_reg(s, MIR_T_D);
        append(s, MIR_new_insn(s->ctx, MIR_DSUB, R(s, reduced), R(s, wide),
                               MIR_new_double_op(s->ctx, half)));
        append(s, MIR_new_insn(s->ctx, MIR_D2I, R(s, result->reg),
                               R(s, reduced)));
        append(s, MIR_new_insn(s->ctx, MIR_XOR, R(s, result->reg),
                               R(s, result->reg), I(s, INT64_MIN)));
        append(s, done);
        return true;
    }
    if ((from->is_wide || to->is_wide) && is_wide_int(from)
        && is_wide_int(to)) {
        static const char *const wide_allowed[] = {"trap", "wrap"};
        if (instruction->n_mods > 1
            || !mods_within(instruction, wide_allowed, 2))
            return reject(s, "unsupported cast modifiers");
        if (!s->emit) return true;
        MIR_reg_t target = wide_target(s, result);
        MIR_reg_t status = new_reg(s, MIR_T_I64);
        bool checked = has_mod(instruction, "trap");
        MIR_op_t args[] = {
            R(s, target), R(s, wide_operand(s, &source)),
            I(s, from->is_signed), I(s, to->width ? to->width : to->size * 8),
            I(s, to->is_signed), I(s, checked),
        };
        call_helper(s, HELPER_WIDE_CAST, status, args);
        failure_t range = {
            .kind = N00BB_FAILURE_CAST, .detail_type = dest_type(instruction),
            .operand_count = 1, .operands = {source},
        };
        if (checked)
            wide_status(s, status, N00B_JIT_WIDE_OVERFLOW, &range);
        wide_finish(s, result, target);
        return true;
    }
    if (!from_int || !to_int)
        return reject_pair(s, "unsupported cast",
                           instruction->operands[0].value->type, from,
                           dest_type(instruction), to);
    static const char *const allowed[] = {"trap", "wrap"};
    if (instruction->n_mods > 1 || !mods_within(instruction, allowed, 2))
        return reject(s, "unsupported cast modifiers");
    if (!s->emit) return true;
    bool checked = has_mod(instruction, "trap");
    failure_t range = {
        .kind = N00BB_FAILURE_CAST,
        .detail_type = dest_type(instruction),
        .operand_count = 1, .operands = {source},
    };
    if (checked && from->is_signed && !to->is_signed) {
        MIR_label_t ok = MIR_new_label(s->ctx);
        append(s, MIR_new_insn(s->ctx, MIR_BGE, L(s, ok), R(s, source.reg),
                               I(s, 0)));
        failure_unless(s, ok, &range);
    }
    append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, result->reg),
                           R(s, source.reg)));
    canonicalize(s, result->reg, to);
    if (checked) {
        MIR_label_t ok = MIR_new_label(s->ctx);
        append(s, MIR_new_insn(s->ctx, MIR_BEQ, L(s, ok), R(s, result->reg),
                               R(s, source.reg)));
        if (!from->is_signed && to->is_signed && to->width == 64)
            append(s, MIR_new_insn(s->ctx, MIR_BGE, L(s, ok),
                                   R(s, result->reg), I(s, 0)));
        failure_unless(s, ok, &range);
    }
    return true;
}

static bool adapt_value(fn_t *s, const slot_t *value, th_type *from,
                        th_type *to, const mtype_t *target, bool in_frame,
                        slot_t *out);

static bool
lower_same_bits(fn_t *s, ir_instr_t *instruction, slot_t *result)
{
    slot_t source;
    if (!operand_value(s, instruction, 0, &source)) return false;
    if (!result) return reject(s, "cast has no result");
    if (source.type.kind == KIND_VOID && result->type.kind == KIND_VOID)
        return true;
    if ((source.type.is_box && !result->type.is_box
         && result->type.kind != KIND_MEMORY)
        || (source.type.kind == KIND_PTR && result->type.is_box)) {
        slot_t adapted;
        if (!adapt_value(s, &source, instruction->operands[0].value->type,
                         dest_type(instruction), &result->type, false,
                         &adapted)) return false;
        if (s->emit) move_value(s, result->reg, &adapted);
        return true;
    }
    if (source.type.size != result->type.size)
        return reject(s, "representations differ in size");
    if (!s->emit) return true;
    if (source.type.kind == result->type.kind
        || (source.type.kind != KIND_F32 && source.type.kind != KIND_F64
            && result->type.kind != KIND_F32
            && result->type.kind != KIND_F64
            && source.type.kind != KIND_MEMORY
            && result->type.kind != KIND_MEMORY)) {
        if (result->type.kind == KIND_MEMORY)
            copy_bytes(s, result->reg, 0, source.reg, 0, result->type.size);
        else
            append(s, MIR_new_insn(s->ctx,
                result->type.kind == KIND_F32 ? MIR_FMOV
                    : result->type.kind == KIND_F64 ? MIR_DMOV : MIR_MOV,
                R(s, result->reg), R(s, source.reg)));
        canonicalize(s, result->reg, &result->type);
        return true;
    }
    MIR_reg_t scratch = stack_slot(s, 16);
    store_value(s, scratch, 0, &source);
    load_value(s, result, scratch, 0);
    canonicalize(s, result->reg, &result->type);
    return true;
}

static bool
lower_undef(fn_t *s, slot_t *result)
{
    if (!result || !s->emit || result->type.kind == KIND_VOID) return true;
    if (result->type.kind == KIND_MEMORY)
        zero_bytes(s, result->reg, result->type.size);
    else if (result->type.kind == KIND_F32)
        append(s, MIR_new_insn(s->ctx, MIR_FMOV, R(s, result->reg),
                               MIR_new_float_op(s->ctx, 0.0f)));
    else if (result->type.kind == KIND_F64)
        append(s, MIR_new_insn(s->ctx, MIR_DMOV, R(s, result->reg),
                               MIR_new_double_op(s->ctx, 0.0)));
    else
        append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, result->reg), I(s, 0)));
    return true;
}

typedef struct {
    const ir_final_member_layout_t *layout;
    th_type *type;
    mtype_t value;
    int64_t offset;
    uint32_t start;
    uint32_t bits;
} member_t;

static bool
member_access(fn_t *s, th_type *record, core_string_t name, member_t *out)
{
    *out = (member_t){0};
    const ir_final_layout_t *layout = final_layout(s->module, record);
    for (size_t i = 0; layout && i < layout->n_members; i++) {
        const ir_final_member_layout_t *member = &layout->members[i];
        if (!member->name.data || !core_string_eq(member->name, name))
            continue;
        th_type *definition = ir_type_definition(s->module, record);
        if (!definition) definition = th_resolve(record);
        th_type *field = definition
            && th_kind_of(definition) == TH_RECORD
            ? th_record_lookup(definition, name) : nullptr;
        out->layout = member;
        out->type = field ? field : member->type;
        out->offset = (int64_t)(member->bit_offset / 8);
        out->start = (uint32_t)(member->bit_offset % 8);
        if (member->inline_element_count)
            return !out->start && member->inline_element_stride_bits % 8 == 0;
        if (!type_info(s->module, out->type, &out->value)) return false;
        if (out->value.kind == KIND_VOID) return true;
        uint64_t width = n00bb_packed_value_width(s->module, out->type);
        bool narrow = out->value.kind == KIND_INT
            && width && width < out->value.size * 8u;
        if (!narrow) return !out->start;
        if (width > 64) return false;
        out->bits = (uint32_t)width;
        return true;
    }
    static const ir_final_member_layout_t empty = {0};
    th_type *definition = ir_type_definition(s->module, record);
    if (!definition) definition = th_resolve(record);
    th_type *field = definition && th_kind_of(definition) == TH_RECORD
        ? th_record_lookup(definition, name) : nullptr;
    if (!field || !type_info(s->module, field, &out->value)
        || out->value.kind != KIND_VOID) return false;
    out->layout = &empty;
    out->type = field;
    return true;
}

static const ir_final_member_layout_t *
member_layout(fn_t *s, th_type *record, core_string_t name, mtype_t *type)
{
    member_t member;
    if (!member_access(s, record, name, &member) || member.bits
        || member.layout->inline_element_count) return nullptr;
    *type = member.value;
    return member.layout;
}

static void
packed_load(fn_t *s, slot_t *into, MIR_reg_t base, const member_t *member)
{
    MIR_reg_t at = new_reg(s, MIR_T_I64);
    append(s, MIR_new_insn(s->ctx, MIR_ADD, R(s, at), R(s, base),
                           I(s, member->offset)));
    MIR_op_t args[] = {R(s, at), I(s, member->start), I(s, member->bits)};
    call_helper(s, HELPER_BITS_LOAD, into->reg, args);
    if (into->type.is_signed && !into->type.is_bool) {
        append(s, MIR_new_insn(s->ctx, MIR_LSH, R(s, into->reg),
            R(s, into->reg), I(s, 64 - member->bits)));
        append(s, MIR_new_insn(s->ctx, MIR_RSH, R(s, into->reg),
            R(s, into->reg), I(s, 64 - member->bits)));
    }
    canonicalize(s, into->reg, &into->type);
}

static void
packed_store(fn_t *s, MIR_reg_t base, const member_t *member,
             const slot_t *value)
{
    MIR_reg_t at = new_reg(s, MIR_T_I64);
    append(s, MIR_new_insn(s->ctx, MIR_ADD, R(s, at), R(s, base),
                           I(s, member->offset)));
    MIR_op_t args[] = {R(s, at), I(s, member->start), I(s, member->bits),
                       R(s, value->reg)};
    call_helper(s, HELPER_BITS_STORE, 0, args);
}

static bool
scalar_member(fn_t *s, ir_instr_t *instruction, const slot_t *record,
              member_t *member)
{
    if (record->type.kind != KIND_MEMORY
        || !member_access(s, instruction->operands[0].value->type,
                          instruction->operands[1].name, member))
        return reject(s, "the record member has no MIR layout");
    if (member->layout->inline_element_count
        && instruction->op != IR_OP_EXTRACT)
        return reject(s, "inline array fields are not supported yet");
    return true;
}

static void
write_array(fn_t *s, MIR_reg_t to, MIR_reg_t data, MIR_reg_t storage)
{
    append(s, MIR_new_insn(s->ctx, MIR_MOV, M(s, MIR_T_P, 0, to),
                           R(s, data)));
    append(s, MIR_new_insn(s->ctx, MIR_MOV, M(s, MIR_T_P, 8, to),
                           R(s, storage)));
}

static MIR_reg_t
shaped_descriptor(fn_t *s, uint64_t count, uint32_t rank,
                  const uint64_t *extents)
{
    uint32_t bytes = sizeof(n00b_abi_array_descriptor_header_v1) + 8 * rank;
    MIR_reg_t descriptor = stack_slot(s, bytes);
    zero_bytes(s, descriptor, bytes);
    append(s, MIR_new_insn(s->ctx, MIR_MOV, M(s, MIR_T_I64, 0, descriptor),
                           I(s, (int64_t)count)));
    append(s, MIR_new_insn(s->ctx, MIR_MOV, M(s, MIR_T_U32, 8, descriptor),
                           I(s, rank)));
    append(s, MIR_new_insn(s->ctx, MIR_MOV, M(s, MIR_T_U32, 12, descriptor),
                           I(s, rank)));
    for (uint32_t d = 0; d < rank; d++)
        append(s, MIR_new_insn(s->ctx, MIR_MOV,
            M(s, MIR_T_I64, 24 + 8 * (int64_t)d, descriptor),
            I(s, (int64_t)extents[d])));
    return descriptor;
}

static MIR_reg_t
flat_descriptor(fn_t *s, uint64_t count)
{
    return shaped_descriptor(s, count, 1, &count);
}

static MIR_reg_t array_storage(fn_t *s, uint32_t index, MIR_reg_t descriptor,
                               uint64_t data_offset, MIR_reg_t data_bytes,
                               uint64_t alignment, bool frame,
                               uint64_t frame_bytes, MIR_reg_t data);

static bool
extract_inline_array(fn_t *s, ir_instr_t *instruction, const slot_t *record,
                     const member_t *member, slot_t *result)
{
    th_type *type = dest_type(instruction);
    uint64_t count = member->layout->inline_element_count;
    uint64_t stride = member->layout->inline_element_stride_bits;
    uint32_t index = 0;
    mtype_t element;
    if (!result || result->type.kind != KIND_MEMORY || result->type.size != 16
        || result->type.is_box || stride % 8
        || th_kind_of(th_resolve(type)) != TH_SEQUENCE
        || !type_info(s->module, th_seq_elem(th_resolve(type)), &element))
        return reject(s, "only byte-strided inline arrays can be extracted");
    if (!type_index_of(s, type, &index))
        return reject(s, "the array type has no type index");
    if (!s->emit) return true;
    uint64_t bytes = count * stride / 8;
    uint64_t alignment = element.align > 8 ? element.align : 8;
    uint64_t descriptor_bytes = sizeof(n00b_abi_array_descriptor_header_v1)
        + 8;
    uint64_t data_offset = (descriptor_bytes + alignment - 1) / alignment
        * alignment;
    MIR_reg_t descriptor = flat_descriptor(s, count);
    MIR_reg_t total = new_reg(s, MIR_T_I64);
    append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, total),
        I(s, (int64_t)(data_offset + (bytes ? bytes : 1)))));
    MIR_reg_t data = new_reg(s, MIR_T_I64);
    MIR_reg_t storage = array_storage(s, index, descriptor, data_offset,
                                      total, alignment, false, 0, data);
    copy_bytes(s, data, 0, record->reg, member->offset, (uint32_t)bytes);
    write_array(s, result->reg, data, storage);
    return true;
}

static bool
lower_extract(fn_t *s, ir_instr_t *instruction, slot_t *result)
{
    if (instruction->n_operands != 2
        || instruction->operands[1].kind != IR_OPD_NAME)
        return reject(s, "malformed extract");
    slot_t record;
    member_t member;
    if (!operand_value(s, instruction, 0, &record)
        || !scalar_member(s, instruction, &record, &member)) return false;
    if (member.layout->inline_element_count)
        return extract_inline_array(s, instruction, &record, &member, result);
    if (!result || !same_representation(&member.value, &result->type))
        return reject(s, "the extracted member differs from its result");
    if (!s->emit || member.value.kind == KIND_VOID) return true;
    if (member.bits) packed_load(s, result, record.reg, &member);
    else load_value(s, result, record.reg, member.offset);
    return true;
}

static bool
lower_insert(fn_t *s, ir_instr_t *instruction, slot_t *result)
{
    if (instruction->n_operands != 3
        || instruction->operands[1].kind != IR_OPD_NAME)
        return reject(s, "malformed insert");
    slot_t record, value;
    member_t member;
    if (!operand_value(s, instruction, 0, &record)
        || !operand_value(s, instruction, 2, &value)
        || !scalar_member(s, instruction, &record, &member)) return false;
    if (!result || !same_representation(&member.value, &value.type)
        || !same_representation(&record.type, &result->type))
        return reject(s, "the inserted member differs from its record");
    if (!s->emit) return true;
    copy_bytes(s, result->reg, 0, record.reg, 0, record.type.size);
    if (member.bits) packed_store(s, result->reg, &member, &value);
    else if (value.type.kind != KIND_VOID)
        store_value(s, result->reg, member.offset, &value);
    return true;
}

static bool
tuple_offset(ir_module_t *module, th_type *tuple, uint32_t index,
             mtype_t *element, uint32_t *offset)
{
    uint32_t at = 0;
    for (uint32_t i = 0; i <= index && i < th_named_nargs(tuple); i++) {
        const th_arg *argument = th_named_arg(tuple, i);
        if (!argument || argument->kind != TH_ARG_TYPE
            || !type_info(module, argument->type, element)) return false;
        uint32_t align = element->align ? element->align : 1;
        at = (at + align - 1) / align * align;
        if (i == index) {
            *offset = at;
            return true;
        }
        at += element->size;
    }
    return false;
}

static bool
lower_extract_index(fn_t *s, ir_instr_t *instruction, slot_t *result)
{
    slot_t tuple;
    if (instruction->n_operands != 2
        || instruction->operands[1].kind != IR_OPD_CONST
        || instruction->operands[1].lit.is_float
        || instruction->operands[1].lit.i.neg
        || instruction->operands[1].lit.i.mag > UINT32_MAX || !result
        || !operand_value(s, instruction, 0, &tuple))
        return result ? false : reject(s, "malformed extract.index");
    th_type *type = th_resolve(instruction->operands[0].value->type);
    mtype_t element;
    uint32_t offset = 0;
    if (tuple.type.is_box || tuple.type.kind != KIND_MEMORY
        || th_builtin_kind_of(type) != TH_BUILTIN_TUPLE
        || !tuple_offset(s->module, type,
                         (uint32_t)instruction->operands[1].lit.i.mag,
                         &element, &offset)
        || !same_representation(&element, &result->type))
        return reject(s, "only closed tuple elements can be extracted");
    if (s->emit && element.kind != KIND_VOID)
        load_value(s, result, tuple.reg, offset);
    return true;
}

static bool
lower_tuple(fn_t *s, ir_instr_t *instruction, slot_t *result, th_type *type)
{
    if (th_named_nargs(type) != instruction->n_operands || !result
        || result->type.kind != KIND_MEMORY)
        return reject(s, "malformed tuple");
    uint32_t offsets[MAX_FAILURE_OPERANDS * 2];
    slot_t values[MAX_FAILURE_OPERANDS * 2];
    if (instruction->n_operands > MAX_FAILURE_OPERANDS * 2)
        return reject(s, "tuples this long are not supported yet");
    uint32_t at = 0;
    for (uint32_t i = 0; i < instruction->n_operands; i++) {
        if (!operand_value(s, instruction, i, &values[i])) return false;
        uint32_t align = values[i].type.align ? values[i].type.align : 1;
        at = (at + align - 1) / align * align;
        offsets[i] = at;
        at += values[i].type.size;
    }
    if (at > result->type.size)
        return reject(s, "the tuple does not fit its layout");
    if (!s->emit) return true;
    zero_bytes(s, result->reg, result->type.size);
    for (uint32_t i = 0; i < instruction->n_operands; i++)
        if (values[i].type.kind != KIND_VOID)
            store_value(s, result->reg, offsets[i], &values[i]);
    return true;
}

static void
shape_failure_unless(fn_t *s, MIR_reg_t wanted, MIR_reg_t actual,
                     const char *text)
{
    MIR_label_t ok = MIR_new_label(s->ctx);
    append(s, MIR_new_insn(s->ctx, MIR_BEQ, L(s, ok), R(s, actual),
                           R(s, wanted)));
    mtype_t word = {.kind = KIND_INT, .size = 8, .width = 64,
                    .machine_width = 64};
    failure_unless(s, ok, &(failure_t){
        .kind = N00BB_FAILURE_SHAPE, .text = borrowed(text),
        .operand_count = 2,
        .operands = {{.type = word, .reg = wanted},
                     {.type = word, .reg = actual}},
    });
}

static MIR_reg_t
load_word(fn_t *s, MIR_type_t type, int64_t offset, MIR_reg_t base)
{
    MIR_reg_t value = new_reg(s, MIR_T_I64);
    append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, value),
                           M(s, type, offset, base)));
    return value;
}

static MIR_reg_t
constant_word(fn_t *s, int64_t value)
{
    MIR_reg_t reg = new_reg(s, MIR_T_I64);
    append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, reg), I(s, value)));
    return reg;
}

static void
rank_check(fn_t *s, MIR_reg_t descriptor, uint32_t rank)
{
    shape_failure_unless(s, constant_word(s, rank),
        load_word(s, MIR_T_U32, 8, descriptor),
        "the array has a different number of dimensions");
}

static MIR_reg_t
fixed_length_data(fn_t *s, MIR_reg_t array, uint64_t count)
{
    MIR_reg_t length = load_word(s, MIR_T_I64, 0,
                                 load_word(s, MIR_T_P, 8, array));
    shape_failure_unless(s, constant_word(s, (int64_t)count), length,
        "the array length does not match the fixed-size array");
    return load_word(s, MIR_T_P, 0, array);
}

static void
fill_inline(fn_t *s, MIR_reg_t record, const member_t *member,
            const slot_t *array)
{
    uint64_t count = member->layout->inline_element_count;
    MIR_reg_t data = fixed_length_data(s, array->reg, count);
    copy_bytes(s, record, member->offset, data, 0,
        (uint32_t)(count * member->layout->inline_element_stride_bits / 8));
}

static MIR_reg_t
array_storage(fn_t *s, uint32_t index, MIR_reg_t descriptor,
              uint64_t data_offset, MIR_reg_t data_bytes, uint64_t alignment,
              bool frame, uint64_t frame_bytes, MIR_reg_t data)
{
    if (frame) {
        MIR_reg_t items = stack_slot(s, (uint32_t)(frame_bytes ? frame_bytes
                                                               : 1));
        zero_bytes(s, items, (uint32_t)frame_bytes);
        append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, data), R(s, items)));
        return descriptor;
    }
    MIR_reg_t storage = allocate(s, index, R(s, data_bytes),
                                 (uint32_t)alignment, R(s, descriptor));
    append(s, MIR_new_insn(s->ctx, MIR_ADD, R(s, data), R(s, storage),
                           I(s, (int64_t)data_offset)));
    return storage;
}

static bool
lower_array_literal(fn_t *s, ir_instr_t *instruction, slot_t *result)
{
    th_type *type = th_resolve(dest_type(instruction));
    th_type *element = th_seq_elem(type);
    ir_shape_t *shape = instruction->dest ? ir_value_shape(instruction->dest)
                                          : nullptr;
    ir_aggregate_form_t form = IR_AGGREGATE_ELEMENTS;
    ir_instr_aggregate_form(instruction, &form);
    mtype_t element_type;
    uint32_t index = 0;
    uint32_t rank = 1;
    uint64_t extents[8] = {instruction->n_operands};
    bool rows = th_kind_of(th_resolve(element)) == TH_SEQUENCE;
    ir_shape_extent_t second = {0};
    if (rows && shape && ir_shape_rank(shape) > 1
        && ir_shape_extent(shape, 1, &second)
        && second.kind == IR_SHAPE_EXTENT_STATIC) {
        rank = ir_shape_rank(shape);
        uint64_t total = 1;
        for (uint32_t d = 0; d < rank && rank <= 8; d++) {
            ir_shape_extent_t extent = {0};
            if (!ir_shape_extent(shape, d, &extent)
                || extent.kind != IR_SHAPE_EXTENT_STATIC) rank = 9;
            else total *= extents[d] = extent.static_value;
            element = th_kind_of(th_resolve(element)) == TH_SEQUENCE
                && d + 1 < rank ? th_seq_elem(th_resolve(element)) : element;
        }
        if (rank > 8 || total != instruction->n_operands
            || th_kind_of(th_resolve(element)) == TH_SEQUENCE)
            return reject(s, "a rectangular array literal does not match "
                             "its shape");
        rows = false;
    }
    if (!result || result->type.kind != KIND_MEMORY || result->type.size != 16
        || result->type.is_box || form != IR_AGGREGATE_ELEMENTS
        || !type_info(s->module, element, &element_type))
        return reject(s, "only flat array literals are supported");
    if (!type_index_of(s, type, &index))
        return reject(s, "the array type has no type index");
    uint32_t count = instruction->n_operands;
    slot_t *values = core_alloc_array(slot_t, count ? count : 1);
    bool ok = true;
    for (uint32_t i = 0; ok && i < count; i++)
        ok = operand_value(s, instruction, i, &values[i])
            && (same_representation(&values[i].type, &element_type)
                || reject(s, "an array literal item differs from the "
                             "element"))
            && (!rows || n00bb_sequence_transfers_storage(
                    instruction->operands[i].value)
                || copy_array(s, &values[i], element, &values[i]));
    uint64_t packed = packed_element_width(s, element);
    if (ok && packed > 64) ok = reject(s, "packed elements are too wide");
    if (!ok || !s->emit) {
        core_free(values);
        return ok;
    }
    uint64_t alignment = element_type.align > 8 ? element_type.align : 8;
    uint64_t descriptor_bytes = sizeof(n00b_abi_array_descriptor_header_v1)
        + 8 * (uint64_t)rank;
    uint64_t data_offset = (descriptor_bytes + alignment - 1) / alignment
        * alignment;
    uint64_t payload = packed ? (count * packed + 7) / 8
                              : (uint64_t)count * element_type.size;
    MIR_reg_t descriptor = shaped_descriptor(s, count, rank, extents);
    MIR_reg_t data_bytes = new_reg(s, MIR_T_I64);
    append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, data_bytes),
        I(s, (int64_t)(data_offset + (payload ? payload : 1)))));
    MIR_reg_t data = new_reg(s, MIR_T_I64);
    ir_annot_t *placed = ir_annot_get(&instruction->annots,
        CORE_STRING_STATIC("ir.allocation_local"));
    bool frame = placed && placed->kind == IR_ANNOT_BOOL && placed->b;
    MIR_reg_t storage = array_storage(s, index, descriptor, data_offset,
        data_bytes, alignment, frame, payload, data);
    for (uint32_t i = 0; i < count; i++) {
        if (values[i].type.kind == KIND_VOID) continue;
        if (!packed) {
            store_value(s, data, (int64_t)i * element_type.size, &values[i]);
            continue;
        }
        uint64_t bit = (uint64_t)i * packed;
        member_t slot = {.offset = (int64_t)(bit / 8),
                         .start = (uint32_t)(bit % 8),
                         .bits = (uint32_t)packed};
        packed_store(s, data, &slot, &values[i]);
    }
    write_array(s, result->reg, data, storage);
    core_free(values);
    return true;
}

static bool
lower_aggregate(fn_t *s, ir_instr_t *instruction, slot_t *result)
{
    th_type *tuple = dest_type(instruction)
        ? th_resolve(dest_type(instruction)) : nullptr;
    if (tuple && th_builtin_kind_of(tuple) == TH_BUILTIN_TUPLE)
        return lower_tuple(s, instruction, result, tuple);
    ir_aggregate_form_t form = IR_AGGREGATE_ELEMENTS;
    ir_instr_aggregate_form(instruction, &form);
    th_type *type = dest_type(instruction);
    th_type *definition = type ? ir_type_definition(s->module, type)
                               : nullptr;
    if (!definition && type) definition = th_resolve(type);
    bool variant = false;
    if (type) th_named_info(type, nullptr, &variant, nullptr);
    if (type && th_kind_of(th_resolve(type)) == TH_SEQUENCE)
        return lower_array_literal(s, instruction, result);
    if (result && result->type.kind == KIND_VOID) {
        for (uint32_t i = 0; i < instruction->n_operands; i++) {
            slot_t ignored;
            if (instruction->operands[i].kind == IR_OPD_VALUE
                && !operand_value(s, instruction, i, &ignored)) return false;
        }
        return true;
    }
    if (!result || result->type.kind != KIND_MEMORY || !definition
        || th_kind_of(definition) != TH_RECORD || variant
        || th_builtin_kind_of(th_resolve(type)) == TH_BUILTIN_TUPLE
        || form != IR_AGGREGATE_ELEMENTS
        || instruction->n_operands != th_record_len(definition))
        return reject(s, "only record literals in field order are supported");
    member_t *members = core_alloc_array(member_t,
        instruction->n_operands ? instruction->n_operands : 1);
    slot_t *values = core_alloc_array(slot_t, instruction->n_operands
                                                  ? instruction->n_operands
                                                  : 1);
    ir_annot_t *absent = ir_annot_get(&instruction->annots,
        CORE_STRING_STATIC("n00bb.union_absent"));
    bool ok = true;
    for (uint32_t i = 0; ok && i < instruction->n_operands; i++) {
        core_string_t name = th_record_member(definition, i)->name;
        ok = member_access(s, type, name, &members[i]);
        if (ok && absent && absent->kind == IR_ANNOT_STR
            && n00bb_union_member_absent(absent->s,
                                         members[i].layout->ordinal)) {
            values[i] = (slot_t){.type = {.kind = KIND_VOID}};
            continue;
        }
        ok = ok && operand_value(s, instruction, i, &values[i]);
        if (ok && members[i].layout->inline_element_count) {
            ok = values[i].type.kind == KIND_MEMORY
                && values[i].type.size == 16 && !values[i].type.is_box;
            continue;
        }
        ok = ok && same_representation(&members[i].value, &values[i].type);
        if (!ok && !s->failed)
            reject(s, "a record literal member has no MIR layout");
    }
    if (ok && s->emit) {
        zero_bytes(s, result->reg, result->type.size);
        for (uint32_t i = 0; i < instruction->n_operands; i++)
            if (members[i].layout->inline_element_count)
                fill_inline(s, result->reg, &members[i], &values[i]);
            else if (!members[i].bits && values[i].type.kind != KIND_VOID)
                store_value(s, result->reg, members[i].offset, &values[i]);
        for (uint32_t i = 0; i < instruction->n_operands; i++)
            if (members[i].bits && values[i].type.kind != KIND_VOID)
                packed_store(s, result->reg, &members[i], &values[i]);
    }
    core_free(members);
    core_free(values);
    return ok;
}

typedef enum {
    ADDRESS_ELSEWHERE,
    ADDRESS_STACK,
    ADDRESS_GLOBAL,
} address_kind_t;

static address_kind_t
address_kind(fn_t *s, const ir_value_t *address)
{
    for (int depth = 0; address && depth < 64; depth++) {
        const ir_instr_t *definition = address->kind == IR_VAL_INSTR
            ? address->def : nullptr;
        if (!definition) return ADDRESS_ELSEWHERE;
        if (definition->op == IR_OP_ALLOCA) return ADDRESS_STACK;
        if (definition->op == IR_OP_ALLOC)
            return ir_allocation_has_only_local_uses(s->function, definition)
                ? ADDRESS_STACK : ADDRESS_ELSEWHERE;
        if (definition->op == IR_OP_ADDRESS_OF) {
            const ir_value_t *target = definition->n_operands == 1
                && definition->operands[0].kind == IR_OPD_VALUE
                ? definition->operands[0].value : nullptr;
            return !target ? ADDRESS_ELSEWHERE
                : target->kind == IR_VAL_GLOBAL ? ADDRESS_GLOBAL
                : target->kind == IR_VAL_LOCAL
                    || target->kind == IR_VAL_PARAM ? ADDRESS_STACK
                : ADDRESS_ELSEWHERE;
        }
        if (definition->op != IR_OP_FIELD || !definition->n_operands
            || definition->operands[0].kind != IR_OPD_VALUE)
            return ADDRESS_ELSEWHERE;
        address = definition->operands[0].value;
    }
    return ADDRESS_ELSEWHERE;
}

static bool
call_runtime_value(fn_t *s, const char *qualified, const MIR_op_t *args,
                   uint32_t count, bool returns, MIR_reg_t result)
{
    ir_func_t *callee = s->lower->hooks.function_named
        ? s->lower->hooks.function_named(s->lower->hooks.context,
                                         borrowed(qualified))
        : nullptr;
    callee = callee ? definition_of(s->lower, callee) : nullptr;
    if (!callee || !callee->n_blocks)
        return reject(s, "the runtime function %s is unavailable",
                      qualified);
    signature_t signature;
    if (!signature_of(s, callee, &signature)) return false;
    bool ok = signature.count == count && !signature.optional_count
        && (returns ? signature.result.kind == KIND_PTR
                          || signature.result.kind == KIND_INT
                    : signature.result.kind == KIND_VOID);
    for (uint32_t i = 0; ok && i < count; i++)
        ok = signature.params[i].kind == KIND_PTR
            || signature.params[i].kind == KIND_INT
            || signature.params[i].kind == KIND_MEMORY;
    if (!ok) {
        int first = signature.count ? (int)signature.params[0].kind : -1;
        int returned = (int)signature.result.kind;
        uint32_t found = signature.count;
        signature_release(&signature);
        return reject(s, "the runtime function %s has an unexpected "
                      "signature (%u params, first %d, result %d)",
                      qualified, found, first, returned);
    }
    if (s->emit) {
        MIR_var_t vars[4] = {0};
        for (uint32_t i = 0; i < count; i++)
            vars[i] = (MIR_var_t){
                .type = signature.params[i].kind == KIND_INT
                    ? MIR_T_I64 : MIR_T_P,
                .name = arg_names[i],
            };
        MIR_type_t returned = MIR_T_I64;
        MIR_item_t proto = MIR_new_proto_arr(s->ctx,
            fresh_name(s->lower, "proto"), returns ? 1 : 0, &returned, count,
            vars);
        MIR_op_t ops[7] = {MIR_new_ref_op(s->ctx, proto),
                           MIR_new_ref_op(s->ctx, callee_item(s, callee))};
        size_t at = 2;
        if (returns) ops[at++] = R(s, result);
        for (uint32_t i = 0; i < count; i++) ops[at++] = args[i];
        append(s, MIR_new_insn_arr(s->ctx, MIR_CALL, at, ops));
    }
    signature_release(&signature);
    return true;
}

static bool
call_runtime(fn_t *s, const char *qualified, const MIR_op_t *args,
             uint32_t count)
{
    return call_runtime_value(s, qualified, args, count, false, 0);
}

static bool
any_type(th_type *type)
{
    return th_builtin_kind_of(th_resolve(type)) == TH_BUILTIN_ANY;
}

static bool runtime_type(fn_t *s, th_type *type, MIR_reg_t out);

static bool
adapt_value(fn_t *s, const slot_t *value, th_type *from, th_type *to,
            const mtype_t *target, bool in_frame, slot_t *out)
{
    if (same_representation(&value->type, target)) {
        *out = *value;
        return true;
    }
    if (any_type(from) || any_type(to))
        return reject(s, "conversions through Any are not supported yet");
    slot_t adapted = {.type = *target};
    if (target->is_box && !value->type.is_box) {
        bool closed = th_is_closed(ir_module_types(s->module), from);
        if ((!closed && value->type.size > 8) || value->type.is_bitptr)
            return reject(s, "boxing this value is not supported yet");
        MIR_reg_t type = s->emit ? new_reg(s, MIR_T_I64) : 0;
        if (!runtime_type(s, from, type)) return false;
        uint32_t index = 0;
        if (closed && !type_index_of(s, from, &index))
            return reject(s, "the boxed type has no type index");
        if (!s->emit) {
            *out = adapted;
            return true;
        }
        adapted.reg = stack_slot(s, 16);
        zero_bytes(s, adapted.reg, 16);
        append(s, MIR_new_insn(s->ctx, MIR_MOV,
            M(s, MIR_T_U32, 4, adapted.reg), R(s, type)));
        if (value->type.kind != KIND_VOID && value->type.size <= 8)
            store_value(s, adapted.reg, 8, value);
        else if (value->type.kind != KIND_VOID) {
            MIR_reg_t storage = in_frame
                ? stack_slot(s, value->type.size)
                : allocate(s, index, I(s, value->type.size),
                           value->type.align, I(s, 0));
            store_value(s, storage, 0, value);
            append(s, MIR_new_insn(s->ctx, MIR_MOV,
                M(s, MIR_T_I64, 8, adapted.reg), R(s, storage)));
        }
        *out = adapted;
        return true;
    }
    if (!value->type.is_box || target->is_box || target->is_bitptr
        || target->kind == KIND_VOID)
        return reject_pair(s, "unsupported representation change", from,
                           &value->type, to, target);
    bool references = target->kind == KIND_PTR
        && th_kind_of(th_resolve(from)) == TH_INDIRECTION
        && th_kind_of(th_resolve(to)) == TH_INDIRECTION;
    if (references) {
        if (s->emit) adapted.reg = new_reg(s, MIR_T_I64);
        MIR_op_t args[] = {R(s, value->reg)};
        if (!call_runtime_value(s, "sys.internal.box.reference_address",
                                args, 1, true, adapted.reg)) return false;
        *out = adapted;
        return true;
    }
    if (!s->emit) {
        *out = adapted;
        return true;
    }
    adapted.reg = target->kind == KIND_MEMORY ? stack_slot(s, target->size)
                                              : new_reg(s, reg_type(target));
    if (target->size <= 8) load_value(s, &adapted, value->reg, 8);
    else {
        MIR_reg_t pointer = new_reg(s, MIR_T_I64);
        append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, pointer),
                               M(s, MIR_T_I64, 8, value->reg)));
        load_value(s, &adapted, pointer, 0);
    }
    *out = adapted;
    return true;
}

static MIR_reg_t
offset_address(fn_t *s, MIR_reg_t base, int64_t offset)
{
    if (!s->emit) return 0;
    MIR_reg_t at = new_reg(s, MIR_T_I64);
    append(s, MIR_new_insn(s->ctx, MIR_ADD, R(s, at), R(s, base),
                           I(s, offset)));
    return at;
}

static bool
box_call(fn_t *s, MIR_reg_t at, const char *function)
{
    MIR_op_t args[] = {R(s, at)};
    return call_runtime(s, function, args, 1);
}

static bool
barrier_free(ir_module_t *module, th_type *type)
{
    th_type *atomic = th_builtin_applied(type, TH_BUILTIN_ATOMIC, 1);
    const th_arg *element = atomic ? th_named_arg(atomic, 0) : nullptr;
    if (element && element->kind == TH_ARG_TYPE) type = element->type;
    ir_class_t category = ir_machine_of(module, type).class;
    return category == IR_CLASS_VOID || category == IR_CLASS_BOOL
        || category == IR_CLASS_SINT || category == IR_CLASS_UINT
        || category == IR_CLASS_FLOAT
        || n00bb_frame_pointer_free_value(module, type);
}

static bool
barrier_value(fn_t *s, MIR_reg_t base, int64_t offset, th_type *type,
              int depth)
{
    if (barrier_free(s->module, type)) return true;
    if (depth > 16) return reject(s, "the stored type nests too deeply");
    mtype_t info;
    if (!type_info(s->module, type, &info))
        return reject_type(s, s->module, "the stored type", type);
    MIR_reg_t at = offset_address(s, base, offset);
    if (info.is_box)
        return box_call(s, at, "sys.internal.gc.box_store.barrier_box");
    if (info.kind == KIND_PTR && (n00bb_frame_reference_type(s->module, type)
            || n00bb_frame_pointer_option(s->module, type))) {
        MIR_reg_t pointer = 0;
        if (s->emit) {
            pointer = new_reg(s, MIR_T_I64);
            append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, pointer),
                                   M(s, MIR_T_P, 0, at)));
        }
        MIR_op_t args[] = {R(s, pointer)};
        return call_runtime(s,
            "sys.internal.gc.alloc.barrier_pointer_runtime", args, 1);
    }
    th_type *definition = ir_type_definition(s->module, type);
    if (!definition) definition = th_resolve(type);
    bool variant = false;
    th_named_info(th_resolve(type), nullptr, &variant, nullptr);
    if (!variant && th_kind_of(definition) == TH_RECORD) {
        bool fields = true;
        for (size_t i = 0; fields && i < th_record_len(definition); i++) {
            const th_member *member = th_record_member(definition, i);
            mtype_t field;
            if (barrier_free(s->module, member->type)) continue;
            const ir_final_member_layout_t *layout = member_layout(s, type,
                member->name, &field);
            fields = layout && barrier_value(s, at, (int64_t)(
                layout->bit_offset / 8), member->type, depth + 1);
        }
        if (fields) return true;
        s->failed = false;
    }
    uint32_t index = 0;
    if (!s->lower->hooks.type_index
        || !s->lower->hooks.type_index(s->lower->hooks.context, s->module,
                                       type, &index))
        return reject(s, "the stored type has no type index");
    MIR_op_t args[] = {R(s, at), I(s, index)};
    return call_runtime(s, "sys.internal.gc.alloc.barrier_runtime", args, 2);
}

static bool
emit_barrier(fn_t *s, const slot_t *value, th_type *type)
{
    if (barrier_free(s->module, type)) return true;
    ir_global_t *counter = s->lower->hooks.global_named
        ? s->lower->hooks.global_named(s->lower->hooks.context,
            CORE_STRING_STATIC("sys.internal.gc.core.marking_heaps"))
        : nullptr;
    if (!counter) return reject(s, "the GC marking counter is unavailable");
    MIR_reg_t address = 0;
    if (!global_address(s, counter, &address)) return false;
    MIR_label_t done = s->emit ? MIR_new_label(s->ctx) : nullptr;
    MIR_reg_t stored = value->reg;
    if (s->emit) {
        MIR_reg_t armed = new_reg(s, MIR_T_I64);
        MIR_op_t args[] = {R(s, address), I(s, 4), I(s, ORDER_SEQ_CST)};
        call_helper(s, HELPER_ATOMIC_LOAD, armed, args);
        append(s, MIR_new_insn(s->ctx, MIR_BF, L(s, done), R(s, armed)));
        if (value->type.kind != KIND_MEMORY) {
            stored = stack_slot(s, 16);
            store_value(s, stored, 0, value);
        }
    }
    if (!barrier_value(s, stored, 0, type, 0)) return false;
    if (s->emit) append(s, done);
    return true;
}

static bool
holds_box(ir_module_t *module, th_type *type, int depth)
{
    mtype_t info;
    if (depth > 16 || !type_info(module, type, &info)) return false;
    if (info.is_box) return true;
    if (info.kind != KIND_MEMORY) return false;
    th_type *definition = ir_type_definition(module, type);
    if (!definition) definition = th_resolve(type);
    if (th_kind_of(definition) == TH_RECORD) {
        for (size_t i = 0; i < th_record_len(definition); i++)
            if (holds_box(module, th_record_member(definition, i)->type,
                          depth + 1)) return true;
        return false;
    }
    th_type *option = th_builtin_applied(th_resolve(type), TH_BUILTIN_OPTION,
                                         1);
    const th_arg *payload = option ? th_named_arg(option, 0) : nullptr;
    return payload && payload->kind == TH_ARG_TYPE
        && holds_box(module, payload->type, depth + 1);
}

static bool
escape_in_place(fn_t *s, MIR_reg_t base, int64_t offset, th_type *type,
                int depth)
{
    if (!holds_box(s->module, type, depth)) return true;
    mtype_t info;
    type_info(s->module, type, &info);
    MIR_reg_t at = offset_address(s, base, offset);
    if (info.is_box)
        return box_call(s, at, "sys.internal.gc.box_store.escape_box");
    th_type *definition = ir_type_definition(s->module, type);
    if (!definition) definition = th_resolve(type);
    if (th_kind_of(definition) == TH_RECORD) {
        for (size_t i = 0; i < th_record_len(definition); i++) {
            const th_member *member = th_record_member(definition, i);
            mtype_t field;
            if (!holds_box(s->module, member->type, depth + 1)) continue;
            const ir_final_member_layout_t *layout = member_layout(s, type,
                member->name, &field);
            if (!layout || !escape_in_place(s, at,
                    (int64_t)(layout->bit_offset / 8), member->type,
                    depth + 1))
                return reject(s, "cannot escape the boxes in this record");
        }
        return true;
    }
    th_type *option = th_builtin_applied(th_resolve(type), TH_BUILTIN_OPTION,
                                         1);
    const th_arg *payload = option ? th_named_arg(option, 0) : nullptr;
    return payload && escape_in_place(s, at, 0, payload->type, depth + 1);
}

static bool
escaped(fn_t *s, slot_t *value, th_type *type)
{
    if (!holds_box(s->module, type, 0)) return true;
    if (value->type.kind != KIND_MEMORY)
        return reject(s, "unexpected box representation");
    MIR_reg_t copy = 0;
    if (s->emit) {
        copy = stack_slot(s, value->type.size);
        copy_bytes(s, copy, 0, value->reg, 0, value->type.size);
    }
    if (!escape_in_place(s, copy, 0, type, 0)) return false;
    if (s->emit) value->reg = copy;
    return true;
}

static bool
type_index_of(fn_t *s, th_type *type, uint32_t *index)
{
    return s->lower->hooks.type_index
        && s->lower->hooks.type_index(s->lower->hooks.context, s->module,
                                      type, index)
        && (*index || th_is_nil(th_resolve(type)));
}

static MIR_reg_t
allocate(fn_t *s, uint32_t index, MIR_op_t bytes, uint32_t alignment,
         MIR_op_t descriptor)
{
    MIR_reg_t pointer = new_reg(s, MIR_T_I64);
    MIR_op_t args[] = {I(s, N00B_ABI_ALLOCATOR_GC), I(s, index), bytes,
                       I(s, alignment), descriptor};
    call_helper(s, HELPER_ALLOCATE, pointer, args);
    return pointer;
}

static bool
lower_heap_alloc(fn_t *s, ir_instr_t *instruction, slot_t *result,
                 const mtype_t *stored)
{
    th_type *type = instruction->operands[0].type;
    bool required = false;
    core_string_t storage = ir_instr_storage_class(instruction, &required);
    uint32_t index = 0;
    if (storage.data && !core_string_eq(storage, CORE_STRING_STATIC("gc")))
        return reject(s, "only GC heap allocations are supported");
    if (stored->is_box)
        return reject(s, "boxed heap allocations are not supported yet");
    if (!type_index_of(s, type, &index))
        return reject(s, "the allocated type has no type index");
    if (!s->emit) return true;
    MIR_reg_t pointer = allocate(s, index, I(s, stored->size), stored->align,
                                 I(s, 0));
    return result->type.is_bitptr ? make_bitptr(s, result, pointer, type)
                                  : pointer_result(s, result, pointer);
}

static void
fill_slots(fn_t *s, MIR_reg_t data, MIR_reg_t count, uint32_t stride,
           bool rows, uint32_t index, const mtype_t *filled)
{
    MIR_reg_t empty = stack_slot(s, 16);
    if (rows) {
        uint64_t alignment = filled->align > 8 ? filled->align : 8;
        uint64_t data_offset = (sizeof(n00b_abi_array_descriptor_header_v1)
            + 8 + alignment - 1) / alignment * alignment;
        MIR_reg_t bytes = new_reg(s, MIR_T_I64);
        append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, bytes),
                               I(s, (int64_t)data_offset + 1)));
        MIR_reg_t row = new_reg(s, MIR_T_I64);
        MIR_reg_t storage = array_storage(s, index, flat_descriptor(s, 0),
            data_offset, bytes, alignment, false, 0, row);
        write_array(s, empty, row, storage);
    }
    MIR_reg_t at = new_reg(s, MIR_T_I64);
    MIR_reg_t slot = new_reg(s, MIR_T_I64);
    MIR_label_t test = MIR_new_label(s->ctx);
    MIR_label_t done = MIR_new_label(s->ctx);
    append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, at), I(s, 0)));
    append(s, test);
    append(s, MIR_new_insn(s->ctx, MIR_UBGE, L(s, done), R(s, at),
                           R(s, count)));
    append(s, MIR_new_insn(s->ctx, MIR_MUL, R(s, slot), R(s, at),
                           I(s, stride)));
    append(s, MIR_new_insn(s->ctx, MIR_ADD, R(s, slot), R(s, slot),
                           R(s, data)));
    if (rows) copy_bytes(s, slot, 0, empty, 0, 16);
    else {
        MIR_reg_t object = allocate(s, index, I(s, filled->size),
                                    filled->align, I(s, 0));
        append(s, MIR_new_insn(s->ctx, MIR_MOV, M(s, MIR_T_P, 0, slot),
                               R(s, object)));
    }
    append(s, MIR_new_insn(s->ctx, MIR_ADD, R(s, at), R(s, at), I(s, 1)));
    append(s, MIR_new_insn(s->ctx, MIR_JMP, L(s, test)));
    append(s, done);
}

static bool
lower_array_new(fn_t *s, ir_instr_t *instruction, slot_t *result)
{
    ir_shape_t *shape = instruction->dest ? ir_value_shape(instruction->dest)
                                          : nullptr;
    ir_shape_storage_t layout = {0};
    ir_array_init_t initialization;
    ir_shape_measure_t measure = {0};
    uint32_t rank = shape ? ir_shape_rank(shape) : 0;
    if (!result || !shape || !rank || !ir_shape_storage(shape, &layout)
        || !layout.classification_known || !layout.flat_prefix_rank
        || layout.flat_prefix_rank > rank
        || instruction->n_operands != layout.flat_prefix_rank
        || !ir_instr_array_init(instruction, &initialization)
        || initialization != IR_ARRAY_INIT_LANGUAGE_ZERO
        || !ir_shape_element_count(shape, &measure) || !measure.value)
        return reject(s, "unsupported array.new shape");
    th_type *type = th_resolve(dest_type(instruction));
    th_type *element = type;
    for (uint32_t i = 0; element && i < layout.flat_prefix_rank; i++)
        element = th_kind_of(th_resolve(element)) == TH_SEQUENCE
            ? th_seq_elem(th_resolve(element)) : nullptr;
    mtype_t element_type;
    if (!element || !type_info(s->module, element, &element_type)
        || result->type.kind != KIND_MEMORY || result->type.size != 16)
        return reject(s, "unsupported array.new element");
    ir_annot_t *objects = ir_annot_get(&instruction->annots,
                                       N00BB_ARRAY_ZERO_OBJECTS_KEY);
    th_type *object = objects && objects->kind == IR_ANNOT_TYPE
        ? objects->t : nullptr;
    bool rows = th_kind_of(th_resolve(element)) == TH_SEQUENCE;
    uint32_t fill_index = 0;
    mtype_t fill_type;
    if ((objects && !object)
        || ((rows || object)
            && (!type_index_of(s, rows ? element : object, &fill_index)
                || !type_info(s->module, rows ? th_seq_elem(
                       th_resolve(element)) : object, &fill_type))))
        return reject(s, "the array's filled slots have no type index");
    slot_t count, extents[8];
    if (rank > 8 || !value_of(s, measure.value, &count)
        || count.type.kind != KIND_INT)
        return reject(s, "unsupported array.new extents");
    for (uint32_t i = 0; i < layout.flat_prefix_rank; i++)
        if (!operand_value(s, instruction, i, &extents[i])
            || extents[i].type.kind != KIND_INT)
            return reject(s, "unsupported array.new extents");
    uint64_t packed = packed_element_width(s, element);
    uint32_t index = 0;
    if (!type_index_of(s, type, &index))
        return reject(s, "the array type has no type index");
    ir_annot_t *placed = ir_annot_get(&instruction->annots,
        CORE_STRING_STATIC("ir.allocation_local"));
    bool frame = placed && placed->kind == IR_ANNOT_BOOL && placed->b
        && layout.flat_prefix_rank == rank;
    (void)frame;
    if (!s->emit) return true;
    uint64_t alignment = element_type.align > 8 ? element_type.align : 8;
    uint64_t descriptor_bytes = sizeof(n00b_abi_array_descriptor_header_v1)
        + (uint64_t)rank * 8;
    uint64_t data_offset = (descriptor_bytes + alignment - 1) / alignment
        * alignment;
    MIR_reg_t descriptor = stack_slot(s, (uint32_t)descriptor_bytes);
    zero_bytes(s, descriptor, (uint32_t)descriptor_bytes);
    append(s, MIR_new_insn(s->ctx, MIR_MOV, M(s, MIR_T_I64, 0, descriptor),
                           R(s, count.reg)));
    append(s, MIR_new_insn(s->ctx, MIR_MOV, M(s, MIR_T_U32, 8, descriptor),
                           I(s, rank)));
    append(s, MIR_new_insn(s->ctx, MIR_MOV, M(s, MIR_T_U32, 12, descriptor),
                           I(s, layout.flat_prefix_rank)));
    for (uint32_t i = 0; i < layout.flat_prefix_rank; i++)
        append(s, MIR_new_insn(s->ctx, MIR_MOV,
            M(s, MIR_T_I64, 24 + 8 * i, descriptor), R(s, extents[i].reg)));
    MIR_reg_t data_bytes = new_reg(s, MIR_T_I64);
    MIR_label_t fits = MIR_new_label(s->ctx);
    if (packed) {
        append(s, MIR_new_insn(s->ctx, MIR_MUL, R(s, data_bytes),
                               R(s, count.reg), I(s, (int64_t)packed)));
        append(s, MIR_new_insn(s->ctx, MIR_ADD, R(s, data_bytes),
                               R(s, data_bytes), I(s, 7)));
        append(s, MIR_new_insn(s->ctx, MIR_URSH, R(s, data_bytes),
                               R(s, data_bytes), I(s, 3)));
        append(s, MIR_new_insn(s->ctx, MIR_UBLE, L(s, fits), R(s, count.reg),
            I(s, (int64_t)((UINT64_MAX - data_offset - 7) / packed))));
    }
    else if (element_type.size) {
        append(s, MIR_new_insn(s->ctx, MIR_MUL, R(s, data_bytes),
                               R(s, count.reg), I(s, element_type.size)));
        append(s, MIR_new_insn(s->ctx, MIR_UBLE, L(s, fits), R(s, count.reg),
            I(s, (int64_t)((UINT64_MAX - data_offset) / element_type.size))));
    }
    else
        append(s, MIR_new_insn(s->ctx, MIR_JMP, L(s, fits)));
    failure_unless(s, fits, &(failure_t){
        .kind = N00BB_FAILURE_ALLOCATION_SIZE, .detail_type = type,
        .operand_count = 1, .operands = {count},
    });
    if (!packed && !element_type.size)
        append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, data_bytes), I(s, 0)));
    MIR_label_t sized = MIR_new_label(s->ctx);
    append(s, MIR_new_insn(s->ctx, MIR_BNE, L(s, sized), R(s, count.reg),
                           I(s, 0)));
    append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, data_bytes), I(s, 1)));
    append(s, sized);
    append(s, MIR_new_insn(s->ctx, MIR_ADD, R(s, data_bytes),
                           R(s, data_bytes), I(s, (int64_t)data_offset)));
    MIR_reg_t data = new_reg(s, MIR_T_I64);
    MIR_reg_t storage = array_storage(s, index, descriptor, data_offset,
                                      data_bytes, alignment, false, 0, data);
    if (rows || object)
        fill_slots(s, data, count.reg, element_type.size, rows, fill_index,
                   &fill_type);
    write_array(s, result->reg, data, storage);
    return true;
}

static bool
lower_alloc(fn_t *s, ir_instr_t *instruction, slot_t *result)
{
    if (instruction->n_operands != 1
        || instruction->operands[0].kind != IR_OPD_TYPE || !result
        || (result->type.kind != KIND_PTR && !result->type.is_bitptr))
        return reject(s, "malformed allocation");
    mtype_t stored;
    if (!type_info(s->module, instruction->operands[0].type, &stored))
        return reject_type(s, s->module, "the allocated type",
                           instruction->operands[0].type);
    if (stored.kind == KIND_VOID) {
        if (result->type.kind != KIND_PTR)
            return reject(s, "malformed nil allocation");
        return !s->emit || pointer_result(s, result, stack_slot(s, 16));
    }
    if (instruction->op == IR_OP_ALLOC
        && !ir_allocation_has_only_local_uses(s->function, instruction))
        return lower_heap_alloc(s, instruction, result, &stored);
    if (result->type.is_bitptr) {
        if (!s->emit)
            return make_bitptr(s, result, 0, instruction->operands[0].type);
        MIR_reg_t storage = stack_slot(s, stored.size);
        zero_bytes(s, storage, stored.size);
        return make_bitptr(s, result, storage, instruction->operands[0].type);
    }
    if (!s->emit) return true;
    MIR_reg_t storage = stack_slot(s, stored.size);
    zero_bytes(s, storage, stored.size);
    return pointer_result(s, result, storage);
}

static bool
lower_address_of(fn_t *s, ir_instr_t *instruction, slot_t *result)
{
    if (instruction->n_operands != 1
        || instruction->operands[0].kind != IR_OPD_VALUE || !result
        || (result->type.kind != KIND_PTR && !result->type.is_bitptr))
        return reject(s, "malformed address.of");
    ir_value_t *binding = instruction->operands[0].value;
    MIR_reg_t address = 0;
    bool found = false;
    slot_t *parameter = binding && binding->kind == IR_VAL_PARAM
        ? core_dict_get(&s->values, binding, &found) : nullptr;
    if (parameter && parameter->addressed)
        address = parameter->address;
    else if (binding && binding->kind == IR_VAL_LOCAL && binding->local)
        address = s->emit ? s->locals[binding->local->index].reg : 0;
    else if (!binding || binding->kind != IR_VAL_GLOBAL || !binding->global)
        return reject(s, "only globals and locals have addresses");
    else if (!global_address(s, binding->global, &address)) return false;
    return result->type.is_bitptr
        ? make_bitptr(s, result, address, binding->type)
        : pointer_result(s, result, address);
}

static const ir_final_member_layout_t *named_inline_member(fn_t *s,
    th_type *record, core_string_t name);

static bool
lower_field(fn_t *s, ir_instr_t *instruction, slot_t *result)
{
    if (instruction->n_operands != 2
        || instruction->operands[1].kind != IR_OPD_NAME || !result
        || (result->type.kind != KIND_PTR && !result->type.is_bitptr))
        return reject(s, "malformed field");
    slot_t base;
    if (!operand_value(s, instruction, 0, &base)) return false;
    th_type *record = th_ind_referent(instruction->operands[0].value->type);
    member_t member;
    if (base.type.kind != KIND_PTR || !record
        || !member_access(s, record, instruction->operands[1].name, &member))
        return reject(s, "the record member has no MIR layout");
    if (member.bits && !result->type.is_bitptr)
        return reject(s, "a packed member needs a bit reference");
    MIR_reg_t address = s->emit ? offset_address(s, base.reg, member.offset)
                                : 0;
    if (result->type.is_bitptr)
        return make_bitptr_at(s, result, address, member.type, member.start);
    const ir_shape_t *shape = instruction->dest
        ? ir_value_shape(instruction->dest) : nullptr;
    uint32_t rank = shape ? ir_shape_rank(shape) : 0;
    if (rank > 1 && named_inline_member(s, record,
                                        instruction->operands[1].name)) {
        uint64_t extents[8], count = 1;
        if (rank > 8) return reject(s, "the field has too many dimensions");
        for (uint32_t d = 0; d < rank; d++) {
            ir_shape_extent_t extent;
            if (!ir_shape_extent(shape, d, &extent)
                || extent.kind != IR_SHAPE_EXTENT_STATIC)
                return reject(s, "inline fields need a static shape");
            extents[d] = extent.static_value;
            count *= extent.static_value;
        }
        if (!s->emit) return true;
        MIR_reg_t view = stack_slot(s, 16);
        write_array(s, view, address,
                    shaped_descriptor(s, count, rank, extents));
        return pointer_result(s, result, view);
    }
    return !s->emit || pointer_result(s, result, address);
}

static int64_t
memory_order(const ir_instr_t *instruction, const char *ordered,
             int64_t ordering)
{
    return has_mod(instruction, "relaxed") ? ORDER_RELAXED
        : has_mod(instruction, ordered) ? ordering : ORDER_SEQ_CST;
}

static bool
atomic_width(fn_t *s, const mtype_t *type)
{
    bool fits = type->size == 1 || type->size == 2 || type->size == 4
        || type->size == 8;
    if (!fits || type->is_box || type->is_bitptr
        || type->kind == KIND_VOID)
        return reject(s, "atomic access to this type is not supported yet");
    return true;
}

static bool
integer_atomic(fn_t *s, const mtype_t *type)
{
    if (type->kind == KIND_F32 || type->kind == KIND_F64)
        return reject(s, "atomic arithmetic on floats is not supported");
    return atomic_width(s, type);
}

static void
bits_to_value(fn_t *s, slot_t *into, MIR_reg_t bits)
{
    bool floating = into->type.kind == KIND_F32 || into->type.kind == KIND_F64;
    if (into->type.kind == KIND_MEMORY || floating) {
        MIR_reg_t at = floating ? stack_slot(s, 8) : into->reg;
        append(s, MIR_new_insn(s->ctx, MIR_MOV,
            M(s, memory_type(&(mtype_t){.kind = KIND_INT,
                                        .size = into->type.size}),
              0, at), R(s, bits)));
        if (floating)
            append(s, MIR_new_insn(s->ctx,
                into->type.kind == KIND_F32 ? MIR_FMOV : MIR_DMOV,
                R(s, into->reg), M(s, memory_type(&into->type), 0, at)));
        return;
    }
    if (into->type.kind == KIND_MEMORY) {
        append(s, MIR_new_insn(s->ctx, MIR_MOV,
            M(s, memory_type(&(mtype_t){.kind = KIND_INT,
                                        .size = into->type.size}),
              0, into->reg), R(s, bits)));
        return;
    }
    append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, into->reg), R(s, bits)));
    if (into->type.is_bool)
        append(s, MIR_new_insn(s->ctx, MIR_AND, R(s, into->reg),
                               R(s, into->reg), I(s, 1)));
    canonicalize(s, into->reg, &into->type);
}

static MIR_reg_t
value_to_bits(fn_t *s, const slot_t *value)
{
    bool floating = value->type.kind == KIND_F32
        || value->type.kind == KIND_F64;
    if (value->type.kind != KIND_MEMORY && !floating) return value->reg;
    MIR_reg_t at = value->reg;
    if (floating) {
        at = stack_slot(s, 8);
        append(s, MIR_new_insn(s->ctx,
            value->type.kind == KIND_F32 ? MIR_FMOV : MIR_DMOV,
            M(s, memory_type(&value->type), 0, at), R(s, value->reg)));
    }
    MIR_reg_t bits = new_reg(s, MIR_T_I64);
    append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, bits),
        M(s, memory_type(&(mtype_t){.kind = KIND_INT,
                                    .size = value->type.size}),
          0, at)));
    return bits;
}

static uint32_t
atomic_record_bytes(fn_t *s, const ir_instr_t *instruction,
                    const mtype_t *value)
{
    th_type *storage = th_ind_referent(
        th_resolve(instruction->operands[0].value->type));
    const ir_final_layout_t *layout = storage
        ? final_layout(s->module, storage) : nullptr;
    uint64_t bytes = layout ? layout->intrinsic_bits / 8 : 0;
    bool fits = bytes == 1 || bytes == 2 || bytes == 4 || bytes == 8
        || bytes == 16;
    return value->kind == KIND_MEMORY && !value->is_box && !value->is_bitptr
        && fits && bytes >= value->size ? (uint32_t)bytes : 0;
}

static bool
lower_atomic_load(fn_t *s, ir_instr_t *instruction, slot_t *result,
                  const slot_t *address)
{
    uint32_t record = atomic_record_bytes(s, instruction, &result->type);
    if (record && address->type.kind == KIND_PTR) {
        if (!s->emit) return true;
        MIR_reg_t buffer = stack_slot(s, 16);
        MIR_op_t args[] = {
            R(s, address->reg), I(s, record), R(s, buffer),
            I(s, has_mod(instruction, "atomic")
                    ? memory_order(instruction, "acquire", ORDER_ACQUIRE)
                    : ORDER_RELAXED),
        };
        call_helper(s, HELPER_ATOMIC_LOAD_BYTES, 0, args);
        load_value(s, result, buffer, 0);
        return true;
    }
    static const char *const allowed[] = {"atomic", "volatile", "relaxed",
                                          "acquire"};
    if (!mods_within(instruction, allowed, 4) || address->type.kind != KIND_PTR
        || !atomic_width(s, &result->type))
        return reject(s, "unsupported atomic load");
    if (!s->emit) return true;
    MIR_reg_t bits = new_reg(s, MIR_T_I64);
    MIR_op_t args[] = {
        R(s, address->reg), I(s, result->type.size),
        I(s, has_mod(instruction, "atomic")
                ? memory_order(instruction, "acquire", ORDER_ACQUIRE)
                : ORDER_RELAXED),
    };
    call_helper(s, HELPER_ATOMIC_LOAD, bits, args);
    bits_to_value(s, result, bits);
    return true;
}

static bool
lower_atomic_store(fn_t *s, ir_instr_t *instruction, const slot_t *address,
                   const slot_t *value)
{
    static const char *const allowed[] = {"atomic", "relaxed", "release"};
    uint32_t record = atomic_record_bytes(s, instruction, &value->type);
    if (!mods_within(instruction, allowed, 3) || address->type.kind != KIND_PTR
        || (!record && !atomic_width(s, &value->type)))
        return reject(s, "unsupported atomic store");
    th_type *storage = th_ind_referent(instruction->operands[0].value->type);
    if (address_kind(s, instruction->operands[0].value) == ADDRESS_ELSEWHERE
        && storage && !emit_barrier(s, value, storage))
        return false;
    if (!s->emit) return true;
    if (record) {
        MIR_reg_t buffer = stack_slot(s, 16);
        zero_bytes(s, buffer, 16);
        copy_bytes(s, buffer, 0, value->reg, 0, value->type.size);
        MIR_op_t bytes[] = {
            R(s, address->reg), I(s, record), R(s, buffer),
            I(s, memory_order(instruction, "release", ORDER_RELEASE)),
        };
        call_helper(s, HELPER_ATOMIC_STORE_BYTES, 0, bytes);
        return true;
    }
    MIR_op_t args[] = {
        R(s, address->reg), I(s, value->type.size), R(s, value_to_bits(s,
                                                                    value)),
        I(s, memory_order(instruction, "release", ORDER_RELEASE)),
    };
    call_helper(s, HELPER_ATOMIC_STORE, 0, args);
    return true;
}

static bool
lower_atomic_rmw(fn_t *s, ir_instr_t *instruction, slot_t *result)
{
    static const char *const allowed[] = {"release", "relaxed", "acquire"};
    static const char *const operations[] = {"xchg", "or", "and", "add",
                                             "sub"};
    if (instruction->n_operands != 3 || instruction->n_mods > 1
        || !mods_within(instruction, allowed, 3)
        || instruction->operands[1].kind != IR_OPD_NAME || !result)
        return reject(s, "malformed atomic.rmw");
    int64_t operation = -1;
    for (size_t i = 0; i < sizeof(operations) / sizeof(operations[0]); i++)
        if (core_string_eq(instruction->operands[1].name,
                           borrowed(operations[i])))
            operation = (int64_t)i;
    slot_t address, value;
    if (operation < 0 || !operand_value(s, instruction, 0, &address)
        || !operand_value(s, instruction, 2, &value))
        return operation < 0 ? reject(s, "unknown atomic operation") : false;
    if (address.type.kind != KIND_PTR || !integer_atomic(s, &value.type)
        || (value.type.kind != KIND_INT && operation != 0)
        || value.type.kind == KIND_MEMORY
        || !same_representation(&value.type, &result->type))
        return reject(s, "unsupported atomic.rmw operands");
    if (!s->emit) return true;
    int64_t order = has_mod(instruction, "release") ? ORDER_RELEASE
        : has_mod(instruction, "relaxed") ? ORDER_RELAXED
        : has_mod(instruction, "acquire") ? ORDER_ACQUIRE : ORDER_SEQ_CST;
    MIR_reg_t bits = new_reg(s, MIR_T_I64);
    MIR_op_t args[] = {R(s, address.reg), I(s, value.type.size),
                       I(s, operation), R(s, value.reg), I(s, order)};
    call_helper(s, HELPER_ATOMIC_RMW, bits, args);
    bits_to_value(s, result, bits);
    return true;
}

static bool
lower_atomic_cas(fn_t *s, ir_instr_t *instruction, slot_t *result)
{
    slot_t address, expected, desired;
    if (instruction->n_operands != 3 || instruction->n_mods || !result
        || !operand_value(s, instruction, 0, &address)
        || !matching_operands(s, instruction, 1, &expected, &desired,
                              &expected, "atomic.cas operands differ"))
        return result ? false : reject(s, "malformed atomic.cas");
    uint32_t record = atomic_record_bytes(s, instruction, &expected.type);
    if (address.type.kind != KIND_PTR || result->type.kind != KIND_INT
        || (!record && !integer_atomic(s, &expected.type)))
        return s->failed ? false
                         : reject(s, "unsupported atomic.cas operands");
    th_type *storage = th_ind_referent(instruction->operands[0].value->type);
    if (expected.type.kind != KIND_INT
        && (!storage || !emit_barrier(s, &desired, storage)))
        return storage ? false : reject(s, "malformed atomic.cas");
    if (!s->emit) return true;
    if (record) {
        MIR_reg_t wanted = stack_slot(s, 16), value = stack_slot(s, 16);
        zero_bytes(s, wanted, 16);
        zero_bytes(s, value, 16);
        copy_bytes(s, wanted, 0, expected.reg, 0, expected.type.size);
        copy_bytes(s, value, 0, desired.reg, 0, desired.type.size);
        MIR_op_t bytes[] = {R(s, address.reg), I(s, record), R(s, wanted),
                            R(s, value)};
        call_helper(s, HELPER_ATOMIC_CAS_BYTES, result->reg, bytes);
        return true;
    }
    MIR_op_t args[] = {R(s, address.reg), I(s, expected.type.size),
                       R(s, expected.reg), R(s, desired.reg)};
    call_helper(s, HELPER_ATOMIC_CAS, result->reg, args);
    return true;
}

static bool
lower_simple_helper(fn_t *s, ir_instr_t *instruction, slot_t *result)
{
    if (instruction->n_operands || instruction->n_mods)
        return reject(s, "malformed instruction");
    if (instruction->op == IR_OP_STACK_POINTER) {
        if (!result || (result->type.kind != KIND_PTR
                        && (result->type.kind != KIND_INT
                            || result->type.size != 8)))
            return reject(s, "stack.pointer needs an address result");
        if (s->emit) call_helper(s, HELPER_STACK_POINTER, result->reg, nullptr);
        return true;
    }
    if (!s->emit) return true;
    if (instruction->op == IR_OP_CPU_RELAX) {
        call_helper(s, HELPER_CPU_RELAX, 0, nullptr);
        return true;
    }
    MIR_op_t args[] = {I(s, instruction->op == IR_OP_SIGNAL_FENCE)};
    call_helper(s, HELPER_FENCE, 0, args);
    return true;
}

static bool
lower_offset(fn_t *s, ir_instr_t *instruction, slot_t *result)
{
    slot_t address, offset;
    if (!operand_value(s, instruction, 0, &address)
        || !operand_value(s, instruction, 1, &offset)) return false;
    th_type *referent = th_ind_referent(instruction->operands[0].value->type);
    mtype_t element;
    if (!result || result->type.kind != KIND_PTR
        || address.type.kind != KIND_PTR || !is_wide_int(&offset.type)
        || !referent || !type_info(s->module, referent, &element))
        return reject_pair(s, "unsupported offset operands",
                           instruction->operands[0].value->type,
                           &address.type,
                           instruction->operands[1].value->type,
                           &offset.type);
    if (!s->emit) return true;
    MIR_reg_t index = new_reg(s, MIR_T_I64);
    append(s, offset.type.is_wide
        ? MIR_new_insn(s->ctx, MIR_MOV, R(s, index),
                       M(s, MIR_T_I64, 0, offset.reg))
        : MIR_new_insn(s->ctx, MIR_MOV, R(s, index), R(s, offset.reg)));
    if (offset.type.size < 8) {
        mtype_t storage = {.kind = KIND_INT, .size = offset.type.size,
                           .width = offset.type.size * 8, .is_signed = true};
        canonicalize(s, index, &storage);
    }
    append(s, MIR_new_insn(s->ctx, MIR_MUL, R(s, index), R(s, index),
                           I(s, element.size)));
    append(s, MIR_new_insn(s->ctx, MIR_ADD, R(s, result->reg),
                           R(s, address.reg), R(s, index)));
    return true;
}

static bool
lower_diff(fn_t *s, ir_instr_t *instruction, slot_t *result)
{
    slot_t left, right;
    if (!operand_value(s, instruction, 0, &left)
        || !operand_value(s, instruction, 1, &right)) return false;
    if (!result || result->type.kind != KIND_INT
        || left.type.kind != KIND_PTR || right.type.kind != KIND_PTR)
        return reject(s, "unsupported diff operands");
    if (!s->emit) return true;
    append(s, MIR_new_insn(s->ctx, MIR_SUB, R(s, result->reg),
                           R(s, left.reg), R(s, right.reg)));
    canonicalize(s, result->reg, &result->type);
    return true;
}

static bool
lower_memory_fill(fn_t *s, ir_instr_t *instruction)
{
    slot_t address, source, length;
    if (instruction->n_operands != 3 || dest_type(instruction)
        || !operand_value(s, instruction, 0, &address)
        || !operand_value(s, instruction, 1, &source)
        || !operand_value(s, instruction, 2, &length)) return false;
    bool copy = instruction->op == IR_OP_MEMCPY;
    if (address.type.kind != KIND_PTR || length.type.kind != KIND_INT
        || (copy ? source.type.kind != KIND_PTR
                 : source.type.kind != KIND_INT || source.type.size != 1))
        return reject(s, "unsupported memory operands");
    if (!s->emit) return true;
    MIR_op_t args[] = {R(s, address.reg), R(s, source.reg),
                       R(s, length.reg)};
    call_helper(s, copy ? HELPER_MEMCPY : HELPER_MEMSET, 0, args);
    return true;
}

static bool
lower_sizeof(fn_t *s, ir_instr_t *instruction, slot_t *result)
{
    mtype_t sized;
    if (instruction->n_operands != 1
        || instruction->operands[0].kind != IR_OPD_TYPE || !result
        || result->type.kind != KIND_INT
        || !type_info(s->module, instruction->operands[0].type, &sized))
        return reject(s, "malformed sizeof");
    if (!s->emit) return true;
    append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, result->reg),
                           I(s, sized.size)));
    return true;
}

static const ir_final_member_layout_t *
named_inline_member(fn_t *s, th_type *record, core_string_t name)
{
    const ir_final_layout_t *layout = record
        ? final_layout(s->module, record)
        : nullptr;
    for (size_t i = 0; layout && i < layout->n_members; i++)
        if (layout->members[i].name.data
            && core_string_eq(layout->members[i].name, name))
            return layout->members[i].inline_element_count
                ? &layout->members[i] : nullptr;
    return nullptr;
}

static const ir_final_member_layout_t *
inline_member(fn_t *s, const ir_value_t *base)
{
    const ir_instr_t *field = base ? base->def : nullptr;
    const ir_shape_t *shape = base ? ir_value_shape(base) : nullptr;
    if (!field || field->op != IR_OP_FIELD || field->n_operands != 2
        || field->operands[0].kind != IR_OPD_VALUE
        || field->operands[1].kind != IR_OPD_NAME
        || (shape && ir_shape_rank(shape) > 1)) return nullptr;
    return named_inline_member(s,
        th_ind_referent(field->operands[0].value->type),
        field->operands[1].name);
}

static uint64_t
packed_element_width(fn_t *s, th_type *element)
{
    if (ir_machine_of(s->module, element).class == IR_CLASS_BOOL) return 1;
    th_type *definition = ir_type_definition(s->module, element);
    if (!definition) definition = th_resolve(element);
    uint64_t bits = 0;
    th_bitint_flavor flavor = TH_BITINT_UNSIGNED;
    return th_kind_of(definition) == TH_BITINT
        && th_bitint_info(definition, &bits, &flavor)
        && flavor == TH_BITINT_BITS ? bits : 0;
}

static bool
lower_sequence_length(fn_t *s, ir_instr_t *instruction, slot_t *result)
{
    slot_t array;
    if (!operand_value(s, instruction, 0, &array)) return false;
    if (!result || result->type.kind != KIND_INT || array.type.is_box
        || array.type.kind != KIND_MEMORY || array.type.size != 16
        || th_kind_of(th_resolve(instruction->operands[0].value->type))
            != TH_SEQUENCE)
        return reject(s, "unsupported sequence.length operand");
    if (!s->emit) return true;
    MIR_reg_t descriptor = new_reg(s, MIR_T_I64);
    append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, descriptor),
                           M(s, MIR_T_P, 8, array.reg)));
    append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, result->reg),
                           M(s, MIR_T_I64, 24, descriptor)));
    canonicalize(s, result->reg, &result->type);
    return true;
}

static MIR_reg_t
checked_position(fn_t *s, const slot_t *index, MIR_reg_t length)
{
    MIR_reg_t position = new_reg(s, MIR_T_I64);
    append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, position),
                           R(s, index->reg)));
    if (index->type.is_signed) {
        MIR_label_t positive = MIR_new_label(s->ctx);
        append(s, MIR_new_insn(s->ctx, MIR_BGE, L(s, positive),
                               R(s, position), I(s, 0)));
        append(s, MIR_new_insn(s->ctx, MIR_ADD, R(s, position),
                               R(s, position), R(s, length)));
        append(s, positive);
    }
    MIR_label_t ok = MIR_new_label(s->ctx);
    append(s, MIR_new_insn(s->ctx, MIR_UBLT, L(s, ok), R(s, position),
                           R(s, length)));
    slot_t limit = {.type = {.kind = KIND_INT, .size = 8, .width = 64,
                             .machine_width = 64},
                    .reg = length};
    failure_unless(s, ok, &(failure_t){
        .kind = N00BB_FAILURE_INDEX,
        .detail = CORE_STRING_STATIC("an array"),
        .operand_count = 2, .operands = {*index, limit},
    });
    return position;
}

static void
rectangular_row(fn_t *s, MIR_reg_t data, MIR_reg_t descriptor,
                MIR_reg_t position, MIR_reg_t flat, th_type *parent,
                uint32_t child_index, MIR_reg_t address)
{
    th_type *leaf = th_resolve(parent);
    uint32_t rank = 0;
    while (leaf && th_kind_of(leaf) == TH_SEQUENCE) {
        leaf = th_resolve(th_seq_elem(leaf));
        rank++;
    }
    mtype_t leaf_type = {0};
    type_info(s->module, leaf, &leaf_type);
    uint64_t packed = packed_element_width(s, leaf);
    rank_check(s, descriptor, rank);
    MIR_label_t full = MIR_new_label(s->ctx);
    append(s, MIR_new_insn(s->ctx, MIR_BEQ, L(s, full), R(s, flat),
                           I(s, rank)));
    invariant_unless(s, full,
        "the MIR backend only indexes fully rectangular array rows");
    MIR_reg_t rows = load_word(s, MIR_T_I64, 0, descriptor);
    append(s, MIR_new_insn(s->ctx, MIR_UDIV, R(s, rows), R(s, rows),
        R(s, load_word(s, MIR_T_I64, 24, descriptor))));
    MIR_reg_t offset = new_reg(s, MIR_T_I64);
    MIR_reg_t origin = new_reg(s, MIR_T_I64);
    append(s, MIR_new_insn(s->ctx, MIR_MUL, R(s, offset), R(s, position),
                           R(s, rows)));
    if (packed) {
        append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, origin),
                               M(s, MIR_T_U32, 16, descriptor)));
        append(s, MIR_new_insn(s->ctx, MIR_MUL, R(s, offset), R(s, offset),
                               I(s, (int64_t)packed)));
        append(s, MIR_new_insn(s->ctx, MIR_ADD, R(s, offset), R(s, offset),
                               R(s, origin)));
        append(s, MIR_new_insn(s->ctx, MIR_AND, R(s, origin), R(s, offset),
                               I(s, N00B_ABI_ARRAY_ORIGIN_BIT_MASK)));
        append(s, MIR_new_insn(s->ctx, MIR_URSH, R(s, offset), R(s, offset),
                               I(s, 3)));
    }
    else
        append(s, MIR_new_insn(s->ctx, MIR_MUL, R(s, offset), R(s, offset),
                               I(s, leaf_type.size)));
    uint64_t descriptor_bytes = sizeof(n00b_abi_array_descriptor_header_v1)
        + (uint64_t)(rank - 1) * 8;
    MIR_reg_t wrapper = allocate(s, child_index,
        I(s, (int64_t)(16 + descriptor_bytes)), 8, I(s, 0));
    MIR_reg_t suffix = offset_address(s, wrapper, 16);
    append(s, MIR_new_insn(s->ctx, MIR_MOV, M(s, MIR_T_I64, 0, suffix),
                           R(s, rows)));
    append(s, MIR_new_insn(s->ctx, MIR_MOV, M(s, MIR_T_U32, 8, suffix),
                           I(s, rank - 1)));
    MIR_reg_t lower = new_reg(s, MIR_T_I64);
    append(s, MIR_new_insn(s->ctx, MIR_SUB, R(s, lower), R(s, flat),
                           I(s, 1)));
    append(s, MIR_new_insn(s->ctx, MIR_MOV, M(s, MIR_T_U32, 12, suffix),
                           R(s, lower)));
    append(s, MIR_new_insn(s->ctx, MIR_MOV, M(s, MIR_T_U32, 16, suffix),
                           packed ? R(s, origin) : I(s, 0)));
    MIR_reg_t extent = new_reg(s, MIR_T_I64);
    for (uint32_t i = 1; i < rank; i++) {
        append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, extent),
            M(s, MIR_T_I64, 24 + 8 * (int64_t)i, descriptor)));
        append(s, MIR_new_insn(s->ctx, MIR_MOV,
            M(s, MIR_T_I64, 24 + 8 * (int64_t)(i - 1), suffix),
            R(s, extent)));
    }
    MIR_reg_t row = new_reg(s, MIR_T_I64);
    append(s, MIR_new_insn(s->ctx, MIR_ADD, R(s, row), R(s, data),
                           R(s, offset)));
    write_array(s, wrapper, row, suffix);
    append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, address), R(s, wrapper)));
}

static bool
lower_index(fn_t *s, ir_instr_t *instruction, slot_t *result)
{
    bool read = instruction->op == IR_OP_SEQUENCE_GET;
    slot_t base, index;
    if (instruction->n_operands != 2 || !result
        || !operand_value(s, instruction, 0, &base)
        || !operand_value(s, instruction, 1, &index))
        return result ? false : reject(s, "malformed index");
    ir_value_t *source = instruction->operands[0].value;
    th_type *sequence = read ? source->type : th_ind_referent(source->type);
    th_type *element = sequence && th_kind_of(th_resolve(sequence))
            == TH_SEQUENCE ? th_seq_elem(th_resolve(sequence)) : nullptr;
    mtype_t element_type;
    if (!element || index.type.kind != KIND_INT
        || !type_info(s->module, element, &element_type))
        return reject(s, "unsupported index operands");
    bool nested = th_kind_of(th_resolve(element)) == TH_SEQUENCE;
    if (nested && (element_type.kind != KIND_MEMORY || element_type.is_box))
        return reject(s, "indexing boxed nested arrays is not supported");
    uint32_t child_index = 0;
    if (nested && !type_index_of(s, element, &child_index))
        return reject(s, "the array row type has no type index");
    const ir_final_member_layout_t *inline_items = read ? nullptr
        : inline_member(s, source);
    if (inline_items && (inline_items->inline_element_stride_bits % 8
            || inline_items->inline_element_stride_bits / 8
                != element_type.size))
        return reject(s, "packed inline arrays are not supported yet");
    if (read ? base.type.kind != KIND_MEMORY || base.type.size != 16
                 || base.type.is_box
             : base.type.kind != KIND_PTR)
        return reject(s, "unsupported array representation");
    uint64_t packed = inline_items ? 0 : packed_element_width(s, element);
    if (packed > 64) return reject(s, "packed elements are too wide");
    if (read ? !same_representation(&element_type, &result->type)
             : (packed ? !result->type.is_bitptr
                       : result->type.kind != KIND_PTR
                           && !result->type.is_bitptr))
        return reject(s, "the index result differs from the element");
    uint32_t element_index = 0;
    if (packed && (!s->lower->hooks.type_index
            || !s->lower->hooks.type_index(s->lower->hooks.context,
                   s->module, element, &element_index)))
        return reject(s, "the packed element has no type index");
    if (!s->emit) return true;
    MIR_reg_t array = base.reg;
    MIR_reg_t flat = new_reg(s, MIR_T_I64);
    MIR_reg_t data = new_reg(s, MIR_T_I64);
    MIR_reg_t descriptor = new_reg(s, MIR_T_I64);
    MIR_reg_t length = new_reg(s, MIR_T_I64);
    if (inline_items) {
        append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, data), R(s, array)));
        append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, length),
            I(s, (int64_t)inline_items->inline_element_count)));
    }
    else {
        append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, data),
                               M(s, MIR_T_P, 0, array)));
        append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, descriptor),
                               M(s, MIR_T_P, 8, array)));
        append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, length),
                               M(s, MIR_T_I64, 24, descriptor)));
        if (nested)
            append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, flat),
                                   M(s, MIR_T_U32, 12, descriptor)));
    }
    MIR_reg_t position = checked_position(s, &index, length);
    if (packed) {
        MIR_reg_t bits = new_reg(s, MIR_T_I64);
        MIR_reg_t flags = new_reg(s, MIR_T_I64);
        append(s, MIR_new_insn(s->ctx, MIR_MUL, R(s, bits), R(s, position),
                               I(s, (int64_t)packed)));
        append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, flags),
                               M(s, MIR_T_U32, 16, descriptor)));
        append(s, MIR_new_insn(s->ctx, MIR_ADD, R(s, bits), R(s, bits),
                               R(s, flags)));
        MIR_reg_t pointer = read ? stack_slot(s, 16) : result->reg;
        MIR_reg_t byte = new_reg(s, MIR_T_I64);
        append(s, MIR_new_insn(s->ctx, MIR_URSH, R(s, byte), R(s, bits),
                               I(s, 3)));
        append(s, MIR_new_insn(s->ctx, MIR_ADD, R(s, byte), R(s, byte),
                               R(s, data)));
        append(s, MIR_new_insn(s->ctx, MIR_AND, R(s, bits), R(s, bits),
                               I(s, N00B_ABI_ARRAY_ORIGIN_BIT_MASK)));
        append(s, MIR_new_insn(s->ctx, MIR_MOV, M(s, MIR_T_P, 0, pointer),
                               R(s, byte)));
        append(s, MIR_new_insn(s->ctx, MIR_MOV, M(s, MIR_T_U32, 8, pointer),
                               I(s, element_index)));
        append(s, MIR_new_insn(s->ctx, MIR_MOV, M(s, MIR_T_U16, 12, pointer),
                               R(s, bits)));
        append(s, MIR_new_insn(s->ctx, MIR_ADD, R(s, bits), R(s, bits),
                               I(s, (int64_t)packed)));
        append(s, MIR_new_insn(s->ctx, MIR_MOV, M(s, MIR_T_U16, 14, pointer),
                               R(s, bits)));
        if (read) load_bits(s, result, pointer);
        return true;
    }
    MIR_reg_t address = new_reg(s, MIR_T_I64);
    append(s, MIR_new_insn(s->ctx, MIR_MUL, R(s, address), R(s, position),
                           I(s, element_type.size)));
    append(s, MIR_new_insn(s->ctx, MIR_ADD, R(s, address), R(s, address),
                           R(s, data)));
    if (nested && !inline_items) {
        MIR_label_t ragged = MIR_new_label(s->ctx);
        append(s, MIR_new_insn(s->ctx, MIR_UBLE, L(s, ragged), R(s, flat),
                               I(s, 1)));
        rectangular_row(s, data, descriptor, position, flat, sequence,
                        child_index, address);
        append(s, ragged);
    }
    if (read) {
        load_value(s, result, address, 0);
        return true;
    }
    if (result->type.is_bitptr)
        return make_bitptr(s, result, address, element);
    append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, result->reg),
                           R(s, address)));
    return true;
}

static bool
constant_gate(fn_t *s, const ir_instr_t *load)
{
    const ir_value_t *source = load->operands[0].value;
    if (!source || source->kind != IR_VAL_GLOBAL || !source->global
        || !core_string_eq(source->global->name,
                           CORE_STRING_STATIC("n00b_comptime"))
        || !load->dest || !s->lower->hooks.runtime_constants
        || !s->lower->hooks.runtime_constants(s->lower->hooks.context,
                                              s->module)) return false;
    if (ir_annot_get((ir_annots_t *)&load->annots,
                     CORE_STRING_STATIC(N00BB_COMPTIME_TRANSITION_KEY)))
        return true;
    const ir_block_t *block = load->block;
    const ir_instr_t *branch = block ? ir_block_terminator(
        (ir_block_t *)block) : nullptr;
    ir_block_t *taken = branch && branch->op == IR_OP_BRANCH
        && branch->n_operands == 3
        && branch->operands[0].kind == IR_OPD_VALUE
        && branch->operands[0].value == load->dest
        ? ir_succ_at((ir_instr_t *)branch, 0) : nullptr;
    return taken && core_string_starts_with(taken->name,
        CORE_STRING_STATIC("__n00bb_const_run"));
}

static bool
inline_array_load(fn_t *s, ir_instr_t *instruction, slot_t *result,
                  MIR_reg_t address, const ir_final_member_layout_t *member)
{
    th_type *type = dest_type(instruction);
    th_type *element = th_seq_elem(th_resolve(type));
    mtype_t element_type;
    uint32_t index = 0;
    if (instruction->n_mods || !element
        || !type_info(s->module, element, &element_type)
        || member->inline_element_stride_bits % 8
        || member->inline_element_stride_bits / 8 != element_type.size)
        return reject(s, "packed inline array loads are not supported yet");
    if (result->type.kind != KIND_MEMORY || result->type.size != 16
        || result->type.is_box)
        return reject(s, "inline array loads need a plain array result");
    if (!type_index_of(s, type, &index))
        return reject(s, "the inline array type has no type index");
    if (!s->emit) return true;
    uint64_t count = member->inline_element_count;
    uint64_t bytes = count * element_type.size;
    uint64_t alignment = element_type.align > 8 ? element_type.align : 8;
    uint64_t descriptor_bytes = sizeof(n00b_abi_array_descriptor_header_v1)
        + sizeof(uint64_t);
    uint64_t data_offset = (descriptor_bytes + alignment - 1)
        & ~(alignment - 1);
    MIR_reg_t descriptor = flat_descriptor(s, count);
    MIR_reg_t backing = allocate(s, index,
        I(s, (int64_t)(data_offset + (bytes ? bytes : 1))),
        (uint32_t)alignment, R(s, descriptor));
    MIR_op_t header[] = {R(s, backing), R(s, descriptor),
                         I(s, (int64_t)descriptor_bytes)};
    call_helper(s, HELPER_MEMCPY, 0, header);
    MIR_reg_t data = offset_address(s, backing, (int64_t)data_offset);
    MIR_op_t items[] = {R(s, data), R(s, address), I(s, (int64_t)bytes)};
    call_helper(s, HELPER_MEMCPY, 0, items);
    write_array(s, result->reg, data, backing);
    return true;
}

static bool
lower_load(fn_t *s, ir_instr_t *instruction, slot_t *result)
{
    if (instruction->n_operands != 1
        || instruction->operands[0].kind != IR_OPD_VALUE || !result)
        return reject(s, "malformed load");
    ir_value_t *source = instruction->operands[0].value;
    if (result->type.kind == KIND_VOID) return true;
    if (constant_gate(s, instruction)) {
        if (s->emit)
            append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, result->reg),
                                   I(s, 1)));
        return true;
    }
    if (source && source->kind == IR_VAL_GLOBAL) {
        slot_t value;
        if (!value_of(s, source, &value)) return false;
        if (!same_representation(&value.type, &result->type))
            return reject(s, "global read differs in representation");
        if (s->emit) move_value(s, result->reg, &value);
        return true;
    }
    slot_t address;
    if (!operand_value(s, instruction, 0, &address)) return false;
    if (instruction->n_mods)
        return lower_atomic_load(s, instruction, result, &address);
    if (address.type.is_bitptr) {
        if (result->type.kind != KIND_INT)
            return reject(s, "only integer bit references are supported");
        if (s->emit) load_bits(s, result, address.reg);
        return true;
    }
    if (address.type.kind != KIND_PTR)
        return reject(s, "load through a boxed reference");
    const ir_final_member_layout_t *member = th_kind_of(th_resolve(
            dest_type(instruction))) == TH_SEQUENCE
        ? inline_member(s, instruction->operands[0].value) : nullptr;
    if (member)
        return inline_array_load(s, instruction, result, address.reg,
                                 member);
    if (!s->emit) return true;
    load_value(s, result, address.reg, 0);
    return true;
}

static bool fixed_array_store(fn_t *s, MIR_reg_t address,
                              const slot_t *value, th_type *type,
                              const char *text);

#define FIXED_TEXT \
    "the assigned array has a different length than the fixed-size array"

static bool
inline_array_store(fn_t *s, MIR_reg_t address, const slot_t *value,
                   th_type *storage, const ir_final_member_layout_t *member)
{
    th_type *element = th_seq_elem(th_resolve(storage));
    mtype_t element_type;
    if (!element || !type_info(s->module, element, &element_type)
        || member->inline_element_stride_bits % 8
        || member->inline_element_stride_bits / 8 != element_type.size)
        return reject(s, "packed inline array stores are not supported yet");
    if (value->type.kind != KIND_MEMORY || value->type.size != 16
        || value->type.is_box)
        return reject(s, "inline array stores need a plain array");
    if (!s->emit) return emit_barrier(s, value, storage);
    MIR_reg_t data = fixed_length_data(s, value->reg,
                                       member->inline_element_count);
    if (!emit_barrier(s, value, storage)) return false;
    MIR_op_t args[] = {
        R(s, address), R(s, data),
        I(s, (int64_t)(member->inline_element_count * element_type.size)),
    };
    call_helper(s, HELPER_MEMMOVE, 0, args);
    return true;
}

static bool
row_store(fn_t *s, ir_instr_t *instruction, MIR_reg_t address,
          const slot_t *value, th_type *storage, MIR_label_t *done)
{
    const ir_instr_t *indexed = instruction->operands[0].value->def;
    slot_t parent;
    if (!indexed || indexed->op != IR_OP_INDEX || !indexed->n_operands
        || indexed->operands[0].kind != IR_OPD_VALUE
        || !value_of(s, indexed->operands[0].value, &parent))
        return !s->failed;
    if (parent.type.kind != KIND_PTR) return true;
    MIR_label_t ragged = s->emit ? MIR_new_label(s->ctx) : nullptr;
    if (s->emit) {
        MIR_reg_t descriptor = new_reg(s, MIR_T_I64);
        MIR_reg_t flat = new_reg(s, MIR_T_I64);
        append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, descriptor),
                               M(s, MIR_T_P, 8, parent.reg)));
        append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, flat),
                               M(s, MIR_T_U32, 12, descriptor)));
        append(s, MIR_new_insn(s->ctx, MIR_UBLE, L(s, ragged), R(s, flat),
                               I(s, 1)));
    }
    if (!fixed_array_store(s, address, value, storage,
            "the assigned row has a different shape than the row it "
            "replaces")) return false;
    if (s->emit) {
        *done = MIR_new_label(s->ctx);
        append(s, MIR_new_insn(s->ctx, MIR_JMP, L(s, *done)));
        append(s, ragged);
    }
    return true;
}

static void
mismatch_if(fn_t *s, MIR_reg_t invalid, MIR_reg_t left, int64_t left_offset,
            MIR_insn_code_t load, MIR_op_t right)
{
    MIR_reg_t value = new_reg(s, MIR_T_I64);
    MIR_reg_t differs = new_reg(s, MIR_T_I64);
    append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, value),
        M(s, load == MIR_UEXT32 ? MIR_T_U32 : MIR_T_I64, left_offset,
          left)));
    append(s, MIR_new_insn(s->ctx, MIR_NE, R(s, differs), R(s, value),
                           right));
    append(s, MIR_new_insn(s->ctx, MIR_OR, R(s, invalid), R(s, invalid),
                           R(s, differs)));
}

static bool
fixed_array_store(fn_t *s, MIR_reg_t address, const slot_t *value,
                  th_type *type, const char *text)
{
    th_type *element = th_resolve(type);
    uint32_t rank = 0;
    while (element && th_kind_of(element) == TH_SEQUENCE) {
        element = th_resolve(th_seq_elem(element));
        rank++;
    }
    const ir_final_layout_t *layout = element
        ? final_layout(s->module, element) : nullptr;
    uint64_t stride_bits = 0;
    if (!rank || !layout || !ir_layout_final_stride_bits(layout,
            &stride_bits) || !stride_bits || stride_bits % 8)
        return reject(s, "unsupported fixed-size array element");
    if (packed_element_width(s, element))
        return reject(s, "packed fixed-size array stores are not supported "
                         "yet");
    if (value->type.kind != KIND_MEMORY || value->type.size != 16
        || value->type.is_box)
        return reject(s, "fixed-size array stores need a plain array");
    if (!s->emit) return emit_barrier(s, value, type);
    MIR_reg_t target_data = load_word(s, MIR_T_P, 0, address);
    MIR_reg_t target = load_word(s, MIR_T_P, 8, address);
    MIR_reg_t source_data = load_word(s, MIR_T_P, 0, value->reg);
    MIR_reg_t source = load_word(s, MIR_T_P, 8, value->reg);
    MIR_reg_t count = load_word(s, MIR_T_I64, 0, target);
    MIR_reg_t source_count = load_word(s, MIR_T_I64, 0, source);
    MIR_reg_t invalid = new_reg(s, MIR_T_I64);
    append(s, MIR_new_insn(s->ctx, MIR_NE, R(s, invalid), R(s, count),
                           R(s, source_count)));
    MIR_reg_t descriptors[] = {target, source};
    for (uint32_t which = 0; which < 2; which++) {
        mismatch_if(s, invalid, descriptors[which], 8, MIR_UEXT32,
                    I(s, rank));
        mismatch_if(s, invalid, descriptors[which], 12, MIR_UEXT32,
                    I(s, rank));
    }
    MIR_reg_t extent = new_reg(s, MIR_T_I64);
    for (uint32_t i = 0; i < rank; i++) {
        append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, extent),
            M(s, MIR_T_I64, 24 + 8 * (int64_t)i, source)));
        mismatch_if(s, invalid, target, 24 + 8 * (int64_t)i, MIR_MOV,
                    R(s, extent));
    }
    MIR_label_t ok = MIR_new_label(s->ctx);
    append(s, MIR_new_insn(s->ctx, MIR_BF, L(s, ok), R(s, invalid)));
    mtype_t word = {.kind = KIND_INT, .size = 8, .width = 64,
                    .machine_width = 64};
    failure_unless(s, ok, &(failure_t){
        .kind = N00BB_FAILURE_SHAPE,
        .text = borrowed(text), .operand_count = 2,
        .operands = {{.type = word, .reg = count},
                     {.type = word, .reg = source_count}},
    });
    if (!emit_barrier(s, value, type)) return false;
    MIR_reg_t bytes = new_reg(s, MIR_T_I64);
    append(s, MIR_new_insn(s->ctx, MIR_MUL, R(s, bytes), R(s, count),
                           I(s, (int64_t)(stride_bits / 8))));
    MIR_op_t args[] = {R(s, target_data), R(s, source_data), R(s, bytes)};
    call_helper(s, HELPER_MEMMOVE, 0, args);
    return true;
}

static bool
lower_store(fn_t *s, ir_instr_t *instruction)
{
    slot_t address, value;
    if (!operand_value(s, instruction, 0, &address)
        || !operand_value(s, instruction, 1, &value)) return false;
    if (value.type.kind == KIND_VOID) return true;
    if (instruction->n_mods)
        return lower_atomic_store(s, instruction, &address, &value);
    if (address.type.is_bitptr) {
        if (value.type.kind != KIND_INT)
            return reject(s, "only integer bit references are supported");
        if (s->emit) store_bits(s, address.reg, &value);
        return true;
    }
    if (address.type.kind != KIND_PTR)
        return reject(s, "store through a boxed reference");
    th_type *storage = th_ind_referent(instruction->operands[0].value->type);
    mtype_t stored;
    if (!storage || !type_info(s->module, storage, &stored)
        || !same_representation(&stored, &value.type))
        return reject(s, "stored value differs from its storage");
    MIR_label_t row_done = nullptr;
    if (th_kind_of(th_resolve(storage)) == TH_SEQUENCE) {
        ir_value_t *target = instruction->operands[0].value;
        const ir_shape_t *shape = ir_value_shape(target);
        bool field = target->def && target->def->op == IR_OP_FIELD;
        if (n00bb_fixed_array_store(instruction)
            || (field && shape && ir_shape_rank(shape) > 1))
            return fixed_array_store(s, address.reg, &value, storage,
                                     FIXED_TEXT);
        const ir_final_member_layout_t *member = inline_member(s, target);
        if (member)
            return inline_array_store(s, address.reg, &value, storage,
                                      member);
        if (!row_store(s, instruction, address.reg, &value, storage,
                       &row_done)) return false;
        if (!n00bb_sequence_transfers_storage(instruction->operands[1].value)
            && !copy_array(s, &value, storage, &value)) return false;
    }
    address_kind_t target = address_kind(s, instruction->operands[0].value);
    if (target != ADDRESS_STACK && !escaped(s, &value, storage)) return false;
    if (target == ADDRESS_ELSEWHERE && !emit_barrier(s, &value, storage))
        return false;
    if (!s->emit || value.type.kind == KIND_VOID) return true;
    store_value(s, address.reg, 0, &value);
    if (row_done) append(s, row_done);
    return true;
}

static bool
lower_global_store(fn_t *s, ir_instr_t *instruction)
{
    if (instruction->n_operands != 2
        || instruction->operands[0].kind != IR_OPD_VALUE
        || !instruction->operands[0].value
        || instruction->operands[0].value->kind != IR_VAL_GLOBAL)
        return reject(s, "malformed global.store");
    ir_global_t *global = instruction->operands[0].value->global;
    slot_t value;
    if (!operand_value(s, instruction, 1, &value)) return false;
    mtype_t stored;
    if (!type_info(s->module, global->type, &stored)
        || !same_representation(&stored, &value.type))
        return reject(s, "stored value differs from the global");
    if (th_kind_of(th_resolve(global->type)) == TH_SEQUENCE) {
        if (n00bb_fixed_array_store(instruction)
            || n00bb_inline_global_count(s->module, global)) {
            MIR_reg_t address = 0;
            return global_address(s, global, &address)
                && fixed_array_store(s, address, &value, global->type,
                       FIXED_TEXT);
        }
        if (!n00bb_sequence_transfers_storage(instruction->operands[1].value)
            && !copy_array(s, &value, global->type, &value)) return false;
    }
    MIR_reg_t address = 0;
    if (!global_address(s, global, &address)
        || !escaped(s, &value, global->type)) return false;
    if (!s->emit || value.type.kind == KIND_VOID) return true;
    store_value(s, address, 0, &value);
    return true;
}

static MIR_type_t
native_type(const mtype_t *type)
{
    if (type->kind == KIND_INT)
        return type->is_bool ? MIR_T_U8 : memory_type(type);
    return memory_type(type);
}

static bool
native_shape(fn_t *s, th_type *type, const mtype_t *info, uint32_t *words)
{
    *words = 1;
    if (info->kind != KIND_MEMORY) return true;
    if (is_string_type(type)) {
        *words = 2;
        return true;
    }
    return reject(s, "only strings cross into C by value");
}

static MIR_item_t
callee_item(fn_t *s, ir_func_t *callee)
{
    bool found = false;
    MIR_item_t item = core_dict_get(&s->lower->items, callee, &found);
    if (found) return item;
    core_string_t symbol = n00bb_mir_function_symbol(s->lower, callee);
    const char *name = keep_name(s->lower, symbol);
    n00bb_mir_hooks_t *hooks = &s->lower->hooks;
    item = hooks->linked && hooks->linked(hooks->context, symbol)
        ? MIR_new_import(s->ctx, name) : MIR_new_forward(s->ctx, name);
    core_dict_put(&s->lower->items, callee, item);
    return item;
}

typedef struct {
    slot_t bits;
    slot_t element;
    MIR_reg_t slot;
} writeback_t;

static const char *const special_natives[] = {
    "__n00bb_array_clear", "__n00bb_array_prefix", "__n00bb_array_length",
    "n00bb_bitptr", "n00bb_box_as", "n00bb_box_of", "n00bb_result_box",
    "n00bb_load_le_u32", "n00bb_load_le_u64",
};

static int static_type_test(fn_t *s, const ir_instr_t *test);

static bool
special_native(core_string_t name)
{
    if (name.u8_bytes > 13 && !memcmp(name.data, "n00b.syscall.", 13))
        return true;
    for (size_t i = 0; i < sizeof(special_natives) / sizeof(*special_natives);
         i++)
        if (core_string_eq(name, borrowed(special_natives[i])))
            return true;
    return false;
}

static bool
lower_box_native(fn_t *s, ir_instr_t *instruction, core_string_t name,
                 slot_t *result)
{
    if (!result) return reject(s, "a box native has no destination");
    if (core_string_eq(name, CORE_STRING_STATIC("n00bb_result_box"))) {
        if (instruction->n_operands != 1 || result->type.kind != KIND_PTR)
            return reject(s, "malformed result box access");
        if (!s->signature.result_box)
            return reject(s, "the function has no result box");
        return !s->emit || pointer_result(s, result, s->result_box);
    }
    slot_t operand;
    if (instruction->n_operands != 2
        || !operand_value(s, instruction, 1, &operand)) return false;
    if (core_string_eq(name, CORE_STRING_STATIC("n00bb_box_as"))) {
        if (operand.type.kind != KIND_PTR || !result->type.is_box)
            return reject(s, "malformed box_as");
        if (s->emit) load_value(s, result, operand.reg, 0);
        return true;
    }
    if (result->type.kind != KIND_PTR)
        return reject(s, "malformed box_of");
    mtype_t box = {0};
    sixteen_bytes(&box, true);
    slot_t boxed;
    if (!adapt_value(s, &operand, instruction->operands[1].value->type,
                     dest_type(instruction), &box, true, &boxed))
        return false;
    if (!s->emit) return true;
    MIR_reg_t slot = stack_slot(s, 16);
    copy_bytes(s, slot, 0, boxed.reg, 0, 16);
    return pointer_result(s, result, slot);
}

static bool
lower_syscall(fn_t *s, ir_instr_t *instruction, core_string_t name,
              slot_t *result)
{
    uint64_t number = 0;
    size_t at = 13;
    for (; at < name.u8_bytes && name.data[at] >= '0'
           && name.data[at] <= '9'; at++)
        number = number * 10 + (uint64_t)(name.data[at] - '0');
    if (at == 13 || at >= name.u8_bytes || name.data[at] != '.'
        || instruction->n_operands > 7)
        return reject(s, "malformed syscall native");
    MIR_op_t args[7] = {I(s, (int64_t)number)};
    for (uint32_t i = 1; i < 7; i++) {
        slot_t value;
        if (i >= instruction->n_operands) {
            args[i] = I(s, 0);
            continue;
        }
        if (!operand_value(s, instruction, i, &value)) return false;
        if (value.type.kind != KIND_INT && value.type.kind != KIND_PTR)
            return reject(s, "a syscall argument is neither an integer "
                             "nor a pointer");
        args[i] = R(s, value.reg);
    }
    if (result && result->type.kind != KIND_INT
        && result->type.kind != KIND_VOID)
        return reject(s, "a syscall result must be an integer");
    if (!s->emit) return true;
    bool returns = result && result->type.kind == KIND_INT;
    call_helper(s, HELPER_SYSCALL, returns ? result->reg : 0, args);
    if (returns) canonicalize(s, result->reg, &result->type);
    return true;
}

static void
write_bitptr(fn_t *s, MIR_reg_t to, MIR_op_t base, MIR_op_t index,
             MIR_op_t start, MIR_op_t end)
{
    append(s, MIR_new_insn(s->ctx, MIR_MOV, M(s, MIR_T_P, 0, to), base));
    append(s, MIR_new_insn(s->ctx, MIR_MOV, M(s, MIR_T_U32, 8, to), index));
    append(s, MIR_new_insn(s->ctx, MIR_MOV, M(s, MIR_T_U16, 12, to), start));
    append(s, MIR_new_insn(s->ctx, MIR_MOV, M(s, MIR_T_U16, 14, to), end));
}

static bool boxed_reference_bitptr(fn_t *s, const slot_t *reference,
                                   slot_t *result);
static bool frame_storage(fn_t *s, const ir_instr_t *instruction);

static bool
lower_reference_bitptr(fn_t *s, ir_instr_t *instruction, slot_t *result)
{
    slot_t reference;
    if (instruction->n_operands != 2 || !result
        || !operand_value(s, instruction, 1, &reference))
        return result ? false : reject(s, "malformed bitptr");
    if (result->type.kind != KIND_MEMORY || result->type.size != 16)
        return reject(s, "bitptr needs the Bitptr record");
    if (reference.type.is_bitptr) {
        if (s->emit) copy_bytes(s, result->reg, 0, reference.reg, 0, 16);
        return true;
    }
    if (reference.type.is_box) {
        MIR_op_t probe[] = {I(s, 0), I(s, 0)};
        if (!s->emit && !call_runtime_value(s,
                "sys.internal.box.type_component", probe, 2, true, 0))
            return false;
        return boxed_reference_bitptr(s, &reference, result);
    }
    th_type *referent = th_ind_referent(
        th_resolve(instruction->operands[1].value->type));
    const ir_final_layout_t *layout = referent
        ? final_layout(s->module, referent)
        : nullptr;
    uint64_t width = 0;
    uint32_t index = 0;
    if (reference.type.kind != KIND_PTR || !layout
        || !ir_layout_final_stride_bits(layout, &width) || width > UINT16_MAX
        || !type_index_of(s, referent, &index))
        return reject(s, "bitptr needs a reference with a known referent");
    if (!s->emit) return true;
    write_bitptr(s, result->reg, R(s, reference.reg), I(s, index), I(s, 0),
                 I(s, (int64_t)width));
    return true;
}

static bool
lower_array_clear(fn_t *s, ir_instr_t *instruction)
{
    slot_t address, index;
    if (instruction->n_operands != 3
        || !operand_value(s, instruction, 1, &address)
        || !operand_value(s, instruction, 2, &index)) return false;
    th_type *cleared = th_ind_referent(
        th_resolve(instruction->operands[1].value->type));
    if (address.type.kind != KIND_PTR || index.type.kind != KIND_INT
        || !cleared || th_kind_of(th_resolve(cleared)) != TH_SEQUENCE)
        return reject(s, "malformed array clear");
    MIR_reg_t type = s->emit ? new_reg(s, MIR_T_I64) : 0;
    if (!runtime_type(s, cleared, type)) return false;
    MIR_op_t args[] = {R(s, address.reg), R(s, type), R(s, index.reg)};
    return call_runtime(s, "sys.internal.box.array_clear_slot", args, 3);
}

static bool
lower_array_prefix(fn_t *s, ir_instr_t *instruction, slot_t *result)
{
    slot_t source, length;
    if (instruction->n_operands != 3 || !result
        || !operand_value(s, instruction, 1, &source)
        || !operand_value(s, instruction, 2, &length))
        return result ? false : reject(s, "malformed array prefix");
    th_type *type = instruction->operands[1].value->type;
    mtype_t box = {0};
    sixteen_bytes(&box, true);
    slot_t boxed;
    if (length.type.kind != KIND_INT
        || !adapt_value(s, &source, type, type, &box, true, &boxed))
        return s->failed ? false : reject(s, "malformed array prefix");
    MIR_reg_t prefix = s->emit ? stack_slot(s, 16) : 0;
    if (s->emit) zero_bytes(s, prefix, 16);
    MIR_op_t args[] = {R(s, boxed.reg), R(s, length.reg), R(s, prefix)};
    if (!call_runtime(s, "sys.internal.gc.box_store.array_prefix", args, 3))
        return false;
    slot_t adapted, prefixed = {.type = box, .reg = prefix};
    if (!adapt_value(s, &prefixed, type, dest_type(instruction),
                     &result->type, frame_storage(s, instruction), &adapted))
        return false;
    if (s->emit) move_value(s, result->reg, &adapted);
    return true;
}

static bool
boxed_reference_bitptr(fn_t *s, const slot_t *reference, slot_t *result)
{
    if (!s->emit) return true;
    MIR_reg_t index = new_reg(s, MIR_T_I64);
    MIR_reg_t data = new_reg(s, MIR_T_I64);
    MIR_reg_t row = new_reg(s, MIR_T_I64);
    MIR_reg_t bits = new_reg(s, MIR_T_I64);
    append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, index),
                           M(s, MIR_T_U32, 4, reference->reg)));
    append(s, MIR_new_insn(s->ctx, MIR_AND, R(s, index), R(s, index),
                           I(s, 0x7fffffff)));
    append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, data),
                           M(s, MIR_T_I64, 8, reference->reg)));
    MIR_op_t row_args[] = {R(s, index)};
    call_helper(s, HELPER_ABI_TYPE, row, row_args);
    append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, bits),
                           M(s, MIR_T_I64, 8, row)));
    MIR_label_t address = MIR_new_label(s->ctx);
    MIR_label_t done = MIR_new_label(s->ctx);
    append(s, MIR_new_insn(s->ctx, MIR_BNE, L(s, address), R(s, bits),
                           I(s, 128)));
    copy_bytes(s, result->reg, 0, data, 0, 16);
    append(s, MIR_new_insn(s->ctx, MIR_JMP, L(s, done)));
    append(s, address);
    MIR_op_t component[] = {R(s, index), I(s, 0)};
    if (!call_runtime_value(s, "sys.internal.box.type_component", component,
                            2, true, index)) return false;
    call_helper(s, HELPER_ABI_TYPE, row, row_args);
    append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, bits),
                           M(s, MIR_T_I64, 8, row)));
    write_bitptr(s, result->reg, R(s, data), R(s, index), I(s, 0),
                 R(s, bits));
    append(s, done);
    return true;
}

static bool
lower_special_native(fn_t *s, ir_instr_t *instruction, core_string_t name,
                     slot_t *result)
{
    if (name.u8_bytes > 13 && !memcmp(name.data, "n00b.syscall.", 13))
        return lower_syscall(s, instruction, name, result);
    if (core_string_eq(name, CORE_STRING_STATIC("n00bb_bitptr")))
        return lower_reference_bitptr(s, instruction, result);
    if (core_string_eq(name, CORE_STRING_STATIC("__n00bb_array_clear")))
        return lower_array_clear(s, instruction);
    if (core_string_eq(name, CORE_STRING_STATIC("__n00bb_array_prefix")))
        return lower_array_prefix(s, instruction, result);
    if (core_string_eq(name, CORE_STRING_STATIC("n00bb_result_box"))
        || core_string_eq(name, CORE_STRING_STATIC("n00bb_box_of"))
        || core_string_eq(name, CORE_STRING_STATIC("n00bb_box_as")))
        return lower_box_native(s, instruction, name, result);
    bool le64 = core_string_eq(name, CORE_STRING_STATIC("n00bb_load_le_u64"));
    bool le32 = core_string_eq(name, CORE_STRING_STATIC("n00bb_load_le_u32"));
    if (!le64 && !le32)
        return reject(s, "the special native %.*s is not supported yet",
                      (int)name.u8_bytes, name.data);
    slot_t address;
    if (instruction->n_operands != 2 || !result
        || !operand_value(s, instruction, 1, &address)
        || address.type.kind != KIND_PTR || result->type.kind != KIND_INT
        || result->type.size != (le64 ? 8u : 4u))
        return result ? false : reject(s, "malformed little-endian load");
    if (s->emit) load_value(s, result, address.reg, 0);
    return true;
}

static bool
boxed_reference_argument(fn_t *s, th_type *source, th_type *formal,
                         slot_t *argument)
{
    mtype_t box = {0};
    sixteen_bytes(&box, true);
    th_type *reference = th_ind(ir_module_types(s->module), 0, formal);
    if (!argument->type.is_box
        && (argument->type.kind != KIND_PTR
            || !adapt_value(s, argument, source, reference, &box, true,
                            argument)))
        return s->failed ? false
            : reject(s, "a by-reference argument is not a reference");
    if (s->emit) {
        MIR_reg_t slot = stack_slot(s, 16);
        copy_bytes(s, slot, 0, argument->reg, 0, 16);
        argument->reg = slot;
    }
    argument->type = (mtype_t){.kind = KIND_PTR, .size = 8, .align = 8,
                               .machine_class = IR_CLASS_PTR};
    return true;
}

static bool
call_arguments(fn_t *s, ir_instr_t *instruction,
               const signature_t *signature, bool native, uint32_t bound,
               slot_t *arguments, bool *missing, uint32_t *words)
{
    *words = bound;
    for (uint32_t i = bound; i < signature->count; i++) {
        const ir_operand_t *operand = &instruction->operands[i + 1 - bound];
        uint32_t needed = 1;
        if (operand->kind == IR_OPD_MISSING) {
            if (!signature->optional[i] || native)
                return reject(s, "an argument is missing");
            missing[i] = true;
            arguments[i] = (slot_t){.type = signature->params[i]};
            *words += 1;
            continue;
        }
        if (operand->kind == IR_OPD_FRESH && signature->by_reference[i]) {
            if (!value_of(s, operand->value, &arguments[i])) return false;
        }
        else if (!operand_value(s, instruction, i + 1, &arguments[i]))
            return false;
        if (signature->boxed_reference[i] && !native) {
            if (!boxed_reference_argument(s, operand->value->type,
                                          signature->formals[i],
                                          &arguments[i])) return false;
            *words += 1;
            continue;
        }
        if (native && signature->params[i].kind == KIND_PTR
            && !signature->by_reference[i] && arguments[i].type.is_bitptr) {
            MIR_reg_t address = s->emit ? new_reg(s, MIR_T_I64) : 0;
            if (s->emit) {
                MIR_reg_t start = new_reg(s, MIR_T_I64);
                append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, start),
                    M(s, MIR_T_U16, 12, arguments[i].reg)));
                append(s, MIR_new_insn(s->ctx, MIR_URSH, R(s, start),
                                       R(s, start), I(s, 3)));
                append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, address),
                    M(s, MIR_T_P, 0, arguments[i].reg)));
                append(s, MIR_new_insn(s->ctx, MIR_ADD, R(s, address),
                                       R(s, address), R(s, start)));
            }
            arguments[i] = (slot_t){.type = signature->params[i],
                                    .reg = address};
        }
        bool native_reference = native && signature->params[i].kind
                == KIND_PTR && arguments[i].type.kind == KIND_PTR;
        if (!native_reference
            && !same_representation(&arguments[i].type, &signature->params[i])
            && ((native && !(arguments[i].type.is_box
                             && signature->params[i].kind == KIND_PTR))
                || signature->by_reference[i]
                || !adapt_value(s, &arguments[i], operand->value->type,
                       signature->formals[i], &signature->params[i], true,
                       &arguments[i])))
            return s->failed ? false
                : reject_pair(s, "an argument differs from its parameter",
                    operand->value->type, &arguments[i].type,
                    signature->formals[i], &signature->params[i]);
        if (native && signature->by_reference[i]
            && arguments[i].type.is_bitptr)
            return reject(s, "bit references cannot cross into C");
        if (native && !signature->by_reference[i]
            && !native_shape(s, signature->formals[i], &signature->params[i],
                             &needed)) return false;
        *words += needed;
    }
    *words += signature->optional_count ? 1 : 0;
    if (*words + 1 > 32)
        return reject(s, "calls with more than 31 argument words are not "
                         "supported yet");
    return true;
}

static void
push_argument(MIR_var_t *vars, MIR_op_t *ops, size_t *var,
              size_t *op_count, MIR_type_t type, MIR_op_t op)
{
    vars[*var] = (MIR_var_t){.type = type, .name = arg_names[*var]};
    (*var)++;
    ops[(*op_count)++] = op;
}

static bool
frame_storage(fn_t *s, const ir_instr_t *instruction)
{
    if (s->emit && !s->live) s->live = ir_func_liveness(s->function);
    return s->emit && s->live
        && !ir_live_block_on_cycle(s->live, instruction->block);
}

static bool
lower_box(fn_t *s, ir_instr_t *instruction, slot_t *result)
{
    slot_t value;
    if (instruction->n_operands != 1 || !result
        || !operand_value(s, instruction, 0, &value))
        return result ? false : reject(s, "malformed box");
    th_type *source = th_resolve(instruction->operands[0].value->type);
    th_type *target = th_resolve(dest_type(instruction));
    if (th_builtin_applied(source, TH_BUILTIN_OPTION, 1)
        && th_builtin_applied(target, TH_BUILTIN_OPTION, 1)
        && !same_representation(&value.type, &result->type))
        return reject(s, "boxing option payloads is not supported yet");
    slot_t adapted;
    if (!adapt_value(s, &value, source, target, &result->type,
                     frame_storage(s, instruction), &adapted)) return false;
    if (s->emit) move_value(s, result->reg, &adapted);
    return true;
}

static bool
variable_path(th_type *pattern, th_type *variable, uint32_t *path,
              uint32_t *depth)
{
    pattern = th_resolve(pattern);
    if (!pattern || *depth >= 8) return false;
    th_kind kind = th_kind_of(pattern);
    if (kind == TH_VAR) return pattern == th_resolve(variable);
    size_t count = kind == TH_NAMED ? th_named_nargs(pattern)
        : kind == TH_SEQUENCE || kind == TH_INDIRECTION ? 1 : 0;
    for (size_t i = 0; i < count; i++) {
        const th_arg *argument = kind == TH_NAMED
            ? th_named_arg(pattern, i) : nullptr;
        th_type *child = kind == TH_SEQUENCE ? th_seq_elem(pattern)
            : kind == TH_INDIRECTION ? th_ind_referent(pattern)
            : argument && argument->kind == TH_ARG_TYPE ? argument->type
            : nullptr;
        if (!child) continue;
        path[(*depth)++] = (uint32_t)i;
        if (variable_path(child, variable, path, depth)) return true;
        (*depth)--;
    }
    return false;
}

static bool
boxed_type_component(fn_t *s, MIR_reg_t box, th_type *pattern,
                     th_type *variable, MIR_reg_t out)
{
    uint32_t path[8], depth = 0;
    if (!variable_path(pattern, variable, path, &depth)) return false;
    if (s->emit) {
        append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, out),
                               M(s, MIR_T_U32, 4, box)));
        append(s, MIR_new_insn(s->ctx, MIR_AND, R(s, out), R(s, out),
                               I(s, 0x7fffffff)));
    }
    for (uint32_t i = 0; i < depth; i++) {
        MIR_op_t args[] = {R(s, out), I(s, path[i])};
        if (!call_runtime_value(s, "sys.internal.box.type_component", args,
                                2, true, out)) return true;
    }
    return true;
}

static bool
variable_type(fn_t *s, th_type *variable, MIR_reg_t out)
{
    for (uint32_t i = 0; i < s->signature.count; i++) {
        bool boxed = s->signature.boxed_reference[i];
        if (s->signature.optional[i]
            || (!boxed && (s->signature.by_reference[i]
                           || !s->signature.params[i].is_box))) continue;
        bool found = false;
        slot_t *slot = core_dict_get(&s->values, s->function->params[i],
                                     &found);
        th_type *pattern = boxed
            ? th_ind(ir_module_types(s->module), 0, s->signature.formals[i])
            : s->signature.formals[i];
        if (slot && boxed_type_component(s, slot->reg, pattern, variable,
                                         out))
            return !s->failed;
    }
    if (s->signature.result_box
        && boxed_type_component(s, s->result_box,
                                th_func_ret(s->function->type), variable,
                                out))
        return !s->failed;
    return reject(s, "a type variable has no run-time source");
}

static bool
runtime_type(fn_t *s, th_type *type, MIR_reg_t out)
{
    type = th_resolve(type);
    if (th_is_closed(ir_module_types(s->module), type)) {
        uint32_t index = 0;
        if (!type_index_of(s, type, &index))
            return reject(s, "the type has no type index");
        if (s->emit)
            append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, out),
                                   I(s, index)));
        return true;
    }
    th_kind kind = th_kind_of(type);
    if (kind == TH_VAR) return variable_type(s, type, out);
    if (kind == TH_SEQUENCE || kind == TH_INDIRECTION) {
        if (!runtime_type(s, kind == TH_SEQUENCE ? th_seq_elem(type)
                                                 : th_ind_referent(type),
                          out)) return false;
        MIR_op_t args[] = {R(s, out)};
        return call_runtime_value(s, kind == TH_SEQUENCE
            ? "sys.internal.box.array_type_of"
            : "sys.internal.box.reference_type_of", args, 1, true, out);
    }
    core_string_t name = {0};
    size_t count = 0;
    if (!th_named_info(type, &name, nullptr, &count) || !name.data || !count
        || count > 64)
        return reject(s, "this open type has no run-time form");
    MIR_reg_t values = s->emit ? stack_slot(s, (uint32_t)count * 4) : 0;
    MIR_reg_t child = s->emit ? new_reg(s, MIR_T_I64) : 0;
    for (size_t i = 0; i < count; i++) {
        const th_arg *argument = th_named_arg(type, i);
        if (!argument || argument->kind != TH_ARG_TYPE)
            return reject(s, "this open type has no run-time form");
        if (!runtime_type(s, argument->type, child)) return false;
        if (s->emit)
            append(s, MIR_new_insn(s->ctx, MIR_MOV,
                M(s, MIR_T_U32, (int64_t)i * 4, values), R(s, child)));
    }
    MIR_reg_t text = 0;
    if (s->emit) {
        text = new_reg(s, MIR_T_I64);
        MIR_item_t bytes = MIR_new_data(s->ctx,
            fresh_name(s->lower, "bytes"), MIR_T_U8, name.u8_bytes,
            name.data);
        append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, text),
                               MIR_new_ref_op(s->ctx, bytes)));
    }
    MIR_op_t args[] = {R(s, text), I(s, (int64_t)name.u8_bytes),
                       R(s, values), I(s, (int64_t)count)};
    return call_runtime_value(s, "sys.internal.box.named_type", args, 4,
                              true, out);
}

enum { FRAME_PAYLOAD_CAPACITY = 64 };

static bool
runtime_payload(fn_t *s, bool frame, MIR_reg_t index, MIR_reg_t bits)
{
    MIR_reg_t bytes = s->emit ? new_reg(s, MIR_T_I64) : 0;
    MIR_op_t args[] = {R(s, index)};
    if (!call_runtime_value(s, "sys.internal.box.payload_bytes", args, 1,
                            true, bytes)) return false;
    MIR_label_t heap = s->emit ? MIR_new_label(s->ctx) : nullptr;
    MIR_label_t done = s->emit ? MIR_new_label(s->ctx) : nullptr;
    if (s->emit) {
        append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, bits), I(s, 0)));
        append(s, MIR_new_insn(s->ctx, MIR_BEQ, L(s, done), R(s, bytes),
                               I(s, 0)));
        if (frame) {
            MIR_reg_t storage = stack_slot(s, FRAME_PAYLOAD_CAPACITY);
            append(s, MIR_new_insn(s->ctx, MIR_UBGT, L(s, heap),
                                   R(s, bytes),
                                   I(s, FRAME_PAYLOAD_CAPACITY)));
            zero_bytes(s, storage, FRAME_PAYLOAD_CAPACITY);
            append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, bits),
                                   R(s, storage)));
            append(s, MIR_new_insn(s->ctx, MIR_JMP, L(s, done)));
        }
        append(s, heap);
    }
    MIR_op_t allocation[] = {R(s, index), R(s, bytes), I(s, 16), I(s, 0)};
    if (!call_runtime_value(s, "sys.internal.gc.alloc.allocate_runtime",
                            allocation, 4, true, bits)) return false;
    if (s->emit) append(s, done);
    return true;
}

static bool
prepare_result_box(fn_t *s, ir_instr_t *instruction, th_type *callee,
                   MIR_reg_t *out)
{
    th_type *signature = ir_instr_call_signature(instruction);
    th_type *success = th_func_ret(signature ? signature : callee);
    th_type *own = th_func_ret(s->function->type);
    if (!th_is_closed(ir_module_types(s->module), success)) {
        if (s->signature.result_box && own
            && instruction->dest_kind == IR_DEST_VALUE && instruction->dest
            && ir_type_eq(s->module, success, own)
            && n00bb_value_only_returned(s->function, instruction->dest, 0)) {
            *out = s->result_box;
            return true;
        }
        MIR_reg_t type = s->emit ? new_reg(s, MIR_T_I64) : 0;
        MIR_reg_t bits = s->emit ? new_reg(s, MIR_T_I64) : 0;
        if (!runtime_type(s, success, type)
            || !runtime_payload(s, frame_storage(s, instruction), type,
                                bits)) return false;
        if (!s->emit) return true;
        *out = stack_slot(s, 16);
        zero_bytes(s, *out, 16);
        append(s, MIR_new_insn(s->ctx, MIR_MOV, M(s, MIR_T_U32, 4, *out),
                               R(s, type)));
        append(s, MIR_new_insn(s->ctx, MIR_MOV, M(s, MIR_T_I64, 8, *out),
                               R(s, bits)));
        return true;
    }
    uint32_t index = 0;
    mtype_t info;
    if (!type_info(s->module, success, &info) || info.is_box)
        return reject_type(s, s->module, "the generic result type", success);
    if (!type_index_of(s, success, &index))
        return reject(s, "the generic result type has no type index");
    if (!s->emit) return true;
    *out = stack_slot(s, 16);
    zero_bytes(s, *out, 16);
    append(s, MIR_new_insn(s->ctx, MIR_MOV, M(s, MIR_T_U32, 4, *out),
                           I(s, index)));
    if (info.size > 8) {
        MIR_reg_t storage = stack_slot(s, info.size);
        zero_bytes(s, storage, info.size);
        append(s, MIR_new_insn(s->ctx, MIR_MOV, M(s, MIR_T_I64, 8, *out),
                               R(s, storage)));
    }
    return true;
}

static bool
filled(fn_t *s, slot_t *value, th_type *type)
{
    if (!s->signature.result_box) return escaped(s, value, type);
    MIR_op_t args[] = {R(s, s->result_box), R(s, value->reg)};
    if (!call_runtime(s, "sys.internal.box.fill", args, 2)) return false;
    value->reg = s->result_box;
    return true;
}

typedef struct {
    ir_func_t *callee;
    th_type *type;
    MIR_reg_t pointer;
    const slot_t *bound;
} call_target_t;

static bool emit_call(fn_t *s, ir_instr_t *instruction,
                      const call_target_t *target, ir_annot_t *native,
                      slot_t *result);

static bool
lower_call(fn_t *s, ir_instr_t *instruction, slot_t *result)
{
    if (!instruction->n_operands
        || instruction->operands[0].kind != IR_OPD_VALUE
        || !instruction->operands[0].value)
        return reject(s, "malformed call");
    if (instruction->operands[0].value->kind != IR_VAL_FUNC) {
        slot_t pointer;
        th_type *type = ir_instr_call_signature(instruction);
        if (!operand_value(s, instruction, 0, &pointer)) return false;
        if (!type) type = instruction->operands[0].value->type;
        if (pointer.type.kind != KIND_PTR)
            return reject(s, "the called value is not a function pointer");
        return emit_call(s, instruction, &(call_target_t){
            .type = type, .pointer = pointer.reg}, nullptr, result);
    }
    ir_func_t *callee = definition_of(s->lower,
                                      instruction->operands[0].value->owner);
    ir_annot_t *native = native_annotation(callee);
    if (native) {
        int resolved = N00BB_MIR_NATIVE_UNKNOWN;
        ir_func_t *root = nullptr;
        if (special_native(native->s))
            return lower_special_native(s, instruction, native->s, result);
        if (s->lower->hooks.native)
            resolved = s->lower->hooks.native(s->lower->hooks.context,
                                              native->s, &root);
        if (resolved == N00BB_MIR_NATIVE_UNKNOWN)
            return reject(s, "the native function %.*s has no definition",
                          (int)native->s.u8_bytes, native->s.data);
        if (resolved == N00BB_MIR_NATIVE_FUNCTION) {
            callee = definition_of(s->lower, root);
            native = nullptr;
        }
    }
    return emit_call(s, instruction, &(call_target_t){
        .callee = callee, .type = callee->type}, native, result);
}

static bool
emit_call(fn_t *s, ir_instr_t *instruction, const call_target_t *target,
          ir_annot_t *native, slot_t *result)
{
    ir_func_t *callee = target->callee;
    uint32_t bound = target->bound ? 1 : 0;
    signature_t signature;
    bool ok = callee ? signature_of(s, callee, &signature)
        : signature_of_type(s, s->module, target->type, nullptr, &signature);
    if (ok && signature.count != instruction->n_operands - 1 + bound)
        ok = reject(s, "the call passes the wrong number of arguments");
    if (ok && callee && !native && !callee->n_blocks)
        ok = reject(s, "the callee has no body");
    if (ok && native && (signature.fallible || signature.optional_count))
        ok = reject(s, "C functions that fail or take optional arguments "
                       "are not supported yet");
    uint32_t words = 0;
    slot_t *arguments = core_alloc_array(slot_t, signature.count + 1);
    bool *missing = core_alloc_array(bool, signature.count + 1);
    if (bound) arguments[0] = *target->bound;
    ok = ok && call_arguments(s, instruction, &signature,
                              native != nullptr, bound, arguments, missing,
                              &words);
    uint32_t result_words = 0;
    slot_t *final = result;
    bool adapts = ok && result && signature.result.kind != KIND_VOID
        && !native && !signature.fallible
        && !same_representation(&signature.result, &result->type);
    if (adapts) {
        slot_t probe = {.type = signature.result};
        slot_t adapted;
        ok = s->emit || adapt_value(s, &probe, th_func_ret(target->type),
                                    dest_type(instruction), &result->type,
                                    false, &adapted);
        if (ok && s->emit) result = new_slot(s, &signature.result, true);
    }
    if (ok && signature.result.kind != KIND_VOID) {
        if (!result || (!adapts && !same_representation(&signature.result,
                                                         &result->type)))
            ok = result ? reject_pair(s, "the call result differs from its "
                    "destination", th_func_ret(target->type),
                    &signature.result, dest_type(instruction), &result->type)
                : reject(s, "the call result has no destination");
        else if (native)
            ok = native_shape(s, th_func_ret(target->type),
                              &signature.result, &result_words);
        else
            result_words = signature.result.kind == KIND_MEMORY ? 0 : 1;
    }
    MIR_reg_t result_box = 0;
    if (ok && signature.result_box)
        ok = prepare_result_box(s, instruction, target->type, &result_box);
    if (!ok || !s->emit) {
        core_free(arguments);
        core_free(missing);
        signature_release(&signature);
        return ok;
    }
    bool memory_result = !native && signature.result.kind == KIND_MEMORY;
    size_t var_count = words + (memory_result ? 1 : 0)
        + (signature.result_box ? 1 : 0);
    MIR_var_t *vars = core_alloc_array(MIR_var_t, var_count + 1);
    MIR_type_t results[2] = {0};
    MIR_op_t *ops = core_alloc_array(MIR_op_t, var_count + 5);
    writeback_t *writebacks = core_alloc_array(writeback_t,
                                               signature.count + 1);
    size_t writeback_count = 0;
    size_t op_count = 2;
    for (uint32_t r = 0; r < result_words; r++) {
        results[r] = native && signature.result.kind == KIND_MEMORY
            ? MIR_T_I64 : native ? native_type(&signature.result)
            : reg_type(&signature.result);
        if (results[r] == MIR_T_P) results[r] = MIR_T_I64;
    }
    MIR_reg_t result_regs[2] = {0};
    for (uint32_t r = 0; r < result_words; r++) {
        result_regs[r] = signature.result.kind == KIND_MEMORY
            || signature.result.is_bool || native
            ? new_reg(s, results[r] == MIR_T_F ? MIR_T_F
                         : results[r] == MIR_T_D ? MIR_T_D : MIR_T_I64)
            : result->reg;
        ops[op_count++] = R(s, result_regs[r]);
    }
    size_t var = 0;
    if (memory_result)
        push_argument(vars, ops, &var, &op_count, MIR_T_P,
                      R(s, result->reg));
    if (signature.result_box)
        push_argument(vars, ops, &var, &op_count, MIR_T_P,
                      R(s, result_box));
    uint64_t omissions = 0;
    uint32_t optional_index = 0;
    for (uint32_t i = 0; i < signature.count; i++) {
        slot_t *argument = &arguments[i];
        if (signature.optional[i] && missing[i])
            omissions |= UINT64_C(1) << optional_index;
        if (signature.optional[i]) optional_index++;
        if (argument->type.kind == KIND_VOID && !missing[i]) continue;
        if (missing[i]) {
            if (argument->type.kind == KIND_VOID) continue;
            if (argument->type.kind == KIND_MEMORY) {
                MIR_reg_t zero = stack_slot(s, argument->type.size);
                zero_bytes(s, zero, argument->type.size);
                push_argument(vars, ops, &var, &op_count, MIR_T_P,
                              R(s, zero));
            }
            else
                push_argument(vars, ops, &var, &op_count,
                    reg_type(&argument->type),
                    argument->type.kind == KIND_F32
                        ? MIR_new_float_op(s->ctx, 0.0f)
                    : argument->type.kind == KIND_F64
                        ? MIR_new_double_op(s->ctx, 0.0) : I(s, 0));
            continue;
        }
        if (signature.by_reference[i] && argument->type.is_bitptr) {
            writeback_t *back = &writebacks[writeback_count++];
            back->bits = *argument;
            type_info(s->module, signature.formals[i], &back->element.type);
            back->element.reg = new_reg(s, MIR_T_I64);
            back->slot = stack_slot(s, 16);
            load_bits(s, &back->element, argument->reg);
            store_value(s, back->slot, 0, &back->element);
            push_argument(vars, ops, &var, &op_count, MIR_T_P,
                          R(s, back->slot));
            continue;
        }
        if (native && argument->type.kind == KIND_MEMORY) {
            for (uint32_t w = 0; w < 2; w++) {
                MIR_reg_t word = new_reg(s, MIR_T_I64);
                append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, word),
                    M(s, MIR_T_I64, 8 * w, argument->reg)));
                push_argument(vars, ops, &var, &op_count, MIR_T_I64,
                              R(s, word));
            }
            continue;
        }
        MIR_type_t type = native ? native_type(&argument->type)
                                 : reg_type(&argument->type);
        if (argument->type.kind == KIND_MEMORY
            || argument->type.kind == KIND_PTR) type = MIR_T_P;
        push_argument(vars, ops, &var, &op_count, type,
                      R(s, argument->reg));
    }
    if (signature.optional_count)
        push_argument(vars, ops, &var, &op_count, MIR_T_I64,
                      I(s, (int64_t)omissions));
    MIR_item_t proto = MIR_new_proto_arr(s->ctx,
        fresh_name(s->lower, "proto"), result_words, results, var, vars);
    ops[0] = MIR_new_ref_op(s->ctx, proto);
    ops[1] = !callee ? R(s, target->pointer)
        : MIR_new_ref_op(s->ctx, native
            ? MIR_new_import(s->ctx, keep_name(s->lower, native->s))
            : callee_item(s, callee));
    append(s, MIR_new_insn_arr(s->ctx, MIR_CALL, op_count, ops));
    for (size_t i = 0; i < writeback_count; i++) {
        load_value(s, &writebacks[i].element, writebacks[i].slot, 0);
        store_bits(s, writebacks[i].bits.reg, &writebacks[i].element);
    }
    if (native && signature.result.kind == KIND_MEMORY) {
        append(s, MIR_new_insn(s->ctx, MIR_MOV, M(s, MIR_T_I64, 0,
                                                  result->reg),
                               R(s, result_regs[0])));
        append(s, MIR_new_insn(s->ctx, MIR_MOV, M(s, MIR_T_I64, 8,
                                                  result->reg),
                               R(s, result_regs[1])));
    } else if (result_words && result_regs[0] != result->reg) {
        append(s, MIR_new_insn(s->ctx,
            result->type.kind == KIND_F32 ? MIR_FMOV
                : result->type.kind == KIND_F64 ? MIR_DMOV : MIR_MOV,
            R(s, result->reg), R(s, result_regs[0])));
        canonicalize(s, result->reg, &result->type);
        if (result->type.is_bool)
            append(s, MIR_new_insn(s->ctx, MIR_AND, R(s, result->reg),
                                   R(s, result->reg), I(s, 1)));
    }
    if (adapts) {
        slot_t adapted;
        if (!adapt_value(s, result, th_func_ret(target->type),
                         dest_type(instruction), &final->type, false,
                         &adapted))
            ok = false;
        else move_value(s, final->reg, &adapted);
    }
    core_free(writebacks);
    core_free(vars);
    core_free(ops);
    core_free(arguments);
    core_free(missing);
    signature_release(&signature);
    return ok;
}

static uint32_t
phi_count(const ir_block_t *block)
{
    uint32_t count = 0;
    while (count < block->n_instrs && block->instrs[count]->op == IR_OP_PHI)
        count++;
    return count;
}

static bool
check_phis(fn_t *s, const ir_block_t *block)
{
    for (uint32_t i = 0; i < phi_count(block); i++) {
        ir_instr_t *phi = block->instrs[i];
        s->current = phi;
        slot_t *result = result_of(s, phi);
        if (!result) return reject(s, "phi has no result");
        for (uint32_t a = 0; a < phi->n_operands; a++) {
            slot_t incoming;
            if (phi->operands[a].kind != IR_OPD_PHI_ARM
                || !value_of(s, phi->operands[a].phi.value, &incoming))
                return reject(s, "malformed phi arm");
            if (!same_representation(&incoming.type, &result->type))
                return reject(s, "phi arm differs in representation");
        }
    }
    return true;
}

static void
edge_moves(fn_t *s, const ir_block_t *from, const ir_block_t *to)
{
    for (uint32_t i = 0; i < phi_count(to); i++) {
        ir_instr_t *phi = to->instrs[i];
        slot_t *result = result_of(s, phi);
        for (uint32_t a = 0; a < phi->n_operands; a++) {
            if (phi->operands[a].phi.block != from) continue;
            slot_t incoming;
            s->current = phi;
            if (!value_of(s, phi->operands[a].phi.value, &incoming)) return;
            if (incoming.type.kind != KIND_VOID)
                move_value(s, result->incoming, &incoming);
            break;
        }
    }
}

static bool
needs_edge(const ir_block_t *to)
{
    return phi_count(to) != 0;
}

static void
jump_to(fn_t *s, const ir_block_t *from, const ir_block_t *to)
{
    edge_moves(s, from, to);
    append(s, MIR_new_insn(s->ctx, MIR_JMP, L(s, s->labels[to->index])));
}

static bool
block_operand(fn_t *s, const ir_operand_t *operand, ir_block_t **out)
{
    if ((operand->kind != IR_OPD_BLOCK
         && operand->kind != IR_OPD_DEFAULT_BLOCK) || !operand->block
        || operand->block->owner != s->function)
        return reject(s, "malformed branch target");
    *out = operand->block;
    return true;
}

static int static_branch(fn_t *s, const ir_instr_t *branch);

static bool
lower_branch(fn_t *s, ir_instr_t *instruction, const ir_block_t *block)
{
    slot_t condition;
    ir_block_t *yes = nullptr, *no = nullptr;
    if (instruction->n_operands != 3
        || !operand_value(s, instruction, 0, &condition)
        || !block_operand(s, &instruction->operands[1], &yes)
        || !block_operand(s, &instruction->operands[2], &no)) return false;
    if (condition.type.kind != KIND_INT)
        return reject(s, "branch on a non-boolean");
    int fixed = static_branch(s, instruction);
    if (!s->emit) return true;
    if (fixed >= 0) {
        jump_to(s, block, fixed ? yes : no);
        return true;
    }
    MIR_label_t taken = needs_edge(yes) ? MIR_new_label(s->ctx)
                                        : s->labels[yes->index];
    append(s, MIR_new_insn(s->ctx, MIR_BT, L(s, taken), R(s, condition.reg)));
    jump_to(s, block, no);
    if (needs_edge(yes)) {
        append(s, taken);
        jump_to(s, block, yes);
    }
    return true;
}

static bool
lower_switch(fn_t *s, ir_instr_t *instruction, const ir_block_t *block)
{
    slot_t scrutinee;
    ir_block_t *otherwise = nullptr;
    if (instruction->n_operands < 2
        || !operand_value(s, instruction, 0, &scrutinee)
        || !block_operand(s, &instruction->operands[1], &otherwise))
        return false;
    if (scrutinee.type.kind != KIND_INT)
        return reject(s, "switch on a non-integer");
    for (uint32_t i = 2; i < instruction->n_operands; i++)
        if (instruction->operands[i].kind != IR_OPD_SWITCH_ARM
            || !instruction->operands[i].arm.block)
            return reject(s, "malformed switch arm");
    if (!s->emit) return true;
    uint32_t arms = instruction->n_operands - 2;
    MIR_label_t *edges = core_alloc_array(MIR_label_t, arms ? arms : 1);
    for (uint32_t i = 0; i < arms; i++) {
        const ir_operand_t *arm = &instruction->operands[i + 2];
        uint64_t magnitude = (uint64_t)arm->arm.value.mag;
        uint64_t value = arm->arm.value.neg ? 0 - magnitude : magnitude;
        MIR_reg_t constant = new_reg(s, MIR_T_I64);
        append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, constant),
                               I(s, (int64_t)value)));
        canonicalize(s, constant, &scrutinee.type);
        edges[i] = needs_edge(arm->arm.block) ? MIR_new_label(s->ctx)
                                              : s->labels[arm->arm.block->index];
        append(s, MIR_new_insn(s->ctx, MIR_BEQ, L(s, edges[i]),
                               R(s, scrutinee.reg), R(s, constant)));
    }
    jump_to(s, block, otherwise);
    for (uint32_t i = 0; i < arms; i++) {
        const ir_operand_t *arm = &instruction->operands[i + 2];
        if (!needs_edge(arm->arm.block)) continue;
        append(s, edges[i]);
        jump_to(s, block, arm->arm.block);
    }
    core_free(edges);
    return true;
}

static bool
outcome_return(fn_t *s, ir_instr_t *instruction, bool failed)
{
    const mtype_t *expected = failed ? &s->signature.error
                                     : &s->signature.success;
    slot_t value = {0};
    if (instruction->n_operands > 1
        || (instruction->n_operands
            && !operand_value(s, instruction, 0, &value)))
        return reject(s, "malformed return");
    bool carries = expected->kind != KIND_VOID;
    if (carries && (!instruction->n_operands
                    || !same_representation(&value.type, expected)))
        return reject(s, "the returned value differs from the result type");
    if (carries && !(failed ? escaped(s, &value,
                                      th_func_error(s->function->type))
                            : filled(s, &value,
                                     th_func_ret(s->function->type))))
        return false;
    if (!s->emit) return true;
    zero_bytes(s, s->ret, s->signature.result.size);
    if (carries) store_value(s, s->ret, 0, &value);
    append(s, MIR_new_insn(s->ctx, MIR_MOV,
        M(s, MIR_T_U8, s->signature.result.outcome_tag, s->ret),
        I(s, failed)));
    append(s, MIR_new_ret_insn(s->ctx, 0));
    return true;
}

static bool
lower_return(fn_t *s, ir_instr_t *instruction)
{
    if (s->signature.fallible)
        return outcome_return(s, instruction,
                              instruction->op == IR_OP_FAIL);
    if (instruction->op == IR_OP_FAIL) {
        if (s->emit)
            emit_failure(s, &(failure_t){
                .kind = N00BB_FAILURE_INVARIANT,
                .text = CORE_STRING_STATIC(
                    "a failure reached a function that cannot fail"),
            });
        return true;
    }
    const mtype_t *expected = &s->signature.result;
    if (expected->kind == KIND_VOID) {
        if (instruction->n_operands > 1)
            return reject(s, "malformed return");
        if (instruction->n_operands == 1) {
            slot_t ignored;
            if (!operand_value(s, instruction, 0, &ignored)) return false;
        }
        if (s->emit) append(s, MIR_new_ret_insn(s->ctx, 0));
        return true;
    }
    slot_t value;
    if (instruction->n_operands != 1
        || !operand_value(s, instruction, 0, &value))
        return reject(s, "malformed return");
    if (!same_representation(&value.type, expected))
        return reject(s, "the returned value differs from the result type");
    if (th_kind_of(th_resolve(th_func_ret(s->function->type)))
            == TH_SEQUENCE
        && !n00bb_return_transfers_storage(s->function,
                                           instruction->operands[0].value)
        && !copy_array(s, &value, th_func_ret(s->function->type), &value))
        return false;
    if (!filled(s, &value, th_func_ret(s->function->type))) return false;
    if (!s->emit) return true;
    if (expected->kind == KIND_MEMORY) {
        copy_bytes(s, s->ret, 0, value.reg, 0, expected->size);
        append(s, MIR_new_ret_insn(s->ctx, 0));
        return true;
    }
    append(s, MIR_new_ret_insn(s->ctx, 1, R(s, value.reg)));
    return true;
}

static bool
failure_operand(const slot_t *value)
{
    const mtype_t *type = &value->type;
    if (type->is_string || type->kind == KIND_F32 || type->kind == KIND_F64)
        return true;
    if (type->kind == KIND_INT) return true;
    return type->kind == KIND_MEMORY && type->size == 16 && !type->is_box
        && !type->is_bitptr && (type->machine_class == IR_CLASS_SINT
                                || type->machine_class == IR_CLASS_UINT);
}

static core_string_t
next_operand_text(core_string_t *texts)
{
    core_string_t text = *texts;
    for (size_t i = 0; i < texts->u8_bytes; i++)
        if (texts->data[i] == N00BB_FAILURE_OPERAND_SEPARATOR) {
            text.u8_bytes = i;
            *texts = core_string_slice(*texts, i + 1,
                                       texts->u8_bytes - i - 1);
            return text;
        }
    *texts = (core_string_t){0};
    return text;
}

static bool
trap_operands(fn_t *s, ir_instr_t *instruction, failure_t *failure)
{
    if (instruction->n_operands > 1
        || (instruction->n_operands
            && instruction->operands[0].kind != IR_OPD_VALUE))
        return reject(s, "malformed trap");
    if (!instruction->n_operands) return true;
    ir_value_t *value = instruction->operands[0].value;
    ir_instr_t *definition = value && value->kind == IR_VAL_INSTR
        ? value->def : nullptr;
    ir_annot_t *annotation = ir_annot_get(&instruction->annots,
        CORE_STRING_STATIC(N00BB_FAILURE_OPERANDS_ANNOTATION));
    core_string_t texts = annotation && annotation->kind == IR_ANNOT_STR
        ? annotation->s : (core_string_t){0};
    if (texts.data && definition && definition->op == IR_OP_AGGREGATE) {
        for (uint32_t i = 0; i < definition->n_operands
                 && failure->operand_count < MAX_FAILURE_OPERANDS; i++) {
            core_string_t text = next_operand_text(&texts);
            if (definition->operands[i].kind != IR_OPD_VALUE) continue;
            slot_t operand;
            if (!value_of(s, definition->operands[i].value, &operand))
                return false;
            if (!failure_operand(&operand)) continue;
            failure->texts[failure->operand_count] = text;
            failure->operands[failure->operand_count++] = operand;
        }
        return true;
    }
    slot_t operand;
    if (!value || !value_of(s, value, &operand)) return false;
    if (failure_operand(&operand))
        failure->operands[failure->operand_count++] = operand;
    if (!failure->detail.data) failure->detail_type = value->type;
    return true;
}

static bool
lower_trap(fn_t *s, ir_instr_t *instruction)
{
    ir_annot_t *kind = ir_annot_get(&instruction->annots,
        CORE_STRING_STATIC(N00BB_FAILURE_KIND_ANNOTATION));
    ir_annot_t *text = ir_annot_get(&instruction->annots,
        CORE_STRING_STATIC(N00BB_FAILURE_TEXT_ANNOTATION));
    ir_annot_t *detail = ir_annot_get(&instruction->annots,
        CORE_STRING_STATIC(N00BB_FAILURE_DETAIL_ANNOTATION));
    if (detail && detail->kind != IR_ANNOT_STR)
        return reject(s, "malformed trap detail");
    failure_t failure = {
        .kind = kind && kind->kind == IR_ANNOT_INT
            ? (n00bb_failure_kind_t)kind->i.mag : N00BB_FAILURE_INVARIANT,
        .text = text && text->kind == IR_ANNOT_STR ? text->s
                                                    : (core_string_t){0},
    };
    if (detail) failure.detail = detail->s;
    if (!kind && !failure.text.data)
        failure.text = CORE_STRING_STATIC("reached code that cannot run");
    if (instruction->op == IR_OP_TRAP && !trap_operands(s, instruction,
                                                        &failure))
        return false;
    if (s->emit) emit_failure(s, &failure);
    return true;
}

static uint64_t
packed_width(fn_t *s, th_type *element, const mtype_t *type)
{
    const ir_final_layout_t *layout = final_layout(s->module, element);
    if (layout && layout->n_occupied == 1 && layout->occupied[0].offset == 0)
        return layout->occupied[0].width;
    return type->width;
}

static bool
make_bitptr_at(fn_t *s, const slot_t *result, MIR_reg_t data,
               th_type *element, uint32_t start)
{
    mtype_t stored;
    uint32_t index = 0;
    if (!element || !type_info(s->module, element, &stored)
        || stored.kind != KIND_INT)
        return reject(s, "only integer bit references are supported");
    if (!s->lower->hooks.type_index
        || !s->lower->hooks.type_index(s->lower->hooks.context, s->module,
                                       element, &index))
        return reject(s, "the bit reference target has no type index");
    uint64_t width = packed_width(s, element, &stored);
    if (!width || width > 64)
        return reject(s, "the bit reference target is too wide");
    if (!s->emit) return true;
    write_bitptr(s, result->reg, R(s, data), I(s, index), I(s, start),
                 I(s, (int64_t)(start + width)));
    return true;
}

static bool
make_bitptr(fn_t *s, const slot_t *result, MIR_reg_t data, th_type *element)
{
    return make_bitptr_at(s, result, data, element, 0);
}

static void
bit_fields(fn_t *s, MIR_reg_t bitptr, MIR_reg_t *base, MIR_reg_t *start,
           MIR_reg_t *width)
{
    *base = new_reg(s, MIR_T_I64);
    *start = new_reg(s, MIR_T_I64);
    *width = new_reg(s, MIR_T_I64);
    append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, *base),
                           M(s, MIR_T_P, 0, bitptr)));
    append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, *start),
                           M(s, MIR_T_U16, 12, bitptr)));
    append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, *width),
                           M(s, MIR_T_U16, 14, bitptr)));
    append(s, MIR_new_insn(s->ctx, MIR_SUB, R(s, *width), R(s, *width),
                           R(s, *start)));
}

static void
load_bits(fn_t *s, slot_t *into, MIR_reg_t bitptr)
{
    MIR_reg_t base, start, width;
    bit_fields(s, bitptr, &base, &start, &width);
    MIR_op_t args[] = {R(s, base), R(s, start), R(s, width)};
    call_helper(s, HELPER_BITS_LOAD, into->reg, args);
    if (into->type.is_bool) {
        append(s, MIR_new_insn(s->ctx, MIR_AND, R(s, into->reg),
                               R(s, into->reg), I(s, 1)));
        return;
    }
    if (into->type.is_signed) {
        MIR_reg_t shift = new_reg(s, MIR_T_I64);
        append(s, MIR_new_insn(s->ctx, MIR_SUB, R(s, shift), I(s, 64),
                               R(s, width)));
        append(s, MIR_new_insn(s->ctx, MIR_LSH, R(s, into->reg),
                               R(s, into->reg), R(s, shift)));
        append(s, MIR_new_insn(s->ctx, MIR_RSH, R(s, into->reg),
                               R(s, into->reg), R(s, shift)));
    }
    canonicalize(s, into->reg, &into->type);
}

static void
store_bits(fn_t *s, MIR_reg_t bitptr, const slot_t *value)
{
    MIR_reg_t base, start, width;
    bit_fields(s, bitptr, &base, &start, &width);
    MIR_op_t args[] = {R(s, base), R(s, start), R(s, width),
                       R(s, value->reg)};
    call_helper(s, HELPER_BITS_STORE, 0, args);
}

static bool
lower_enum_value(fn_t *s, ir_instr_t *instruction, slot_t *result)
{
    slot_t source;
    if (!operand_value(s, instruction, 0, &source)) return false;
    if (result && is_wide_int(&source.type) && result->type.is_wide) {
        if (!s->emit) return true;
        MIR_reg_t status = new_reg(s, MIR_T_I64);
        MIR_op_t args[] = {
            R(s, result->reg), R(s, wide_operand(s, &source)),
            I(s, source.type.is_signed), I(s, result->type.width),
            I(s, result->type.is_signed), I(s, 0),
        };
        call_helper(s, HELPER_WIDE_CAST, status, args);
        return true;
    }
    if (!result || source.type.kind != KIND_INT
        || result->type.kind != KIND_INT)
        return reject(s, "enum values must be integers (%d/%u -> %d)",
                      source.type.kind, source.type.size,
                      result ? (int)result->type.kind : -1);
    if (!s->emit) return true;
    append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, result->reg),
                           R(s, source.reg)));
    canonicalize(s, result->reg, &result->type);
    return true;
}

static slot_t
constant_operand(fn_t *s, uint32_t value, uint32_t bits)
{
    slot_t slot = {.type = {.kind = KIND_INT, .size = bits / 8,
                            .width = bits, .machine_width = bits}};
    slot.reg = new_reg(s, MIR_T_I64);
    append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, slot.reg), I(s, value)));
    return slot;
}

static bool
lower_shift(fn_t *s, ir_instr_t *instruction, slot_t *result)
{
    static const char *const allowed[] = {"trap", "wrap"};
    if (instruction->n_mods > 1 || !mods_within(instruction, allowed, 2))
        return reject(s, "unsupported modifiers");
    slot_t value, count;
    if (!operand_value(s, instruction, 0, &value)
        || !operand_value(s, instruction, 1, &count)) return false;
    if (result && value.type.is_wide && is_wide_int(&count.type)
        && same_representation(&value.type, &result->type)) {
        if (!s->emit) return true;
        uint32_t width = value.type.machine_width ? value.type.machine_width
                                                  : value.type.width;
        failure_t range = {
            .kind = N00BB_FAILURE_SHIFT,
            .detail_type = instruction->operands[0].value->type,
            .operand_count = 2,
            .operands = {count, constant_operand(s, width, 32)},
        };
        failure_t overflow = {
            .kind = N00BB_FAILURE_OVERFLOW,
            .text = operator_text(instruction->op),
            .detail_type = instruction->operands[0].value->type,
            .operand_count = 2, .operands = {value, count},
        };
        bool left = instruction->op == IR_OP_SHL;
        wide_call(s, left ? N00B_JIT_WIDE_SHL : N00B_JIT_WIDE_SHR, result,
            &value, &count, &value.type,
            (instruction->n_mods ? 1 : 0)
                | (left && has_mod(instruction, "trap") ? 2 : 0),
            &overflow, nullptr, &range);
        return true;
    }
    if (!result || value.type.kind != KIND_INT || value.type.is_bool
        || count.type.kind != KIND_INT || count.type.is_bool
        || !same_representation(&value.type, &result->type))
        return reject(s, "shifts need integer operands (%d/%u, %d/%u)",
                      value.type.kind, value.type.size, count.type.kind,
                      count.type.size);
    if (!s->emit) return true;
    th_type *value_type = instruction->operands[0].value->type;
    uint32_t value_width = value.type.machine_width
        ? value.type.machine_width : value.type.width;
    mtype_t storage = value.type;
    storage.width = storage.size * 8;
    if (instruction->n_mods) {
        failure_t range = {
            .kind = N00BB_FAILURE_SHIFT, .detail_type = value_type,
            .operand_count = 2,
            .operands = {count, constant_operand(s, value_width, 32)},
        };
        MIR_label_t ok = MIR_new_label(s->ctx);
        MIR_label_t bad = MIR_new_label(s->ctx);
        if (count.type.is_signed)
            append(s, MIR_new_insn(s->ctx, MIR_BLT, L(s, bad),
                                   R(s, count.reg), I(s, 0)));
        append(s, MIR_new_insn(s->ctx, MIR_UBLT, L(s, ok), R(s, count.reg),
                               I(s, value_width)));
        append(s, bad);
        failure_unless(s, ok, &range);
    }
    bool left = instruction->op == IR_OP_SHL;
    append(s, MIR_new_insn(s->ctx,
        left ? MIR_LSH : value.type.is_signed ? MIR_RSH : MIR_URSH,
        R(s, result->reg), R(s, value.reg), R(s, count.reg)));
    canonicalize(s, result->reg, &storage);
    failure_t overflow = {
        .kind = N00BB_FAILURE_OVERFLOW, .text = operator_text(instruction->op),
        .detail_type = value_type, .operand_count = 2,
        .operands = {value, count},
    };
    bool checked = left && has_mod(instruction, "trap");
    if (checked) {
        MIR_reg_t restored = new_reg(s, MIR_T_I64);
        append(s, MIR_new_insn(s->ctx,
            value.type.is_signed ? MIR_RSH : MIR_URSH, R(s, restored),
            R(s, result->reg), R(s, count.reg)));
        MIR_label_t ok = MIR_new_label(s->ctx);
        append(s, MIR_new_insn(s->ctx, MIR_BEQ, L(s, ok), R(s, restored),
                               R(s, value.reg)));
        failure_unless(s, ok, &overflow);
        semantic_check(s, result->reg, &result->type, &overflow);
    }
    canonicalize(s, result->reg, &result->type);
    return true;
}

typedef struct {
    th_type *payload_type;
    mtype_t payload;
    bool niche;
    uint64_t presence_bit;
} option_t;

static bool
option_info(fn_t *s, th_type *type, const mtype_t *repr, option_t *out)
{
    *out = (option_t){0};
    th_type *option = type ? th_builtin_applied(th_resolve(type),
                                                TH_BUILTIN_OPTION, 1)
                           : nullptr;
    const th_arg *argument = option ? th_named_arg(option, 0) : nullptr;
    if (!argument || argument->kind != TH_ARG_TYPE)
        return reject(s, "the value is not an option");
    out->payload_type = argument->type;
    if (!type_info(s->module, argument->type, &out->payload))
        return reject_type(s, s->module, "the option payload type",
                           argument->type);
    if (repr->kind == KIND_PTR) {
        out->niche = true;
        return out->payload.kind == KIND_PTR
            || reject(s, "pointer options need pointer payloads");
    }
    if (repr->kind != KIND_MEMORY || out->payload.size > repr->size)
        return reject(s, "unexpected option representation (kind %d, "
                      "size %u, payload kind %d size %u)", repr->kind,
                      repr->size, out->payload.kind, out->payload.size);
    const ir_final_layout_t *layout = final_layout(s->module, type);
    if (!th_is_closed(ir_module_types(s->module), type) || !layout) {
        out->presence_bit = (uint64_t)out->payload.size * 8;
        return true;
    }
    if (!layout || !layout->has_discriminant
        || layout->discriminant_is_niche
        || layout->discriminant.unit_width_bits != 8
        || layout->discriminant.value_width_bits != 1)
        return reject(s, "unexpected option layout (%d %d %d %u %u)",
                      layout != nullptr,
                      layout ? layout->has_discriminant : 0,
                      layout ? layout->discriminant_is_niche : 0,
                      layout ? layout->discriminant.unit_width_bits : 0,
                      layout ? layout->discriminant.value_width_bits : 0);
    out->presence_bit = layout->discriminant.unit_bit_offset
        + layout->discriminant.lsb;
    if (out->presence_bit / 8 >= repr->size)
        return reject(s, "unexpected option layout");
    return true;
}

static void
presence_test(fn_t *s, MIR_reg_t into, const slot_t *option,
              const option_t *info)
{
    if (info->niche) {
        append(s, MIR_new_insn(s->ctx, MIR_NE, R(s, into),
                               R(s, option->reg), I(s, 0)));
        return;
    }
    append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, into),
        M(s, MIR_T_U8, (int64_t)(info->presence_bit / 8), option->reg)));
    append(s, MIR_new_insn(s->ctx, MIR_URSH, R(s, into), R(s, into),
                           I(s, (int64_t)(info->presence_bit % 8))));
    append(s, MIR_new_insn(s->ctx, MIR_AND, R(s, into), R(s, into),
                           I(s, 1)));
}

static void
option_payload(fn_t *s, slot_t *into, const slot_t *option,
               const option_t *info)
{
    if (into->type.kind == KIND_VOID) return;
    if (info->niche) {
        move_value(s, into->reg, option);
        return;
    }
    load_value(s, into, option->reg, 0);
    if (info->presence_bit >= (uint64_t)info->payload.size * 8) return;
    if (into->type.kind == KIND_MEMORY) {
        MIR_reg_t byte = new_reg(s, MIR_T_I64);
        int64_t at = (int64_t)(info->presence_bit / 8);
        append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, byte),
                               M(s, MIR_T_U8, at, into->reg)));
        append(s, MIR_new_insn(s->ctx, MIR_AND, R(s, byte), R(s, byte),
            I(s, ~(int64_t)(1 << (info->presence_bit % 8)) & 0xff)));
        append(s, MIR_new_insn(s->ctx, MIR_MOV,
                               M(s, MIR_T_U8, at, into->reg), R(s, byte)));
        return;
    }
    append(s, MIR_new_insn(s->ctx, MIR_AND, R(s, into->reg), R(s, into->reg),
        I(s, ~(int64_t)((uint64_t)1 << info->presence_bit))));
    canonicalize(s, into->reg, &into->type);
}

static bool
lower_option(fn_t *s, ir_instr_t *instruction, slot_t *result)
{
    ir_op_t op = instruction->op;
    if (op == IR_OP_OPTION_NONE) {
        option_t info;
        if (!result || instruction->n_operands)
            return reject(s, "malformed option.none");
        return option_info(s, dest_type(instruction), &result->type, &info)
            && lower_undef(s, result);
    }
    slot_t first;
    if (!operand_value(s, instruction, 0, &first)) return false;
    if (!result) return reject(s, "option operations need a result");
    if (op == IR_OP_OPTION_SOME) {
        option_t info;
        if (!option_info(s, dest_type(instruction), &result->type, &info))
            return false;
        if (!same_representation(&first.type, &info.payload))
            return reject(s, "the payload differs from the option");
        if (!s->emit) return true;
        if (info.niche) {
            move_value(s, result->reg, &first);
            return true;
        }
        zero_bytes(s, result->reg, result->type.size);
        if (first.type.kind != KIND_VOID)
            store_value(s, result->reg, 0, &first);
        MIR_reg_t byte = new_reg(s, MIR_T_I64);
        int64_t at = (int64_t)(info.presence_bit / 8);
        append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, byte),
                               M(s, MIR_T_U8, at, result->reg)));
        append(s, MIR_new_insn(s->ctx, MIR_OR, R(s, byte), R(s, byte),
                               I(s, 1 << (info.presence_bit % 8))));
        append(s, MIR_new_insn(s->ctx, MIR_MOV,
                               M(s, MIR_T_U8, at, result->reg), R(s, byte)));
        return true;
    }
    th_type *option_type = instruction->operands[0].value->type;
    if (op == IR_OP_OPTION_IS_NIL && th_is_nil(th_resolve(option_type))) {
        if (!s->emit) return true;
        append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, result->reg), I(s, 1)));
        return true;
    }
    option_t info;
    if (!option_info(s, option_type, &first.type, &info)) return false;
    if (op == IR_OP_OPTION_IS_NIL) {
        if (result->type.kind != KIND_INT)
            return reject(s, "is_nil needs a boolean result");
        if (!s->emit) return true;
        presence_test(s, result->reg, &first, &info);
        append(s, MIR_new_insn(s->ctx, MIR_XOR, R(s, result->reg),
                               R(s, result->reg), I(s, 1)));
        return true;
    }
    if (!same_representation(&info.payload, &result->type))
        return reject(s, "the payload differs from the result");
    if (op == IR_OP_OPTION_GET) {
        if (s->emit) option_payload(s, result, &first, &info);
        return true;
    }
    slot_t fallback;
    if (!operand_value(s, instruction, 1, &fallback)) return false;
    if (!same_representation(&fallback.type, &result->type))
        return reject(s, "the fallback differs from the payload");
    if (!s->emit) return true;
    MIR_reg_t present = new_reg(s, MIR_T_I64);
    presence_test(s, present, &first, &info);
    MIR_label_t missing = MIR_new_label(s->ctx);
    MIR_label_t done = MIR_new_label(s->ctx);
    append(s, MIR_new_insn(s->ctx, MIR_BF, L(s, missing), R(s, present)));
    option_payload(s, result, &first, &info);
    append(s, MIR_new_insn(s->ctx, MIR_JMP, L(s, done)));
    append(s, missing);
    move_value(s, result->reg, &fallback);
    append(s, done);
    return true;
}

static bool
lower_type_index(fn_t *s, ir_instr_t *instruction, slot_t *result)
{
    if (instruction->n_operands != 1
        || instruction->operands[0].kind != IR_OPD_TYPE || !result
        || result->type.kind != KIND_INT)
        return reject(s, "malformed type.index");
    th_type *type = th_resolve(instruction->operands[0].type);
    uint32_t index = 0;
    if (ir_annot_get(&instruction->annots,
                     CORE_STRING_STATIC("n00bb.type_index.static"))) {
        if (!type_index_of(s, type, &index))
            return reject(s, "the type has no type index");
        if (s->emit)
            append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, result->reg),
                                   I(s, index)));
    }
    else if (!runtime_type(s, type, result->reg)) return false;
    if (s->emit) canonicalize(s, result->reg, &result->type);
    return true;
}

static bool
lower_param_present(fn_t *s, ir_instr_t *instruction, slot_t *result)
{
    const ir_value_t *parameter = instruction->n_operands == 1
        && instruction->operands[0].kind == IR_OPD_VALUE
        ? instruction->operands[0].value : nullptr;
    if (!parameter || parameter->kind != IR_VAL_PARAM
        || parameter->owner != s->function || !result
        || result->type.kind != KIND_INT)
        return reject(s, "malformed param.present");
    uint32_t optional_index = 0;
    bool found = false;
    for (uint32_t i = 0; i < s->signature.count && !found; i++) {
        if (s->function->params[i] == parameter) {
            found = s->signature.optional[i];
            break;
        }
        if (s->signature.optional[i]) optional_index++;
    }
    if (!found) return reject(s, "param.present of a required parameter");
    if (!s->emit) return true;
    append(s, MIR_new_insn(s->ctx, MIR_URSH, R(s, result->reg),
                           R(s, s->omissions), I(s, optional_index)));
    append(s, MIR_new_insn(s->ctx, MIR_AND, R(s, result->reg),
                           R(s, result->reg), I(s, 1)));
    append(s, MIR_new_insn(s->ctx, MIR_XOR, R(s, result->reg),
                           R(s, result->reg), I(s, 1)));
    return true;
}

static MIR_type_t
unit_type(uint32_t bits)
{
    return bits == 8 ? MIR_T_U8 : bits == 16 ? MIR_T_U16
        : bits == 32 ? MIR_T_U32 : MIR_T_I64;
}

static MIR_reg_t
physical_tag(fn_t *s, MIR_reg_t storage, const ir_final_layout_t *layout)
{
    const ir_layout_access_t *access = &layout->discriminant;
    MIR_reg_t tag = new_reg(s, MIR_T_I64);
    append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, tag),
        M(s, unit_type(access->unit_width_bits),
          (int64_t)(access->unit_bit_offset / 8), storage)));
    if (access->lsb)
        append(s, MIR_new_insn(s->ctx, MIR_URSH, R(s, tag), R(s, tag),
                               I(s, access->lsb)));
    if (access->value_width_bits < 64)
        append(s, MIR_new_insn(s->ctx, MIR_AND, R(s, tag), R(s, tag),
            I(s, (int64_t)((UINT64_C(1) << access->value_width_bits) - 1))));
    return tag;
}

static void
store_physical_tag(fn_t *s, MIR_reg_t storage,
                   const ir_final_layout_t *layout, uint64_t tag)
{
    const ir_layout_access_t *access = &layout->discriminant;
    uint64_t mask = access->value_width_bits == 64 ? UINT64_MAX
        : (UINT64_C(1) << access->value_width_bits) - 1;
    MIR_op_t unit = M(s, unit_type(access->unit_width_bits),
                      (int64_t)(access->unit_bit_offset / 8), storage);
    MIR_reg_t word = new_reg(s, MIR_T_I64);
    append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, word), unit));
    append(s, MIR_new_insn(s->ctx, MIR_AND, R(s, word), R(s, word),
                           I(s, (int64_t)~(mask << access->lsb))));
    append(s, MIR_new_insn(s->ctx, MIR_OR, R(s, word), R(s, word),
                           I(s, (int64_t)(tag << access->lsb))));
    append(s, MIR_new_insn(s->ctx, MIR_MOV, unit, R(s, word)));
}

static bool
payload_offset(fn_t *s, const ir_final_layout_t *layout, uint64_t stride,
               const ir_final_member_layout_t *member, th_type *payload,
               uint64_t *offset)
{
    const ir_final_layout_t *payload_layout = final_layout(s->module, payload);
    uint64_t payload_stride = 0;
    return member && payload_layout
        && ir_layout_final_stride_bits(payload_layout, &payload_stride)
        && n00bb_variant_payload_bytes(layout, member, payload_stride,
                                       stride, offset);
}

static bool
lower_general_variant(fn_t *s, ir_instr_t *instruction, slot_t *result,
                      const slot_t *variant)
{
    const ir_final_layout_t *layout = nullptr;
    uint64_t stride = 0;
    th_type *type = instruction->operands[0].value->type;
    if (variant->type.kind != KIND_MEMORY
        || !n00bb_variant_layout(s->module, type, &layout, &stride))
        return reject(s, "the variant has no tagged layout");
    if (instruction->op == IR_OP_VARIANT_TAG) {
        if (!result || result->type.kind != KIND_INT)
            return reject(s, "malformed variant.tag");
        if (!s->emit) return true;
        MIR_reg_t tag = physical_tag(s, variant->reg, layout);
        append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, result->reg), I(s, 0)));
        for (size_t i = 0; i < layout->n_members; i++) {
            const ir_final_member_layout_t *member = &layout->members[i];
            MIR_label_t next = MIR_new_label(s->ctx);
            append(s, MIR_new_insn(s->ctx, MIR_BNE, L(s, next), R(s, tag),
                                   I(s, (int64_t)member->ordinal + 1)));
            append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, result->reg),
                I(s, (int64_t)th_arm_tag(member->name))));
            append(s, next);
        }
        canonicalize(s, result->reg, &result->type);
        return true;
    }
    if (instruction->n_operands != 2
        || instruction->operands[1].kind != IR_OPD_NAME)
        return reject(s, "malformed variant.payload");
    if (!result || result->type.kind == KIND_VOID) return true;
    const ir_final_member_layout_t *member = n00bb_variant_member(layout,
        instruction->operands[1].name);
    uint64_t offset = 0;
    if (!payload_offset(s, layout, stride, member, dest_type(instruction),
                        &offset))
        return reject(s, "the variant payload has no byte offset");
    if (!s->emit) return true;
    MIR_reg_t tag = physical_tag(s, variant->reg, layout);
    MIR_label_t ok = MIR_new_label(s->ctx);
    append(s, MIR_new_insn(s->ctx, MIR_BEQ, L(s, ok), R(s, tag),
                           I(s, (int64_t)member->ordinal + 1)));
    failure_unless(s, ok, &(failure_t){
        .kind = N00BB_FAILURE_VARIANT, .text = instruction->operands[1].name,
        .detail_type = type, .operand_count = 1,
        .operands = {{.type = {.kind = KIND_INT, .size = 8, .width = 64,
                               .machine_width = 64}, .reg = tag}},
    });
    load_value(s, result, variant->reg, (int64_t)offset);
    return true;
}

static bool
lower_variant_new(fn_t *s, ir_instr_t *instruction, slot_t *result)
{
    bool variant = false;
    th_type *type = dest_type(instruction);
    if (instruction->n_operands || !result || !type
        || !th_named_info(th_resolve(type), nullptr, &variant, nullptr)
        || !variant || result->type.kind != KIND_MEMORY)
        return reject(s, "malformed variant.new");
    if (s->emit) zero_bytes(s, result->reg, result->type.size);
    return true;
}

static bool
lower_variant_make(fn_t *s, ir_instr_t *instruction, slot_t *result)
{
    const ir_final_layout_t *layout = nullptr;
    uint64_t stride = 0;
    slot_t payload;
    if (instruction->n_operands != 2
        || instruction->operands[0].kind != IR_OPD_NAME || !result
        || result->type.kind != KIND_MEMORY
        || !operand_value(s, instruction, 1, &payload))
        return result ? false : reject(s, "malformed variant.make");
    if (!n00bb_variant_layout(s->module, dest_type(instruction), &layout,
                              &stride) || stride != result->type.size)
        return reject(s, "the variant has no tagged layout");
    const ir_final_member_layout_t *member = n00bb_variant_member(layout,
        instruction->operands[0].name);
    uint64_t offset = 0;
    if (!member || (payload.type.kind != KIND_VOID
            && !payload_offset(s, layout, stride, member,
                   instruction->operands[1].value->type, &offset)))
        return reject(s, "the variant payload has no byte offset");
    if (!s->emit) return true;
    zero_bytes(s, result->reg, result->type.size);
    store_physical_tag(s, result->reg, layout, member->ordinal + 1);
    if (payload.type.kind != KIND_VOID)
        store_value(s, result->reg, (int64_t)offset, &payload);
    return true;
}

static bool
lower_variant(fn_t *s, ir_instr_t *instruction, slot_t *result)
{
    slot_t variant;
    if (!operand_value(s, instruction, 0, &variant)) return false;
    if (!variant.type.is_outcome)
        return lower_general_variant(s, instruction, result, &variant);
    if (instruction->op == IR_OP_VARIANT_TAG) {
        if (!result || result->type.kind != KIND_INT)
            return reject(s, "malformed variant.tag");
        if (!s->emit) return true;
        MIR_reg_t tag = new_reg(s, MIR_T_I64);
        append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, tag),
            M(s, MIR_T_U8, variant.type.outcome_tag, variant.reg)));
        MIR_label_t failed = MIR_new_label(s->ctx);
        MIR_label_t done = MIR_new_label(s->ctx);
        append(s, MIR_new_insn(s->ctx, MIR_BT, L(s, failed), R(s, tag)));
        append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, result->reg),
            I(s, (int64_t)th_arm_tag(CORE_STRING_STATIC("ok")))));
        append(s, MIR_new_insn(s->ctx, MIR_JMP, L(s, done)));
        append(s, failed);
        append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, result->reg),
            I(s, (int64_t)th_arm_tag(CORE_STRING_STATIC("error")))));
        append(s, done);
        canonicalize(s, result->reg, &result->type);
        return true;
    }
    if (instruction->n_operands != 2
        || instruction->operands[1].kind != IR_OPD_NAME)
        return reject(s, "malformed variant.payload");
    if (!result || result->type.kind == KIND_VOID) return true;
    if (!s->emit) return true;
    load_value(s, result, variant.reg, 0);
    return true;
}

static bool
lower_count_bits(fn_t *s, ir_instr_t *instruction, slot_t *result)
{
    slot_t value;
    if (instruction->n_mods || !result
        || !operand_value(s, instruction, 0, &value)
        || value.type.kind != KIND_INT || result->type.kind != KIND_INT)
        return result ? reject(s, "unsupported bit count") : false;
    if (!s->emit) return true;
    uint32_t width = value.type.is_bool ? 1 : value.type.size * 8;
    MIR_op_t args[] = {I(s, instruction->op == IR_OP_CTZ), R(s, value.reg),
                       I(s, width)};
    call_helper(s, HELPER_COUNT_BITS, result->reg, args);
    canonicalize(s, result->reg, &result->type);
    return true;
}

static bool
call_function(fn_t *s, const char *qualified, slot_t *arguments,
              uint32_t count, slot_t *result)
{
    ir_func_t *callee = s->lower->hooks.function_named
        ? s->lower->hooks.function_named(s->lower->hooks.context,
                                         borrowed(qualified))
        : nullptr;
    callee = callee ? definition_of(s->lower, callee) : nullptr;
    if (!callee || !callee->n_blocks)
        return reject(s, "the function %s is unavailable", qualified);
    signature_t signature;
    if (!signature_of(s, callee, &signature)) return false;
    bool ok = signature.count == count && !signature.optional_count
        && !signature.fallible && !signature.result_box && count < 6
        && (result ? same_representation(&signature.result, &result->type)
                   : signature.result.kind == KIND_VOID);
    for (uint32_t i = 0; ok && i < count; i++)
        ok = !signature.by_reference[i]
            && same_representation(&signature.params[i], &arguments[i].type);
    if (!ok) {
        signature_release(&signature);
        return reject(s, "the function %s has an unexpected signature",
                      qualified);
    }
    if (s->emit) {
        bool memory = result && result->type.kind == KIND_MEMORY;
        bool returns = result && !memory && result->type.kind != KIND_VOID;
        MIR_var_t vars[8] = {0};
        MIR_op_t ops[10];
        size_t var = 0, at = 2;
        MIR_type_t returned = returns ? reg_type(&result->type) : MIR_T_I64;
        if (returns) ops[at++] = R(s, result->reg);
        if (memory) {
            vars[var] = (MIR_var_t){.type = MIR_T_P, .name = arg_names[var]};
            var++;
            ops[at++] = R(s, result->reg);
        }
        for (uint32_t i = 0; i < count; i++) {
            if (arguments[i].type.kind == KIND_VOID) continue;
            bool pointer = arguments[i].type.kind == KIND_MEMORY
                || arguments[i].type.kind == KIND_PTR;
            vars[var] = (MIR_var_t){
                .type = pointer ? MIR_T_P : reg_type(&arguments[i].type),
                .name = arg_names[var],
            };
            var++;
            ops[at++] = R(s, arguments[i].reg);
        }
        MIR_item_t proto = MIR_new_proto_arr(s->ctx,
            fresh_name(s->lower, "proto"), returns ? 1 : 0, &returned, var,
            vars);
        ops[0] = MIR_new_ref_op(s->ctx, proto);
        ops[1] = MIR_new_ref_op(s->ctx, callee_item(s, callee));
        append(s, MIR_new_insn_arr(s->ctx, MIR_CALL, at, ops));
    }
    signature_release(&signature);
    return true;
}

static bool
lower_buffer_slice(fn_t *s, ir_instr_t *instruction, slot_t *result)
{
    bool begin = instruction->op == IR_OP_BUFFER_AS_STRING;
    uint32_t arity = begin ? 1 : 2;
    slot_t arguments[2];
    if (instruction->n_operands != arity || begin != (result != nullptr))
        return reject(s, "malformed buffer slice");
    for (uint32_t i = 0; i < arity; i++)
        if (!operand_value(s, instruction, i, &arguments[i])) return false;
    bool held = !begin && instruction->operands[0].value->type
        && th_option_item(th_resolve(instruction->operands[0].value->type));
    const char *name = begin
        ? n00bb_buffer_slice_copies(instruction)
            ? "builtin.containers.buffer.buffer_slice_copy"
            : "builtin.containers.buffer.buffer_slice_begin"
        : held ? "builtin.containers.buffer.buffer_slice_end_if_held"
        : "builtin.containers.buffer.buffer_slice_end";
    return call_function(s, name, arguments, arity, result);
}

static bool
fn_type_index(void *context, th_type *type, uint32_t *index)
{
    return type_index_of(context, type, index);
}

static int
static_type_test(fn_t *s, const ir_instr_t *test)
{
    if (!test || test->op != IR_OP_TYPE_TEST || test->n_operands != 2
        || test->operands[0].kind != IR_OPD_VALUE
        || test->operands[1].kind != IR_OPD_TYPE
        || !test->operands[0].value) return -1;
    th_ctx *types = ir_module_types(s->module);
    th_type *source = n00bb_type_test_source(types, test->operands[0].value);
    th_type *pattern = test->operands[1].type;
    mtype_t info;
    if (!source || !pattern || !th_is_closed(types, source)
        || !type_info(s->module, source, &info) || info.is_box) return -1;
    return n00bb_static_type_match(types, source, pattern, fn_type_index,
                                   s);
}

static bool
lower_type_test(fn_t *s, ir_instr_t *instruction, slot_t *result)
{
    int fixed = static_type_test(s, instruction);
    if (fixed < 0 || !result || result->type.kind != KIND_INT)
        return reject(s, "dynamic type tests are not supported yet");
    if (s->emit)
        append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, result->reg),
                               I(s, fixed)));
    return true;
}

static bool
lower_type_of(fn_t *s, ir_instr_t *instruction, slot_t *result)
{
    th_type *source = instruction->n_operands == 1
        && instruction->operands[0].kind == IR_OPD_VALUE
        && instruction->operands[0].value
        ? th_resolve(instruction->operands[0].value->type) : nullptr;
    uint32_t index = 0;
    if (!source || !result || result->type.kind != KIND_INT
        || !th_is_closed(ir_module_types(s->module), source)
        || th_kind_of(source) == TH_SUM || any_type(source))
        return reject(s, "dynamic type.of is not supported yet");
    if (!type_index_of(s, source, &index))
        return reject(s, "the type has no type index");
    if (s->emit)
        append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, result->reg),
                               I(s, index)));
    return true;
}

static bool
lower_type_narrow(fn_t *s, ir_instr_t *instruction, slot_t *result)
{
    slot_t value;
    if (instruction->n_operands != 2
        || instruction->operands[1].kind != IR_OPD_TYPE || !result
        || !operand_value(s, instruction, 0, &value))
        return result ? false : reject(s, "malformed type.narrow");
    th_type *source = instruction->operands[0].value->type;
    th_type *target = instruction->operands[1].type;
    th_ctx *types = ir_module_types(s->module);
    if (result->type.kind == KIND_VOID) return true;
    th_type *option = th_builtin_applied(th_resolve(target),
                                         TH_BUILTIN_OPTION, 1);
    if (value.type.is_box && option && !th_is_closed(types, option))
        return reject(s, "narrowing to open options is not supported yet");
    if (!value.type.is_box && !same_representation(&value.type,
                                                   &result->type)
        && th_is_closed(types, source) && th_is_closed(types, target)) {
        uint32_t from = 0, to = 0;
        if (type_index_of(s, source, &from) && type_index_of(s, target, &to)
            && from != to)
            return lower_undef(s, result);
    }
    slot_t adapted;
    if (!adapt_value(s, &value, source, target, &result->type, false,
                     &adapted)) return false;
    if (s->emit) move_value(s, result->reg, &adapted);
    return true;
}

static bool
lower_identity(fn_t *s, ir_instr_t *instruction, slot_t *result)
{
    slot_t value;
    if (instruction->n_operands != 1 || !result
        || !operand_value(s, instruction, 0, &value))
        return result ? false : reject(s, "malformed identity operation");
    if (!same_representation(&value.type, &result->type))
        return reject(s, "an identity operation changes the "
                         "representation");
    if (s->emit) move_value(s, result->reg, &value);
    return true;
}

static bool
lower_trait_method(fn_t *s, ir_instr_t *instruction, slot_t *result)
{
    slot_t receiver;
    if (instruction->n_operands < 3
        || instruction->operands[0].kind != IR_OPD_NAME
        || instruction->operands[1].kind != IR_OPD_NAME || !result
        || result->type.kind != KIND_PTR
        || !operand_value(s, instruction, 2, &receiver))
        return result ? false : reject(s, "malformed trait.method");
    core_string_t trait = instruction->operands[0].name;
    core_string_t method = instruction->operands[1].name;
    th_ctx *types = ir_module_types(s->module);
    th_type *contract = n00bb_trait_contract_named(types, trait);
    size_t ordinal = n00bb_trait_method_ordinal(contract, method);
    uint32_t trait_index = 0, receiver_index = 0;
    th_type *receiver_type = instruction->operands[2].value->type;
    if (!contract || ordinal == th_trait_len(contract))
        return reject(s, "the trait method has no requirement");
    if (!type_index_of(s, contract, &trait_index)
        || (!receiver.type.is_box
            && (!th_is_closed(types, receiver_type)
                || !type_index_of(s, receiver_type, &receiver_index))))
        return reject(s, "the trait dispatch has no run-time types");
    if (!s->emit) return true;
    MIR_reg_t receiver_reg = new_reg(s, MIR_T_I64);
    if (receiver.type.is_box) {
        append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, receiver_reg),
                               M(s, MIR_T_U32, 4, receiver.reg)));
        append(s, MIR_new_insn(s->ctx, MIR_AND, R(s, receiver_reg),
                               R(s, receiver_reg), I(s, 0x7fffffff)));
    }
    else
        append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, receiver_reg),
                               I(s, receiver_index)));
    MIR_op_t args[] = {I(s, trait_index), I(s, (int64_t)ordinal),
                       R(s, receiver_reg)};
    call_helper(s, HELPER_TRAIT_METHOD, result->reg, args);
    MIR_label_t found = MIR_new_label(s->ctx);
    append(s, MIR_new_insn(s->ctx, MIR_BNE, L(s, found), R(s, result->reg),
                           I(s, 0)));
    core_buffer_t name = {0};
    core_buffer_append_string(&name, trait);
    core_buffer_putc(&name, '.');
    core_buffer_append_string(&name, method);
    failure_unless(s, found, &(failure_t){
        .kind = N00BB_FAILURE_NO_IMPLEMENTATION,
        .text = borrowed(
            keep_name(s->lower, core_buffer_string(&name))),
    });
    core_buffer_release(&name);
    return true;
}

static bool
lower_callback_invoke(fn_t *s, ir_instr_t *instruction, slot_t *result)
{
    slot_t callback;
    if (!instruction->n_operands
        || !operand_value(s, instruction, 0, &callback))
        return reject(s, "malformed callback.invoke");
    th_type *handler = ir_instr_callback_invoke_handler(instruction);
    if (!handler) handler = ir_instr_call_signature(instruction);
    if (!handler || th_kind_of(th_resolve(handler)) != TH_FUNCTION
        || callback.type.kind != KIND_MEMORY || callback.type.size < 16)
        return reject(s, "the callback has no native handler signature");
    size_t parameters = th_func_nparams(handler);
    bool stateful = parameters == instruction->n_operands;
    if (!stateful && parameters + 1 != instruction->n_operands)
        return reject(s, "the callback handler takes the wrong arguments");
    const th_param *first = stateful ? th_func_param(handler, 0) : nullptr;
    if (stateful && (!first || first->mode != TH_INOUT))
        return reject(s, "a stateful callback needs an inout state");
    slot_t environment = {.type = {.kind = KIND_PTR, .size = 8, .align = 8,
                                   .machine_class = IR_CLASS_PTR}};
    MIR_reg_t target = 0;
    if (s->emit) {
        MIR_reg_t index = new_reg(s, MIR_T_I64);
        append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, index),
                               M(s, MIR_T_U32, 0, callback.reg)));
        target = new_reg(s, MIR_T_I64);
        MIR_op_t args[] = {R(s, index)};
        call_helper(s, HELPER_FUNCTION_ADDRESS, target, args);
        MIR_label_t resolved = MIR_new_label(s->ctx);
        MIR_label_t present = MIR_new_label(s->ctx);
        append(s, MIR_new_insn(s->ctx, MIR_BEQ, L(s, present), R(s, target),
                               I(s, 0)));
        if (stateful) {
            environment.reg = new_reg(s, MIR_T_I64);
            append(s, MIR_new_insn(s->ctx, MIR_MOV, R(s, environment.reg),
                                   M(s, MIR_T_P, 8, callback.reg)));
            append(s, MIR_new_insn(s->ctx, MIR_BNE, L(s, resolved),
                                   R(s, environment.reg), I(s, 0)));
        }
        else append(s, MIR_new_insn(s->ctx, MIR_JMP, L(s, resolved)));
        append(s, present);
        failure_unless(s, resolved, &(failure_t){
            .kind = N00BB_FAILURE_NULL_CALLBACK,
            .detail_type = instruction->operands[0].value->type,
        });
    }
    return emit_call(s, instruction, &(call_target_t){
        .type = handler, .pointer = target,
        .bound = stateful ? &environment : nullptr}, nullptr, result);
}

static bool
bitset_mask(fn_t *s, th_type *type, int64_t *mask)
{
    th_type *representation = ir_type_definition(s->module, type);
    uint64_t bits = 0;
    th_bitint_flavor flavor = TH_BITINT_UNSIGNED;
    if (!representation
        || !th_bitint_info(representation, &bits, &flavor) || bits > 64)
        return reject(s, "bitsets wider than 64 bits are not supported yet");
    *mask = bits == 64 ? -1 : (int64_t)((UINT64_C(1) << bits) - 1);
    return true;
}

static bool
lower_bitset_value(fn_t *s, ir_instr_t *instruction, slot_t *result)
{
    if (instruction->op == IR_OP_BITSET_FROM_VALUE
        && has_mod(instruction, "trap")) {
        slot_t value;
        int64_t mask = 0;
        if (!result) return reject(s, "malformed bitset.from_value");
        if (!operand_value(s, instruction, 0, &value)) return false;
        if (value.type.kind != KIND_INT)
            return reject(s, "bitset values must be integers");
        if (!bitset_mask(s, dest_type(instruction), &mask)) return false;
        if (s->emit) {
            MIR_reg_t outside = new_reg(s, MIR_T_I64);
            append(s, MIR_new_insn(s->ctx, MIR_AND, R(s, outside),
                                   R(s, value.reg), I(s, ~mask)));
            MIR_label_t ok = MIR_new_label(s->ctx);
            append(s, MIR_new_insn(s->ctx, MIR_BEQ, L(s, ok), R(s, outside),
                                   I(s, 0)));
            failure_unless(s, ok, &(failure_t){
                .kind = N00BB_FAILURE_CAST,
                .detail_type = dest_type(instruction), .operand_count = 1,
                .operands = {value},
            });
        }
    }
    return lower_enum_value(s, instruction, result);
}

static bool
lower_bitset_operation(fn_t *s, ir_instr_t *instruction, slot_t *result)
{
    slot_t left, right = {0}, enabled = {0};
    int64_t mask = 0;
    uint32_t count = instruction->n_operands;
    if (!count || !result || !operand_value(s, instruction, 0, &left)
        || (count >= 2 && !operand_value(s, instruction, 1, &right))
        || (count == 3 && !operand_value(s, instruction, 2, &enabled)))
        return result ? false : reject(s, "malformed bitset operation");
    if (left.type.kind != KIND_INT || result->type.kind != KIND_INT
        || !bitset_mask(s, instruction->operands[0].value->type, &mask))
        return s->failed ? false : reject(s, "malformed bitset operation");
    bool binary = instruction->op != IR_OP_BITSET_COMPLEMENT
        && instruction->op != IR_OP_BITSET_IS_EMPTY;
    if (binary && count < 2)
        return reject(s, "malformed bitset operation");
    if (instruction->op == IR_OP_BITSET_SET && count != 3)
        return reject(s, "malformed bitset.set");
    if (!s->emit) return true;
    MIR_reg_t out = result->reg;
    MIR_reg_t scratch = new_reg(s, MIR_T_I64);
    switch (instruction->op) {
    case IR_OP_BITSET_UNION:
        append(s, MIR_new_insn(s->ctx, MIR_OR, R(s, out), R(s, left.reg),
                               R(s, right.reg)));
        break;
    case IR_OP_BITSET_DIFFERENCE:
        append(s, MIR_new_insn(s->ctx, MIR_XOR, R(s, scratch),
                               R(s, right.reg), I(s, -1)));
        append(s, MIR_new_insn(s->ctx, MIR_AND, R(s, out), R(s, left.reg),
                               R(s, scratch)));
        break;
    case IR_OP_BITSET_INTERSECTION:
        append(s, MIR_new_insn(s->ctx, MIR_AND, R(s, out), R(s, left.reg),
                               R(s, right.reg)));
        break;
    case IR_OP_BITSET_XOR:
        append(s, MIR_new_insn(s->ctx, MIR_XOR, R(s, out), R(s, left.reg),
                               R(s, right.reg)));
        break;
    case IR_OP_BITSET_COMPLEMENT:
        append(s, MIR_new_insn(s->ctx, MIR_XOR, R(s, out), R(s, left.reg),
                               I(s, mask)));
        break;
    case IR_OP_BITSET_CONTAINS:
        append(s, MIR_new_insn(s->ctx, MIR_AND, R(s, scratch),
                               R(s, left.reg), R(s, right.reg)));
        append(s, MIR_new_insn(s->ctx, MIR_EQ, R(s, out), R(s, scratch),
                               R(s, right.reg)));
        break;
    case IR_OP_BITSET_SET: {
        MIR_label_t clear = MIR_new_label(s->ctx);
        MIR_label_t done = MIR_new_label(s->ctx);
        append(s, MIR_new_insn(s->ctx, MIR_BF, L(s, clear),
                               R(s, enabled.reg)));
        append(s, MIR_new_insn(s->ctx, MIR_OR, R(s, out), R(s, left.reg),
                               R(s, right.reg)));
        append(s, MIR_new_insn(s->ctx, MIR_JMP, L(s, done)));
        append(s, clear);
        append(s, MIR_new_insn(s->ctx, MIR_XOR, R(s, scratch),
                               R(s, right.reg), I(s, -1)));
        append(s, MIR_new_insn(s->ctx, MIR_AND, R(s, out), R(s, left.reg),
                               R(s, scratch)));
        append(s, done);
        break;
    }
    default:
        append(s, MIR_new_insn(s->ctx, MIR_EQ, R(s, out), R(s, left.reg),
                               I(s, 0)));
        break;
    }
    canonicalize(s, out, &result->type);
    return true;
}

static bool
lower_prefetch(fn_t *s, ir_instr_t *instruction, slot_t *result)
{
    (void)result;
    for (uint32_t i = 0; i < instruction->n_operands; i++) {
        slot_t ignored;
        if (instruction->operands[i].kind == IR_OPD_VALUE
            && !operand_value(s, instruction, i, &ignored)) return false;
    }
    return true;
}

static bool
lower_callback_create(fn_t *s, ir_instr_t *instruction, slot_t *result)
{
    th_type *setup = nullptr;
    slot_t handler;
    if (!result || !ir_instr_callback_contract(instruction, nullptr, nullptr,
                                               &setup))
        return reject(s, "malformed callback.create");
    if (setup)
        return reject(s, "callbacks with setup functions are not supported "
                         "yet");
    if (instruction->n_operands != 1
        || !operand_value(s, instruction, 0, &handler)
        || handler.type.kind != KIND_PTR || result->type.kind != KIND_MEMORY
        || result->type.size < 16)
        return s->failed ? false : reject(s, "malformed callback.create");
    MIR_reg_t type = s->emit ? new_reg(s, MIR_T_I64) : 0;
    if (!runtime_type(s, dest_type(instruction), type)) return false;
    if (!s->emit) return true;
    MIR_reg_t index = new_reg(s, MIR_T_I64);
    MIR_op_t args[] = {R(s, handler.reg)};
    call_helper(s, HELPER_FUNCTION_INDEX, index, args);
    MIR_label_t known = MIR_new_label(s->ctx);
    append(s, MIR_new_insn(s->ctx, MIR_BNE, L(s, known), R(s, index),
                           I(s, 0)));
    failure_unless(s, known, &(failure_t){
        .kind = N00BB_FAILURE_INVARIANT,
        .text = CORE_STRING_STATIC(
            "a callback handler is not a known n00b function"),
    });
    zero_bytes(s, result->reg, result->type.size);
    append(s, MIR_new_insn(s->ctx, MIR_MOV, M(s, MIR_T_U32, 0, result->reg),
                           R(s, index)));
    append(s, MIR_new_insn(s->ctx, MIR_MOV, M(s, MIR_T_U32, 4, result->reg),
                           R(s, type)));
    return true;
}

static bool
lower_shape_check(fn_t *s, ir_instr_t *instruction, slot_t *result)
{
    (void)result;
    slot_t array;
    const ir_shape_t *shape = instruction->shape_constraint;
    uint32_t rank = shape ? ir_shape_rank(shape) : 0;
    if (instruction->n_operands != 1 || !rank
        || !operand_value(s, instruction, 0, &array))
        return rank ? false : reject(s, "malformed sequence.shape.check");
    if (array.type.kind != KIND_MEMORY || array.type.size != 16
        || array.type.is_box)
        return reject(s, "only plain arrays have shape checks");
    ir_shape_storage_t storage = {0};
    bool ragged = ir_shape_storage(shape, &storage)
        && storage.classification_known
        && storage.flat_prefix_rank < rank;
    uint32_t checked = ragged ? 1 : rank;
    slot_t extents[8];
    ir_shape_extent_t kinds[8];
    if (checked > 8) return reject(s, "the shape has too many dimensions");
    for (uint32_t i = 0; i < checked; i++) {
        if (!ir_shape_extent(shape, i, &kinds[i]))
            return reject(s, "malformed shape extent");
        if (kinds[i].kind == IR_SHAPE_EXTENT_STATIC
            || kinds[i].kind == IR_SHAPE_EXTENT_UNRESOLVED) continue;
        if (!kinds[i].value || !value_of(s, kinds[i].value, &extents[i])
            || extents[i].type.kind != KIND_INT)
            return s->failed ? false : reject(s, "malformed shape extent");
    }
    if (!s->emit) return true;
    MIR_reg_t descriptor = load_word(s, MIR_T_P, 8, array.reg);
    if (!ragged) rank_check(s, descriptor, rank);
    for (uint32_t i = 0; i < checked; i++) {
        if (kinds[i].kind == IR_SHAPE_EXTENT_UNRESOLVED) continue;
        MIR_reg_t wanted = kinds[i].kind == IR_SHAPE_EXTENT_STATIC
            ? constant_word(s, (int64_t)kinds[i].static_value)
            : extents[i].reg;
        shape_failure_unless(s, wanted,
            load_word(s, MIR_T_I64, 24 + 8 * (int64_t)i, descriptor),
            "the array has a different length than its type requires");
    }
    return true;
}

typedef bool (*result_lowering_t)(fn_t *s, ir_instr_t *instruction,
                                  slot_t *result);

static const struct {
    ir_op_t op;
    result_lowering_t lower;
} result_lowerings[] = {
    {IR_OP_TYPE_TEST, lower_type_test},
    {IR_OP_TYPE_OF, lower_type_of},
    {IR_OP_TYPE_NARROW, lower_type_narrow},
    {IR_OP_BOX, lower_box},
    {IR_OP_CLZ, lower_count_bits},
    {IR_OP_CTZ, lower_count_bits},
    {IR_OP_BUFFER_AS_STRING, lower_buffer_slice},
    {IR_OP_BUFFER_SLICE_END, lower_buffer_slice},
    {IR_OP_RETAIN_REF, lower_identity},
    {IR_OP_TRAIT_METHOD, lower_trait_method},
    {IR_OP_CALLBACK_INVOKE, lower_callback_invoke},
    {IR_OP_VARIANT_NEW, lower_variant_new},
    {IR_OP_ATOMIC_WRAP, lower_identity},
    {IR_OP_EXTRACT_INDEX, lower_extract_index},
    {IR_OP_SEQUENCE_SHAPE_CHECK, lower_shape_check},
    {IR_OP_PREFETCH, lower_prefetch},
    {IR_OP_CALLBACK_CREATE, lower_callback_create},
    {IR_OP_VARIANT_MAKE, lower_variant_make},
    {IR_OP_BITSET_CONST, lower_enum_const},
    {IR_OP_BITSET_VALUE, lower_bitset_value},
    {IR_OP_BITSET_FROM_VALUE, lower_bitset_value},
    {IR_OP_BITSET_UNION, lower_bitset_operation},
    {IR_OP_BITSET_DIFFERENCE, lower_bitset_operation},
    {IR_OP_BITSET_INTERSECTION, lower_bitset_operation},
    {IR_OP_BITSET_XOR, lower_bitset_operation},
    {IR_OP_BITSET_COMPLEMENT, lower_bitset_operation},
    {IR_OP_BITSET_CONTAINS, lower_bitset_operation},
    {IR_OP_BITSET_SET, lower_bitset_operation},
    {IR_OP_BITSET_IS_EMPTY, lower_bitset_operation},
};

static bool
lower_instruction(fn_t *s, ir_instr_t *instruction, const ir_block_t *block)
{
    s->current = instruction;
    slot_t *result = result_of(s, instruction);
    bool ok;
    switch (instruction->op) {
    case IR_OP_PHI: return true;
    case IR_OP_CONST: ok = result && lower_const(s, instruction, result);
        break;
    case IR_OP_ENUM_CONST: ok = result
        && lower_enum_const(s, instruction, result);
        break;
    case IR_OP_COPY:
    case IR_OP_CONSUME: ok = lower_copy(s, instruction, result); break;
    case IR_OP_NOMINAL_CAST:
    case IR_OP_BITCAST: ok = lower_same_bits(s, instruction, result); break;
    case IR_OP_UNDEF: ok = lower_undef(s, result); break;
    case IR_OP_NIL:
        ok = !result || result->type.kind == KIND_VOID
            || reject(s, "nil of a non-nil type");
        break;
    case IR_OP_ADD:
    case IR_OP_SUB:
    case IR_OP_MUL:
    case IR_OP_DIV:
    case IR_OP_REM: ok = lower_arithmetic(s, instruction, result); break;
    case IR_OP_NEG: ok = lower_negate(s, instruction, result); break;
    case IR_OP_AND:
    case IR_OP_OR:
    case IR_OP_XOR: ok = lower_bitwise(s, instruction, result); break;
    case IR_OP_NOT: ok = lower_not(s, instruction, result); break;
    case IR_OP_SHL:
    case IR_OP_SHR: ok = lower_shift(s, instruction, result); break;
    case IR_OP_TYPE_INDEX: ok = lower_type_index(s, instruction, result);
        break;
    case IR_OP_ATOMIC_RMW: ok = lower_atomic_rmw(s, instruction, result);
        break;
    case IR_OP_ATOMIC_CAS: ok = lower_atomic_cas(s, instruction, result);
        break;
    case IR_OP_SIGNAL_FENCE:
    case IR_OP_THREAD_FENCE:
    case IR_OP_CPU_RELAX:
    case IR_OP_STACK_POINTER:
        ok = lower_simple_helper(s, instruction, result);
        break;
    case IR_OP_SIZEOF: ok = lower_sizeof(s, instruction, result); break;
    case IR_OP_OFFSET: ok = lower_offset(s, instruction, result); break;
    case IR_OP_SEQUENCE_LENGTH: ok = lower_sequence_length(s, instruction,
                                                           result);
        break;
    case IR_OP_INDEX:
    case IR_OP_SEQUENCE_GET: ok = lower_index(s, instruction, result);
        break;
    case IR_OP_ARRAY_NEW: ok = lower_array_new(s, instruction, result);
        break;
    case IR_OP_DIFF: ok = lower_diff(s, instruction, result); break;
    case IR_OP_MEMCPY:
    case IR_OP_MEMSET: ok = lower_memory_fill(s, instruction); break;
    case IR_OP_ENUM_VALUE:
    case IR_OP_ENUM_FROM_VALUE: ok = lower_enum_value(s, instruction, result);
        break;
    case IR_OP_OPTION_NONE:
    case IR_OP_OPTION_SOME:
    case IR_OP_OPTION_GET:
    case IR_OP_OPTION_IS_NIL:
    case IR_OP_OPTION_GET_OR_ELSE: ok = lower_option(s, instruction, result);
        break;
    case IR_OP_EQ:
    case IR_OP_NE:
    case IR_OP_LT:
    case IR_OP_LE:
    case IR_OP_GT:
    case IR_OP_GE: ok = lower_compare(s, instruction, result); break;
    case IR_OP_SELECT: ok = lower_select(s, instruction, result); break;
    case IR_OP_CAST: ok = lower_cast(s, instruction, result); break;
    case IR_OP_EXTRACT: ok = lower_extract(s, instruction, result); break;
    case IR_OP_INSERT: ok = lower_insert(s, instruction, result); break;
    case IR_OP_AGGREGATE: ok = lower_aggregate(s, instruction, result);
        break;
    case IR_OP_ALLOC:
    case IR_OP_ALLOCA: ok = lower_alloc(s, instruction, result); break;
    case IR_OP_ADDRESS_OF: ok = lower_address_of(s, instruction, result);
        break;
    case IR_OP_FIELD: ok = lower_field(s, instruction, result); break;
    case IR_OP_LOAD: ok = lower_load(s, instruction, result); break;
    case IR_OP_STORE: ok = lower_store(s, instruction); break;
    case IR_OP_GLOBAL_STORE: ok = lower_global_store(s, instruction); break;
    case IR_OP_CALL: ok = lower_call(s, instruction, result); break;
    case IR_OP_JUMP: {
        ir_block_t *target = nullptr;
        ok = instruction->n_operands == 1
            && block_operand(s, &instruction->operands[0], &target);
        if (ok && s->emit) jump_to(s, block, target);
        break;
    }
    case IR_OP_BRANCH: ok = lower_branch(s, instruction, block); break;
    case IR_OP_SWITCH: ok = lower_switch(s, instruction, block); break;
    case IR_OP_RETURN:
    case IR_OP_FAIL: ok = lower_return(s, instruction); break;
    case IR_OP_PARAM_PRESENT: ok = lower_param_present(s, instruction,
                                                       result);
        break;
    case IR_OP_VARIANT_TAG:
    case IR_OP_VARIANT_PAYLOAD: ok = lower_variant(s, instruction, result);
        break;
    case IR_OP_UNREACHABLE:
    case IR_OP_TRAP: ok = lower_trap(s, instruction); break;
    default: {
        result_lowering_t lower = nullptr;
        for (size_t i = 0;
             i < sizeof(result_lowerings) / sizeof(*result_lowerings); i++)
            if (result_lowerings[i].op == instruction->op)
                lower = result_lowerings[i].lower;
        if (!lower) return reject(s, "not supported by the MIR backend yet");
        ok = lower(s, instruction, result);
        break;
    }
    }
    if (!ok) return false;
    if (dest_type(instruction) && !result)
        return reject(s, "the result has no MIR representation");
    return finish_result(s, instruction, result);
}

static bool
raw_reference(fn_t *s, const ir_instr_t *instruction, mtype_t *type)
{
    if (instruction->op != IR_OP_ALLOC && instruction->op != IR_OP_ALLOCA
        && instruction->op != IR_OP_ADDRESS_OF
        && instruction->op != IR_OP_RETAIN_REF) return false;
    th_type *result = th_resolve(dest_type(instruction));
    if (!type->is_box || th_kind_of(result) != TH_INDIRECTION
        || th_is_closed(ir_module_types(s->module), result)) return false;
    *type = (mtype_t){.kind = KIND_PTR, .size = 8, .align = 8,
                      .machine_class = IR_CLASS_PTR};
    return true;
}

static bool
prepare_values(fn_t *s)
{
    for (uint32_t b = 0; b < s->function->n_blocks; b++) {
        ir_block_t *block = s->function->blocks[b];
        for (uint32_t i = 0; i < block->n_instrs; i++) {
            ir_instr_t *instruction = block->instrs[i];
            s->current = instruction;
            if (!dest_type(instruction)) continue;
            mtype_t type;
            if (!type_info(s->module, dest_type(instruction), &type))
                return reject_type(s, s->module, "the result type",
                                   dest_type(instruction));
            raw_reference(s, instruction, &type);
            slot_t *slot = new_slot(s, &type, true);
            if (instruction->op == IR_OP_PHI && s->emit
                && type.kind != KIND_VOID)
                slot->incoming = type.kind == KIND_MEMORY
                    ? stack_slot(s, type.size) : new_reg(s, reg_type(&type));
            core_dict_put(&s->values, result_key(instruction), slot);
        }
    }
    s->current = nullptr;
    return true;
}

static bool
prepare_locals(fn_t *s)
{
    s->locals = core_alloc_array(slot_t, s->function->n_locals
                                             ? s->function->n_locals : 1);
    for (uint32_t i = 0; i < s->function->n_locals; i++) {
        ir_local_t *local = s->function->locals[i];
        mtype_t type;
        if (!type_info(s->module, local->type, &type))
            return reject_type(s, s->module, "the local type", local->type);
        s->locals[i].type = type;
        if (s->emit && type.kind != KIND_VOID) {
            s->locals[i].reg = stack_slot(s, type.size);
            zero_bytes(s, s->locals[i].reg, type.size);
        }
    }
    return true;
}

static bool
prepare_params(fn_t *s)
{
    if (s->function->n_params != s->signature.count)
        return reject(s, "the parameters differ from the signature");
    for (uint32_t i = 0; i < s->function->n_params; i++) {
        ir_value_t *parameter = s->function->params[i];
        bool by_reference = s->signature.by_reference[i];
        mtype_t value_type = s->signature.params[i];
        if (by_reference
            && !type_info(s->module, parameter->type, &value_type))
            return reject_type(s, s->module, "the parameter type",
                               parameter->type);
        bool rebuild = by_reference && value_type.is_bitptr;
        bool load = by_reference && value_type.kind != KIND_PTR && !rebuild;
        slot_t *slot = new_slot(s, &value_type, load || rebuild);
        core_dict_put(&s->values, parameter, slot);
        if (rebuild && !s->emit
            && !make_bitptr(s, slot, 0, s->signature.formals[i]))
            return false;
        if (!s->emit || value_type.kind == KIND_VOID) continue;
        char name[16];
        snprintf(name, sizeof name, "p%u", i);
        MIR_reg_t incoming = MIR_reg(s->ctx, name, s->func);
        if (rebuild)
            make_bitptr(s, slot, incoming, s->signature.formals[i]);
        else if (load)
            load_value(s, slot, incoming, 0);
        else
            append(s, MIR_new_insn(s->ctx,
                value_type.kind == KIND_F32 ? MIR_FMOV
                    : value_type.kind == KIND_F64 ? MIR_DMOV : MIR_MOV,
                R(s, slot->reg), R(s, incoming)));
        root_pointer(s, slot);
    }
    for (uint32_t b = 0; b < s->function->n_blocks; b++) {
        ir_block_t *block = s->function->blocks[b];
        for (uint32_t i = 0; i < block->n_instrs; i++) {
            ir_instr_t *instruction = block->instrs[i];
            ir_value_t *value = instruction->op == IR_OP_ADDRESS_OF
                && instruction->n_operands == 1
                && instruction->operands[0].kind == IR_OPD_VALUE
                ? instruction->operands[0].value : nullptr;
            bool found = false;
            slot_t *slot = value && value->kind == IR_VAL_PARAM
                ? core_dict_get(&s->values, value, &found) : nullptr;
            if (!slot || slot->addressed) continue;
            slot->addressed = true;
            if (!s->emit || slot->type.kind == KIND_VOID) continue;
            slot->address = stack_slot(s, slot->type.size);
            store_value(s, slot->address, 0, slot);
        }
    }
    return true;
}

static bool
constant_integer(const ir_value_t *value, ir_lit_t *out)
{
    const ir_instr_t *def = value && value->kind == IR_VAL_INSTR
        ? value->def : nullptr;
    if (!def || def->op != IR_OP_CONST || def->n_operands != 1
        || def->operands[0].kind != IR_OPD_CONST
        || def->operands[0].lit.is_float) return false;
    *out = def->operands[0].lit.i;
    if (!out->mag) out->neg = false;
    return true;
}

static int
static_branch(fn_t *s, const ir_instr_t *branch)
{
    if (branch->op != IR_OP_BRANCH || !branch->n_operands
        || branch->operands[0].kind != IR_OPD_VALUE) return -1;
    const ir_value_t *condition = branch->operands[0].value;
    const ir_instr_t *def = condition && condition->kind == IR_VAL_INSTR
        ? condition->def : nullptr;
    int fixed = static_type_test(s, def);
    if (fixed >= 0) return fixed;
    ir_lit_t value, left, right;
    if (constant_integer(condition, &value)) return value.mag != 0;
    if (!def || (def->op != IR_OP_EQ && def->op != IR_OP_NE)
        || def->n_operands != 2
        || def->operands[0].kind != IR_OPD_VALUE
        || def->operands[1].kind != IR_OPD_VALUE
        || !constant_integer(def->operands[0].value, &left)
        || !constant_integer(def->operands[1].value, &right)) return -1;
    bool equal = left.mag == right.mag && left.neg == right.neg;
    return def->op == IR_OP_EQ ? equal : !equal;
}

static bool *
reachable_blocks(fn_t *s)
{
    uint32_t count = s->function->n_blocks;
    bool *reached = core_alloc_array(bool, count ? count : 1);
    uint32_t *stack = core_alloc_array(uint32_t, count ? count : 1);
    uint32_t depth = 0;
    ir_block_t *entry = ir_block_entry(s->function);
    if (entry) {
        reached[entry->index] = true;
        stack[depth++] = entry->index;
    }
    while (depth) {
        ir_block_t *block = s->function->blocks[stack[--depth]];
        ir_instr_t *term = ir_block_terminator(block);
        if (!term) continue;
        int fixed = static_branch(s, term);
        for (uint32_t i = 0; i < ir_succ_count(term); i++) {
            if (fixed >= 0 && i != (fixed ? 0u : 1u)) continue;
            ir_block_t *next = ir_succ_at(term, i);
            if (!next || reached[next->index]) continue;
            reached[next->index] = true;
            stack[depth++] = next->index;
        }
    }
    core_free(stack);
    return reached;
}

static bool
lower_body(fn_t *s)
{
    if (!prepare_params(s) || !prepare_locals(s) || !prepare_values(s))
        return false;
    if (s->emit) {
        s->labels = core_alloc_array(MIR_label_t, s->function->n_blocks);
        for (uint32_t b = 0; b < s->function->n_blocks; b++)
            s->labels[b] = MIR_new_label(s->ctx);
        ir_block_t *entry = ir_block_entry(s->function);
        if (!entry) return reject(s, "the function has no entry block");
        append(s, MIR_new_insn(s->ctx, MIR_JMP,
                               L(s, s->labels[entry->index])));
    }
    bool *reached = reachable_blocks(s);
    for (uint32_t b = 0; b < s->function->n_blocks; b++) {
        ir_block_t *block = s->function->blocks[b];
        if (!reached[b]) continue;
        if (!s->emit && !check_phis(s, block)) {
            core_free(reached);
            return false;
        }
        if (s->emit) {
            append(s, s->labels[b]);
            for (uint32_t i = 0; i < phi_count(block); i++) {
                slot_t *phi = result_of(s, block->instrs[i]);
                if (phi->type.kind == KIND_VOID) continue;
                slot_t incoming = {.type = phi->type, .reg = phi->incoming};
                move_value(s, phi->reg, &incoming);
                root_pointer(s, phi);
            }
        }
        for (uint32_t i = phi_count(block); i < block->n_instrs; i++)
            if (!lower_instruction(s, block->instrs[i], block)) {
                core_free(reached);
                return false;
            }
    }
    core_free(reached);
    return true;
}

static void
fn_release(fn_t *s)
{
    for (size_t i = 0; i < s->owned_count; i++) core_free(s->owned[i]);
    core_free(s->owned);
    core_free(s->locals);
    core_free(s->labels);
    core_dict_free(&s->values);
    signature_release(&s->signature);
}

static jmp_buf *mir_error_target;
static char mir_error_text[512];

static void MIR_NO_RETURN
mir_error(MIR_error_type_t error, const char *format, ...)
{
    (void)error;
    va_list args;
    va_start(args, format);
    vsnprintf(mir_error_text, sizeof mir_error_text, format, args);
    va_end(args);
    if (mir_error_target) longjmp(*mir_error_target, 1);
    fprintf(stderr, "MIR: %s\n", mir_error_text);
    abort();
}

n00bb_mir_lower_t *
n00bb_mir_lower_new(MIR_context_t context, const n00bb_mir_hooks_t *hooks)
{
    n00bb_mir_lower_t *lower = core_alloc(n00bb_mir_lower_t);
    *lower = (n00bb_mir_lower_t){
        .ctx = context,
        .hooks = hooks ? *hooks : (n00bb_mir_hooks_t){0},
        .names = core_list_new(cstring_t),
    };
    core_dict_init(&lower->items, nullptr, nullptr);
    MIR_set_error_func(context, mir_error);
    layout_hooks = &lower->hooks;
    return lower;
}

void
n00bb_mir_lower_free(n00bb_mir_lower_t *lower)
{
    if (!lower) return;
    if (layout_hooks == &lower->hooks) layout_hooks = nullptr;
    for (size_t i = 0; i < lower->names.len; i++)
        core_free(lower->names.data[i]);
    core_list_free(lower->names);
    core_dict_free(&lower->items);
    core_buffer_release(&lower->reason);
    core_free(lower);
}

static void fn_init(fn_t *s, n00bb_mir_lower_t *lower, ir_func_t *function,
                    bool emit);

static bool
handle_receiver(ir_func_t *function)
{
    const th_param *parameter = th_func_param(th_resolve(function->type), 0);
    th_type *self = parameter ? th_resolve(parameter->type) : nullptr;
    th_type *referent = self && th_kind_of(self) == TH_INDIRECTION
        ? th_resolve(th_ind_referent(self)) : nullptr;
    th_type *definition = referent && th_kind_of(referent) == TH_NAMED
        ? th_type_definition(ir_module_types(function->owner), referent)
        : nullptr;
    return definition && th_kind_of(th_resolve(definition)) == TH_INDIRECTION;
}

static bool
dispatch_case(fn_t *s, ir_func_t *function, bool finalizer, MIR_reg_t index,
              uint32_t type_index, MIR_reg_t argument, MIR_reg_t result)
{
    fn_t probe;
    fn_init(&probe, s->lower, function, false);
    signature_t signature;
    bool ok = signature_of(&probe, function, &signature)
        && signature.count == 1 && !signature.optional_count
        && !signature.fallible && !signature.result_box
        && (finalizer ? signature.result.kind == KIND_VOID
                      : signature.result.kind == KIND_PTR)
        && (signature.by_reference[0]
            || signature.params[0].kind == KIND_PTR
            || (!finalizer && signature.params[0].kind != KIND_VOID));
    mtype_t parameter = ok ? signature.params[0] : (mtype_t){0};
    bool pointer = ok && (signature.by_reference[0]
        || parameter.kind == KIND_MEMORY || finalizer);
    signature_release(&signature);
    fn_release(&probe);
    if (!ok) return false;
    MIR_label_t next = MIR_new_label(s->ctx);
    append(s, MIR_new_insn(s->ctx, MIR_BNE, L(s, next), R(s, index),
                           I(s, type_index)));
    MIR_reg_t passed = argument;
    if (finalizer && handle_receiver(function)) {
        passed = stack_slot(s, 8);
        append(s, MIR_new_insn(s->ctx, MIR_MOV, M(s, MIR_T_P, 0, passed),
                               R(s, argument)));
    }
    else if (!pointer) {
        passed = new_reg(s, reg_type(&parameter));
        MIR_insn_code_t move = parameter.kind == KIND_F32 ? MIR_FMOV
            : parameter.kind == KIND_F64 ? MIR_DMOV : MIR_MOV;
        append(s, MIR_new_insn(s->ctx, move, R(s, passed),
            M(s, memory_type(&parameter), 0, argument)));
    }
    MIR_var_t var = {
        .type = pointer ? MIR_T_P : reg_type(&parameter),
        .name = arg_names[0],
    };
    MIR_type_t returned = MIR_T_P;
    MIR_item_t proto = MIR_new_proto_arr(s->ctx,
        fresh_name(s->lower, "proto"), finalizer ? 0 : 1, &returned, 1,
        &var);
    MIR_item_t target = MIR_new_import(s->ctx, keep_name(s->lower,
        n00bb_mir_function_symbol(s->lower, function)));
    if (finalizer)
        append(s, MIR_new_call_insn(s->ctx, 3, MIR_new_ref_op(s->ctx, proto),
            MIR_new_ref_op(s->ctx, target), R(s, passed)));
    else
        append(s, MIR_new_call_insn(s->ctx, 4, MIR_new_ref_op(s->ctx, proto),
            MIR_new_ref_op(s->ctx, target), R(s, result), R(s, passed)));
    append(s, finalizer ? MIR_new_ret_insn(s->ctx, 0)
                        : MIR_new_ret_insn(s->ctx, 1, R(s, result)));
    append(s, next);
    return true;
}

bool
n00bb_mir_lower_dispatcher(n00bb_mir_lower_t *lower, const char *name,
                           bool finalizer, const uint32_t *type_indices,
                           ir_func_t *const *functions, size_t count,
                           core_string_t *reason)
{
    MIR_var_t vars[] = {{.type = MIR_T_I64, .name = "index"},
                        {.type = MIR_T_P, .name = "argument"}};
    MIR_type_t returned = MIR_T_P;
    MIR_new_export(lower->ctx, name);
    fn_t s = {.lower = lower, .ctx = lower->ctx, .emit = true};
    s.item = MIR_new_func_arr(lower->ctx, name, finalizer ? 0 : 1, &returned,
                              2, vars);
    s.func = s.item->u.func;
    s.anchor = MIR_new_label(s.ctx);
    append(&s, s.anchor);
    MIR_reg_t index = MIR_reg(s.ctx, "index", s.func);
    MIR_reg_t argument = MIR_reg(s.ctx, "argument", s.func);
    MIR_reg_t result = finalizer ? 0 : new_reg(&s, MIR_T_I64);
    append(&s, MIR_new_insn(s.ctx, MIR_AND, R(&s, index), R(&s, index),
                            I(&s, UINT32_MAX)));
    bool ok = true;
    for (size_t i = 0; ok && i < count; i++) {
        ir_func_t *function = definition_of(lower, functions[i]);
        ok = function && dispatch_case(&s, function, finalizer, index,
                                       type_indices[i], argument, result);
        if (!ok && reason) {
            lower->reason.byte_len = 0;
            core_buffer_printf(&lower->reason,
                "%s cannot call its bound function %.*s", name,
                function ? (int)function->name.u8_bytes : 0,
                function ? function->name.data : "");
            *reason = core_buffer_string(&lower->reason);
        }
    }
    if (finalizer) {
        MIR_var_t fail_vars[] = {{.type = MIR_T_I32, .name = "kind"},
                                 {.type = MIR_T_I64, .name = "detail"}};
        MIR_item_t proto = MIR_new_proto_arr(s.ctx,
            fresh_name(lower, "proto"), 0, nullptr, 2, fail_vars);
        MIR_item_t fail = MIR_new_import(s.ctx, "n00bb_runtime_fail");
        append(&s, MIR_new_call_insn(s.ctx, 4, MIR_new_ref_op(s.ctx, proto),
            MIR_new_ref_op(s.ctx, fail), I(&s, N00BB_FAILURE_INVARIANT),
            I(&s, N00BB_INVARIANT_UNKNOWN_FINALIZER)));
        append(&s, MIR_new_ret_insn(s.ctx, 0));
    }
    else append(&s, MIR_new_ret_insn(s.ctx, 1, I(&s, 0)));
    MIR_finish_func(s.ctx);
    return ok;
}

bool
n00bb_mir_guard(void (*body)(void *context), void *context,
                core_string_t *reason)
{
    jmp_buf target;
    jmp_buf *previous = mir_error_target;
    mir_error_target = &target;
    bool ok = false;
    if (!setjmp(target)) {
        body(context);
        ok = true;
    }
    else if (reason)
        *reason = core_string_borrow(mir_error_text, strlen(mir_error_text));
    mir_error_target = previous;
    return ok;
}

MIR_item_t
n00bb_mir_lower_item(n00bb_mir_lower_t *lower, const ir_func_t *function)
{
    bool found = false;
    MIR_item_t item = function
        ? core_dict_get(&lower->items, definition_of(lower,
                                                     (ir_func_t *)function),
                        &found)
        : nullptr;
    return found && item && item->item_type == MIR_func_item ? item
                                                             : nullptr;
}

core_string_t
n00bb_mir_function_symbol(n00bb_mir_lower_t *lower,
                          const ir_func_t *function)
{
    function = definition_of(lower, (ir_func_t *)function);
    core_buffer_t symbol = {0};
    core_buffer_append_string(&symbol, ir_module_name(function->owner));
    core_buffer_putc(&symbol, '.');
    core_buffer_append_string(&symbol, function->name);
    const char *kept = keep_name(lower, core_buffer_string(&symbol));
    core_buffer_release(&symbol);
    return borrowed(kept);
}

static void
fn_init(fn_t *s, n00bb_mir_lower_t *lower, ir_func_t *function, bool emit)
{
    *s = (fn_t){
        .lower = lower, .ctx = lower->ctx, .function = function,
        .module = function->owner, .emit = emit,
    };
    core_dict_init(&s->values, nullptr, nullptr);
}

bool
n00bb_mir_lower_check(n00bb_mir_lower_t *lower, ir_func_t *function,
                      core_string_t *reason)
{
    fn_t s;
    fn_init(&s, lower, function, false);
    bool ok = function->n_blocks
        ? signature_of(&s, function, &s.signature) && lower_body(&s)
        : reject(&s, "the function has no body");
    if (!ok && reason) *reason = core_buffer_string(&lower->reason);
    fn_release(&s);
    return ok;
}

static void
abandon_function(MIR_context_t ctx, MIR_item_t item)
{
    MIR_func_t func = item->u.func;
    MIR_insn_t insn;
    while ((insn = DLIST_HEAD(MIR_insn_t, func->insns)) != nullptr)
        MIR_remove_insn(ctx, item, insn);
    MIR_op_t zeros[2];
    for (uint32_t i = 0; i < func->nres && i < 2; i++)
        zeros[i] = func->res_types[i] == MIR_T_F
            ? MIR_new_float_op(ctx, 0.0f)
            : func->res_types[i] == MIR_T_D
            ? MIR_new_double_op(ctx, 0.0) : MIR_new_int_op(ctx, 0);
    MIR_append_insn(ctx, item, MIR_new_insn_arr(ctx, MIR_RET, func->nres,
                                                zeros));
    MIR_finish_func(ctx);
}

MIR_item_t
n00bb_mir_lower_function(n00bb_mir_lower_t *lower, ir_func_t *function,
                         core_string_t *reason)
{
    if (!n00bb_mir_lower_check(lower, function, reason)) return nullptr;
    fn_t s;
    fn_init(&s, lower, function, true);
    jmp_buf target;
    jmp_buf *previous = mir_error_target;
    mir_error_target = &target;
    bool ok = false;
    if (!setjmp(target)) {
        signature_of(&s, function, &s.signature);
        bool memory_result = s.signature.result.kind == KIND_MEMORY;
        size_t count = s.signature.count + (memory_result ? 1 : 0)
            + (s.signature.result_box ? 1 : 0) + 1;
        MIR_var_t *vars = core_alloc_array(MIR_var_t, count + 1);
        char **names = core_alloc_array(char *, count + 1);
        size_t var = 0;
        if (memory_result)
            vars[var++] = (MIR_var_t){.type = MIR_T_P, .name = "ret"};
        if (s.signature.result_box)
            vars[var++] = (MIR_var_t){.type = MIR_T_P, .name = "rbox"};
        for (uint32_t i = 0; i < s.signature.count; i++) {
            names[i] = core_alloc_array(char, 16);
            snprintf(names[i], 16, "p%u", i);
            if (s.signature.params[i].kind == KIND_VOID) continue;
            bool pointer = s.signature.by_reference[i]
                || s.signature.params[i].kind == KIND_MEMORY;
            vars[var++] = (MIR_var_t){
                .type = pointer ? MIR_T_P : reg_type(&s.signature.params[i]),
                .name = names[i],
            };
        }
        if (s.signature.optional_count)
            vars[var++] = (MIR_var_t){.type = MIR_T_I64, .name = "omit"};
        MIR_type_t result = reg_type(&s.signature.result);
        size_t results = s.signature.result.kind == KIND_VOID
            || memory_result ? 0 : 1;
        core_string_t symbol = n00bb_mir_function_symbol(lower, function);
        MIR_new_export(s.ctx, symbol.data);
        s.item = MIR_new_func_arr(s.ctx, symbol.data, results, &result,
                                  var, vars);
        for (uint32_t i = 0; i < s.signature.count; i++) core_free(names[i]);
        core_free(names);
        core_free(vars);
        s.func = s.item->u.func;
        lower->open_item = s.item;
        if (memory_result) s.ret = MIR_reg(s.ctx, "ret", s.func);
        if (s.signature.result_box)
            s.result_box = MIR_reg(s.ctx, "rbox", s.func);
        if (s.signature.optional_count)
            s.omissions = MIR_reg(s.ctx, "omit", s.func);
        s.anchor = MIR_new_label(s.ctx);
        append(&s, s.anchor);
        ok = lower_body(&s);
        MIR_finish_func(s.ctx);
        lower->open_item = nullptr;
        core_dict_put(&lower->items, function, s.item);
    } else {
        lower->reason.byte_len = 0;
        core_buffer_printf(&lower->reason, "MIR rejected %.*s: %s",
                           (int)function->name.u8_bytes, function->name.data,
                           mir_error_text);
        MIR_item_t open = lower->open_item;
        if (open && !setjmp(target)) abandon_function(lower->ctx, open);
    }
    lower->open_item = nullptr;
    mir_error_target = previous;
    if (!ok && reason) *reason = core_buffer_string(&lower->reason);
    MIR_item_t item = ok ? s.item : nullptr;
    fn_release(&s);
    return item;
}

#endif
