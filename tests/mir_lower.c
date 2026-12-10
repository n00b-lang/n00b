#include "builtin_types.h"
#include "jit_bridge.h"
#include "mir_lower.h"
#include "n00b-abi-v1.h"
#include "runtime_panic.h"

#include "ir/layout.h"
#include "ir/shape.h"
#include "th/typehash.h"

#include <mir-gen.h>

#include <errno.h>
#include <pthread.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

#define S(x) CORE_STRING_STATIC(x)

#if defined(__aarch64__)
#define TARGET "arm64-linux"
#else
#define TARGET "x86_64-linux"
#endif

static int failures;

#define CHECK(cond)                                                         \
    do {                                                                    \
        if (!(cond)) {                                                      \
            fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__,          \
                    __LINE__, #cond);                                       \
            failures++;                                                     \
        }                                                                   \
    } while (0)

typedef struct {
    n00b_abi_string_v1 path;
    n00b_abi_string_v1 text;
    n00b_abi_string_v1 detail;
    uint32_t kind;
    uint32_t line;
    uint32_t column;
    uint32_t operand_count;
    const void *operands;
} site_t;

static jmp_buf failed_at;
static site_t caught;
static int64_t caught_values[4];

static void
fake_failed(const void *site, const void *values)
{
    caught = *(const site_t *)site;
    memset(caught_values, 0, sizeof caught_values);
    if (values)
        memcpy(caught_values, values, 16 * (caught.operand_count < 2
                                                ? caught.operand_count : 2));
    longjmp(failed_at, 1);
}

static uint64_t
string_length(n00b_abi_string_v1 value)
{
    if ((value.short_value.selector >> 6) == N00B_ABI_STRING_SHORT)
        return value.short_value.selector & 0x0f;
    return value.words[1] & ((UINT64_C(1) << N00B_ABI_STRING_ENCODING_SHIFT)
                             - 1);
}

static uint64_t
mir_test_strlen(n00b_abi_string_v1 value)
{
    return string_length(value);
}

static void *fake_allocate(uint32_t allocator, uint32_t index,
                           uint64_t bytes, uint32_t alignment,
                           const void *descriptor);

static void *
resolve(const char *name)
{
    if (!strcmp(name, "n00bb_runtime_check_failed")) return (void *)fake_failed;
    if (!strcmp(name, "mir_test_strlen")) return (void *)mir_test_strlen;
    if (!strcmp(name, "memcpy")) return (void *)memcpy;
    if (!strcmp(name, "n00b_jit_bits_load")) return (void *)n00b_jit_bits_load;
    if (!strcmp(name, "n00b_jit_bits_store"))
        return (void *)n00b_jit_bits_store;
    if (!strcmp(name, "n00b_jit_atomic_rmw")) return (void *)n00b_jit_atomic_rmw;
    if (!strcmp(name, "n00b_allocate")) return (void *)fake_allocate;
    if (!strcmp(name, "n00b_jit_tls_block")) return (void *)n00b_jit_tls_block;
    if (!strcmp(name, "n00b_jit_syscall")) return (void *)n00b_jit_syscall;
    return nullptr;
}

typedef struct {
    ir_ctx_t *ctx;
    th_ctx *types;
    ir_module_t *module;
    th_type *t_int, *t_i32, *t_u8, *t_bool, *t_f64, *t_nil, *t_string;
    th_type *t_point;
    th_type *t_option, *t_ref_bool, *t_ref_int, *t_u32;
    th_type *t_array, *t_ref_array;
    ir_global_t *counter;
    ir_global_t *tick;
    MIR_item_t counter_item;
    ir_func_t *escape_box;
    ir_func_t *box_fill;
} fixture_t;

static fixture_t fx;

static int64_t (*tick_function)(int64_t);

static void *
tick_thread(void *argument)
{
    *(int64_t *)argument = tick_function(7);
    return nullptr;
}

static void
publish(th_type *type, uint64_t bits, uint32_t align,
        const ir_final_member_layout_t *members, size_t count)
{
    ir_layout_bit_run_t occupied = {.offset = 0, .width = bits};
    ir_final_layout_t layout = {
        .intrinsic_bits = bits, .alignment_bytes = align,
        .occupied = &occupied, .n_occupied = 1,
        .members = members, .n_members = count,
    };
    ir_layout_pin_size(fx.module, type, bits / 8);
    ir_layout_pin_align(fx.module, type, align);
    if (!ir_layout_publish_final(fx.module, type, S(TARGET), &layout)) {
        fprintf(stderr, "could not publish a test layout\n");
        exit(1);
    }
}

static MIR_item_t
global_item(void *context, ir_global_t *global)
{
    (void)context;
    return global == fx.counter ? fx.counter_item : nullptr;
}

static ir_func_t *
function_named(void *context, core_string_t qualified)
{
    (void)context;
    return core_string_eq(qualified,
                          S("sys.internal.gc.box_store.escape_box"))
        ? fx.escape_box
        : core_string_eq(qualified, S("sys.internal.box.fill"))
        ? fx.box_fill : nullptr;
}

static int
native(void *context, core_string_t name, ir_func_t **function)
{
    (void)context, (void)function;
    return core_string_eq(name, S("mir_test_strlen")) ? N00BB_MIR_NATIVE_C
                                                     : N00BB_MIR_NATIVE_UNKNOWN;
}

static bool
thread_offset(void *context, ir_global_t *global, uint64_t *offset)
{
    (void)context;
    *offset = 8;
    return global == fx.tick;
}

static bool
type_index(void *context, ir_module_t *module, th_type *type,
           uint32_t *index)
{
    (void)context, (void)module;
    *index = th_resolve(type) == th_resolve(fx.t_int) ? 77
        : th_resolve(type) == th_resolve(fx.t_bool) ? 5
        : th_resolve(type) == th_resolve(fx.t_array) ? 9
        : th_resolve(type) == th_resolve(fx.t_point) ? 11 : 0;
    return *index != 0;
}

static void *
fake_allocate(uint32_t allocator, uint32_t index, uint64_t bytes,
              uint32_t alignment, const void *descriptor)
{
    (void)allocator, (void)alignment;
    if (index != 9 && index != 77 && index != 11) return nullptr;
    uint8_t *memory = calloc(1, bytes);
    if (descriptor) memcpy(memory, descriptor, 32);
    return memory;
}

static th_type *
func_type(th_type *result, const th_type *const *params, size_t count,
          th_mode mode)
{
    th_param list[8] = {0};
    for (size_t i = 0; i < count; i++)
        list[i] = (th_param){.mode = mode, .type = (th_type *)params[i]};
    return th_func(fx.types, result, list, count, nullptr, nullptr, 0);
}

static ir_value_t *
value_instr(ir_block_t *block, ir_op_t op, th_type *type, ir_instr_t **out)
{
    ir_instr_t *in = ir_instr_add(block, op);
    ir_instr_set_fresh_dest(in, "v", type);
    if (out) *out = in;
    return in->dest;
}

static ir_value_t *
constant(ir_block_t *block, th_type *type, int64_t value)
{
    ir_instr_t *in = nullptr;
    ir_value_t *v = value_instr(block, IR_OP_CONST, type, &in);
    ir_instr_operand_int(in, value);
    return v;
}

static ir_value_t *
binary(ir_block_t *block, ir_op_t op, th_type *type, ir_value_t *a,
       ir_value_t *b, const char *mod)
{
    ir_instr_t *in = nullptr;
    ir_value_t *v = value_instr(block, op, type, &in);
    if (mod) ir_instr_add_mod(in, core_string_from_cstr(mod));
    ir_instr_operand_value(in, a);
    ir_instr_operand_value(in, b);
    return v;
}

static void
ret(ir_block_t *block, ir_value_t *value)
{
    ir_instr_t *in = ir_instr_add(block, IR_OP_RETURN);
    if (value) ir_instr_operand_value(in, value);
}

