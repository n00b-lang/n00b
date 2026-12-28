#ifndef N00BB_WRAP_ARCHIVE_H
#define N00BB_WRAP_ARCHIVE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "lib/buffer.h"
#include "lib/string.h"
#include "th/typehash.h"

typedef enum {
    N00BB_WRAP_PRED_MAY_WRITE = 0,
    N00BB_WRAP_PRED_MAY_READ = 1,
    N00BB_WRAP_PRED_NOT = 2,
    N00BB_WRAP_PRED_AND = 3,
    N00BB_WRAP_PRED_OR = 4,
} n00bb_wrap_pred_op_t;

typedef struct n00bb_wrap_pred_t {
    uint8_t op;
    struct n00bb_wrap_pred_t *const *children;
    size_t child_count;
} n00bb_wrap_pred_t;

typedef struct {
    core_string_t method;
    core_string_t function_name;
    size_t forward_start;
    size_t forward_count;
    uint64_t optional_mask;
    uint64_t mode_bits;
    th_type *layer;
    uint32_t layer_index;
    bool record_inner;
    bool exact;
    bool deferred;
} n00bb_wrap_archive_template_t;

typedef struct {
    core_string_t target;
    core_string_t scope;
    const core_string_t *keywords;
    size_t keyword_count;
    const n00bb_wrap_pred_t *predicate;
    th_type *receiver;
    uint32_t receiver_index;
    const n00bb_wrap_archive_template_t *templates;
    size_t template_count;
    uint32_t ordinal;
    uint8_t attachment;
    bool has_target;
    bool has_predicate;
    bool has_body;
    bool proceeds;
} n00bb_wrap_archive_clause_t;

bool n00bb_wrap_archive_write(core_buffer_t *out,
    const n00bb_wrap_archive_clause_t *clauses, size_t clause_count);

typedef struct {
    n00bb_wrap_archive_clause_t *clauses;
    size_t clause_count;
} n00bb_wrap_archive_t;

typedef struct {
    core_string_t name;
    th_type *type;
    uint32_t type_index;
    bool private;
} n00bb_wrap_archive_field_t;

typedef struct {
    core_string_t name;
    n00bb_wrap_archive_field_t *fields;
    size_t field_count;
    n00bb_wrap_archive_clause_t *clauses;
    size_t clause_count;
} n00bb_wrap_archive_declaration_t;

typedef struct {
    n00bb_wrap_archive_declaration_t *declarations;
    size_t declaration_count;
} n00bb_wrap_archive_module_t;

bool n00bb_wrap_archive_module_supported(const uint8_t *data, size_t size);
bool n00bb_wrap_archive_module_write(th_ctx *types, core_buffer_t *out,
    const n00bb_wrap_archive_declaration_t *declarations, size_t count);
bool n00bb_wrap_archive_module_parse(th_ctx *types, const uint8_t *data,
    size_t size, n00bb_wrap_archive_module_t *out);
void n00bb_wrap_archive_module_free(n00bb_wrap_archive_module_t *archive);

bool n00bb_wrap_archive_parse(const uint8_t *data, size_t size,
                              n00bb_wrap_archive_t *out);
void n00bb_wrap_archive_free(n00bb_wrap_archive_t *archive);

#endif
