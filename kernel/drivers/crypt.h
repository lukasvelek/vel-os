#pragma once
#include "drivers/block.h"

// Encrypted volumes (M36g; format in lib/vcrypt.h). If part starts with a volume header, asks for the passphrase on the
// console (three tries) and returns a block device for the plain text, which the filesystem mounts; NULL if part has no
// header or the passphrase was wrong. The command line's word "crypttest" with "crypt.pass=..." gives the passphrase
// without asking: for make test only, since a passphrase on a command line is readable by anyone.
struct block_dev *crypt_unlock(struct block_dev *part);
