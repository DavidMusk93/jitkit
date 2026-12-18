/* jitkit optimization gates.
 *
 * The lane is an IR level: a caller declares an optimization level and the lane
 * runs LLVM's per-module pipeline on the target-attached module before codegen.
 * This gate proves three things: every level preserves semantics, O3 actually
 * optimizes (dead code is gone and the object is smaller than the O0 one), and
 * the level is recorded in the receipt through the object hash. */

#include "jitkit.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define CHECK(condition, message)                                              \
  do {                                                                         \
    if (!(condition)) {                                                        \
      printf("FAIL %s:%d %s\n", __FILE__, __LINE__, message);                  \
      return 1;                                                                \
    }                                                                          \
  } while (0)

/* A reduction plus a function whose body is almost entirely dead: O0 emits the
 * arithmetic, O3 folds it away. */
static const char *kOptIr = "define i64 @loop_sum(i64 %n) {\n"
                            "entry:\n"
                            "  br label %loop\n"
                            "loop:\n"
                            "  %i = phi i64 [ 0, %entry ], [ %next, %loop ]\n"
                            "  %acc = phi i64 [ 0, %entry ], [ %acc2, %loop ]\n"
                            "  %acc2 = add nsw i64 %acc, %i\n"
                            "  %next = add nuw nsw i64 %i, 1\n"
                            "  %more = icmp ult i64 %next, %n\n"
                            "  br i1 %more, label %loop, label %done\n"
                            "done:\n"
                            "  ret i64 %acc2\n"
                            "}\n"
                            "define i64 @mostly_dead(i64 %x) {\n"
                            "entry:\n"
                            "  %a = add i64 %x, 11\n"
                            "  %b = mul i64 %a, 7\n"
                            "  %c = xor i64 %b, 12345\n"
                            "  %d = sub i64 %c, %a\n"
                            "  %e = and i64 %d, 255\n"
                            "  ret i64 %x\n"
                            "}\n";

typedef int64_t (*SumFn)(int64_t);
typedef int64_t (*DeadFn)(int64_t);

static int compile_level(int opt_level, jitkit_engine **out_engine,
                         jitkit_ledger *ledger, char *err, size_t errlen) {
  jitkit_config config = {.triple = NULL,
                          .cpu = NULL,
                          .features = NULL,
                          .max_object_bytes = 1u << 20,
                          .opt_level = opt_level};
  if (jitkit_create(&config, out_engine, err, errlen) != JITKIT_OK)
    return 0;
  if (jitkit_add_ir(*out_engine, kOptIr, strlen(kOptIr), err, errlen) !=
      JITKIT_OK)
    return 0;
  return jitkit_ledger_read(*out_engine, ledger) == JITKIT_OK;
}

static int compile_override(const char *pipeline, jitkit_engine **out_engine,
                            jitkit_ledger *ledger, char *err, size_t errlen) {
  jitkit_config config = {.triple = NULL,
                          .cpu = NULL,
                          .features = NULL,
                          .max_object_bytes = 1u << 20,
                          .opt_level = 0,
                          .pipeline = pipeline};
  if (jitkit_create(&config, out_engine, err, errlen) != JITKIT_OK)
    return 0;
  if (jitkit_add_ir(*out_engine, kOptIr, strlen(kOptIr), err, errlen) !=
      JITKIT_OK)
    return 0;
  return jitkit_ledger_read(*out_engine, ledger) == JITKIT_OK;
}

int main(void) {
  uint64_t bytes[4] = {0, 0, 0, 0};
  uint64_t hashes[4] = {0, 0, 0, 0};
  int level;

  printf("jitkit optimization gates (llvm %s)\n", jitkit_llvm_version());
  for (level = 0; level <= 3; ++level) {
    jitkit_engine *engine = NULL;
    jitkit_ledger ledger = {0};
    jitkit_ledger final_counts = {0};
    void *sum_entry = NULL;
    void *dead_entry = NULL;
    char err[512] = {0};
    SumFn sum;
    DeadFn dead;
    int64_t n;

    CHECK(compile_level(level, &engine, &ledger, err, sizeof err), err);
    bytes[level] = ledger.generated_bytes;
    hashes[level] = ledger.generated_hash;
    CHECK(jitkit_lookup(engine, "loop_sum", &sum_entry, err, sizeof err) ==
              JITKIT_OK,
          err);
    CHECK(jitkit_lookup(engine, "mostly_dead", &dead_entry, err, sizeof err) ==
              JITKIT_OK,
          err);
    sum = (SumFn)sum_entry;
    dead = (DeadFn)dead_entry;
    for (n = 0; n <= 4096; n += 257)
      CHECK(sum(n) == n * (n - 1) / 2,
            "loop_sum preserves semantics at every level");
    CHECK(dead(123456789) == 123456789,
          "mostly_dead preserves its returned value at every level");
    CHECK(jitkit_destroy(engine, &final_counts, err, sizeof err) == JITKIT_OK,
          err);
    CHECK(final_counts.mapping_live == 0,
          "destroy leaves no executable page above the baseline");
  }
  CHECK(bytes[3] < bytes[0], "O3 emits a smaller object than O0");
  CHECK(hashes[3] != hashes[0], "the O3 object differs from the O0 object");
  {
    jitkit_engine *engine = NULL;
    jitkit_ledger ledger = {0};
    jitkit_ledger final_counts = {0};
    jitkit_config bad = {.opt_level = 3, .pipeline = ""};
    char err[512] = {0};
    void *entry = NULL;
    CHECK(compile_override("default<O3>", &engine, &ledger, err, sizeof err),
          err);
    CHECK(ledger.generated_bytes < bytes[0],
          "explicit O3 pipeline optimizes even when opt_level is 0");
    CHECK(jitkit_lookup(engine, "loop_sum", &entry, err, sizeof err) ==
              JITKIT_OK,
          err);
    CHECK(((SumFn)entry)(1024) == 1024 * 1023 / 2,
          "explicit pipeline preserves loop semantics");
    CHECK(jitkit_destroy(engine, &final_counts, err, sizeof err) == JITKIT_OK,
          err);
    CHECK(final_counts.mapping_live == 0,
          "explicit-pipeline lane releases its mappings");
    engine = (jitkit_engine *)(uintptr_t)1;
    CHECK(jitkit_create(&bad, &engine, err, sizeof err) ==
              JITKIT_INVALID_ARGUMENT,
          "empty pipeline rejected");
    CHECK(engine == NULL, "rejected pipeline clears the engine output");
  }
  printf("{\"status\":\"passed\",\"levels\":4,\"object_bytes_o0\":%llu,"
         "\"object_bytes_o3\":%llu,\"pipeline_override\":true}\n",
         (unsigned long long)bytes[0], (unsigned long long)bytes[3]);
  return 0;
}
