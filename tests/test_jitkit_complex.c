/* jitkit complex-scenario gates.
 *
 * The simple gates prove one lane works once. These prove the lane survives the
 * shapes a real project hits: many plans over a process lifetime, two engines
 * that must not interfere, a rejection in the middle that must not poison the
 * lane, and repeated compile-and-teardown cycles whose ledger must return to
 * zero every time. */

#include "jitkit.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(condition, message)                                              \
  do {                                                                         \
    if (!(condition)) {                                                        \
      printf("FAIL %s:%d %s\n", __FILE__, __LINE__, message);                  \
      return 1;                                                                \
    }                                                                          \
  } while (0)

/* A key set large enough that an interpreter would scan, and a matcher emitted
 * as straight-line code: length dispatch, then a constant compare. */
static int build_matcher_ir(char *buffer, size_t capacity, const char **keys,
                            size_t key_count) {
  size_t used = 0;
  used +=
      (size_t)snprintf(buffer + used, capacity - used,
                       "define i32 @match(i8* %%key, i64 %%len) {\nentry:\n");
  for (size_t length = 1; length < 16; ++length) {
    int any = 0;
    for (size_t index = 0; index < key_count; ++index)
      if (strlen(keys[index]) == length)
        any = 1;
    if (!any)
      continue;
    used += (size_t)snprintf(
        buffer + used, capacity - used,
        "  %%l%zu = icmp eq i64 %%len, %zu\n"
        "  br i1 %%l%zu, label %%a%zu, label %%nlen%zu\na%zu:\n",
        length, length, length, length, length, length);
    for (size_t index = 0; index < key_count; ++index) {
      if (strlen(keys[index]) != length)
        continue;
      for (size_t byte = 0; byte < length; ++byte) {
        used += (size_t)snprintf(
            buffer + used, capacity - used,
            "  %%p%zu_%zu = getelementptr i8, i8* %%key, i64 %zu\n"
            "  %%v%zu_%zu = load i8, i8* %%p%zu_%zu\n"
            "  %%c%zu_%zu = icmp eq i8 %%v%zu_%zu, %u\n"
            "  br i1 %%c%zu_%zu, label %%k%zu_%zu, label "
            "%%nkey%zu\nk%zu_%zu:\n",
            index, byte, byte, index, byte, index, byte, index, byte, index,
            byte, (unsigned)(unsigned char)keys[index][byte], index, byte,
            index, byte, index, index, byte);
      }
      used += (size_t)snprintf(buffer + used, capacity - used,
                               "  ret i32 %zu\nnkey%zu:\n", index, index);
    }
    used +=
        (size_t)snprintf(buffer + used, capacity - used,
                         "  br label %%nlen%zu\nnlen%zu:\n", length, length);
  }
  used += (size_t)snprintf(buffer + used, capacity - used, "  ret i32 -1\n}\n");
  if (getenv("JITKIT_DUMP_IR") != NULL)
    fprintf(stderr, "---- IR begin ----\n%s---- IR end ----\n", buffer);
  return 0;
}

static int make_engine(jitkit_engine **engine, size_t max_object_bytes,
                       char *err, size_t errlen) {
  jitkit_config config = {.triple = NULL,
                          .cpu = NULL,
                          .features = NULL,
                          .max_object_bytes = max_object_bytes};
  return jitkit_create(&config, engine, err, errlen);
}

/* Many plans over one process lifetime: every teardown must return to zero, and
 * a plan must not see another plan's symbols. */
static int case_many_plans(void) {
  char err[512];
  static char ir[64 * 1024];
  const char *keys_a[] = {"alpha", "beta", "gamma", "delta"};
  const char *keys_b[] = {"one", "two", "three", "four"};
  unsigned long long total_objects = 0;

  for (int round = 0; round < 24; ++round) {
    const char **keys = (round % 2 == 0) ? keys_a : keys_b;
    jitkit_engine *engine = NULL;
    CHECK(make_engine(&engine, 1u << 20, err, sizeof err) == JITKIT_OK, err);
    build_matcher_ir(ir, sizeof ir, keys, 4);
    CHECK(jitkit_add_ir(engine, ir, strlen(ir), err, sizeof err) == JITKIT_OK,
          err);

    void *entry = NULL;
    CHECK(jitkit_lookup(engine, "match", &entry, err, sizeof err) == JITKIT_OK,
          err);
    int (*match)(const char *, size_t) = (int (*)(const char *, size_t))entry;
    CHECK(match(keys[2], strlen(keys[2])) == 2, "plan matches its own key set");
    CHECK(match("absent", 6) == -1, "plan rejects an absent key");

    jitkit_ledger ledger = {0};
    jitkit_ledger_read(engine, &ledger);
    total_objects += ledger.objects;
    jitkit_ledger final_counts = {0};
    CHECK(jitkit_destroy(engine, &final_counts, err, sizeof err) == JITKIT_OK,
          err);
    CHECK(final_counts.mapping_live == 0,
          "every round returns to zero mappings");
    CHECK(final_counts.mapping_bytes == 0, "every round returns to zero bytes");
  }
  CHECK(total_objects == 24, "one object per round");
  return 0;
}

