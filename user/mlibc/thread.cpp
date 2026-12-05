// Threads (M26b): what pthread_create and pthread_exit need from the kernel. In libc only, not
// ld.so: the clone stub (thread.S) calls back into libc.
#include <errno.h>
#include <sys/mman.h>
#include <bits/ensure.h>
#include <mlibc/all-sysdeps.hpp>
#include <mlibc/tcb.hpp>
#include <mlibc/threads.hpp>

#define VELOS_LIBC
#include <velos/syscall.h>

extern "C" long __velos_clone(void *stack, void *tls); // thread.S

namespace {

constexpr size_t default_stack = 2 * 1024 * 1024; // demand-zero: only what a thread touches uses memory

long sc0(long n) {
	long ret;
	asm volatile("syscall" : "=a"(ret) : "a"(n) : "rcx", "r11", "memory");
	return ret;
}

} // namespace

namespace mlibc {

int Sysdeps<PrepareStack>::operator()(void **stack, void *entry, void *arg, void *tcb,
		size_t *stack_size, size_t *guard_size, void **stack_base) {
	// shortcut: no guard page below a thread's stack; mprotect one when a program overflows one
	*guard_size = 0;
	*stack_size = *stack_size ? *stack_size : default_stack;
	if (*stack == nullptr) {
		*stack_base = mmap(nullptr, *stack_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (*stack_base == MAP_FAILED)
			return errno;
	} else {
		*stack_base = *stack;
	}

	// what thread.S pops, from the top of the (16-byte aligned) stack down
	void **sp = (void **)(((uintptr_t)*stack_base + *stack_size) & ~(uintptr_t)15);
	*--sp = nullptr;
	*--sp = arg;
	*--sp = tcb;
	*--sp = entry;
	*stack = sp;
	return 0;
}

int Sysdeps<Clone>::operator()(void *tcb, pid_t *tid_out, void *stack) {
	long r = __velos_clone(stack, tcb);
	if (r < 0)
		return (int)-r;
	*tid_out = (pid_t)r;
	return 0;
}

void Sysdeps<ThreadExit>::operator()() {
	sc0(SYS_THREAD_EXIT);
	__builtin_unreachable();
}

} // namespace mlibc

extern "C" void __mlibc_thread_trampoline(void *(*fn)(void *), Tcb *tcb, void *arg) {
	if (mlibc::sysdep<TcbSet>(tcb))
		__ensure(!"failed to set the tcb of a new thread");
	// pthread_create stores our tid once clone has returned it
	while (__atomic_load_n(&tcb->tid, __ATOMIC_RELAXED) == 0)
		mlibc::sysdep<FutexWait>(&tcb->tid, 0, nullptr);
	__atomic_fetch_or(&tcb->cancelBits, tcbCancelEnableBit, __ATOMIC_RELAXED);
	tcb->invokeThreadFunc(reinterpret_cast<void *>(fn), arg);
	mlibc::thread_exit(tcb->returnValue);
}
