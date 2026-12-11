// syscall_cp.s (Fastix) - replaces musl's: a cancellation-point system call.
// Prepares the call first, pops its own stack frame, then checks self->cancel and issues
// the procd seL4_Call directly inside [__cp_begin, __cp_end). That way musl's SIGCANCEL
// handler sees PC in [__cp_begin, __cp_end) and redirects to __cp_cancel with intact SP/LR.
// __syscall_cp_asm(&self->cancel, nr, u, v, w, x, y, z)

.global __cp_begin
.hidden __cp_begin
.global __cp_end
.hidden __cp_end
.global __cp_cancel
.hidden __cp_cancel
.hidden __cancel
.hidden __fastix_cp_prep
.hidden __fastix_cp_stale_fd
.global __syscall_cp_asm
.hidden __syscall_cp_asm
.type   __syscall_cp_asm,%function
__syscall_cp_asm:
	ldr w9,[x0]
	cbnz w9,__cp_cancel

	// Stack frame (128B, 16-byte aligned):
	//   [sp,#0]  x29, x30    [sp,#16] &self->cancel    [sp,#24] done_res
	//   [sp,#32] args[0..5]  [sp,#80] struct fastix_cp_plan (48B)
	stp x29,x30,[sp,#-128]!
	str x0,[sp,#16]
	stp x2,x3,[sp,#32]
	stp x4,x5,[sp,#48]
	stp x6,x7,[sp,#64]

	mov x0,x1
	add x1,sp,#32
	add x2,sp,#80
	add x3,sp,#24
	bl __fastix_cp_prep
	cbnz w0,.Lprocd_cp

	ldr x0,[sp,#24]
	ldp x29,x30,[sp],#128
	ret

.Lprocd_cp:
	// Move plan + &self->cancel into caller-saved regs preserved by seL4_Call, then pop frame.
	ldr x9,[sp,#16]
	ldp x11,x12,[sp,#80]
	ldp x13,x14,[sp,#96]
	ldp x15,x16,[sp,#112]
	ldp x29,x30,[sp],#128

.Lprocd_retry:
	mov x0,x11
	mov x1,x12
	mov x2,x13
	mov x3,x14
	mov x4,x15
	mov x5,x16
	mov x6,#0
	mov x7,#-1
__cp_begin:
	ldr w10,[x9]
	cbnz w10,__cp_cancel
	svc #0
__cp_end:
	mov x0,x2
	cmn x0,#4094
	b.eq .Lprocd_retry
	cmn x0,#4095
	b.eq .Lstale_fd
	ret
.Lstale_fd:
	// x3 = MR1 (new_owner from procd), x16 = nr (plan->mr[3]), x13..x15 = fd, buf, len.
	mov x4,x3
	mov x0,x16
	mov x1,x13
	mov x2,x14
	mov x3,x15
	b __fastix_cp_stale_fd
__cp_cancel:
	b __cancel
