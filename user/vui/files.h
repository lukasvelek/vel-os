// M54c: how an app without the permission for the user's files asks for one: /bin/velrun, which started it, stands outside with the
// other end of the socket $VEL_FILES names. It shows the file dialog, and answers with the path and, as SCM_RIGHTS, the file.
#pragma once
struct files_ask { int save; char title[128], dir[256], filter[64], name[256]; };
struct files_answer { int ok; char path[256]; }; // ok 0: cancelled, and no file
