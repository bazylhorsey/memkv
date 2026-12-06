/*
 * Compile-check shim ONLY: lets memkv be type-checked against PostgreSQL 16
 * headers, which predate the DSM registry. memkv itself needs 17 or later;
 * this declares the PostgreSQL 17 APIs it uses that 16 doesn't have. Never
 * link or ship this. On 17 and later test/compile-check.sh doesn't use it.
 */
#ifndef MEMKV_COMPAT_DSM_REGISTRY_H
#define MEMKV_COMPAT_DSM_REGISTRY_H
#include "utils/dsa.h"
#include "datatype/timestamp.h"

extern void *GetNamedDSMSegment(const char *name, size_t size,
                                void (*init_callback) (void *ptr),
                                bool *found);
extern size_t dsa_get_total_size(dsa_area *area);

/* custom wait events for extensions are new in PostgreSQL 17 */
extern uint32 WaitEventExtensionNew(const char *wait_event_name);

/* PostgreSQL 17 renamed the backend's slot number, and made it 0-based. */
#include "storage/backendid.h"
#define MyProcNumber (MyBackendId - 1)

#ifndef INTERVAL_NOEND
#define INTERVAL_NOEND(i) \
    do { (i)->time = PG_INT64_MAX; (i)->day = PG_INT32_MAX; \
         (i)->month = PG_INT32_MAX; } while (0)
#endif
#endif
