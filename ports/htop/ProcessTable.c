
// VEL OS
#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <time.h>

#include "Machine.h"
#include "UsersTable.h"

void ProcessTable_goThroughEntries(ProcessTable* super) {
   static double last;
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   double now = (double)ts.tv_sec + (double)ts.tv_nsec / 1e9, passed = last > 0 ? now - last : 0;
   last = now;

   DIR* dir = opendir("/proc");
   struct dirent* d;
   while (dir && (d = readdir(dir))) {
      if (!isdigit((unsigned char)d->d_name[0]))
         continue;
      char path[300], line[300], name[64] = "?", exe[256] = "", state = 'R';
      long pid = 0, ppid = 0, pgid = 0, sid = 0;
      unsigned int uid = 0, threads = 1;
      unsigned long long rss = 0, ms = 0;
      snprintf(path, sizeof(path), "/proc/%s/status", d->d_name);
      FILE* f = fopen(path, "r");
      if (!f)
         continue; // it ended since readdir
      while (fgets(line, sizeof(line), f)) {
         sscanf(line, "Name:\t%63[^\n]", name);
         sscanf(line, "State:\t%c", &state);
         sscanf(line, "Pid:\t%ld", &pid);
         sscanf(line, "PPid:\t%ld", &ppid);
         sscanf(line, "Pgid:\t%ld", &pgid);
         sscanf(line, "Sid:\t%ld", &sid);
         sscanf(line, "Uid:\t%u", &uid);
         sscanf(line, "Threads:\t%u", &threads);
         sscanf(line, "Path:\t%255[^\n]", exe);
         sscanf(line, "VmRSS:\t%llu", &rss);
         sscanf(line, "CpuTime:\t%llu", &ms);
      }
      fclose(f);
      if (!pid)
         continue;

      bool known;
      Process* proc = ProcessTable_getProcess(super, (pid_t)pid, &known, UnsupportedProcess_new);
      Process_setPid(proc, (pid_t)pid);
      Process_setParent(proc, (pid_t)ppid);
      Process_setThreadGroup(proc, (pid_t)pid);
      Process_updateComm(proc, name);
      Process_updateCmdline(proc, exe[0] ? exe : name, 0, (int)strlen(exe[0] ? exe : name));
      Process_updateExe(proc, exe);
      unsigned long long hundredths = ms / 10;
      double used = known && passed > 0 && ms / 10 >= proc->time ? (double)(hundredths - proc->time) / passed : 0; // percent of one cpu
      proc->time = hundredths;
      proc->percent_cpu = (float)used;
      proc->percent_mem = super->super.host->totalMem ? (float)((double)rss * 100.0 / (double)super->super.host->totalMem) : 0;
      Process_updateCPUFieldWidths(proc->percent_cpu);
      proc->m_virt = proc->m_resident = (long)rss;
      proc->pgrp = (int)pgid;
      proc->session = (int)sid;
      proc->nlwp = (long)threads;
      proc->state = state == 'Z' ? ZOMBIE : state == 'T' ? STOPPED : used > 0 ? RUNNING : SLEEPING;
      if (!known || proc->st_uid != uid) {
         proc->st_uid = uid;
         proc->user = UsersTable_getRef(super->super.host->usersTable, uid);
      }
      proc->super.updated = true;
      proc->super.show = true;
      super->totalTasks++;
      if (proc->state == RUNNING)
         super->runningTasks++;
      if (!known)
         ProcessTable_add(super, proc);
   }
   if (dir)
      closedir(dir);
}
