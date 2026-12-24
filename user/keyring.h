#pragma once
// The keyring (M53c): passwords and keys of programs, encrypted on the disk with a key made from the user's login
// password. keyringd (root) keeps the files and, while the user is logged in, the keys in memory; whose keyring it is
// comes from the kernel (SO_PEERCRED). Any program of the user can read all of it, as on other systems: it protects
// against other users and against whoever has the disk.
// One request a connection to KEYRING_SOCKET (SOCK_SEQPACKET): struct keyring_msg and its text, answered the same way.
#include <errno.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#define KEYRING_SOCKET "/run/keyring.sock"
#define KEYRING_NAME 128    // with its NUL
#define KEYRING_VALUE 8192
#define KEYRING_TOTAL 60000 // all of one user's; a list's names have to fit in one packet

struct keyring_key {
    uint8_t salt[16];
    uint32_t blocks, passes; // Argon2id's memory in KiB and rounds
    uint8_t key[32];         // what it made of the password; zeroes in KEYRING_INFO's answer
};
enum { KEYRING_GET = 1, // text: a name; answer: its value
       KEYRING_SET,     // text: a name, NUL, the value
       KEYRING_DELETE,  // text: a name
       KEYRING_LIST,    // answer: the names, each with its NUL
       KEYRING_INFO,    // answer: struct keyring_key; -ENOENT when the user has no keyring yet
       KEYRING_OPEN,    // text: struct keyring_key; makes the keyring if there is none
       KEYRING_CHANGE,  // text: two of them, the old and the new
       KEYRING_LOCK };  // forgets the key
struct keyring_msg {
    int32_t op;   // in an answer 0 or -errno: -EACCES locked, or the wrong key
    uint32_t uid; // whose; only root may name somebody else
};

// sends the request and returns how many bytes of answer are in out, or -errno
__attribute__((unused)) static long keyring_call(int op, uint32_t uid, const void *text, size_t len, void *out, size_t size)
{
    struct keyring_msg m = { op, uid };
    struct sockaddr_un a = { .sun_family = AF_UNIX, .sun_path = KEYRING_SOCKET };
    int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    long n = -errno;
    if (fd >= 0 && connect(fd, (struct sockaddr *)&a, sizeof(a)) == 0)
    {
        struct iovec v[2] = { { &m, sizeof(m) }, { (void *)text, len } };
        struct msghdr h = { .msg_iov = v, .msg_iovlen = 2 };
        n = sendmsg(fd, &h, MSG_NOSIGNAL) < 0 ? -errno : 0;
        v[1] = (struct iovec){ out, size };
        if (n == 0)
            n = recvmsg(fd, &h, 0);
        n = n < 0 ? -errno : n < (long)sizeof(m) ? -EPIPE : m.op < 0 ? m.op : n - (long)sizeof(m);
    }
    else if (fd >= 0)
        n = -errno;
    if (fd >= 0)
        close(fd);
    return n;
}

// for the programs that have just checked a password (root): `secret WHAT UID`, with the passwords on its stdin, a line
// each. A login goes on without its keyring if this fails.
__attribute__((unused)) static int keyring_tell(const char *what, uint32_t uid, const char *password, const char *password2)
{
    int p[2];
    if (pipe(p) < 0)
        return -1;
    pid_t pid = fork();
    if (pid == 0)
    {
        char id[16];
        snprintf(id, sizeof(id), "%u", (unsigned)uid);
        dup2(p[0], STDIN_FILENO);
        for (int fd = 3; fd < 64; fd++)
            close(fd);
        execl("/bin/secret", "secret", what, id, (char *)NULL);
        _exit(127);
    }
    close(p[0]);
    const char *lines[] = { password, password2 };
    for (int i = 0; i < 2 && pid > 0; i++)
        if (lines[i] != NULL)
        {
            write(p[1], lines[i], strlen(lines[i]));
            write(p[1], "\n", 1);
        }
    close(p[1]);
    int status = -1;
    if (pid > 0)
        waitpid(pid, &status, 0);
    return status == 0 ? 0 : -1;
}
