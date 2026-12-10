#pragma once

#include "lib/string.h"
#include "lib/target.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct n00bb_jit_image n00bb_jit_image_t;

n00bb_jit_image_t *n00bb_jit_image_load(core_target_object_format_t format,
                                        const uint8_t *object, size_t bytes,
                                        core_string_t *failure);
void n00bb_jit_image_free(void *image);
void *n00bb_jit_image_symbol(const n00bb_jit_image_t *image,
                             core_string_t name);
bool n00bb_jit_image_thread_symbol(const n00bb_jit_image_t *image,
                                   core_string_t name, uint64_t *offset);
const uint8_t *n00bb_jit_image_thread_template(const n00bb_jit_image_t *image,
                                               uint64_t *bytes);
const uint8_t *n00bb_jit_image_section(const n00bb_jit_image_t *image,
                                       core_string_t name, uint64_t *bytes);
