#pragma once
// lwIP's operating system types (lwip/sys.h): kernel objects behind pointers, made in sys_arch.c.
// NULL is "invalid".
struct sys_sem;
struct sys_mbox;
struct mutex;
struct thread;

typedef struct sys_sem *sys_sem_t;
typedef struct mutex *sys_mutex_t;
typedef struct sys_mbox *sys_mbox_t;
typedef struct thread *sys_thread_t;
typedef unsigned long sys_prot_t; // the interrupt flag to restore

#define SYS_MBOX_NULL NULL
#define SYS_SEM_NULL  NULL
