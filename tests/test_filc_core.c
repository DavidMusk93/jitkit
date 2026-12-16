/* Fil-C core gates: every line of this repository that does not call LLVM.
 *
 * The lane itself links libLLVM, whose symbols are not `pizlonated_`, so Fil-C
 * cannot link a process that calls it. What Fil-C can and does gate is the C
 * that the lane and its generators own: the /proc/<pid>/maps parser behind the
 * ledger, the ledger arithmetic, and the plan emitter that turns a key set into
 * IR text. This test builds with filcc and asserts those behaviours directly.
 */

#include "jitkit_core.h"
#include "jitkit_plan.h"

#include <stdio.h>
#include <string.h>

#define CHECK(condition, message)                                              \
  do {                                                                         \
    if (!(condition)) {                                                        \
      printf("FAIL %d %s\n", __LINE__, message);                               \
      return 1;                                                                \
    }                                                                          \
  } while (0)

static const char *kMaps =
    "55d3f0e3d000-55d3f0e5e000 r-xp 00000000 fd:01 1234567  /usr/bin/tool\n"
    "7f2c1a000000-7f2c1a001000 r-xp 00000000 00:00 0\n"
    "7f2c1a001000-7f2c1a012000 rw-p 00000000 00:00 0\n"
    "7f2c1b000000-7f2c1b004000 r-xp 00000000 00:00 0\n"
    "7f2c1c000000-7f2c1c002000 rwxp 00000000 00:00 0\n"
    "7f2c1d000000-7f2c1d010000 r--p 00000000 00:00 0\n";

static int case_maps(void) {
  /* File-backed text (0x21000) is not generated code; the two anonymous
   * r-xp regions are (0x1000 + 0x4000), and the rwxp region is (0x2000). */
  const uint64_t want = 0x1000 + 0x4000 + 0x2000;
  CHECK(jitkit_maps_executable_bytes(kMaps, strlen(kMaps)) == want,
        "counts anonymous executable mappings and skips file-backed text");
  CHECK(jitkit_maps_executable_bytes("", 0) == 0, "empty dump is zero");
  CHECK(jitkit_maps_executable_bytes(NULL, 0) == 0, "null dump is zero");
  CHECK(jitkit_maps_executable_bytes("garbage line\n", 13) == 0,
        "a malformed line contributes nothing");
  return 0;
}

static int case_footprint(void) {
  jitkit_ledger ledger = {0};
  jitkit_ledger_footprint(1000, 1000 + 3 * 4096, 4096, &ledger);
  CHECK(ledger.mapping_bytes == 3 * 4096, "growth in bytes");
  CHECK(ledger.mapping_live == 3, "growth in pages");
  jitkit_ledger_footprint(2000, 2000 + 1, 4096, &ledger);
  CHECK(ledger.mapping_live == 1, "a partial page counts as one page");
  jitkit_ledger_footprint(4000, 1000, 4096, &ledger);
  CHECK(ledger.mapping_live == 0 && ledger.mapping_bytes == 0,
        "shrinking below the baseline clamps to zero");
  jitkit_ledger_footprint(4000, 5000, 0, &ledger);
  CHECK(ledger.mapping_live == 1, "zero page size falls back to 4 KiB");
  return 0;
}

static int case_plan(void) {
  char buffer[8192];
  char small[16];
  jitkit_plan_key keys[3];
  size_t written;

  keys[0].bytes = "alpha";
  keys[0].length = 5;
  keys[1].bytes = "bytetree_env_upstream";
  keys[1].length = 22;
  keys[2].bytes = "bytetree_idc_upstream";
  keys[2].length = 22;

  written = jitkit_plan_emit_keymatch(keys, 3, buffer, sizeof buffer);
  CHECK(written > 0, "plan emitter writes a matcher");
  CHECK(strstr(buffer, "define i32 @km_match") != NULL,
        "plan defines the matcher entry point");
  CHECK(strstr(buffer, "icmp eq i64 %len, 5") != NULL,
        "plan dispatches on key length");
  CHECK(strstr(buffer, "ret i32 -1") != NULL, "plan has a miss path");
  /* Two 22-byte keys share their first eight bytes; the emitter must not
   * return on the head compare alone. */
  CHECK(strstr(buffer, "tail") != NULL,
        "keys with a shared head still compare their tail");
  CHECK(jitkit_plan_emit_keymatch(keys, 3, small, sizeof small) == 0,
        "a too-small buffer is refused instead of truncated");
  CHECK(jitkit_plan_emit_keymatch(keys, 0, buffer, sizeof buffer) == 0,
        "an empty key set is refused");
  keys[0].length = 0;
  CHECK(jitkit_plan_emit_keymatch(keys, 3, buffer, sizeof buffer) == 0,
        "a zero-length key is refused");
  return 0;
}

int main(void) {
  int failures = 0;
  printf("jitkit Fil-C core gates\n");
  failures += case_maps();
  failures += case_footprint();
  failures += case_plan();
  if (failures != 0) {
    printf("jitkit Fil-C core gates FAILED: %d case(s)\n", failures);
    return 1;
  }
  printf("{\"status\":\"passed\",\"cases\":3}\n");
  return 0;
}
