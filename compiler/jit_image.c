#include "jit_image.h"

#include "lib/alloc.h"
#include "lib/object_section.h"

#include <stdlib.h>
#include <string.h>

enum {
    ELF_SECTION_ALLOC = 0x2,
    ELF_SECTION_TLS = 0x400,
    ELF_SYMTAB = 2,
    ELF_ABS64_AARCH64 = 257,
    ELF_ABS64_X86_64 = 1,
};

typedef struct {
    uint32_t native_index;
    core_string_t name;
    uint8_t *base;
    uint64_t size;
    bool thread;
    uint64_t thread_offset;
    core_object_section_t source;
} image_section_t;

typedef struct {
    core_string_t name;
    uint32_t section;
    uint64_t offset;
} image_symbol_t;

struct n00bb_jit_image {
    image_section_t *sections;
    size_t section_count;
    image_symbol_t *symbols;
    size_t symbol_count;
    uint8_t *thread;
    uint64_t thread_bytes;
};

static uint64_t
load_u64(const uint8_t *at)
{
    uint64_t value;
    memcpy(&value, at, sizeof value);
    return value;
}

static uint16_t
load_u16(const uint8_t *at)
{
    uint16_t value;
    memcpy(&value, at, sizeof value);
    return value;
}

static uint64_t
symbol_count(const uint8_t *object, size_t bytes)
{
    if (bytes < 64) return 0;
    uint64_t headers = load_u64(object + 0x28);
    uint16_t width = load_u16(object + 0x3a);
    uint16_t count = load_u16(object + 0x3c);
    for (uint16_t i = 0; i < count; i++) {
        const uint8_t *header = object + headers + (uint64_t)i * width;
        if (headers + (uint64_t)(i + 1) * width > bytes) return 0;
        uint32_t type;
        memcpy(&type, header + 4, sizeof type);
        uint64_t size = load_u64(header + 32);
        uint64_t entry = load_u64(header + 56);
        if (type == ELF_SYMTAB && entry) return size / entry;
    }
    return 0;
}

static image_section_t *
section_at_index(const n00bb_jit_image_t *image, uint32_t native_index)
{
    for (size_t i = 0; i < image->section_count; i++)
        if (image->sections[i].native_index == native_index)
            return &image->sections[i];
    return nullptr;
}

static bool
fail(core_string_t *failure, const char *text)
{
    if (failure) *failure = core_string_borrow(text, strlen(text));
    return false;
}

static bool
copy_sections(n00bb_jit_image_t *image, core_target_object_format_t format,
              const uint8_t *object, size_t bytes, core_string_t *failure)
{
    uint32_t count = 0;
    if (!core_object_section_count(object, bytes, format, &count))
        return fail(failure, "the ABI object has no section table");
    image->sections = core_alloc_array(image_section_t, count ? count : 1);
    for (uint32_t i = 1; i < count; i++) {
        core_object_section_t section;
        if (!core_object_section_at(object, bytes, format, i, &section)
            || !(section.flags & ELF_SECTION_ALLOC)) continue;
        image_section_t *out = &image->sections[image->section_count++];
        uint64_t align = section.alignment > 8 ? section.alignment : 8;
        *out = (image_section_t){
            .native_index = i, .size = section.size, .source = section,
            .name = core_string_borrow((const char *)section.name,
                                       section.name_length),
            .thread = (section.flags & ELF_SECTION_TLS) != 0,
        };
        if (out->thread) {
            out->thread_offset = (image->thread_bytes + align - 1) / align
                * align;
            image->thread_bytes = out->thread_offset + section.size;
            continue;
        }
        size_t rounded = (section.size + align - 1) / align * align;
        out->base = aligned_alloc(align, rounded ? rounded : align);
        if (!out->base) return fail(failure, "out of memory");
        memset(out->base, 0, rounded ? rounded : align);
        memcpy(out->base, section.bytes, section.size);
    }
    image->thread = calloc(1, image->thread_bytes ? image->thread_bytes : 1);
    for (size_t i = 0; i < image->section_count; i++) {
        image_section_t *section = &image->sections[i];
        if (!section->thread) continue;
        section->base = image->thread + section->thread_offset;
        memcpy(section->base, section->source.bytes, section->size);
    }
    return true;
}

