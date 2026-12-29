#ifndef SAFEREAD_SEH_COPY_H
#define SAFEREAD_SEH_COPY_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Returns 1 on success. If reading src faults, returns 0 with the exception
 * code and the faulting address (0 if unknown). Other exceptions propagate. */
int saferead_seh_copy(void* dst, const void* src, size_t size, unsigned long* code, uintptr_t* fault_address);

#ifdef __cplusplus
}
#endif
#endif
