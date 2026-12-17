#include <stdbool.h>
#include <stdint.h>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#define n00b_null_device "NUL"
#define n00b_open _open
#define n00b_dup _dup
#define n00b_dup2 _dup2
#else
#include <fcntl.h>
#include <unistd.h>
#define n00b_null_device "/dev/null"
#if defined(__linux__) && defined(N00B_LIBC_FREE)
#include "linux_start.h"
#define n00b_open n00b_linux_open
#define n00b_dup n00b_linux_dup
#define n00b_dup2 n00b_linux_dup2
#else
#define n00b_open open
#define n00b_dup dup
#define n00b_dup2 dup2
#endif
#endif

bool n00b_comptime;
void (*n00b_comptime_exit)(int64_t code);

static _Thread_local bool explicit_output;
static int saved_stdout = -1;
static int saved_stderr = -1;
static int null_output = -1;

void
n00b_comptime_divert_output(void)
{
    if (saved_stderr != -1) return;
    saved_stdout = n00b_dup(1);
    saved_stderr = n00b_dup(2);
    null_output = n00b_open(n00b_null_device, O_WRONLY, 0);
    if (saved_stdout == -1 || saved_stderr == -1 || null_output == -1) return;
    n00b_dup2(null_output, 1);
    n00b_dup2(null_output, 2);
}

uint8_t
n00b_comptime_output_intent(uint8_t enabled)
{
    uint8_t previous = explicit_output;
    explicit_output = enabled != 0;
    if (null_output != -1) {
        n00b_dup2(enabled ? saved_stdout : null_output, 1);
        n00b_dup2(enabled ? saved_stderr : null_output, 2);
    }
    return previous;
}

bool
n00b_comptime_output_suppressed(int32_t fd)
{
    return n00b_comptime && !explicit_output && (fd == 1 || fd == 2);
}

int32_t
n00b_comptime_diagnostic_fd(int32_t fd)
{
    if (!n00b_comptime || (fd != 1 && fd != 2)) return fd;
    int saved = fd == 1 ? saved_stdout : saved_stderr;
    return saved == -1 ? fd : saved;
}
