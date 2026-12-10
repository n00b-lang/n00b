#if defined(__linux__) && !defined(N00B_LIBC_FREE)

#define _GNU_SOURCE

#include <pthread.h>
#include <stdint.h>
#include <sys/auxv.h>

uintptr_t
n00b_linux_auxv(uintptr_t type)
{
    return (uintptr_t)getauxval((unsigned long)type);
}

uintptr_t
n00b_linux_stack_high(uintptr_t sp)
{
    (void)sp;
    pthread_attr_t attributes;
    void *low = nullptr;
    size_t size = 0;
    if (pthread_getattr_np(pthread_self(), &attributes)) return 0;
    int failed = pthread_attr_getstack(&attributes, &low, &size);
    pthread_attr_destroy(&attributes);
    return failed ? 0 : (uintptr_t)low + size;
}

#endif
