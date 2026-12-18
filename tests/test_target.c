/* Host specialization must be explicit, reproducible and independent of the
 * caller's config storage. Real host features previously exceeded 256 bytes. */
#include "jitkit.h"

#include <stdio.h>
#include <string.h>

#define CHECK(condition, message)                                              \
  do {                                                                         \
    if (!(condition)) {                                                        \
      fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, message);         \
      return 1;                                                                \
    }                                                                          \
  } while (0)

static int gate_target(const jitkit_target_info *host, int native) {
  jitkit_target_info supplied = *host;
  jitkit_config config = {.max_object_bytes = 1u << 20, .opt_level = 3};
  if (native) {
    config.triple = supplied.triple;
    config.cpu = supplied.cpu;
    config.features = supplied.features;
  }
  jitkit_engine *engine = NULL;
  jitkit_target_info actual;
  jitkit_ledger final = {0};
  char error[512] = {0};
  CHECK(jitkit_create(&config, &engine, error, sizeof error) == JITKIT_OK,
        error);
  memset(&supplied, 0, sizeof supplied);
  CHECK(jitkit_target_read(engine, &actual) == JITKIT_OK,
        "effective target read");
  CHECK(strcmp(actual.triple, host->triple) == 0, "effective triple is copied");
  CHECK(strcmp(actual.cpu, native ? host->cpu : "generic") == 0,
        "CPU policy is explicit");
  CHECK(strcmp(actual.features, native ? host->features : "") == 0,
        "features are complete");
  const char *ir =
      "define i64 @target_add(i64 %x) { %y = add i64 %x, 17 ret i64 %y }";
  CHECK(jitkit_add_ir(engine, ir, strlen(ir), error, sizeof error) == JITKIT_OK,
        error);
  void *address = NULL;
  CHECK(jitkit_lookup(engine, "target_add", &address, error, sizeof error) ==
            JITKIT_OK,
        error);
  int64_t (*add)(int64_t) = (int64_t (*)(int64_t))address;
  CHECK(add(-19) == -2 && add(0) == 17 && add(123) == 140,
        "compiled native semantics");
  CHECK(jitkit_destroy(engine, &final, error, sizeof error) == JITKIT_OK,
        error);
  CHECK(final.mapping_live == 0, "target lane releases its mappings");
  CHECK(strcmp(actual.cpu, native ? host->cpu : "generic") == 0,
        "snapshot survives teardown");
  return 0;
}

int main(void) {
  jitkit_target_info host;
  char error[512] = {0};
  CHECK(jitkit_target_host(NULL, error, sizeof error) ==
            JITKIT_INVALID_ARGUMENT,
        "null host output");
  CHECK(jitkit_target_read(NULL, &host) == JITKIT_INVALID_ARGUMENT,
        "null lane");
  CHECK(host.triple[0] == '\0', "failed read zeroes output");
  CHECK(jitkit_target_host(&host, error, sizeof error) == JITKIT_OK, error);
  CHECK(host.triple[0] && host.cpu[0], "host identity present");
  CHECK(gate_target(&host, 0) == 0, "legacy generic target");
  CHECK(gate_target(&host, 1) == 0, "native target");
  char oversized[JITKIT_TARGET_FEATURE_BYTES + 1];
  memset(oversized, 'x', sizeof oversized - 1);
  oversized[sizeof oversized - 1] = '\0';
  jitkit_config config = {.features = oversized};
  jitkit_engine *engine = (jitkit_engine *)(uintptr_t)1;
  CHECK(jitkit_create(&config, &engine, error, sizeof error) ==
            JITKIT_INVALID_ARGUMENT,
        "oversized features rejected");
  CHECK(engine == NULL, "rejected lane output cleared");
  config.features = NULL;
  config.cpu = oversized;
  CHECK(jitkit_create(&config, &engine, error, sizeof error) ==
            JITKIT_INVALID_ARGUMENT,
        "oversized CPU rejected");
  CHECK(jitkit_target_read(NULL, NULL) == JITKIT_INVALID_ARGUMENT,
        "null snapshot output");
  {
    jitkit_target_info synthetic = {0};
    snprintf(synthetic.features, sizeof synthetic.features,
             "+avx512f, -avx2, bare");
    CHECK(jitkit_target_has_feature(&synthetic, "avx512f") == 1,
          "enabled feature");
    CHECK(jitkit_target_has_feature(&synthetic, "+avx512f") == 1, "plus query");
    CHECK(jitkit_target_has_feature(&synthetic, "bare") == 1, "bare feature");
    CHECK(jitkit_target_has_feature(&synthetic, "avx2") == 0,
          "disabled feature");
    CHECK(jitkit_target_has_feature(&synthetic, "-avx2") == 0, "minus query");
    CHECK(jitkit_target_has_feature(&synthetic, "avx512bw") == 0,
          "absent feature");
    CHECK(jitkit_target_has_feature(&synthetic, "") == 0,
          "empty feature query");
    CHECK(jitkit_target_has_feature(NULL, "avx512f") == 0, "null target");
  }
  printf("{\"status\":\"passed\",\"cpu\":\"%s\",\"feature_bytes\":%zu,"
         "\"targets\":2}\n",
         host.cpu, strlen(host.features));
  return 0;
}