static ir_func_t *
function(const char *name, th_type *result, th_type *const *params,
         size_t count, th_mode mode)
{
    ir_func_t *f = ir_func_add(fx.module, core_string_from_cstr(name),
        func_type(result, (const th_type *const *)params, count, mode),
        IR_LINK_EXTERNAL);
    static const char *names[] = {"a", "b", "c", "d"};
    for (size_t i = 0; i < count; i++)
        ir_param_add(f, core_string_from_cstr(names[i]), params[i]);
    return f;
}

static ir_func_t *
build_binary(const char *name, ir_op_t op, th_type *type, const char *mod)
{
    th_type *params[] = {type, type};
    ir_func_t *f = function(name, type, params, 2, TH_IN);
    ir_block_t *entry = ir_block_add(f, S("entry"));
    ret(entry, binary(entry, op, type, f->params[0], f->params[1], mod));
    return f;
}

static ir_func_t *
build_sum_to(void)
{
    th_type *params[] = {fx.t_int};
    ir_func_t *f = function("sum_to", fx.t_int, params, 1, TH_IN);
    ir_block_t *entry = ir_block_add(f, S("entry"));
    ir_block_t *header = ir_block_add(f, S("header"));
    ir_block_t *body = ir_block_add(f, S("body"));
    ir_block_t *done = ir_block_add(f, S("done"));
    ir_value_t *zero = constant(entry, fx.t_int, 0);
    ir_value_t *one = constant(entry, fx.t_int, 1);
    ir_instr_operand_block(ir_instr_add(entry, IR_OP_JUMP), header);
    ir_instr_t *i_phi = nullptr, *acc_phi = nullptr, *a_phi = nullptr,
               *b_phi = nullptr;
    ir_value_t *i = value_instr(header, IR_OP_PHI, fx.t_int, &i_phi);
    ir_value_t *acc = value_instr(header, IR_OP_PHI, fx.t_int, &acc_phi);
    ir_value_t *a = value_instr(header, IR_OP_PHI, fx.t_int, &a_phi);
    ir_value_t *b = value_instr(header, IR_OP_PHI, fx.t_int, &b_phi);
    ir_value_t *more = binary(header, IR_OP_LT, fx.t_bool, i, f->params[0],
                              nullptr);
    ir_instr_t *branch = ir_instr_add(header, IR_OP_BRANCH);
    ir_instr_operand_value(branch, more);
    ir_instr_operand_block(branch, body);
    ir_instr_operand_block(branch, done);
    ir_value_t *acc2 = binary(body, IR_OP_ADD, fx.t_int, acc, i, "trap");
    ir_value_t *i2 = binary(body, IR_OP_ADD, fx.t_int, i, one, "trap");
    ir_instr_operand_block(ir_instr_add(body, IR_OP_JUMP), header);
    ir_instr_operand_phi_arm(i_phi, entry, zero);
    ir_instr_operand_phi_arm(i_phi, body, i2);
    ir_instr_operand_phi_arm(acc_phi, entry, zero);
    ir_instr_operand_phi_arm(acc_phi, body, acc2);
    ir_instr_operand_phi_arm(a_phi, entry, one);
    ir_instr_operand_phi_arm(a_phi, body, b);
    ir_instr_operand_phi_arm(b_phi, entry, zero);
    ir_instr_operand_phi_arm(b_phi, body, a);
    ir_value_t *swaps = binary(done, IR_OP_MUL, fx.t_int, a, constant(done,
                               fx.t_int, 1000), "trap");
    ret(done, binary(done, IR_OP_ADD, fx.t_int, acc, swaps, "trap"));
    return f;
}

static ir_func_t *
build_make_point(void)
{
    th_type *params[] = {fx.t_int, fx.t_i32};
    ir_func_t *f = function("make_point", fx.t_point, params, 2, TH_IN);
    ir_block_t *entry = ir_block_add(f, S("entry"));
    ir_instr_t *in = nullptr;
    ir_value_t *point = value_instr(entry, IR_OP_AGGREGATE, fx.t_point, &in);
    ir_instr_operand_value(in, f->params[0]);
    ir_instr_operand_value(in, f->params[1]);
    ret(entry, point);
    return f;
}

static ir_func_t *
build_point_y_plus_x(ir_func_t *make, th_mode mode)
{
    th_type *params[] = {fx.t_int, fx.t_i32};
    ir_func_t *f = function(mode == TH_VIEW ? "view_sum" : "value_sum",
                            fx.t_int, params, 2, TH_IN);
    ir_block_t *entry = ir_block_add(f, S("entry"));
    ir_instr_t *call = nullptr;
    ir_value_t *point = value_instr(entry, IR_OP_CALL, fx.t_point, &call);
    ir_instr_operand_value(call, ir_func_reference(fx.module, make));
    ir_instr_operand_value(call, f->params[0]);
    ir_instr_operand_value(call, f->params[1]);
    ir_value_t *shifted = binary(entry, IR_OP_ADD, fx.t_int, f->params[0],
                                 constant(entry, fx.t_int, 100), "trap");
    ir_instr_t *insert = nullptr;
    ir_value_t *moved = value_instr(entry, IR_OP_INSERT, fx.t_point, &insert);
    ir_instr_operand_value(insert, point);
    ir_instr_operand_name(insert, S("x"));
    ir_instr_operand_value(insert, shifted);
    ir_instr_t *ex = nullptr, *ey = nullptr;
    ir_value_t *x = value_instr(entry, IR_OP_EXTRACT, fx.t_int, &ex);
    ir_instr_operand_value(ex, moved);
    ir_instr_operand_name(ex, S("x"));
    ir_value_t *y = value_instr(entry, IR_OP_EXTRACT, fx.t_i32, &ey);
    ir_instr_operand_value(ey, point);
    ir_instr_operand_name(ey, S("y"));
    ir_instr_t *cast = nullptr;
    ir_value_t *wide = value_instr(entry, IR_OP_CAST, fx.t_int, &cast);
    ir_instr_add_mod(cast, S("trap"));
    ir_instr_operand_value(cast, y);
    ret(entry, binary(entry, IR_OP_ADD, fx.t_int, x, wide, "trap"));
    return f;
}

static ir_func_t *
build_counter(const char *name, ir_global_t *counter)
{
    th_type *params[] = {fx.t_int};
    ir_func_t *f = function(name, fx.t_int, params, 1, TH_IN);
    ir_block_t *entry = ir_block_add(f, S("entry"));
    ir_value_t *global = ir_global_address(fx.module, counter);
    ir_value_t *read = nullptr;
    ir_instr_t *load = nullptr;
    read = value_instr(entry, IR_OP_LOAD, fx.t_int, &load);
    ir_instr_operand_value(load, global);
    ir_value_t *sum = binary(entry, IR_OP_ADD, fx.t_int, read, f->params[0],
                             "trap");
    ir_instr_t *store = ir_instr_add(entry, IR_OP_GLOBAL_STORE);
    ir_instr_operand_value(store, global);
    ir_instr_operand_value(store, sum);
    ret(entry, sum);
    return f;
}

static ir_func_t *
build_classify(void)
{
    th_type *params[] = {fx.t_int};
    ir_func_t *f = function("classify", fx.t_int, params, 1, TH_IN);
    ir_block_t *entry = ir_block_add(f, S("entry"));
    ir_block_t *one = ir_block_add(f, S("one"));
    ir_block_t *minus = ir_block_add(f, S("minus"));
    ir_block_t *other = ir_block_add(f, S("other"));
    ir_block_t *join = ir_block_add(f, S("join"));
    ir_instr_t *sw = ir_instr_add(entry, IR_OP_SWITCH);
    ir_instr_operand_value(sw, f->params[0]);
    ir_instr_operand_default(sw, other);
    ir_instr_operand_switch_arm(sw, 1, one);
    ir_instr_operand_switch_arm(sw, -5, minus);
    ir_value_t *a = constant(one, fx.t_int, 10);
    ir_instr_operand_block(ir_instr_add(one, IR_OP_JUMP), join);
    ir_value_t *b = constant(minus, fx.t_int, 20);
    ir_instr_operand_block(ir_instr_add(minus, IR_OP_JUMP), join);
    ir_value_t *c = constant(other, fx.t_int, 30);
    ir_instr_operand_block(ir_instr_add(other, IR_OP_JUMP), join);
    ir_instr_t *phi = nullptr;
    ir_value_t *merged = value_instr(join, IR_OP_PHI, fx.t_int, &phi);
    ir_instr_operand_phi_arm(phi, one, a);
    ir_instr_operand_phi_arm(phi, minus, b);
    ir_instr_operand_phi_arm(phi, other, c);
    ret(join, merged);
    return f;
}

