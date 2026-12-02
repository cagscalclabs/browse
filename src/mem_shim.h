#ifndef MEM_SHIM_H
#define MEM_SHIM_H

/* Heap calls for the platform-neutral modules (html.c, http.c, url.c).
 * On the calculator they go through lwIP's mem_request API so the stack
 * knows how much heap the browser holds; the host tests use libc. */

#ifdef BROWSE_HOST_TEST
#include <stdlib.h>
#define buf_alloc(n)     malloc(n)
#define buf_resize(p, n) realloc((p), (n))
#define buf_free(p)      free(p)
#else
#include <lwip.h>
#define buf_alloc(n)     mem_request(n)
#define buf_resize(p, n) mem_resize((p), (n))
#define buf_free(p)      mem_release(p)
#endif

#endif /* MEM_SHIM_H */
