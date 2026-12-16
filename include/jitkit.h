/* jitkit: a small, auditable LLVM ORC v2 lane.
 *
 * The lane owns the parts that a JIT integration usually gets wrong: one
 * JITDylib per compilation, an explicit symbol surface instead of a blanket
 * process search, a bound on generated code, an identity for the emitted
 * object, and a memory ledger that must return to zero on destroy.
 */
#ifndef JITKIT_H
#define JITKIT_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
  JITKIT_OK = 0,
  JITKIT_INVALID_ARGUMENT = 1,
  JITKIT_LLVM_ERROR = 2,
  JITKIT_REJECTED = 3,
  JITKIT_NOT_FOUND = 4
} jitkit_status;

typedef struct {
  /* Target triple. NULL uses the host triple; set it explicitly when the JIT
   * arm must be comparable with a static arm. */
  const char *triple;
  /* Target CPU and feature string, for example "x86-64-v3" and "+avx2". */
  const char *cpu;
  const char *features;
  /* Reject an object larger than this many bytes. 0 disables the bound. */
  size_t max_object_bytes;
} jitkit_config;

typedef struct {
  uint64_t compile_cpu_ns;  /* CPU time spent parsing, verifying, emitting */
  uint64_t objects;         /* objects added to the lane */
  uint64_t generated_bytes; /* total emitted object bytes */
  uint64_t generated_hash;  /* FNV-1a 64 of the most recent object */
  uint64_t mapping_live;    /* code mappings currently alive */
  uint64_t mapping_bytes;   /* bytes currently mapped for generated code */
} jitkit_ledger;

typedef struct jitkit_engine jitkit_engine;

/* Create a lane. `err` receives a NUL-terminated message on failure. */
jitkit_status jitkit_create(const jitkit_config *config, jitkit_engine **out,
                            char *err, size_t errlen);

/* Parse LLVM IR text, verify it, emit an object, apply the size bound, and add
 * the object to this lane's own JITDylib. */
jitkit_status jitkit_add_ir(jitkit_engine *engine, const char *ir,
                            size_t length, char *err, size_t errlen);

/* Publish one host function under `name`. The lane resolves nothing else from
 * the process: this is the audited ABI surface. */
jitkit_status jitkit_add_host_symbol(jitkit_engine *engine, const char *name,
                                     void *address, char *err, size_t errlen);

/* Resolve a symbol to an executable address. */
jitkit_status jitkit_lookup(jitkit_engine *engine, const char *symbol,
                            void **address, char *err, size_t errlen);

/* Read the current ledger. */
jitkit_status jitkit_ledger_read(const jitkit_engine *engine,
                                 jitkit_ledger *out);

/* Tear the lane down. `final_ledger` (optional) reports the counters after all
 * mappings were released; a non-zero mapping_live there is a leak. */
jitkit_status jitkit_destroy(jitkit_engine *engine, jitkit_ledger *final_ledger,
                             char *err, size_t errlen);

/* Build identity: LLVM version this lane was compiled against. */
const char *jitkit_llvm_version(void);

#ifdef __cplusplus
}
#endif

#endif /* JITKIT_H */
