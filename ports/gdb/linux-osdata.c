/* gdb's "info os" (tables of processes, sockets, semaphores from Linux's /proc): left out on VEL OS.  */
#include "gdbsupport/common-defs.h"
#include "nat/linux-osdata.h"

int linux_common_core_of_thread (ptid_t ptid) { return -1; }

LONGEST
linux_common_xfer_osdata (const char *annex, gdb_byte *readbuf, ULONGEST offset, ULONGEST len)
{
  return 0;
}
