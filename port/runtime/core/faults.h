/* The port's fault chain on the platforms without Windows' vectored exception handlers: one signal
 * handler per fatal signal, calling the registered handlers in registration order until one takes a
 * fault. memory.c commits the heaps' granules through it (a first access to reserved memory faults),
 * io_guard.c stops the game at DS addresses the rewrite missed, and diag.c reports what nothing took.
 * Windows keeps its own VEHs and never calls into this (PLAN.md). */
#ifndef KHDAYS_FAULTS_H
#define KHDAYS_FAULTS_H

#include <stdint.h>
#include <stddef.h>

#if !defined(_WIN32)

/* A fault the chain was called for: where it was, what made it, and the signal's context (the
 * registers, as a ucontext_t -- diag.c reads them for its report). */
typedef struct {
    void *address;         /* the address the access was to */
    uintptr_t pc;          /* the instruction that made it */
    int sig;               /* the signal (SIGSEGV and friends) */
    const void *ucontext;  /* the signal's ucontext_t */
} KhdaysFault;

/* A handler: 1 when it has taken the fault -- execution goes again from the instruction, onto memory
 * it committed if it could commit it, or to the process' end if the handler restored the signal's
 * default disposition (diag.c's reporter does that after printing); 0 to pass the fault on. */
typedef int (*khdays_fault_handler)(const KhdaysFault *fault);

/* Adds a handler to the chain; the first one installs the signal handlers. Registration order is call
 * order: memory.c's commit runs before io_guard's check, which runs before diag.c's report. */
void khdays_fault_add(khdays_fault_handler handler);

/* Reads `size` bytes at `address` through the kernel (process_vm_readv on ourselves): it returns an
 * error instead of faulting us, so a stack walk in a signal handler can probe with it. 1 when read. */
int khdays_fault_read(const void *src, void *dst, size_t size);

#endif /* !_WIN32 */

#endif