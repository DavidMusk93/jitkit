/* jitkit: a small, auditable LLVM ORC v2 lane, written in C.
 *
 * The lane owns the parts that a JIT integration usually gets wrong: one LLJIT
 * per compilation, an explicit symbol surface instead of a blanket process
 * search, a bound on generated code, an identity for the emitted object, and a
 * mapping ledger that must show zero net growth on destroy.
 *
 * There is one layer below this API: LLVM's own C API (llvm-c/). Generators
 * build modules with LLVM-C calls and hand them over with jitkit.h's module
 * entry point (include/jitkit_ir.h) or as text with jitkit_add_ir. The lane
 * never asks a generator to write C++ and never adds a wrapper "expression
 * language" of its own: C is already the free-form layer.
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
  /* Optimization pipeline applied before codegen: 0 keeps the module as
   * written, 1-3 run LLVM's per-module default pipeline at O1/O2/O3. The level
   * is part of the measured configuration, like -DNDEBUG, and belongs in the
   * same receipt as the object hash. */
  int opt_level;
  /* Optional explicit LLVM pass-pipeline string (for example "default<O3>"
   * or a custom pass composition). NULL selects default<O1|O2|O3> from
   * opt_level. Non-NULL overrides the level default but still runs only after
   * verification and before the post-pass verification/object hash. */
  const char *pipeline;
} jitkit_config;

#define JITKIT_TARGET_TRIPLE_BYTES 128u
#define JITKIT_TARGET_CPU_BYTES 128u
#define JITKIT_TARGET_FEATURE_BYTES 4096u
#define JITKIT_PIPELINE_BYTES 256u

/* Owned, bounded target description. Copies remain valid after lane teardown;
 * callers can use host fields in config and record the effective lane target.
 */
typedef struct {
  char triple[JITKIT_TARGET_TRIPLE_BYTES];
  char cpu[JITKIT_TARGET_CPU_BYTES];
  char features[JITKIT_TARGET_FEATURE_BYTES];
} jitkit_target_info;

typedef struct {
  uint64_t compile_cpu_ns;  /* CPU time spent verifying, optimizing, emitting */
  uint64_t objects;         /* objects added to the lane */
  uint64_t generated_bytes; /* total emitted object bytes */
  uint64_t generated_hash;  /* FNV-1a 64 of the most recent object */
  /* Anonymous executable pages the process holds above this lane's baseline,
   * read from /proc/self/maps. The counter is process-wide: two lanes mapping
   * code at the same time cannot be told apart, which is why the lane is meant
   * to be created, used and destroyed by one owner at a time. */
  uint64_t mapping_live;  /* 4 KiB pages above the baseline */
  uint64_t mapping_bytes; /* bytes above the baseline */
} jitkit_ledger;

typedef struct jitkit_engine jitkit_engine;

/* Detect this host's LLVM target, CPU and enabled/disabled features. Native
 * compilation is explicit: NULL config CPU/features still mean generic/empty.
 * On failure, a non-NULL out is zeroed; descriptions are never truncated. */
jitkit_status jitkit_target_host(jitkit_target_info *out, char *err,
                                 size_t errlen);

/* Copy the effective description used by both lane target machines. */
jitkit_status jitkit_target_read(const jitkit_engine *engine,
                                 jitkit_target_info *out);

/* Return 1 when `feature` is explicitly enabled in the target snapshot's
 * feature string. Both "+avx512f" and bare tokens count as enabled; a
 * "-avx512f" token or absent token is not enabled. NULL/empty returns 0. */
int jitkit_target_has_feature(const jitkit_target_info *target,
                              const char *feature);

/* Create a lane. `err` receives a NUL-terminated message on failure. */
jitkit_status jitkit_create(const jitkit_config *config, jitkit_engine **out,
                            char *err, size_t errlen);

/* Parse LLVM IR text, verify it, attach the engine's target description, run
 * the declared optimization pipeline, emit an object, apply the size bound and
 * add the object to this lane. */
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
 * mappings were released; a non-zero mapping_live there is a leak, and destroy
 * then fails instead of returning quietly. */
jitkit_status jitkit_destroy(jitkit_engine *engine, jitkit_ledger *final_ledger,
                             char *err, size_t errlen);

/* Build identity: LLVM version this lane was compiled against. */
const char *jitkit_llvm_version(void);

#ifdef __cplusplus
}
#endif

#endif /* JITKIT_H */
