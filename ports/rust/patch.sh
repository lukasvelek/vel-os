#!/bin/sh
# VEL OS's mlibc has Linux's types except for these; the target counts as linux-musl with the vendor "velos".
# usage: patch.sh DIRECTORY-OF-THE-LIBC-CRATE...
set -eu
for crate; do
	d=$crate/src/unix/linux_like/linux/musl
	perl -0pi -e 's/(pub const __SIZEOF_PTHREAD_(?:CONDATTR|MUTEXATTR)_T: usize = )4;/${1}8;/g;
		s/(pub struct sigaction \{\n        pub sa_sigaction: crate::sighandler_t,\n)        pub sa_mask: crate::sigset_t,\n        pub sa_flags: c_int,\n        pub sa_restorer: Option<extern "C" fn\(\)>,\n/$1        pub sa_flags: c_int,\n        pub sa_restorer: Option<extern "C" fn()>,\n        pub sa_mask: crate::sigset_t,\n/' "$d/mod.rs"
	perl -0pi -e 's/(pub const __SIZEOF_PTHREAD_(?:RWLOCK|MUTEX)_T: usize = )\d+;/${1}64;/g' "$d/b64/mod.rs"
	perl -0pi -e 's/(pub const __SIZEOF_PTHREAD_COND_T: usize = )\d+;/${1}64;/g' "$crate/src/unix/linux_like/linux/mod.rs" "$d/mod.rs"
	grep -q 'MUTEXATTR_T: usize = 8' "$d/mod.rs" && grep -q '_MUTEX_T: usize = 64' "$d/b64/mod.rs"
	grep -A2 'pub struct sigaction {' "$d/mod.rs" | grep -q sa_flags
	perl -pi -e 's/"files":\{.*?\}/"files":{}/' "$crate/.cargo-checksum.json"
done