static void
read_symbols(n00bb_jit_image_t *image, core_target_object_format_t format,
             const uint8_t *object, size_t bytes)
{
    const core_object_section_t *table = nullptr;
    for (size_t i = 0; i < image->section_count && !table; i++)
        if (image->sections[i].source.relocations)
            table = &image->sections[i].source;
    if (!table) return;
    uint64_t count = symbol_count(object, bytes);
    image->symbols = core_alloc_array(image_symbol_t, count ? count : 1);
    for (uint64_t i = 1; i < count; i++) {
        core_object_symbol_t symbol;
        if (!core_object_symbol_at(object, bytes, format, table, (uint32_t)i,
                                   &symbol)
            || !symbol.native_section_index || !symbol.name.length)
            continue;
        image->symbols[image->symbol_count++] = (image_symbol_t){
            .name = core_string_borrow((const char *)symbol.name.bytes,
                                       symbol.name.length),
            .section = symbol.native_section_index,
            .offset = symbol.section_offset,
        };
    }
    for (size_t i = 0; i < image->symbol_count; i++)
        image->symbols[i].name = core_string_dup(image->symbols[i].name);
}

static bool
relocate(n00bb_jit_image_t *image, core_target_object_format_t format,
         const uint8_t *object, size_t bytes, core_string_t *failure)
{
    for (size_t i = 0; i < image->section_count; i++) {
        image_section_t *section = &image->sections[i];
        for (uint32_t r = 0; r < section->source.relocation_count; r++) {
            core_object_relocation_t relocation;
            uint32_t target_index = 0;
            uint64_t offset = 0;
            if (!core_object_relocation_at(&section->source, format, r,
                                           &relocation)
                || !core_object_relocation_target(object, bytes, format,
                       &section->source, &relocation, &target_index,
                       &offset))
                return fail(failure, "an ABI relocation is unreadable");
            if (relocation.type != ELF_ABS64_AARCH64
                && relocation.type != ELF_ABS64_X86_64)
                return fail(failure, "an ABI relocation is not absolute");
            image_section_t *target = section_at_index(image, target_index);
            if (!target || target->thread
                || relocation.section_offset + 8 > section->size
                || offset > target->size)
                return fail(failure, "an ABI relocation has no target");
            uint64_t value = (uint64_t)(uintptr_t)target->base + offset;
            memcpy(section->base + relocation.section_offset, &value,
                   sizeof value);
        }
    }
    return true;
}

n00bb_jit_image_t *
n00bb_jit_image_load(core_target_object_format_t format,
                     const uint8_t *object, size_t bytes,
                     core_string_t *failure)
{
    if (format != CORE_TARGET_OBJECT_ELF) {
        fail(failure, "the JIT loads only ELF ABI objects");
        return nullptr;
    }
    n00bb_jit_image_t *image = core_alloc(n00bb_jit_image_t);
    if (copy_sections(image, format, object, bytes, failure)) {
        read_symbols(image, format, object, bytes);
        if (relocate(image, format, object, bytes, failure)) return image;
    }
    n00bb_jit_image_free(image);
    return nullptr;
}

void
n00bb_jit_image_free(void *opaque)
{
    n00bb_jit_image_t *image = opaque;
    if (!image) return;
    for (size_t i = 0; i < image->section_count; i++)
        if (!image->sections[i].thread) free(image->sections[i].base);
    for (size_t i = 0; i < image->symbol_count; i++)
        core_free(image->symbols[i].name.data);
    core_free(image->sections);
    core_free(image->symbols);
    free(image->thread);
    core_free(image);
}

static const image_symbol_t *
symbol_named(const n00bb_jit_image_t *image, core_string_t name)
{
    for (size_t i = 0; i < image->symbol_count; i++)
        if (core_string_eq(image->symbols[i].name, name))
            return &image->symbols[i];
    return nullptr;
}

void *
n00bb_jit_image_symbol(const n00bb_jit_image_t *image, core_string_t name)
{
    const image_symbol_t *symbol = symbol_named(image, name);
    image_section_t *section = symbol
        ? section_at_index(image, symbol->section) : nullptr;
    return section && !section->thread ? section->base + symbol->offset
                                       : nullptr;
}

bool
n00bb_jit_image_thread_symbol(const n00bb_jit_image_t *image,
                              core_string_t name, uint64_t *offset)
{
    const image_symbol_t *symbol = symbol_named(image, name);
    image_section_t *section = symbol
        ? section_at_index(image, symbol->section) : nullptr;
    if (!section || !section->thread) return false;
    *offset = section->thread_offset + symbol->offset;
    return true;
}

const uint8_t *
n00bb_jit_image_thread_template(const n00bb_jit_image_t *image,
                                uint64_t *bytes)
{
    *bytes = image->thread_bytes;
    return image->thread;
}

const uint8_t *
n00bb_jit_image_section(const n00bb_jit_image_t *image, core_string_t name,
                        uint64_t *bytes)
{
    for (size_t i = 0; i < image->section_count; i++)
        if (core_string_eq(image->sections[i].name, name)) {
            *bytes = image->sections[i].size;
            return image->sections[i].base;
        }
    *bytes = 0;
    return nullptr;
}
