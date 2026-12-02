#pragma once
#include "fs/file.h"

// Creates a pipe: bytes written to *write_end can be read from *read_end.
void pipe_create(struct file **read_end, struct file **write_end);
