#pragma once
#include "fs/file.h"
// Coverage for the fuzzer (M46a, make test-fuzz): a kernel built with -DKCOV notes every basic block that the thread which
// turned it on runs. /dev/kcov, root's to open: a write starts for the writing thread, a read stops and gives the blocks,
// uint32_t offsets into the kernel, in the order they ran. A write of more than a byte is the program about to run, as text:
// panic() prints it. Other kernels have no such device.
extern const struct file_ops kcov_ops;
const char *kcov_program(void);