static ir_func_t *
build_average(void)
{
    th_type *params[] = {fx.t_int, fx.t_int};
    ir_func_t *f = function("average", fx.t_f64, params, 2, TH_IN);
    ir_block_t *entry = ir_block_add(f, S("entry"));
    ir_instr_t *ca = nullptr, *cb = nullptr;
    ir_value_t *a = value_instr(entry, IR_OP_CAST, fx.t_f64, &ca);
    ir_instr_add_mod(ca, S("nearest"));
    ir_instr_operand_value(ca, f->params[0]);
    ir_value_t *b = value_instr(entry, IR_OP_CAST, fx.t_f64, &cb);
    ir_instr_add_mod(cb, S("nearest"));
    ir_instr_operand_value(cb, f->params[1]);
    ir_value_t *sum = binary(entry, IR_OP_ADD, fx.t_f64, a, b, nullptr);
    ir_instr_t *two = nullptr;
    ir_value_t *divisor = value_instr(entry, IR_OP_CONST, fx.t_f64, &two);
    ir_instr_operand_float(two, 2.0);
    ret(entry, binary(entry, IR_OP_DIV, fx.t_f64, sum, divisor, nullptr));
    return f;
}

static ir_func_t *
build_native_length(void)
{
    th_type *params[] = {fx.t_string};
    ir_func_t *native = function("strlen_native", fx.t_int, params, 1, TH_IN);
    ir_annot_set(fx.ctx, &native->annots, (ir_annot_t){
        .key = S("n00bb.abi.native"), .kind = IR_ANNOT_STR,
        .s = S("mir_test_strlen"),
    });
    ir_func_t *f = function("lengths", fx.t_int, nullptr, 0, TH_IN);
    ir_block_t *entry = ir_block_add(f, S("entry"));
    static const char *texts[] = {"short", "a string longer than fourteen"};
    ir_value_t *total = constant(entry, fx.t_int, 0);
    for (size_t i = 0; i < 2; i++) {
        ir_instr_t *in = nullptr;
        ir_value_t *text = value_instr(entry, IR_OP_CONST, fx.t_string, &in);
        ir_instr_set_const_bytes(in, (const uint8_t *)texts[i],
                                 strlen(texts[i]));
        ir_instr_t *call = nullptr;
        ir_value_t *length = value_instr(entry, IR_OP_CALL, fx.t_int, &call);
        ir_instr_operand_value(call, ir_func_reference(fx.module, native));
        ir_instr_operand_value(call, text);
        total = binary(entry, IR_OP_ADD, fx.t_int, total, length, "trap");
    }
    ret(entry, total);
    return f;
}

static ir_func_t *
syscall_native(const char *name, long number, size_t count)
{
    char symbol[64];
    snprintf(symbol, sizeof symbol, "n00b.syscall.%ld.%s", number, name);
    th_type *params[] = {fx.t_int, fx.t_int, fx.t_int};
    ir_func_t *native = function(name, fx.t_int, params, count, TH_IN);
    ir_annot_set(fx.ctx, &native->annots, (ir_annot_t){
        .key = S("n00bb.abi.native"), .kind = IR_ANNOT_STR,
        .s = core_string_dup(core_string_from_cstr(symbol)),
    });
    return native;
}

static ir_func_t *
build_syscalls(void)
{
    ir_func_t *pid = syscall_native("getpid", SYS_getpid, 0);
    ir_func_t *write = syscall_native("write", SYS_write, 3);
    ir_func_t *f = function("syscalls", fx.t_int, nullptr, 0, TH_IN);
    ir_block_t *entry = ir_block_add(f, S("entry"));
    ir_instr_t *call = nullptr;
    ir_value_t *own = value_instr(entry, IR_OP_CALL, fx.t_int, &call);
    ir_instr_operand_value(call, ir_func_reference(fx.module, pid));
    ir_value_t *arguments[] = {constant(entry, fx.t_int, -1),
                               constant(entry, fx.t_int, 0),
                               constant(entry, fx.t_int, 0)};
    ir_value_t *failed = value_instr(entry, IR_OP_CALL, fx.t_int, &call);
    ir_instr_operand_value(call, ir_func_reference(fx.module, write));
    for (size_t i = 0; i < 3; i++) ir_instr_operand_value(call, arguments[i]);
    ir_value_t *scaled = binary(entry, IR_OP_MUL, fx.t_int, own,
                                constant(entry, fx.t_int, 1000), "trap");
    ret(entry, binary(entry, IR_OP_ADD, fx.t_int, scaled, failed, "trap"));
    return f;
}

static ir_func_t *
build_flip(void)
{
    th_type *params[] = {fx.t_bool};
    ir_func_t *f = function("flip", fx.t_bool, params, 1, TH_IN);
    ir_block_t *entry = ir_block_add(f, S("entry"));
    ir_instr_t *alloc = nullptr;
    ir_value_t *slot = value_instr(entry, IR_OP_ALLOCA, fx.t_ref_bool, &alloc);
    ir_instr_operand_type(alloc, fx.t_bool);
    ir_instr_t *store = ir_instr_add(entry, IR_OP_STORE);
    ir_instr_operand_value(store, slot);
    ir_instr_operand_value(store, f->params[0]);
    ir_instr_t *load = nullptr;
    ir_value_t *read = value_instr(entry, IR_OP_LOAD, fx.t_bool, &load);
    ir_instr_operand_value(load, slot);
    ir_instr_t *not = nullptr;
    ir_value_t *flipped = value_instr(entry, IR_OP_NOT, fx.t_bool, &not);
    ir_instr_operand_value(not, read);
    ret(entry, flipped);
    return f;
}

static ir_func_t *
build_option(void)
{
    th_type *params[] = {fx.t_int, fx.t_bool};
    ir_func_t *f = function("option", fx.t_int, params, 2, TH_IN);
    ir_block_t *entry = ir_block_add(f, S("entry"));
    ir_instr_t *in = nullptr;
    ir_value_t *some = value_instr(entry, IR_OP_OPTION_SOME, fx.t_option, &in);
    ir_instr_operand_value(in, f->params[0]);
    ir_value_t *none = value_instr(entry, IR_OP_OPTION_NONE, fx.t_option,
                                   nullptr);
    ir_value_t *chosen = value_instr(entry, IR_OP_SELECT, fx.t_option, &in);
    ir_instr_operand_value(in, f->params[1]);
    ir_instr_operand_value(in, some);
    ir_instr_operand_value(in, none);
    ir_value_t *empty = value_instr(entry, IR_OP_OPTION_IS_NIL, fx.t_bool,
                                    &in);
    ir_instr_operand_value(in, chosen);
    ir_value_t *fallback = constant(entry, fx.t_int, -1);
    ir_value_t *payload = value_instr(entry, IR_OP_OPTION_GET_OR_ELSE,
                                      fx.t_int, &in);
    ir_instr_operand_value(in, chosen);
    ir_instr_operand_value(in, fallback);
    ir_value_t *thousand = constant(entry, fx.t_int, 1000);
    ir_value_t *zero = constant(entry, fx.t_int, 0);
    ir_value_t *weighted = value_instr(entry, IR_OP_SELECT, fx.t_int, &in);
    ir_instr_operand_value(in, empty);
    ir_instr_operand_value(in, thousand);
    ir_instr_operand_value(in, zero);
    ret(entry, binary(entry, IR_OP_ADD, fx.t_int, payload, weighted, "trap"));
    return f;
}

