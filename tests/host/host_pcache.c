/* host_pcache.c - malloc-backed page-cache frames for host tests that use tmpfs (see .h). */
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include <fastix/config.h>
#include <fastix/errno.h>

#include "../../servers/vfsd/pcache.h"
#include "host_pcache.h"

#define HOST_FRAMES 4096u

static void *frames[HOST_FRAMES];
static uint64_t live;

static int host_alloc(void *ctx, uint32_t *pc_id_out, void **data_out)
{
    (void)ctx;
    for (uint32_t i = 0; i < HOST_FRAMES; i++) {
        if (frames[i] == NULL) {
            void *p = aligned_alloc(FASTIX_PAGE_SIZE, FASTIX_PAGE_SIZE);
            if (p == NULL) {
                return -FASTIX_ENOMEM;
            }
            memset(p, 0, FASTIX_PAGE_SIZE);
            frames[i] = p;
            live++;
            *pc_id_out = i + 1u;
            *data_out = p;
            return 0;
        }
    }
    return -FASTIX_ENOMEM;
}

static void host_free(void *ctx, uint32_t pc_id, uint64_t mmap_id, uint64_t page_idx,
                      bool unmap_users)
{
    (void)ctx;
    (void)mmap_id;
    (void)page_idx;
    (void)unmap_users;
    if (pc_id >= 1u && pc_id <= HOST_FRAMES && frames[pc_id - 1u] != NULL) {
        free(frames[pc_id - 1u]);
        frames[pc_id - 1u] = NULL;
        live--;
    }
}

void host_pcache_init_limit(uint64_t max_pages, uint64_t max_pinned)
{
    struct pcache_backend be = { .alloc_frame = host_alloc, .free_frame = host_free };
    pcache_init(&be, max_pages < HOST_FRAMES ? max_pages : HOST_FRAMES, max_pinned);
}

void host_pcache_init(void)
{
    host_pcache_init_limit(HOST_FRAMES, HOST_FRAMES);
}

uint64_t host_pcache_live(void)
{
    return live;
}
