#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "core/syscall.h"

// Resource groups (M60a, SYS_GROUP): a tree of process sets with limits on memory, tasks, CPU time and disk throughput. A
// process starts in its parent's group; whatever it uses counts for its group and every group above. A group lives while a
// process, a file descriptor or a group below holds it. NULL is the system itself, which has no limits.
struct group;
struct file;

struct group *group_ref(struct group *g);
void group_put(struct group *g); // may sleep: not with a spinlock held
bool group_within(const struct group *g, const struct group *top); // g is top or below it

// memory, in pages. may: would n more fit; NULL if they would, else the group whose limit is in the way
struct group *group_memory_full(struct group *g, uint64_t n);
void group_memory(struct group *g, int64_t n); // counted, whatever the limit
void group_killed(struct group *g);            // one of its processes was ended for memory

bool group_task_new(struct group *g); // one more process or thread; false: a limit is reached and nothing was counted
void group_task_end(struct group *g);

void group_cpu(struct group *g, uint64_t ns);   // any context
void group_disk(struct group *g, uint64_t bytes);
uint64_t group_debt(struct group *g, uint64_t now); // ns until its CPU and disk limits let it go on; 0: now
// the scheduler's weights: which group has had least for its weight. groups_exist false: there is nothing to weigh
bool groups_exist(void);
uint64_t group_vtime(const struct group *g);

uint32_t group_address(struct group *g); // its own IPv4 address (network order), its nearest group's above, or 0: the system's

int64_t sys_group(uint64_t op, uint64_t a, uint64_t user, uint64_t sig);

// process.c
int64_t process_group_join(struct group *g);          // the calling process, while it has one thread
struct group *process_group_of(int64_t pid);          // a reference, or NULL
void process_group_kill(struct group *g, int sig);    // every process in it but the caller
bool process_group_oom(struct group *g);              // SIGKILL to its biggest process; true: that is the caller
