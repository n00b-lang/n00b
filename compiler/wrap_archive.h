#ifndef N00BB_WRAP_ARCHIVE_H
#define N00BB_WRAP_ARCHIVE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "lib/buffer.h"
#include "lib/string.h"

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
    core_string_t target;
    core_string_t scope;
    const core_string_t *keywords;
    size_t keyword_count;
    const n00bb_wrap_pred_t *predicate;
    uint32_t ordinal;
    uint8_t attachment;
    bool has_target;
    bool has_predicate;
    bool has_body;
} n00bb_wrap_archive_clause_t;

bool n00bb_wrap_archive_write(core_buffer_t *out,
    const n00bb_wrap_archive_clause_t *clauses, size_t clause_count);

typedef struct {
    n00bb_wrap_archive_clause_t *clauses;
    size_t clause_count;
} n00bb_wrap_archive_t;

bool n00bb_wrap_archive_parse(const uint8_t *data, size_t size,
                              n00bb_wrap_archive_t *out);
void n00bb_wrap_archive_free(n00bb_wrap_archive_t *archive);

#endif
