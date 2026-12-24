// SDL's configuration for VEL OS (replaces include/SDL_config.h in the build's copy of the headers):
// SDL_config_minimal.h's set (no joysticks) plus the C library, the unix
// timer, SDL_velosvideo.c as the video driver and SDL_velosaudio.c as the audio one.
#ifndef SDL_config_h_
#define SDL_config_h_
#include "SDL_platform.h"

#define HAVE_LIBC 1
#define HAVE_STDARG_H 1
#define HAVE_STDDEF_H 1
#define HAVE_STDINT_H 1
#define HAVE_INTTYPES_H 1
#define HAVE_STDIO_H 1
#define HAVE_STDLIB_H 1
#define HAVE_STRING_H 1
#define HAVE_STRINGS_H 1
#define HAVE_CTYPE_H 1
#define HAVE_LIMITS_H 1
#define HAVE_FLOAT_H 1
#define HAVE_MATH_H 1
#define HAVE_SIGNAL_H 1
#define HAVE_SYS_TYPES_H 1
#define HAVE_MALLOC 1
#define HAVE_CALLOC 1
#define HAVE_REALLOC 1
#define HAVE_FREE 1
#define HAVE_GETENV 1
#define HAVE_SETENV 1
#define HAVE_UNSETENV 1
#define HAVE_QSORT 1
#define HAVE_MEMSET 1
#define HAVE_MEMCPY 1
#define HAVE_MEMMOVE 1
#define HAVE_MEMCMP 1
#define HAVE_STRLEN 1
#define HAVE_NANOSLEEP 1
#define HAVE_CLOCK_GETTIME 1
#define HAVE_GCC_ATOMICS 1

#define SDL_AUDIO_DRIVER_DUMMY 1 // the slot SDL_velosaudio.c fills
#define SDL_JOYSTICK_DISABLED 1
#define SDL_HAPTIC_DISABLED 1
#define SDL_HIDAPI_DISABLED 1
#define SDL_SENSOR_DISABLED 1
#define SDL_LOADSO_DLOPEN 1     // libEGL.so.1 (M40a)
#define SDL_VIDEO_OPENGL 1      // through EGL, if the mesa port is there: found when a program asks for it
#define SDL_VIDEO_OPENGL_ES2 1
#define SDL_VIDEO_OPENGL_EGL 1
#define SDL_THREAD_PTHREAD 1    // threads since M26b (mlibc's pthreads)
#define SDL_THREAD_PTHREAD_RECURSIVE_MUTEX 1
#define SDL_TIMER_UNIX 1
#define SDL_VIDEO_DRIVER_DUMMY 1 // the slot SDL_velosvideo.c fills
#define SDL_FILESYSTEM_DUMMY 1

#endif
