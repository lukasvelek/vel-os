
// VEL OS
#include <stdio.h>
#include <string.h>

#include "UnsupportedMachine.h"

unsigned long long velos_cpu[65][2]; // busy and idle, 1/100 s: [0] all of them, then each cpu
unsigned long long velos_cpu_before[65][2];

void Machine_scan(Machine* super) {
   char line[256];
   FILE* f = fopen("/proc/stat", "r");
   unsigned int cpus = 0;
   memcpy(velos_cpu_before, velos_cpu, sizeof(velos_cpu));
   while (f && fgets(line, sizeof(line), f)) {
      unsigned int n = 0;
      unsigned long long busy, idle;
      if (sscanf(line, "cpu  %llu 0 0 %llu", &busy, &idle) != 2) {
         if (sscanf(line, "cpu%u %llu 0 0 %llu", &n, &busy, &idle) != 3 || n >= 64)
            continue;
         n++;
         cpus++;
      }
      velos_cpu[n][0] = busy;
      velos_cpu[n][1] = idle;
   }
   if (f)
      fclose(f);
   super->existingCPUs = super->activeCPUs = cpus ? cpus : 1;

   unsigned long long total = 0, available = 0, stotal = 0, sfree = 0;
   f = fopen("/proc/meminfo", "r");
   while (f && fgets(line, sizeof(line), f)) {
      sscanf(line, "MemTotal: %llu", &total);
      sscanf(line, "MemAvailable: %llu", &available);
      sscanf(line, "SwapTotal: %llu", &stotal);
      sscanf(line, "SwapFree: %llu", &sfree);
   }
   if (f)
      fclose(f);
   super->totalMem = total;
   super->availableMem = available;
   super->usedMem = total - available;
   super->totalSwap = stotal;
   super->usedSwap = stotal - sfree;
}

Machine* Machine_new(UsersTable* usersTable, uid_t userId) {
   Machine* m = old_Machine_new(usersTable, userId);
   Machine_scan(m); // the meters are made for as many cpus as are known then
   return m;
}