/* An opaque identity call: chaining through it keeps the emitted code wide,
 * because an external call cannot be folded the way a constant chain can. */
static int opaqueIdentity(int value) { return value; }

/* A real host function: publishing a data pointer would send control into
 * non-code and is exactly the mistake this gate would otherwise hide. */
static int onlyInFirst(int value) { return value + 1; }

/* Two live engines must stay isolated: a symbol published in one is invisible
 * in the other. */
static int case_isolation(void) {
  char err[512];
  jitkit_engine *first = NULL;
  jitkit_engine *second = NULL;
  CHECK(make_engine(&first, 1u << 20, err, sizeof err) == JITKIT_OK, err);
  CHECK(make_engine(&second, 1u << 20, err, sizeof err) == JITKIT_OK, err);

  static const char host_ir[] = "declare i32 @only_in_first(i32)\n"
                                "define i32 @call_first(i32 %v) {\n"
                                "entry:\n"
                                "  %r = call i32 @only_in_first(i32 %v)\n"
                                "  ret i32 %r\n"
                                "}\n";
  CHECK(jitkit_add_host_symbol(first, "only_in_first", (void *)&onlyInFirst,
                               err, sizeof err) == JITKIT_OK,
        err);
  CHECK(jitkit_add_ir(first, host_ir, strlen(host_ir), err, sizeof err) ==
            JITKIT_OK,
        err);

  void *entry = NULL;
  CHECK(jitkit_lookup(first, "call_first", &entry, err, sizeof err) ==
            JITKIT_OK,
        err);
  CHECK(((int (*)(int))entry)(21) == 22,
        "the publishing engine runs its host function");
  /* The second engine never published the symbol, so the audit rejects the
   * module at add time instead of failing a lookup later and poisoning its
   * JITDylib. */
  CHECK(jitkit_add_ir(second, host_ir, strlen(host_ir), err, sizeof err) ==
            JITKIT_REJECTED,
        "a module needing an unpublished symbol is rejected at add time");
  CHECK(strstr(err, "unpublished symbol") != NULL,
        "the rejection names the cause");

  jitkit_ledger a = {0};
  jitkit_ledger b = {0};
  CHECK(jitkit_destroy(first, &a, err, sizeof err) == JITKIT_OK, err);
  CHECK(jitkit_destroy(second, &b, err, sizeof err) == JITKIT_OK, err);
  CHECK(a.mapping_live == 0 && b.mapping_live == 0,
        "both engines released their mappings");
  return 0;
}

/* A rejection in the middle must leave the lane usable for the next object. */
static int case_reject_then_continue(void) {
  char err[512];
  jitkit_engine *engine = NULL;
  CHECK(make_engine(&engine, 4096, err, sizeof err) == JITKIT_OK,
        err); /* tight bound */
  CHECK(jitkit_add_host_symbol(engine, "opaque_identity",
                               (void *)&opaqueIdentity, err,
                               sizeof err) == JITKIT_OK,
        err);

  static const char small_ir[] =
      "define i32 @tiny() {\nentry:\n  ret i32 7\n}\n";
  CHECK(jitkit_add_ir(engine, small_ir, strlen(small_ir), err, sizeof err) ==
            JITKIT_OK,
        "a small object is accepted under a tight bound");

  /* A live chain: every value feeds the next one and the last is returned, so
   * codegen cannot delete the work and the object really grows. */
  static char big_ir[512 * 1024];
  /* A chain of opaque host calls: external calls cannot be folded, so codegen
   * really emits one call site per step. */
  int last = 0;
  size_t used =
      (size_t)snprintf(big_ir, sizeof big_ir,
                       "declare i32 @opaque_identity(i32)\n"
                       "define i32 @big(i32 %%x) {\nentry:\n"
                       "  %%a0 = call i32 @opaque_identity(i32 %%x)\n");
  for (int index = 1; index < 3000; ++index) {
    if (used + 128 >= sizeof big_ir)
      break; /* bounded: never let a format exceed the buffer */
    used += (size_t)snprintf(big_ir + used, sizeof big_ir - used,
                             "  %%a%d = call i32 @opaque_identity(i32 %%a%d)\n",
                             index, index - 1);
    last = index;
  }
  used += (size_t)snprintf(big_ir + used, sizeof big_ir - used,
                           "  ret i32 %%a%d\n}\n", last);
  {
    const jitkit_status big_status =
        jitkit_add_ir(engine, big_ir, strlen(big_ir), err, sizeof err);
    CHECK(big_status == JITKIT_REJECTED, "the oversized object is rejected");
  }

  void *entry = NULL;
  CHECK(jitkit_lookup(engine, "tiny", &entry, err, sizeof err) == JITKIT_OK,
        "the lane still resolves after a rejection");
  CHECK(((int (*)(void))entry)() == 7, "the surviving object still runs");

  jitkit_ledger final_counts = {0};
  CHECK(jitkit_destroy(engine, &final_counts, err, sizeof err) == JITKIT_OK,
        err);
  CHECK(final_counts.mapping_live == 0, "teardown after a rejection is clean");
  return 0;
}

