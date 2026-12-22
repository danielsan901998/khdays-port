/* The fault chain (faults.h): one signal handler per fatal signal on the platforms without Windows'
 * vectored exception handlers. A handler that takes a fault lets execution go again from the
 * instruction; when nothing takes it, the default disposition ends the process -- after a last word to
 * stderr, so a crash with no report at all still says where. */
#define _GNU_SOURCE /* process_vm_readv (khdays_fault_read) */
#include "faults.h"

#if !defined(_WIN32)

#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/ucontext.h> /* the faulting instruction's registers */
#include <sys/uio.h>
#include <unistd.h>

#define KHDAYS_FAULT_MAX 8
static khdays_fault_handler handlers[KHDAYS_FAULT_MAX];
static int handler_count;

int khdays_fault_read(const void *src, void *dst, size_t size)
{
    /* the kernel reads for us: an unmapped page comes back as an error, not a fault of ours */
    struct iovec local = {.iov_base = dst, .iov_len = size};
    const struct iovec remote = {.iov_base = (void *)src, .iov_len = size};
    return process_vm_readv(getpid(), &local, 1, &remote, 1, 0) == (ssize_t)size;
}

static void on_signal(int sig, siginfo_t *info, void *ucontext)
{
    const ucontext_t *const uc = (const ucontext_t *)ucontext;
    KhdaysFault fault;
    fault.address = info->si_addr;
    fault.sig = sig;
    fault.ucontext = uc;
#if defined(__x86_64__)
    fault.pc = (uintptr_t)uc->uc_mcontext.gregs[REG_RIP];
#else
    fault.pc = 0;
#endif
    for (int i = 0; i < handler_count; ++i) {
        if (handlers[i](&fault)) {
            return; /* taken: the instruction goes again, and succeeds or ends us as the handler left it */
        }
    }
    /* nothing took it: the kernel's own disposition does now, on the instruction going again */
    fprintf(stderr, "khdays-native: signal %d at %p (pc %p)\n", sig, fault.address, (const void *)fault.pc);
    fflush(stderr);
    signal(sig, SIG_DFL);
}

void khdays_fault_add(khdays_fault_handler handler)
{
    static const int signals[] = {SIGSEGV, SIGBUS, SIGILL, SIGFPE};
    if (handler_count == KHDAYS_FAULT_MAX || handler == NULL) {
        return;
    }
    handlers[handler_count++] = handler;
    if (handler_count != 1) {
        return; /* the first one installs */
    }
    /* A crash on an exhausted stack must still be able to report: the handler runs on its own stack
     * (SIGSTKSZ is not a constant in newer glibc, so size it here). */
    static char alt_stack[65536];
    const stack_t alt = {.ss_sp = alt_stack, .ss_size = sizeof(alt_stack), .ss_flags = 0};
    sigaltstack(&alt, NULL);
    struct sigaction action;
    memset(&action, 0, sizeof(action));
    action.sa_sigaction = on_signal;
    action.sa_flags = SA_SIGINFO | SA_NODEFER | SA_ONSTACK; /* a fault inside a report is still reported */
    sigemptyset(&action.sa_mask);
    for (size_t i = 0; i < sizeof(signals) / sizeof(signals[0]); ++i) {
        sigaction(signals[i], &action, NULL);
    }
}

#endif /* !_WIN32 */