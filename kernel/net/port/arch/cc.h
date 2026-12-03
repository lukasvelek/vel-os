#pragma once
// lwIP's compiler and platform definitions for VEL OS (the list is in lwip/arch.h).
#include <stdint.h>
#include "core/kprintf.h"

#define LWIP_NO_INTTYPES_H 1 // freestanding: no <inttypes.h> or <ctype.h>
#define LWIP_NO_CTYPE_H    1
#define X8_F  "02x"
#define U16_F "u"
#define S16_F "d"
#define X16_F "x"
#define U32_F "u"
#define S32_F "d"
#define X32_F "x"
#define SZT_F "lu"

#define LWIP_PLATFORM_DIAG(x)   do { kprintf x; } while (0)
#define LWIP_PLATFORM_ASSERT(x) panic("lwip: %s (%s:%d)", x, __FILE__, __LINE__)

uint32_t lwip_port_rand(void); // sys_arch.c
#define LWIP_RAND() lwip_port_rand()

// lwIP's sockets report errors in errno, so every thread gets its own
int *thread_errno(void);
#define errno (*thread_errno())