/* Compile cost and object size scale with the emitted code, and the ledger
 * reports both, which is what a break-even calculation needs. */
static int case_compile_ledger_scales(void) {
  char err[512];
  jitkit_engine *engine = NULL;
  CHECK(make_engine(&engine, 4u << 20, err, sizeof err) == JITKIT_OK, err);
  CHECK(jitkit_add_host_symbol(engine, "opaque_identity",
                               (void *)&opaqueIdentity, err,
                               sizeof err) == JITKIT_OK,
        err);

  static char ir[256 * 1024];
  int last = 0;
  size_t used =
      (size_t)snprintf(ir, sizeof ir,
                       "declare i32 @opaque_identity(i32)\n"
                       "define i32 @wide(i32 %%x) {\nentry:\n"
                       "  %%a0 = call i32 @opaque_identity(i32 %%x)\n");
  for (int index = 1; index < 600; ++index) {
    if (used + 128 >= sizeof ir)
      break;
    used += (size_t)snprintf(ir + used, sizeof ir - used,
                             "  %%a%d = call i32 @opaque_identity(i32 %%a%d)\n",
                             index, index - 1);
    last = index;
  }
  used += (size_t)snprintf(ir + used, sizeof ir - used, "  ret i32 %%a%d\n}\n",
                           last);

  CHECK(jitkit_add_ir(engine, ir, strlen(ir), err, sizeof err) == JITKIT_OK,
        err);
  jitkit_ledger ledger = {0};
  CHECK(jitkit_ledger_read(engine, &ledger) == JITKIT_OK, "ledger read");
  CHECK(ledger.objects == 1, "one object");
  if (getenv("JITKIT_DUMP_IR") != NULL)
    fprintf(stderr, "wide: bytes=%llu compile_cpu_ns=%llu\n",
            (unsigned long long)ledger.generated_bytes,
            (unsigned long long)ledger.compile_cpu_ns);
  CHECK(ledger.generated_bytes > 1000, "a wide function emits a real object");
  CHECK(ledger.compile_cpu_ns > 0, "compile CPU is measured, not assumed");
  void *entry = NULL;
  CHECK(jitkit_lookup(engine, "wide", &entry, err, sizeof err) == JITKIT_OK,
        err);
  CHECK(((int (*)(int))entry)(5) == 5,
        "the wide chain passes its argument through unchanged");

  jitkit_ledger final_counts = {0};
  CHECK(jitkit_destroy(engine, &final_counts, err, sizeof err) == JITKIT_OK,
        err);
  CHECK(final_counts.mapping_live == 0, "wide lane releases its mapping");
  return 0;
}

int main(void) {
  setvbuf(stdout, NULL, _IONBF, 0);
  printf("jitkit complex gates (llvm %s)\n", jitkit_llvm_version());
  int failures = 0;
  printf("case many_plans\n");
  failures += case_many_plans();
  printf("case many_plans done\n");
  printf("case isolation\n");
  failures += case_isolation();
  printf("case isolation done\n");
  printf("case reject_then_continue\n");
  failures += case_reject_then_continue();
  printf("case reject_then_continue done\n");
  printf("case compile_ledger_scales\n");
  failures += case_compile_ledger_scales();
  printf("case compile_ledger_scales done\n");
  if (failures != 0) {
    printf("jitkit complex gates FAILED: %d case(s)\n", failures);
    return 1;
  }
  printf("{\"status\":\"passed\",\"cases\":4}\n");
  return 0;
}
