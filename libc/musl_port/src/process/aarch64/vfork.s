// vfork.s (Fastix) - replaces musl's: calls stackless fastix_vfork_raw so the child
// never overwrites a parent stack frame before execve/_exit.

.global vfork
.type   vfork,%function
vfork:
	mov x8,x30
	bl fastix_vfork_raw
	mov x30,x8
	.hidden __syscall_ret
	b __syscall_ret
