/* Plan emitters: the generator side of the lane, in plain C.
 *
 * This is what "jitkit does not write code, it writes IR" means concretely. A
 * plan arrives as data (a key set, a schema), this file emits the LLVM IR text
 * that implements it, and the lane compiles that text. No LLVM types, no C++,
 * no template language: the emitter is ordinary C, so the development
 * toolchain gates it like any other C.
 */
#ifndef JITKIT_PLAN_H
#define JITKIT_PLAN_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
  const char *bytes;
  size_t length;
} jitkit_plan_key;

/* Emit a matcher for `keys` that returns the key's index or -1.
 *
 * The emitted function has the signature `i32 @km_match(i8* key, i64 len)` and
 * assumes the host publishes `jitkit_km_load64`. Grouping is by length so the
 * code is a chain of immediate compares instead of a loop over a table.
 *
 * Returns the number of bytes written, excluding the terminating NUL, or 0 when
 * the buffer is too small or an argument is invalid. `out` is always
 * NUL-terminated on success. */
size_t jitkit_plan_emit_keymatch(const jitkit_plan_key *keys, size_t count,
                                 char *out, size_t capacity);

#ifdef __cplusplus
}
#endif

#endif /* JITKIT_PLAN_H */
