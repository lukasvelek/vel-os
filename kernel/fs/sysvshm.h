#pragma once
#include <stdint.h>
#include "core/syscall.h"

// System V shared memory (M45b): the system calls SYS_SHMGET, SYS_SHMAT, SYS_SHMDT, SYS_SHMCTL.
int64_t sysvshm_get(int64_t key, uint64_t size, uint64_t flags);    // -> segment id
int64_t sysvshm_at(int64_t id, uint64_t addr, uint64_t flags);      // -> the address it is mapped at
int64_t sysvshm_dt(uint64_t addr);
int64_t sysvshm_ctl(int64_t id, int64_t cmd, struct sys_shmid_ds *ds); // ds: a kernel copy (IPC_STAT fills it)