static ir_func_t *
build_type_index(void)
{
    ir_func_t *f = function("int_index", fx.t_u32, nullptr, 0, TH_IN);
    ir_block_t *entry = ir_block_add(f, S("entry"));
    ir_instr_t *in = nullptr;
    ir_value_t *index = value_instr(entry, IR_OP_TYPE_INDEX, fx.t_u32, &in);
    ir_instr_operand_type(in, fx.t_int);
    ret(entry, index);
    return f;
}

static ir_func_t *
build_fetch_add(void)
{
    th_type *params[] = {fx.t_int};
    ir_func_t *f = function("fetch_add", fx.t_int, params, 1, TH_IN);
    ir_block_t *entry = ir_block_add(f, S("entry"));
    ir_instr_t *in = nullptr;
    ir_value_t *address = value_instr(entry, IR_OP_ADDRESS_OF, fx.t_ref_int,
                                      &in);
    ir_instr_operand_value(in, ir_global_address(fx.module, fx.counter));
    ir_value_t *old = value_instr(entry, IR_OP_ATOMIC_RMW, fx.t_int, &in);
    ir_instr_operand_value(in, address);
    ir_instr_operand_name(in, S("add"));
    ir_instr_operand_value(in, f->params[0]);
    ret(entry, old);
    return f;
}

static ir_func_t *
build_trap_value(void)
{
    th_type *params[] = {fx.t_int};
    ir_func_t *f = function("trap_value", fx.t_nil, params, 1, TH_IN);
    ir_block_t *entry = ir_block_add(f, S("entry"));
    ir_instr_t *trap = ir_instr_add(entry, IR_OP_TRAP);
    ir_instr_operand_value(trap, f->params[0]);
    ir_annot_set(fx.ctx, &trap->annots, (ir_annot_t){
        .key = S(N00BB_FAILURE_KIND_ANNOTATION), .kind = IR_ANNOT_INT,
        .i = ir_lit_of(N00BB_FAILURE_REQUIRE),
    });
    return f;
}

static ir_func_t *
build_fallible(ir_func_t **caller)
{
    th_param formal = {.mode = TH_IN, .type = fx.t_int};
    th_type *type = th_func_with_error(fx.types, fx.t_int, fx.t_int, &formal,
                                       1, nullptr, nullptr, 0);
    ir_func_t *f = ir_func_add(fx.module, S("checked_half"), type,
                               IR_LINK_EXTERNAL);
    ir_param_add(f, S("x"), fx.t_int);
    ir_block_t *entry = ir_block_add(f, S("entry"));
    ir_block_t *odd = ir_block_add(f, S("odd"));
    ir_block_t *even = ir_block_add(f, S("even"));
    ir_value_t *bit = binary(entry, IR_OP_AND, fx.t_int, f->params[0],
                             constant(entry, fx.t_int, 1), nullptr);
    ir_value_t *is_odd = binary(entry, IR_OP_NE, fx.t_bool, bit,
                                constant(entry, fx.t_int, 0), nullptr);
    ir_instr_t *branch = ir_instr_add(entry, IR_OP_BRANCH);
    ir_instr_operand_value(branch, is_odd);
    ir_instr_operand_block(branch, odd);
    ir_instr_operand_block(branch, even);
    ir_instr_operand_value(ir_instr_add(odd, IR_OP_FAIL), f->params[0]);
    ret(even, binary(even, IR_OP_DIV, fx.t_int, f->params[0],
                     constant(even, fx.t_int, 2), "trap"));

    th_type *params[] = {fx.t_int};
    ir_func_t *g = function("half_or_negated", fx.t_int, params, 1, TH_IN);
    ir_block_t *start = ir_block_add(g, S("entry"));
    ir_block_t *good = ir_block_add(g, S("good"));
    ir_block_t *bad = ir_block_add(g, S("bad"));
    th_type *outcome_type = ir_call_outcome_type(fx.module, type);
    ir_instr_t *in = nullptr;
    ir_value_t *outcome = value_instr(start, IR_OP_CALL, outcome_type, &in);
    ir_instr_operand_value(in, ir_func_reference(fx.module, f));
    ir_instr_operand_value(in, g->params[0]);
    th_type *t_uint = th_name(fx.types, S("uint"));
    ir_value_t *tag = value_instr(start, IR_OP_VARIANT_TAG, t_uint, &in);
    ir_instr_operand_value(in, outcome);
    ir_value_t *ok_tag = value_instr(start, IR_OP_CONST, t_uint, &in);
    ir_instr_operand_uint(in, th_arm_tag(S("ok")));
    ir_value_t *is_ok = binary(start, IR_OP_EQ, fx.t_bool, tag, ok_tag,
                               nullptr);
    branch = ir_instr_add(start, IR_OP_BRANCH);
    ir_instr_operand_value(branch, is_ok);
    ir_instr_operand_block(branch, good);
    ir_instr_operand_block(branch, bad);
    ir_value_t *value = value_instr(good, IR_OP_VARIANT_PAYLOAD, fx.t_int,
                                    &in);
    ir_instr_operand_value(in, outcome);
    ir_instr_operand_name(in, S("ok"));
    ret(good, value);
    ir_value_t *error = value_instr(bad, IR_OP_VARIANT_PAYLOAD, fx.t_int,
                                    &in);
    ir_instr_operand_value(in, outcome);
    ir_instr_operand_name(in, S("error"));
    ir_value_t *negated = value_instr(bad, IR_OP_NEG, fx.t_int, &in);
    ir_instr_operand_value(in, error);
    ret(bad, negated);
    *caller = g;
    return f;
}

static ir_func_t *
build_inout(ir_func_t **caller)
{
    th_param formal = {.mode = TH_INOUT, .type = fx.t_int};
    ir_func_t *f = ir_func_add(fx.module, S("bump_ref"),
        th_func(fx.types, fx.t_nil, &formal, 1, nullptr, nullptr, 0),
        IR_LINK_EXTERNAL);
    ir_param_add(f, S("x"), fx.t_ref_int);
    ir_block_t *entry = ir_block_add(f, S("entry"));
    ir_instr_t *in = nullptr;
    ir_value_t *value = value_instr(entry, IR_OP_LOAD, fx.t_int, &in);
    ir_instr_operand_value(in, f->params[0]);
    ir_value_t *bumped = binary(entry, IR_OP_ADD, fx.t_int, value,
                                constant(entry, fx.t_int, 1), "trap");
    ir_instr_t *store = ir_instr_add(entry, IR_OP_STORE);
    ir_instr_operand_value(store, f->params[0]);
    ir_instr_operand_value(store, bumped);
    ret(entry, nullptr);

    th_type *params[] = {fx.t_int};
    ir_func_t *g = function("bump_twice", fx.t_int, params, 1, TH_IN);
    ir_block_t *start = ir_block_add(g, S("entry"));
    ir_value_t *slot = value_instr(start, IR_OP_ALLOCA, fx.t_ref_int, &in);
    ir_instr_operand_type(in, fx.t_int);
    store = ir_instr_add(start, IR_OP_STORE);
    ir_instr_operand_value(store, slot);
    ir_instr_operand_value(store, g->params[0]);
    for (int i = 0; i < 2; i++) {
        ir_instr_t *call = ir_instr_add(start, IR_OP_CALL);
        ir_instr_operand_value(call, ir_func_reference(fx.module, f));
        ir_instr_operand_value(call, slot);
    }
    ir_value_t *result = value_instr(start, IR_OP_LOAD, fx.t_int, &in);
    ir_instr_operand_value(in, slot);
    ret(start, result);
    *caller = g;
    return f;
}

