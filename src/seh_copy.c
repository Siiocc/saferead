/* Plain C on purpose: a function using __try must not hold C++ objects with
 * destructors (MSVC error C2712). */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <string.h>

#include "seh_copy.h"

static int filter(const EXCEPTION_POINTERS* info, unsigned long* code, uintptr_t* fault_address)
{
    const EXCEPTION_RECORD* rec = info->ExceptionRecord;
    if (rec->ExceptionCode != EXCEPTION_ACCESS_VIOLATION && rec->ExceptionCode != EXCEPTION_IN_PAGE_ERROR &&
        rec->ExceptionCode != EXCEPTION_GUARD_PAGE) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    *code = rec->ExceptionCode;
    *fault_address = rec->NumberParameters >= 2 ? (uintptr_t)rec->ExceptionInformation[1] : 0;
    return EXCEPTION_EXECUTE_HANDLER;
}

int saferead_seh_copy(void* dst, const void* src, size_t size, unsigned long* code, uintptr_t* fault_address)
{
    *code = 0;
    *fault_address = 0;
    __try {
        if (size <= 16) {
            /* volatile keeps the loads inside the guarded region */
            volatile unsigned char* d = (volatile unsigned char*)dst;
            const volatile unsigned char* s = (const volatile unsigned char*)src;
            size_t i;
            for (i = 0; i < size; ++i) d[i] = s[i];
        } else {
            memcpy(dst, src, size);
        }
        return 1;
    } __except (filter(GetExceptionInformation(), code, fault_address)) {
        return 0;
    }
}
