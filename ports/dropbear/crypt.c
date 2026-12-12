// crypt() for Dropbear's password login: VEL OS's /etc/shadow holds sha512-crypt hashes (user/crypt.h)
#include "crypt.h"

char *crypt(const char *key, const char *setting)
{
	static char out[SHA512_CRYPT_MAX];
	return sha512_crypt(key, setting, out);
}