static ir_func_t *
build_optional(ir_func_t **caller)
{
    th_type *params[] = {fx.t_int, fx.t_int};
    ir_func_t *f = function("add_or_hundred", fx.t_int, params, 2, TH_IN);
    ir_func_set_parameter_optional(f, 1, true);
    ir_block_t *entry = ir_block_add(f, S("entry"));
    ir_instr_t *in = nullptr;
    ir_value_t *present = value_instr(entry, IR_OP_PARAM_PRESENT, fx.t_bool,
                                      &in);
    ir_instr_operand_value(in, f->params[1]);
    ir_value_t *hundred = constant(entry, fx.t_int, 100);
    ir_value_t *chosen = value_instr(entry, IR_OP_SELECT, fx.t_int, &in);
    ir_instr_operand_value(in, present);
    ir_instr_operand_value(in, f->params[1]);
    ir_instr_operand_value(in, hundred);
    ret(entry, binary(entry, IR_OP_ADD, fx.t_int, f->params[0], chosen,
                      "trap"));

    th_type *outer[] = {fx.t_int};
    ir_func_t *g = function("omit_second", fx.t_int, outer, 1, TH_IN);
    ir_block_t *start = ir_block_add(g, S("entry"));
    ir_value_t *with = value_instr(start, IR_OP_CALL, fx.t_int, &in);
    ir_instr_operand_value(in, ir_func_reference(fx.module, f));
    ir_instr_operand_value(in, g->params[0]);
    ir_instr_operand_value(in, g->params[0]);
    ir_value_t *without = value_instr(start, IR_OP_CALL, fx.t_int, &in);
    ir_instr_operand_value(in, ir_func_reference(fx.module, f));
    ir_instr_operand_value(in, g->params[0]);
    ir_instr_operand_missing(in);
    ir_value_t *scaled = binary(start, IR_OP_MUL, fx.t_int, with,
                                constant(start, fx.t_int, 1000), "trap");
    ret(start, binary(start, IR_OP_ADD, fx.t_int, scaled, without, "trap"));
    *caller = g;
    return f;
}

static ir_func_t *
build_array(void)
{
    th_type *params[] = {fx.t_int};
    ir_func_t *f = function("array_round_trip", fx.t_int, params, 1, TH_IN);
    ir_block_t *entry = ir_block_add(f, S("entry"));
    ir_instr_t *in = nullptr;
    ir_value_t *array = value_instr(entry, IR_OP_ARRAY_NEW, fx.t_array, &in);
    ir_instr_operand_value(in, f->params[0]);
    ir_instr_set_array_init(fx.ctx, in, IR_ARRAY_INIT_LANGUAGE_ZERO);
    ir_shape_t *shape = ir_shape_new(fx.ctx, fx.t_int, 1);
    ir_shape_set_storage(shape, 1, true);
    ir_shape_set_element_count(shape, (ir_shape_measure_t){
        .kind = IR_SHAPE_MEASURE_RUNTIME, .value = f->params[0]});
    ir_value_set_shape(array, shape);
    ir_value_t *slot = value_instr(entry, IR_OP_ALLOCA, fx.t_ref_array, &in);
    ir_instr_operand_type(in, fx.t_array);
    ir_instr_t *store = ir_instr_add(entry, IR_OP_STORE);
    ir_instr_operand_value(store, slot);
    ir_instr_operand_value(store, array);
    ir_value_t *last = constant(entry, fx.t_int, -1);
    ir_value_t *element = value_instr(entry, IR_OP_INDEX, fx.t_ref_int, &in);
    ir_instr_operand_value(in, slot);
    ir_instr_operand_value(in, last);
    ir_value_t *seven = constant(entry, fx.t_int, 7);
    store = ir_instr_add(entry, IR_OP_STORE);
    ir_instr_operand_value(store, element);
    ir_instr_operand_value(store, seven);
    ir_value_t *loaded = value_instr(entry, IR_OP_LOAD, fx.t_array, &in);
    ir_instr_operand_value(in, slot);
    ir_value_t *copy_slot = value_instr(entry, IR_OP_ALLOCA, fx.t_ref_array,
                                        &in);
    ir_instr_operand_type(in, fx.t_array);
    store = ir_instr_add(entry, IR_OP_STORE);
    ir_instr_operand_value(store, copy_slot);
    ir_instr_operand_value(store, loaded);
    ir_value_t *copied = value_instr(entry, IR_OP_INDEX, fx.t_ref_int, &in);
    ir_instr_operand_value(in, copy_slot);
    ir_instr_operand_value(in, last);
    ir_value_t *nine = constant(entry, fx.t_int, 9);
    store = ir_instr_add(entry, IR_OP_STORE);
    ir_instr_operand_value(store, copied);
    ir_instr_operand_value(store, nine);
    ir_value_t *read = value_instr(entry, IR_OP_SEQUENCE_GET, fx.t_int, &in);
    ir_instr_operand_value(in, loaded);
    ir_instr_operand_value(in, last);
    th_type *t_uint = th_name(fx.types, S("uint"));
    ir_value_t *length = value_instr(entry, IR_OP_SEQUENCE_LENGTH, t_uint,
                                     &in);
    ir_instr_operand_value(in, loaded);
    ir_value_t *wide = value_instr(entry, IR_OP_CAST, fx.t_int, &in);
    ir_instr_add_mod(in, S("trap"));
    ir_instr_operand_value(in, length);
    ir_value_t *scaled = binary(entry, IR_OP_MUL, fx.t_int, wide,
                                constant(entry, fx.t_int, 100), "trap");
    ret(entry, binary(entry, IR_OP_ADD, fx.t_int, scaled, read, "trap"));
    return f;
}

static ir_func_t *
build_escape_box(void)
{
    th_type *box = th_var_named(fx.types, S("b"));
    th_type *params[] = {th_ind(fx.types, 0, box)};
    publish(params[0], 64, 8, nullptr, 0);
    ir_func_t *f = function("escape_box", fx.t_nil, params, 1, TH_IN);
    ret(ir_block_add(f, S("entry")), nullptr);
    fx.escape_box = f;
    return f;
}

static ir_func_t *
build_box_fill(void)
{
    th_type *slot = th_ind(fx.types, 0, fx.t_point);
    publish(slot, 64, 8, nullptr, 0);
    th_type *params[] = {slot, slot};
    ir_func_t *f = function("fill", fx.t_nil, params, 2, TH_IN);
    ir_block_t *entry = ir_block_add(f, S("entry"));
    ir_instr_t *load = nullptr;
    ir_value_t *source = value_instr(entry, IR_OP_LOAD, fx.t_point, &load);
    ir_instr_operand_value(load, f->params[1]);
    ir_instr_t *store = ir_instr_add(entry, IR_OP_STORE);
    ir_instr_operand_value(store, f->params[0]);
    ir_instr_operand_value(store, source);
    ret(entry, nullptr);
    fx.box_fill = f;
    return f;
}

static ir_value_t *
member(ir_block_t *block, th_type *type, ir_value_t *record,
       const char *name)
{
    ir_instr_t *in = nullptr;
    ir_value_t *value = value_instr(block, IR_OP_EXTRACT, type, &in);
    ir_instr_operand_value(in, record);
    ir_instr_operand_name(in, core_string_from_cstr(name));
    return value;
}

