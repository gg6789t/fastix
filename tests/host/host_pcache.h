/* host_pcache.h - malloc-backed page-cache frames for host tests that use tmpfs. */
#ifndef TEST_HOST_PCACHE_H
#define TEST_HOST_PCACHE_H

#include <stdint.h>

/* Installs the host frame backend in servers/vfsd/pcache.c. Call before tmpfs_module_init. */
void host_pcache_init(void);

/* Frames handed out and not freed yet (for leak checks). */
uint64_t host_pcache_live(void);

#endif /* TEST_HOST_PCACHE_H */
