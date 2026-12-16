/* The lane's plan-independent C core.
 *
 * Everything here is plain C with no LLVM types: the map parser the ledger
 * reads, and the ledger arithmetic. It exists as its own translation unit so
 * the development toolchain (Fil-C) can compile and run it, which it cannot do
 * for anything that links libLLVM. See feedback/0002.
 */
#ifndef JITKIT_CORE_H
#define JITKIT_CORE_H

#include <stddef.h>
#include <stdint.h>

#include "jitkit.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Sum the bytes of anonymous executable mappings in a /proc/<pid>/maps dump.
 * `text` need not be NUL-terminated; `length` bounds the scan. Returns 0 on a
 * dump with no such mapping and on any truncated line, which is the conservative
 * answer: a parse failure cannot invent a leak. */
uint64_t jitkit_maps_executable_bytes(const char *text, size_t length);

/* Turn two kernel observations into ledger fields. `after` below `before` means
 * pages were released beyond the baseline; the counters clamp to zero instead of
 * reporting a negative footprint. */
void jitkit_ledger_footprint(uint64_t before, uint64_t after,
                             uint64_t page_bytes, jitkit_ledger *out);

#ifdef __cplusplus
}
#endif

#endif /* JITKIT_CORE_H */
