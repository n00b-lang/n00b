#include <stdbool.h>
#include <stdint.h>

bool n00b_comptime;
void (*n00b_comptime_exit)(int64_t code);

static _Thread_local bool explicit_output;

uint8_t
n00b_comptime_output_intent(uint8_t enabled)
{
    uint8_t previous = explicit_output;
    explicit_output = enabled != 0;
    return previous;
}

bool
n00b_comptime_output_suppressed(int32_t fd)
{
    return n00b_comptime && !explicit_output && (fd == 1 || fd == 2);
}
