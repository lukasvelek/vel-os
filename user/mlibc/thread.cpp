// Threads (M26b): what pthread_create and pthread_exit need from the kernel. In libc only, not
// ld.so: the clone stub (thread.S) calls back into libc.
#include <string.h>
#include <errno.h>
#include <sys/mman.h>
#include <bits/ensure.h>
#include <mlibc/all-sysdeps.hpp>
#include <mlibc/tcb.hpp>
#include <mlibc/thread.hpp>
#include <mlibc/threads.hpp>

#define VELOS_LIBC
#include <velos/syscall.h>
#include "syscall.hpp"

extern "C" long __velos_clone(void *stack, void *tls); // thread.S

namespace {

constexpr size_t default_stack = 2 * 1024 * 1024; // demand-zero: only what a thread touches uses memory


} // namespace

namespace mlibc {

int Sysdeps<PrepareStack>::operator()(void **stack, void *entry, void *arg, void *tcb,
		size_t *stack_size, size_t *guard_size, void **stack_base) {
	*stack_size = *stack_size ? *stack_size : default_stack;
	if (*stack == nullptr) {
		// M46a: a page no one may touch below the stack, so an overflow faults instead of running into other memory
		*guard_size = (*guard_size + 4095) & ~(size_t)4095;
		if (*guard_size == 0)
			*guard_size = 4096;
		char *map = (char *)mmap(nullptr, *guard_size + *stack_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (map == MAP_FAILED)
			return errno;
		if (mprotect(map, *guard_size, PROT_NONE) < 0) {
			int e = errno;
			munmap(map, *guard_size + *stack_size);
			return e;
		}
		*stack_base = map + *guard_size;
	} else { // the caller's own stack: its guard is its business
		*guard_size = 0;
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
	syscall6(SYS_THREAD_EXIT);
	__builtin_unreachable();
}

// shortcut: a thread knows only its own name (another's: ENOENT), and the kernel none; keep it in the kernel when a tool shows threads
static thread_local char thread_name[16];

int Sysdeps<ThreadSetname>::operator()(void *thread, const char *name) {
	if (strlen(name) > 15)
		return ERANGE;
	if (thread == mlibc::get_current_tcb())
		strcpy(thread_name, name);
	return 0;
}

int Sysdeps<ThreadGetname>::operator()(void *thread, char *name, size_t size) {
	if (thread != mlibc::get_current_tcb())
		return ENOENT;
	if (strlen(thread_name) >= size)
		return ERANGE;
	strcpy(name, thread_name);
	return 0;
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
