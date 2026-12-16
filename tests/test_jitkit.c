/* jitkit gates: lifecycle, rejection and equivalence.
 *
 * Every case fails closed. A lane that maps code it should have rejected, or
 * that leaks a mapping, fails here rather than in a campaign. */

#include "jitkit.h"

#include <stdio.h>
#include <string.h>

#define CHECK(condition, message)                                              \
  do {                                                                         \
    if (!(condition)) {                                                        \
      printf("FAIL %s:%d %s\n", __FILE__, __LINE__, message);                  \
      return 1;                                                                \
    }                                                                          \
  } while (0)

static const char *answer_ir = "define i32 @jit_answer() {\n"
                               "entry:\n"
                               "  ret i32 42\n"
                               "}\n";

static const char *call_ir = "declare i32 @hostDouble(i32)\n"
                             "define i32 @jit_call_host() {\n"
                             "entry:\n"
                             "  %v = call i32 @hostDouble(i32 21)\n"
                             "  ret i32 %v\n"
                             "}\n";

static const char *bad_ir = "this is not llvm ir\n";

static int hostDouble(int value) { return value * 2; }

static int caseLifecycle(void) {
  jitkit_engine *engine = NULL;
  char err[512] = {0};
  jitkit_config config = {
      .triple = NULL, .cpu = NULL, .features = NULL, .max_object_bytes = 0};
  CHECK(jitkit_create(&config, &engine, err, sizeof err) == JITKIT_OK, err);
  CHECK(jitkit_add_ir(engine, answer_ir, strlen(answer_ir), err, sizeof err) ==
            JITKIT_OK,
        err);

  jitkit_ledger busy = {0};
  CHECK(jitkit_ledger_read(engine, &busy) == JITKIT_OK, "ledger read");
  CHECK(busy.objects == 1, "one object recorded");
  CHECK(busy.generated_bytes > 0, "object bytes recorded");
  CHECK(busy.generated_hash != 0, "object hash recorded");
  CHECK(busy.compile_cpu_ns > 0, "compile CPU recorded");
  /* LLJIT materializes lazily: adding an object queues it, and the mapping
   * appears when a symbol in it is looked up. A ledger that expected a mapping
   * at add time would report a false leak. */
  CHECK(busy.mapping_live == 0, "nothing is mapped before the first lookup");

  void *address = NULL;
  CHECK(jitkit_lookup(engine, "jit_answer", &address, err, sizeof err) ==
            JITKIT_OK,
        err);
  CHECK(((int (*)(void))address)() == 42,
        "generated function returns its constant");

  jitkit_ledger mapped = {0};
  CHECK(jitkit_ledger_read(engine, &mapped) == JITKIT_OK,
        "ledger read after lookup");
  CHECK(mapped.mapping_live > 0, "first lookup materializes a mapping");
  CHECK(mapped.mapping_bytes > 0, "mapping bytes are counted");

  jitkit_ledger final_counts = {0};
  CHECK(jitkit_destroy(engine, &final_counts, err, sizeof err) == JITKIT_OK,
        err);
  CHECK(final_counts.mapping_live == 0, "destroy released every mapping");
  CHECK(final_counts.mapping_bytes == 0, "destroy released every byte");
  return 0;
}

