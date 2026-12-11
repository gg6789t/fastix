// __unmapself.s (Fastix) - replaces musl's: unmaps a detached thread's own stack and
// calls exit(0) via stackless leaf assembly in arch/aarch64/fastix_sys_leaf.S.

.global __unmapself
.type   __unmapself,%function
__unmapself:
	b fastix_unmapself_raw
