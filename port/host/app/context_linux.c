/* The contexts on Linux (context.h): the switch is the port's own code (context_x64.S); each
 * context runs on a stack the port allocates, in the game's memory when the runtime provides it.
 * The same registers Windows keeps across a call are kept here -- rbx, rbp, r12-r15, xmm6-xmm15,
 * MXCSR and the x87 control word -- except for the thread's stack bounds Windows switches with the
 * context (its TIB): Linux has no portable equivalent, and nothing on this side relies on them; a
 * context that overflows its stack hits the guard page below it instead. */
#include "context.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <unistd.h>

#if !defined(__x86_64__)
#error "context_linux.c: a switch for x86-64 (context_x64.S) only"
#endif

struct KhdaysContext {
    void *sp;             /* its stack pointer where it stopped (khdays_context_jump) */
    unsigned char *stack; /* its stack's lowest address; NULL: the thread's own stack */
    size_t size;
    void (*release)(void *stack, size_t size); /* how its stack is given back */
    void (*entry)(void *argument);
    void *argument;
};

void khdays_context_jump(void **save_sp, void *load_sp);
void khdays_context_trampoline(void);

/* The game's threads all switch on one host thread, so one "current" is enough. */
static KhdaysContext *current;

static void *(*allocate_stack)(size_t size);
static void (*release_stack)(void *stack, size_t size);

void khdays_context_stack_source(void *(*allocate)(size_t size), void (*release)(void *stack, size_t size))
{
    allocate_stack = allocate;
    release_stack = release;
}

/* One page rounded up to the next multiple of it. */
static size_t pages(size_t bytes)
{
    return (bytes + 0xfffu) & ~(size_t)0xfff;
}

/* A stack in the host's own memory, with a guard page below it to catch an overflow: one mapping,
 * its first page no access at all, the rest readable and writable. */
static void *host_stack(size_t size)
{
    size_t total = pages(size) + 0x1000;
    unsigned char *base = (unsigned char *)mmap(NULL, total, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (base == MAP_FAILED) {
        return NULL;
    }
    if (mprotect(base + 0x1000, total - 0x1000, PROT_READ | PROT_WRITE) != 0) {
        munmap(base, total);
        return NULL;
    }
    return base + 0x1000;
}

static void host_release(void *stack, size_t size)
{
    size_t total = pages(size) + 0x1000;
    munmap((unsigned char *)stack - 0x1000, total);
}

/* A context's stack size: what the process may ask of its main thread (its stack limit), as a
 * fiber's default is Windows's. */
static size_t stack_size(void)
{
    struct rlimit limit;
    size_t size = 8u * 1024u * 1024u; /* the usual soft limit, when there is no readable one */
    if (getrlimit(RLIMIT_STACK, &limit) == 0 && limit.rlim_cur != RLIM_INFINITY && limit.rlim_cur >= 65536) {
        size = (size_t)limit.rlim_cur;
    }
    return pages(size);
}

void khdays_context_started(KhdaysContext *context)
{
    context->entry(context->argument);
    /* an entry must never return (context.h): stop the process at once */
    fprintf(stderr, "khdays: a context's entry returned\n");
    abort();
}

KhdaysContext *khdays_context_init(void)
{
    KhdaysContext *context = (KhdaysContext *)calloc(1, sizeof(*context));
    if (context != NULL) {
        current = context;
    }
    return context;
}

KhdaysContext *khdays_context_current(void)
{
    return current;
}

KhdaysContext *khdays_context_create(void (*entry)(void *argument), void *argument)
{
    KhdaysContext *context = (KhdaysContext *)calloc(1, sizeof(*context));
    unsigned long long *frame;
    unsigned char *saved;
    if (context == NULL) {
        return NULL;
    }
    context->size = stack_size();
    context->stack = (unsigned char *)(allocate_stack ? allocate_stack(context->size) : host_stack(context->size));
    context->release = allocate_stack ? release_stack : host_release;
    if (context->stack == NULL) {
        free(context);
        return NULL;
    }
    context->entry = entry;
    context->argument = argument;
    /* Build the frame the first switch to it pops (context_x64.S): it returns into the trampoline,
     * which starts the context. From the top down: a slot so that the return leaves the stack at
     * the 16-byte alignment a call's own return does, then where it returns to, then the registers
     * khdays_context_jump pops (r15-r12, rbx carrying the context for the trampoline, rbp), then
     * the xmm6-xmm15 area with MXCSR and the x87 control word zeroed. */
    frame = (unsigned long long *)(context->stack + context->size);
    *--frame = 0; /* a slot above the first frame, for the alignment's sake */
    *--frame = (unsigned long long)khdays_context_trampoline;
    *--frame = 0;                           /* rbp */
    *--frame = (unsigned long long)context; /* rbx: the trampoline's argument */
    *--frame = 0;                           /* r12 */
    *--frame = 0;                           /* r13 */
    *--frame = 0;                           /* r14 */
    *--frame = 0;                           /* r15 */
    frame -= 168 / 8;                       /* xmm6-xmm15, MXCSR, the x87 control word */
    saved = (unsigned char *)frame;
    memset(saved, 0, 168);
    *(unsigned int *)(saved + 160) = 0x1f80;   /* MXCSR: every exception masked, round to nearest */
    *(unsigned short *)(saved + 164) = 0x027f; /* x87: masked, 53-bit precision */
    context->sp = frame;
    return context;
}

void khdays_context_switch(KhdaysContext *to)
{
    KhdaysContext *from = current;
    if (to == from) {
        return;
    }
    current = to;
    khdays_context_jump(&from->sp, to->sp);
}

void khdays_context_delete(KhdaysContext *context)
{
    if (context->stack != NULL) {
        context->release(context->stack, context->size);
    }
    free(context);
}