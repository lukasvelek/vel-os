
// VEL OS
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>

extern unsigned long long velos_cpu[65][2], velos_cpu_before[65][2]; // UnsupportedMachine.c

int Platform_getUptime(void) {
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (int)ts.tv_sec;
}

double Platform_setCPUValues(Meter* this, unsigned int cpu) {
   unsigned long long busy = 0, idle = 0;
   if (cpu < 65) {
      busy = velos_cpu[cpu][0] - velos_cpu_before[cpu][0];
      idle = velos_cpu[cpu][1] - velos_cpu_before[cpu][1];
   }
   double* v = this->values;
   v[CPU_METER_NICE] = 0;
   v[CPU_METER_NORMAL] = busy + idle ? 100.0 * (double)busy / (double)(busy + idle) : 0;
   v[CPU_METER_FREQUENCY] = NAN;
   v[CPU_METER_TEMPERATURE] = NAN;
   this->curItems = 2;
   return v[CPU_METER_NORMAL];
}

void Platform_setMemoryValues(Meter* this) {
   this->total = (double)this->host->totalMem;
   this->values[MEMORY_METER_USED] = (double)this->host->usedMem;
   this->values[MEMORY_METER_AVAILABLE] = (double)this->host->availableMem;
}

void Platform_setSwapValues(Meter* this) {
   this->total = (double)this->host->totalSwap;
   this->values[SWAP_METER_USED] = (double)this->host->usedSwap;
}

void Platform_getHostname(char* buffer, size_t size) {
   if (gethostname(buffer, size) != 0)
      String_safeStrncpy(buffer, "velos", size);
}

void Platform_getRelease(char** string) {
   struct utsname u;
   char line[256] = "VEL OS";
   if (uname(&u) == 0)
      snprintf(line, sizeof(line), "%s %s", u.sysname, u.release);
   *string = xStrdup(line);
}