static int caseHostSymbol(void) {
  jitkit_engine *engine = NULL;
  char err[512] = {0};
  jitkit_config config = {
      .triple = NULL, .cpu = NULL, .features = NULL, .max_object_bytes = 0};
  CHECK(jitkit_create(&config, &engine, err, sizeof err) == JITKIT_OK, err);
  CHECK(jitkit_add_host_symbol(engine, "hostDouble", (void *)&hostDouble, err,
                               sizeof err) == JITKIT_OK,
        err);
  CHECK(jitkit_add_ir(engine, call_ir, strlen(call_ir), err, sizeof err) ==
            JITKIT_OK,
        err);

  void *address = NULL;
  CHECK(jitkit_lookup(engine, "jit_call_host", &address, err, sizeof err) ==
            JITKIT_OK,
        err);
  CHECK(((int (*)(void))address)() == 42,
        "generated code calls the published host symbol");

  /* The lane resolves only the symbols it was given: a blanket process search
   * would make this lookup succeed. */
  static const char kDeclarationIr[] = "declare i32 @not_published();\n";
  CHECK(jitkit_add_ir(engine, kDeclarationIr, strlen(kDeclarationIr), err,
                      sizeof err) == JITKIT_OK,
        "a declaration alone is accepted");
  void *absent = NULL;
  CHECK(jitkit_lookup(engine, "not_published", &absent, err, sizeof err) ==
            JITKIT_NOT_FOUND,
        "an unpublished host symbol is not resolvable");

  jitkit_ledger final_counts = {0};
  CHECK(jitkit_destroy(engine, &final_counts, err, sizeof err) == JITKIT_OK,
        err);
  CHECK(final_counts.mapping_live == 0,
        "host-symbol lane released its mappings");
  return 0;
}

static int caseRejection(void) {
  jitkit_engine *engine = NULL;
  char err[512] = {0};
  jitkit_config config = {
      .triple = NULL, .cpu = NULL, .features = NULL, .max_object_bytes = 8};
  CHECK(jitkit_create(&config, &engine, err, sizeof err) == JITKIT_OK, err);
  CHECK(jitkit_add_ir(engine, answer_ir, strlen(answer_ir), err, sizeof err) ==
            JITKIT_REJECTED,
        "oversized object is rejected before it is mapped");

  jitkit_ledger ledger = {0};
  CHECK(jitkit_ledger_read(engine, &ledger) == JITKIT_OK, "ledger read");
  CHECK(ledger.objects == 0, "a rejected object is not counted as generated");
  CHECK(ledger.mapping_live == 0, "a rejected object maps nothing");

  jitkit_ledger final_counts = {0};
  CHECK(jitkit_destroy(engine, &final_counts, err, sizeof err) == JITKIT_OK,
        err);
  return 0;
}

static int caseMalformedIr(void) {
  jitkit_engine *engine = NULL;
  char err[512] = {0};
  jitkit_config config = {
      .triple = NULL, .cpu = NULL, .features = NULL, .max_object_bytes = 0};
  CHECK(jitkit_create(&config, &engine, err, sizeof err) == JITKIT_OK, err);
  CHECK(jitkit_add_ir(engine, bad_ir, strlen(bad_ir), err, sizeof err) ==
            JITKIT_LLVM_ERROR,
        "malformed IR fails closed");
  CHECK(err[0] != '\0', "malformed IR reports a reason");

  jitkit_ledger final_counts = {0};
  CHECK(jitkit_destroy(engine, &final_counts, err, sizeof err) == JITKIT_OK,
        err);
  return 0;
}

static int caseArgumentGuards(void) {
  char err[256] = {0};
  CHECK(jitkit_create(NULL, NULL, err, sizeof err) == JITKIT_INVALID_ARGUMENT,
        "null out pointer is refused");
  CHECK(jitkit_destroy(NULL, NULL, err, sizeof err) == JITKIT_INVALID_ARGUMENT,
        "null engine is refused");
  CHECK(strstr(jitkit_llvm_version(), "14") != NULL ||
            jitkit_llvm_version()[0] != '\0',
        "build identity is reported");
  return 0;
}

int main(void) {
  printf("jitkit llvm %s\n", jitkit_llvm_version());
  int failures = 0;
  failures += caseLifecycle();
  failures += caseHostSymbol();
  failures += caseRejection();
  failures += caseMalformedIr();
  failures += caseArgumentGuards();
  if (failures != 0) {
    printf("jitkit gates FAILED: %d case(s)\n", failures);
    return 1;
  }
  printf("{\"status\":\"passed\",\"cases\":5}\n");
  return 0;
}
