// clone.s (Fastix) - replaces musl's arch clone.s.
// Routes CLONE_THREAD -> FASTIX_SYS_thread_create, CLONE_VFORK -> stackless fastix_vfork_raw,
// and non-CLONE_VM -> fork on the supplied child stack.
// __clone(func, stack, flags, arg, ptid, tls, ctid)
//         x0,   x1,    w2,    x3,  x4,   x5,  x6

.global __clone
.hidden __clone
.hidden __fastix_clone_thread
.hidden __fastix_clone_fork
.hidden __fastix_clone_exit
.type   __clone,%function
__clone:
	// Align child stack and push {func, arg} onto it (same convention as musl).
	and x1,x1,#-16
	stp x0,x3,[x1,#-16]!

	// 1. Thread creation (pthread_create): CLONE_THREAD (bit 16 = 0x10000).
	tbnz w2,#16,.Lthread

	// 2. vfork-style clone (posix_spawn): CLONE_VFORK (bit 14 = 0x4000).
	tbnz w2,#14,.Lvfork

	// 3. Reject unsupported CLONE_VM without CLONE_THREAD/CLONE_VFORK (bit 8 = 0x100).
	tbnz w2,#8,.Lenosys

	// 4. Plain fork on custom child stack (faccessat, clone(2)).
	stp x29,x30,[sp,#-32]!
	str x1,[sp,#16]
	bl __fastix_clone_fork
	ldr x1,[sp,#16]
	ldp x29,x30,[sp],#32
	cbz x0,.Lchild_switch
	ret

.Lvfork:
	// Zero parent-stack usage: fastix_vfork_raw and seL4_Call preserve x10 and x11.
	mov x10,x1
	mov x11,x30
	bl fastix_vfork_raw
	cbz x0,.Lchild_vfork
	mov x30,x11
	ret

.Lchild_vfork:
	mov sp,x10
	b .Lchild_run

.Lchild_switch:
	mov sp,x1
.Lchild_run:
	mov x29,#0
	mov x30,#0
	ldp x1,x0,[sp],#16
	blr x1
	b __fastix_clone_exit

.Lthread:
	adr x0,.Lchild_run
	uxtw x2,w2
	mov x3,x4
	mov x4,x5
	mov x5,x6
	b __fastix_clone_thread

.Lenosys:
	mov x0,#-38
	ret
