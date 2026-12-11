// restore.s (Fastix) - replaces musl's: removes Linux svc 0 from libc.a.
// procd always returns from signal handlers via the VDSO trampoline; this is a fallback.

.global __restore
.hidden __restore
.type   __restore,%function
__restore:
.global __restore_rt
.hidden __restore_rt
.type   __restore_rt,%function
__restore_rt:
	b fastix_sigreturn_raw
