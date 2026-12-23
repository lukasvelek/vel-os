// The screen reader (M64): says what libvui and wm send it (vui/reader.h) with eSpeak NG, a program of its own, through
// soundd. wm runs it (the `reader` setting, Ctrl+Alt+S), at the greeter too: there it starts as root and gives that up
// once it has its socket. `reader --print` writes the lines out instead of saying them, for the tests.
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include "sound.h"
#include "vui/reader.h"

#define MAX_CLIENTS 32
#define WAV_HEADER 44

static struct { int fd, len; char buf[READER_LINE]; } clients[MAX_CLIENTS];
static char next[2048];                 // what is said after the present text
static int voice = -1, sound = -1;      // espeak-ng's output, the connection to soundd
static pid_t speaker;
static char pcm[8 + 4096];              // a frame on its way to soundd
static int pcm_len, pcm_at, skip;       // skip: what is left of the WAV header
static unsigned char half; static bool have_half; // a sample's first byte
static bool print;

static void hush(void)
{
    if (speaker > 0)
    {
        kill(speaker, SIGKILL);
        waitpid(speaker, NULL, 0);
    }
    speaker = 0;
    if (voice >= 0)
        close(voice);
    if (sound >= 0)
        close(sound); // soundd still plays what it has: a fifth of a second at most
    voice = sound = -1;
    pcm_len = pcm_at = 0;
}

static void speak(const char *text)
{
    int in[2], out[2];
    const char *lang = getenv("LANG");
    char name[4];
    snprintf(name, sizeof(name), "%.2s", lang && lang[0] >= 'a' ? lang : "en");
    if (pipe2(in, O_CLOEXEC) < 0)
        return;
    if (pipe2(out, O_CLOEXEC) < 0)
    {
        close(in[0]), close(in[1]);
        return;
    }
    if ((speaker = fork()) == 0)
    {
        dup2(in[0], STDIN_FILENO); // the text: not an argument, which every user could read in ps
        dup2(out[1], STDOUT_FILENO);
        execl("/usr/bin/espeak-ng", "espeak-ng", "-v", name, "-s", "190", "--stdin", "--stdout", (char *)NULL);
        _exit(127);
    }
    close(in[0]), close(out[1]);
    if (write(in[1], text, strlen(text)) < 0) // fits the pipe
        perror("reader: espeak-ng");
    close(in[1]);
    voice = out[0];
    skip = WAV_HEADER;
    have_half = false;
    if (speaker < 0 || (sound = sound_connect()) < 0)
    {
        hush();
        return;
    }
    sound_control(sound, SOUND_RATE, 22050); // espeak-ng's
    fcntl(sound, F_SETFL, O_NONBLOCK);
}

// espeak-ng's mono samples into the next stereo frame
static void more_sound(void)
{
    unsigned char in[2048 - 2];
    int n = read(voice, in, sizeof(in)), at = 0;
    if (n <= 0)
    {
        hush();
        if (next[0])
        {
            char text[sizeof(next)];
            strcpy(text, next);
            next[0] = '\0';
            speak(text);
        }
        return;
    }
    at = skip < n ? skip : n;
    skip -= at;
    int out = 8;
    for (; at < n; at++)
    {
        if (!have_half)
        {
            half = in[at], have_half = true;
            continue;
        }
        for (int side = 0; side < 2; side++)
            pcm[out++] = (char)half, pcm[out++] = (char)in[at];
        have_half = false;
    }
    if (out > 8)
    {
        uint32_t head[2] = { SOUND_PCM, (uint32_t)out - 8 };
        memcpy(pcm, head, 8);
        pcm_len = out, pcm_at = 0;
    }
}

static void line(const char *s)
{
    if (print)
    {
        puts(s);
        fflush(stdout);
        return;
    }
    if (s[0] == READER_THEN && speaker > 0)
    {
        size_t used = strlen(next);
        snprintf(next + used, sizeof(next) - used, "%s. ", s + 1);
        return;
    }
    hush();
    next[0] = '\0';
    if (s[0] != READER_STOP && s[1])
        speak(s + 1);
}

int main(int argc, char **argv)
{
    print = argc > 1 && strcmp(argv[1], "--print") == 0;
    signal(SIGPIPE, SIG_IGN);
    struct sockaddr_un a = { .sun_family = AF_UNIX };
    reader_socket(a.sun_path, sizeof(a.sun_path));
    int server = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    unlink(a.sun_path);
    umask(0177);
    if (server < 0 || bind(server, (struct sockaddr *)&a, sizeof(a)) < 0 || listen(server, 8) < 0)
    {
        perror("reader");
        return 1;
    }
    if (argc > 1 && strcmp(argv[1], "--wm") == 0)
        kill(getppid(), SIGUSR1); // wm has the window with the keys introduce itself
    if (getuid() == 0 && !print && (setgid(65534) < 0 || setuid(65534) < 0))
        return 1;
    for (int i = 0; i < MAX_CLIENTS; i++)
        clients[i].fd = -1;
    if (print)
        line("ready");
    for (;;)
    {
        struct pollfd p[MAX_CLIENTS + 2] = { { .fd = server, .events = POLLIN } };
        // a frame waits for soundd to take it, else for espeak-ng to make one
        p[1] = pcm_at < pcm_len ? (struct pollfd){ .fd = sound, .events = POLLOUT } : (struct pollfd){ .fd = voice, .events = POLLIN };
        for (int i = 0; i < MAX_CLIENTS; i++)
            p[i + 2] = (struct pollfd){ .fd = clients[i].fd, .events = POLLIN };
        if (poll(p, MAX_CLIENTS + 2, -1) < 0 && errno != EINTR)
            return 1;
        if (p[1].revents && pcm_at < pcm_len)
        {
            int n = write(sound, pcm + pcm_at, pcm_len - pcm_at);
            if (n < 0 && errno != EAGAIN)
                hush();
            else if (n > 0)
                pcm_at += n;
        }
        else if (p[1].revents)
            more_sound();
        for (int i = 0; i < MAX_CLIENTS; i++)
            if (p[i + 2].revents)
            {
                int n = read(clients[i].fd, clients[i].buf + clients[i].len, READER_LINE - clients[i].len);
                if (n <= 0 || (clients[i].len += n) == 0)
                {
                    close(clients[i].fd);
                    clients[i].fd = -1;
                    continue;
                }
                char *start = clients[i].buf, *end;
                while ((end = memchr(start, '\n', clients[i].buf + clients[i].len - start)))
                {
                    *end = '\0';
                    line(start);
                    start = end + 1;
                }
                clients[i].len -= start - clients[i].buf;
                memmove(clients[i].buf, start, clients[i].len);
                if (clients[i].len == READER_LINE) // not our protocol
                    clients[i].len = 0;
            }
        if (p[0].revents & POLLIN)
        {
            int fd = accept(server, NULL, NULL), i = 0;
            while (i < MAX_CLIENTS && clients[i].fd >= 0)
                i++;
            if (i == MAX_CLIENTS)
                close(fd);
            else if (fd >= 0)
                clients[i].fd = fd, clients[i].len = 0, fcntl(fd, F_SETFD, FD_CLOEXEC);
        }
    }
}
