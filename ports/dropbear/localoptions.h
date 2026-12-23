// Dropbear's build options for VEL OS: no agent or X11 forwarding, no PAM, no zlib (compression off)
#define DROPBEAR_SVR_AGENTFWD 0
#define DROPBEAR_CLI_AGENTFWD 0
#define DROPBEAR_X11FWD 0
#define DROPBEAR_SVR_PASSWORD_AUTH 1
#define DROPBEAR_CLI_PASSWORD_AUTH 1
#define DROPBEAR_USE_PASSWORD_ENV 1
#define DROPBEAR_SVR_LOCALSTREAMFWD 0
#define DROPBEAR_SVR_REMOTETCPFWD 0
#define DROPBEAR_SVR_LOCALTCPFWD 1 // ssh -L, the tunnel M55b wants
#define DROPBEAR_CLI_LOCALTCPFWD 1
#define DROPBEAR_SFTPSERVER 1 // the port openssh-sftp
#define SFTPSERVER_PATH "/usr/libexec/sftp-server"
#define DROPBEAR_CLI_REMOTETCPFWD 0
#define DROPBEAR_DELAY_HOSTKEY 1

// mlibc has no crypt.h: this one is crypt.c in libcrypt.a
extern char *crypt(const char *key, const char *setting);