static ir_func_t *
build_packed(void)
{
    th_type *u16 = th_name(fx.types, S("u16"));
    ir_layout_bit_run_t twelve = {.offset = 0, .width = 12};
    ir_final_layout_t narrow = {
        .intrinsic_bits = 16, .alignment_bytes = 2,
        .occupied = &twelve, .n_occupied = 1,
    };
    ir_layout_pin_size(fx.module, u16, 2);
    ir_layout_pin_align(fx.module, u16, 2);
    ir_layout_publish_final(fx.module, u16, S(TARGET), &narrow);
    th_member fields[] = {{S("lo"), u16}, {S("hi"), u16}, {S("tail"),
                                                           fx.t_u8}};
    th_type *flags = th_record(fx.types, fields, 3);
    ir_final_member_layout_t layout[] = {
        {.name = S("lo"), .type = u16, .ordinal = 0, .bit_offset = 0},
        {.name = S("hi"), .type = u16, .ordinal = 1, .bit_offset = 12},
        {.name = S("tail"), .type = fx.t_u8, .ordinal = 2,
         .bit_offset = 24},
    };
    publish(flags, 32, 2, layout, 3);
    th_type *params[] = {u16, u16, fx.t_u8};
    ir_func_t *f = function("packed_sum", u16, params, 3, TH_IN);
    ir_block_t *entry = ir_block_add(f, S("entry"));
    ir_instr_t *in = nullptr;
    ir_value_t *record = value_instr(entry, IR_OP_AGGREGATE, flags, &in);
    for (uint32_t i = 0; i < 3; i++) ir_instr_operand_value(in, f->params[i]);
    ir_value_t *x = member(entry, u16, record, "lo");
    ir_value_t *y = member(entry, u16, record, "hi");
    ir_value_t *updated = value_instr(entry, IR_OP_INSERT, flags, &in);
    ir_instr_operand_value(in, record);
    ir_instr_operand_name(in, S("lo"));
    ir_instr_operand_value(in, y);
    ir_value_t *z = member(entry, u16, updated, "lo");
    ir_value_t *w = member(entry, u16, updated, "hi");
    ir_value_t *tail = member(entry, fx.t_u8, updated, "tail");
    ir_value_t *wide = value_instr(entry, IR_OP_CAST, u16, &in);
    ir_instr_operand_value(in, tail);
    ir_value_t *sum = binary(entry, IR_OP_ADD, u16, x, y, "trap");
    sum = binary(entry, IR_OP_ADD, u16, sum, z, "trap");
    sum = binary(entry, IR_OP_ADD, u16, sum, w, "trap");
    ret(entry, binary(entry, IR_OP_ADD, u16, sum, wide, "trap"));
    return f;
}

static ir_func_t *
build_literal(void)
{
    th_type *params[] = {fx.t_int};
    ir_func_t *f = function("literal_get", fx.t_int, params, 1, TH_IN);
    ir_block_t *entry = ir_block_add(f, S("entry"));
    ir_value_t *items[] = {constant(entry, fx.t_int, 10),
                           constant(entry, fx.t_int, 20),
                           constant(entry, fx.t_int, 30)};
    ir_instr_t *in = nullptr;
    ir_value_t *array = value_instr(entry, IR_OP_AGGREGATE, fx.t_array, &in);
    for (uint32_t i = 0; i < 3; i++) ir_instr_operand_value(in, items[i]);
    ir_value_t *item = value_instr(entry, IR_OP_SEQUENCE_GET, fx.t_int, &in);
    ir_instr_operand_value(in, array);
    ir_instr_operand_value(in, f->params[0]);
    ret(entry, item);
    return f;
}

static ir_func_t *
variant_function(const char *name, th_type *shape, th_type *result,
                 const char *arm)
{
    th_type *params[] = {fx.t_int};
    ir_func_t *f = function(name, result, params, 1, TH_IN);
    ir_block_t *entry = ir_block_add(f, S("entry"));
    ir_instr_t *in = nullptr;
    ir_value_t *made = value_instr(entry, IR_OP_VARIANT_MAKE, shape, &in);
    ir_instr_operand_name(in, S("big"));
    ir_instr_operand_value(in, f->params[0]);
    ir_value_t *read = value_instr(entry, arm ? IR_OP_VARIANT_PAYLOAD
                                              : IR_OP_VARIANT_TAG,
                                   result, &in);
    ir_instr_operand_value(in, made);
    if (arm) ir_instr_operand_name(in, core_string_from_cstr(arm));
    ret(entry, read);
    return f;
}

static void
build_variants(ir_func_t **out)
{
    th_type *shape = th_variant(fx.types, S("Shape"), nullptr, 0);
    ir_final_member_layout_t arms[] = {
        {.name = S("small"), .type = fx.t_u8, .ordinal = 0, .bit_offset = 0},
        {.name = S("big"), .type = fx.t_int, .ordinal = 1, .bit_offset = 64},
    };
    ir_layout_bit_run_t occupied = {.offset = 0, .width = 192};
    ir_final_layout_t layout = {
        .intrinsic_bits = 192, .alignment_bytes = 8,
        .occupied = &occupied, .n_occupied = 1,
        .members = arms, .n_members = 2, .has_discriminant = true,
        .discriminant = {.unit_bit_offset = 128, .unit_width_bits = 8,
                         .value_width_bits = 8},
    };
    ir_layout_pin_size(fx.module, shape, 24);
    ir_layout_pin_align(fx.module, shape, 8);
    ir_layout_publish_final(fx.module, shape, S(TARGET), &layout);
    th_type *uint = th_name(fx.types, S("uint"));
    out[0] = variant_function("variant_payload", shape, fx.t_int, "big");
    out[1] = variant_function("variant_tag", shape, uint, nullptr);
    out[2] = variant_function("variant_wrong", shape, fx.t_u8, "small");
}

static ir_func_t *
build_indirect(ir_func_t *target)
{
    th_type *params[] = {fx.t_int};
    ir_func_t *f = function("indirect", fx.t_int, params, 1, TH_IN);
    ir_block_t *entry = ir_block_add(f, S("entry"));
    ir_instr_t *in = nullptr;
    ir_value_t *pointer = value_instr(entry, IR_OP_COPY, target->type, &in);
    ir_instr_operand_value(in, ir_func_reference(fx.module, target));
    ir_value_t *sum = value_instr(entry, IR_OP_CALL, fx.t_int, &in);
    ir_instr_operand_value(in, pointer);
    ir_instr_operand_value(in, f->params[0]);
    ir_instr_operand_value(in, f->params[0]);
    ir_instr_set_call_signature(in, target->type);
    ret(entry, sum);
    return f;
}

static ir_func_t *
build_generic(ir_func_t **callers)
{
    th_type *open = th_var_named(fx.types, S("a"));
    th_type *params[] = {open};
    ir_func_t *identity = function("identity", open, params, 1, TH_IN);
    ir_block_t *entry = ir_block_add(identity, S("entry"));
    ret(entry, identity->params[0]);

    th_type *ints[] = {fx.t_int};
    ir_func_t *g = function("boxed_int", fx.t_int, ints, 1, TH_IN);
    ir_block_t *start = ir_block_add(g, S("entry"));
    ir_instr_t *in = nullptr;
    ir_value_t *back = value_instr(start, IR_OP_CALL, fx.t_int, &in);
    ir_instr_operand_value(in, ir_func_reference(fx.module, identity));
    ir_instr_operand_value(in, g->params[0]);
    ir_instr_set_call_signature(in, func_type(fx.t_int,
        (const th_type *const *)ints, 1, TH_IN));
    ret(start, back);

    th_type *pair[] = {fx.t_int, fx.t_i32};
    ir_func_t *h = function("boxed_point", fx.t_int, pair, 2, TH_IN);
    start = ir_block_add(h, S("entry"));
    ir_value_t *point = value_instr(start, IR_OP_AGGREGATE, fx.t_point, &in);
    ir_instr_operand_value(in, h->params[0]);
    ir_instr_operand_value(in, h->params[1]);
    ir_value_t *returned = value_instr(start, IR_OP_CALL, fx.t_point, &in);
    ir_instr_operand_value(in, ir_func_reference(fx.module, identity));
    ir_instr_operand_value(in, point);
    th_type *points[] = {fx.t_point};
    ir_instr_set_call_signature(in, func_type(fx.t_point,
        (const th_type *const *)points, 1, TH_IN));
    ir_value_t *x = value_instr(start, IR_OP_EXTRACT, fx.t_int, &in);
    ir_instr_operand_value(in, returned);
    ir_instr_operand_name(in, S("x"));
    ir_value_t *y = value_instr(start, IR_OP_EXTRACT, fx.t_i32, &in);
    ir_instr_operand_value(in, returned);
    ir_instr_operand_name(in, S("y"));
    ir_value_t *wide = value_instr(start, IR_OP_CAST, fx.t_int, &in);
    ir_instr_operand_value(in, y);
    ret(start, binary(start, IR_OP_ADD, fx.t_int, x, wide, "trap"));
    callers[0] = g;
    callers[1] = h;
    return identity;
}

static bool
caught_failure(void (*call)(void *), void *argument)
{
    if (setjmp(failed_at)) return true;
    call(argument);
    return false;
}

typedef struct {
    int64_t (*fn)(int64_t, int64_t);
    int64_t a, b;
} pair_call_t;

static void
call_pair(void *argument)
{
    pair_call_t *c = argument;
    (void)c->fn(c->a, c->b);
}

static void
call_single(void *argument)
{
    pair_call_t *c = argument;
    ((void (*)(int64_t))(void *)c->fn)(c->a);
}

int
main(void)
{
    n00bb_register_builtin_types();
    fx.ctx = ir_ctx_new();
    fx.types = ir_ctx_types(fx.ctx);
    fx.module = ir_module_new(fx.ctx, S("mirtest"), n00bb_type_profile(),
                              S(TARGET));
    ir_file_add(fx.module, S("mir_test.n"));
    fx.t_int = th_name(fx.types, S("int"));
    fx.t_i32 = th_name(fx.types, S("i32"));
    fx.t_u8 = th_name(fx.types, S("u8"));
    fx.t_bool = th_name(fx.types, S("bool"));
    fx.t_f64 = th_name(fx.types, S("f64"));
    fx.t_nil = th_name(fx.types, S("nil"));
    fx.t_string = th_name(fx.types, S("string"));
    th_member members[] = {{S("x"), fx.t_int}, {S("y"), fx.t_i32}};
    fx.t_point = th_record(fx.types, members, 2);
    fx.t_u32 = th_name(fx.types, S("u32"));
    fx.t_ref_bool = th_ind(fx.types, 0, fx.t_bool);
    fx.t_ref_int = th_ind(fx.types, 0, fx.t_int);
    fx.t_array = th_array(fx.types, fx.t_int);
    fx.t_ref_array = th_ind(fx.types, 0, fx.t_array);
    th_arg option_arg = {.kind = TH_ARG_TYPE, .type = fx.t_int};
    fx.t_option = th_apply(fx.types, S("Option"), &option_arg, 1);
    publish(fx.t_int, 64, 8, nullptr, 0);
    publish(fx.t_i32, 32, 4, nullptr, 0);
    publish(fx.t_u8, 8, 1, nullptr, 0);
    publish(fx.t_bool, 8, 1, nullptr, 0);
    publish(fx.t_f64, 64, 8, nullptr, 0);
    publish(fx.t_string, 128, 8, nullptr, 0);
    ir_final_member_layout_t point_members[] = {
        {.name = S("x"), .type = fx.t_int, .ordinal = 0, .bit_offset = 0},
        {.name = S("y"), .type = fx.t_i32, .ordinal = 1, .bit_offset = 64},
    };
    publish(fx.t_point, 128, 8, point_members, 2);
    publish(fx.t_u32, 32, 4, nullptr, 0);
    publish(th_name(fx.types, S("uint")), 64, 8, nullptr, 0);
    publish(fx.t_ref_bool, 128, 8, nullptr, 0);
    publish(fx.t_ref_int, 64, 8, nullptr, 0);
    publish(fx.t_array, 128, 8, nullptr, 0);
    publish(fx.t_ref_array, 64, 8, nullptr, 0);
    {
        ir_layout_bit_run_t occupied = {.offset = 0, .width = 65};
        ir_final_layout_t layout = {
            .intrinsic_bits = 128, .alignment_bytes = 8,
            .occupied = &occupied, .n_occupied = 1,
            .has_discriminant = true,
            .discriminant = {.unit_bit_offset = 64, .unit_width_bits = 8,
                             .lsb = 0, .value_width_bits = 1},
        };
        ir_layout_pin_size(fx.module, fx.t_option, 16);
        ir_layout_pin_align(fx.module, fx.t_option, 8);
        if (!ir_layout_publish_final(fx.module, fx.t_option, S(TARGET),
                                     &layout)) {
            fprintf(stderr, "could not publish the option layout\n");
            return 1;
        }
    }
    fx.counter = ir_global_add(fx.module, S("counter"), fx.t_int);
    fx.tick = ir_global_add(fx.module, S("tick"), fx.t_int);
    ir_global_set_storage_duration(fx.ctx, fx.tick,
                                   IR_STORAGE_DURATION_THREAD);

    ir_func_t *add_int = build_binary("add_int", IR_OP_ADD, fx.t_int, "trap");
    ir_func_t *add_u8 = build_binary("add_u8", IR_OP_ADD, fx.t_u8, "trap");
    ir_func_t *wrap_u8 = build_binary("wrap_u8", IR_OP_ADD, fx.t_u8, "wrap");
    ir_func_t *div_int = build_binary("div_int", IR_OP_DIV, fx.t_int, "trap");
    ir_func_t *sub_i32 = build_binary("sub_i32", IR_OP_SUB, fx.t_i32, "trap");
    ir_func_t *sum_to = build_sum_to();
    ir_func_t *make = build_make_point();
    ir_func_t *value_sum = build_point_y_plus_x(make, TH_IN);
    ir_func_t *bump = build_counter("bump", fx.counter);
    ir_func_t *classify = build_classify();
    ir_func_t *average = build_average();
    ir_func_t *lengths = build_native_length();
    ir_func_t *flip = build_flip();
    ir_func_t *shl8 = build_binary("shl_u8", IR_OP_SHL, fx.t_u8, "trap");
    ir_func_t *option = build_option();
    ir_func_t *int_index = build_type_index();
    ir_func_t *fetch_add = build_fetch_add();
    ir_func_t *trap_value = build_trap_value();
    ir_func_t *half_caller = nullptr, *inout_caller = nullptr,
              *optional_caller = nullptr;
    ir_func_t *half = build_fallible(&half_caller);
    ir_func_t *bump_ref = build_inout(&inout_caller);
    ir_func_t *optional_add = build_optional(&optional_caller);
    ir_func_t *arrays = build_array();
    ir_func_t *escape_box = build_escape_box();
    ir_func_t *box_fill = build_box_fill();
    ir_func_t *packed = build_packed();
    ir_func_t *literal = build_literal();
    ir_func_t *tick = build_counter("tick_bump", fx.tick);
    ir_func_t *syscalls = build_syscalls();
    ir_func_t *variants[3] = {0};
    build_variants(variants);
    ir_func_t *indirect = build_indirect(add_int);
    ir_func_t *generic_callers[2] = {0};
    ir_func_t *identity = build_generic(generic_callers);
    ir_func_t *all[] = {add_int, add_u8, wrap_u8, div_int, sub_i32, sum_to,
                        make, value_sum, bump, classify, average, lengths,
                        flip, shl8, option, int_index, fetch_add,
                        trap_value, half, half_caller, bump_ref,
                        inout_caller, optional_add, optional_caller,
                        arrays, identity, generic_callers[0],
                        generic_callers[1], escape_box, box_fill,
                        packed, literal, tick, syscalls, variants[0],
                        variants[1], variants[2], indirect};
    size_t count = sizeof(all) / sizeof(all[0]);

    MIR_context_t ctx = MIR_init();
    n00bb_mir_hooks_t hooks = {.global = global_item,
                               .type_index = type_index,
                               .function_named = function_named,
                               .native = native,
                               .thread_offset = thread_offset};
    n00bb_mir_lower_t *lower = n00bb_mir_lower_new(ctx, &hooks);
    MIR_module_t module = MIR_new_module(ctx, "mirtest");
    fx.counter_item = MIR_new_bss(ctx, "counter", 8);
    MIR_item_t items[40] = {0};
    for (size_t i = 0; i < count; i++) {
        core_string_t reason = {0};
        items[i] = n00bb_mir_lower_function(lower, all[i], &reason);
        if (!items[i]) {
            fprintf(stderr, "could not lower %.*s: %.*s\n",
                    (int)all[i]->name.u8_bytes, all[i]->name.data,
                    (int)reason.u8_bytes, reason.data);
            failures++;
        }
    }
    MIR_finish_module(ctx);
    if (getenv("MIR_TEST_DUMP")) {
        MIR_output_item(ctx, stderr, items[6]);
        MIR_output_item(ctx, stderr, items[7]);
    }
    if (failures) return 1;
    MIR_load_module(ctx, module);
    MIR_gen_init(ctx);
    MIR_link(ctx, MIR_set_gen_interface, resolve);

    int64_t (*add)(int64_t, int64_t) = items[0]->addr;
    CHECK(add(40, 2) == 42);
    pair_call_t overflow = {add, INT64_MAX, 1};
    CHECK(caught_failure(call_pair, &overflow));
    CHECK(caught.kind == N00BB_FAILURE_OVERFLOW);
    CHECK(caught.operand_count == 2);
    CHECK(caught_values[0] == INT64_MAX && caught_values[1] == 0);
    CHECK(caught_values[2] == 1 && caught_values[3] == 0);
    CHECK(string_length(caught.text) == 1 && caught.text.short_value.bytes[0] == '+');
    CHECK(string_length(caught.detail) == 3);

    int64_t (*add8)(int64_t, int64_t) = items[1]->addr;
    CHECK(add8(200, 55) == 255);
    pair_call_t narrow = {add8, 200, 100};
    CHECK(caught_failure(call_pair, &narrow));
    int64_t (*wrap8)(int64_t, int64_t) = items[2]->addr;
    CHECK(wrap8(200, 100) == 44);

    int64_t (*divide)(int64_t, int64_t) = items[3]->addr;
    CHECK(divide(-7, 2) == -3);
    pair_call_t zero = {divide, 1, 0};
    CHECK(caught_failure(call_pair, &zero));
    CHECK(caught.kind == N00BB_FAILURE_DIVIDE_BY_ZERO);
    pair_call_t min = {divide, INT64_MIN, -1};
    CHECK(caught_failure(call_pair, &min));
    CHECK(caught.kind == N00BB_FAILURE_OVERFLOW);

    int64_t (*sub32)(int64_t, int64_t) = items[4]->addr;
    CHECK(sub32(-2147483647, 1) == INT32_MIN);
    pair_call_t under = {sub32, INT32_MIN, 1};
    CHECK(caught_failure(call_pair, &under));

    int64_t (*sum)(int64_t) = items[5]->addr;
    CHECK(sum(10) == 45 + 1000);
    CHECK(sum(11) == 55);

    int64_t (*point_sum)(int64_t, int64_t) = items[7]->addr;
    CHECK(point_sum(1, -7) == 1 + 100 - 7);

    int64_t (*bumped)(int64_t) = items[8]->addr;
    CHECK(bumped(5) == 5);
    CHECK(bumped(7) == 12);
    CHECK(*(int64_t *)fx.counter_item->addr == 12);

    int64_t (*classified)(int64_t) = items[9]->addr;
    CHECK(classified(1) == 10);
    CHECK(classified(-5) == 20);
    CHECK(classified(99) == 30);

    double (*mean)(int64_t, int64_t) = items[10]->addr;
    CHECK(mean(3, 4) == 3.5);

    int64_t (*measured)(void) = items[11]->addr;
    CHECK(measured() == 5 + 29);

    int64_t (*flipped)(int64_t) = items[12]->addr;
    CHECK(flipped(1) == 0);
    CHECK(flipped(0) == 1);

    int64_t (*shifted)(int64_t, int64_t) = items[13]->addr;
    CHECK(shifted(1, 7) == 128);
    pair_call_t lost = {shifted, 3, 7};
    CHECK(caught_failure(call_pair, &lost));
    CHECK(caught.kind == N00BB_FAILURE_OVERFLOW);
    pair_call_t wide = {shifted, 1, 8};
    CHECK(caught_failure(call_pair, &wide));
    CHECK(caught.kind == N00BB_FAILURE_SHIFT);
    CHECK(caught_values[0] == 8 && caught_values[2] == 8);

    int64_t (*optional)(int64_t, int64_t) = items[14]->addr;
    CHECK(optional(42, 1) == 42);
    CHECK(optional(42, 0) == -1 + 1000);

    int64_t (*indexed)(void) = items[15]->addr;
    CHECK(indexed() == 77);

    int64_t (*fetched)(int64_t) = items[16]->addr;
    int64_t before = *(int64_t *)fx.counter_item->addr;
    CHECK(fetched(3) == before);
    CHECK(*(int64_t *)fx.counter_item->addr == before + 3);

    pair_call_t trapped = {(int64_t (*)(int64_t, int64_t))items[17]->addr,
                           -9, 0};
    CHECK(caught_failure(call_single, &trapped));
    CHECK(caught.kind == N00BB_FAILURE_REQUIRE);
    CHECK(caught.operand_count == 1);
    CHECK(caught_values[0] == -9 && caught_values[1] == -1);

    int64_t (*halved)(int64_t) = items[19]->addr;
    CHECK(halved(10) == 5);
    CHECK(halved(7) == -7);

    int64_t (*bumped_twice)(int64_t) = items[21]->addr;
    CHECK(bumped_twice(40) == 42);

    int64_t (*omitted)(int64_t) = items[23]->addr;
    CHECK(omitted(5) == 10 * 1000 + 105);

    int64_t (*round_trip)(int64_t) = items[24]->addr;
    CHECK(round_trip(3) == 300 + 7);
    pair_call_t empty = {(int64_t (*)(int64_t, int64_t))items[24]->addr, 0,
                         0};
    CHECK(caught_failure(call_single, &empty));
    CHECK(caught.kind == N00BB_FAILURE_INDEX);

    int64_t (*boxed_int)(int64_t) = items[26]->addr;
    CHECK(boxed_int(-123456789) == -123456789);
    int64_t (*boxed_point)(int64_t, int64_t) = items[27]->addr;
    CHECK(boxed_point(40, 2) == 42);

    uint64_t (*packed_sum)(uint64_t, uint64_t, uint64_t) = items[30]->addr;
    CHECK(packed_sum(0x123, 0xABC, 0x55) == 0x123 + 3 * 0xABC + 0x55);

    n00b_jit_bridge.tls_size = 16;
    int64_t (*tick_bump)(int64_t) = items[32]->addr;
    tick_function = tick_bump;
    CHECK(tick_bump(5) == 5);
    CHECK(tick_bump(5) == 10);
    pthread_t other;
    int64_t elsewhere = 0;
    pthread_create(&other, nullptr, tick_thread, &elsewhere);
    pthread_join(other, nullptr);
    CHECK(elsewhere == 7);
    CHECK(tick_bump(1) == 11);

    int64_t (*raw_syscalls)(void) = items[33]->addr;
    CHECK(raw_syscalls() == (int64_t)getpid() * 1000 - EBADF);

    int64_t (*variant_payload)(int64_t) = items[34]->addr;
    CHECK(variant_payload(-77) == -77);
    uint64_t (*variant_tag)(int64_t) = items[35]->addr;
    CHECK(variant_tag(1) == th_arm_tag(S("big")));
    pair_call_t wrong = {(int64_t (*)(int64_t, int64_t))items[36]->addr, 1,
                         0};
    CHECK(caught_failure(call_single, &wrong));
    CHECK(caught.kind == N00BB_FAILURE_VARIANT);
    int64_t (*through_pointer)(int64_t) = items[37]->addr;
    CHECK(through_pointer(21) == 42);

    int64_t (*literal_get)(int64_t) = items[31]->addr;
    CHECK(literal_get(1) == 20);
    CHECK(literal_get(-1) == 30);

    MIR_gen_finish(ctx);
    n00bb_mir_lower_free(lower);
    MIR_finish(ctx);
    ir_ctx_free(fx.ctx);
    if (failures) {
        fprintf(stderr, "%d MIR lowering checks failed\n", failures);
        return 1;
    }
    puts("ok");
    return 0;
}
