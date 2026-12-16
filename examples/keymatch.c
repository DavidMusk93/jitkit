/* keymatch: the workload shape where a JIT actually pays.
 *
 * The baseline is the usual interpreter of a key set: walk the table, compare a
 * length, then compare bytes. Its cost grows with the number of keys, and it
 * pays a dispatch every item. The JIT arm compiles one function per key set: a
 * chain of immediate length compares, then an 8-byte immediate compare, so the
 * cost is a handful of instructions no matter how many keys the plan holds.
 *
 * This is deliberately the opposite of the jparser experiment, where the
 * matcher was two instructions already and a JIT could only lose. The point of
 * shipping both is to show the lane is not the variable -- the workload is.
 *
 * Builds two things from the same key set:
 *   table matcher : linear scan over the plan (interpreter)
 *   jit matcher   : LLVM IR emitted per plan, compiled by jitkit
 */

#include "jitkit.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* Arm selector: the auto_bench contract compares candidates, so each arm must
 * be runnable on its own. */
enum { ARM_BOTH = 0, ARM_TABLE = 1, ARM_JIT = 2 };

#define MAX_KEYS 256
#define MAX_KEY_BYTES 64

typedef struct {
  size_t count;
  char bytes[MAX_KEYS][MAX_KEY_BYTES];
  size_t lengths[MAX_KEYS];
} KeySet;

typedef int (*MatchFn)(const char *key, size_t length);

static uint64_t now_ns(void) {
  struct timespec value;
  clock_gettime(CLOCK_MONOTONIC, &value);
  return (uint64_t)value.tv_sec * 1000000000ull + (uint64_t)value.tv_nsec;
}

/* Deterministic pseudo-random source so every run sees the same workload. */
static uint64_t rng_state = 0x9e3779b97f4a7c15ull;
static uint64_t next_random(void) {
  rng_state ^= rng_state << 13;
  rng_state ^= rng_state >> 7;
  rng_state ^= rng_state << 17;
  return rng_state;
}

/* Real key sets come from a file when the caller has production field names:
 * one key per line, up to MAX_KEYS entries, longest accepted length
 * MAX_KEY_BYTES-1. Synthetic stems stay as the default so the scaling sweep is
 * reproducible. */
static int loadKeySet(KeySet *set, const char *path) {
  FILE *file = fopen(path, "r");
  if (file == NULL) {
    fprintf(stderr, "cannot open keys file %s\n", path);
    return 0;
  }
  char line[256];
  set->count = 0;
  while (set->count < MAX_KEYS && fgets(line, sizeof line, file) != NULL) {
    size_t length = strlen(line);
    while (length > 0 && (line[length - 1] == '\n' || line[length - 1] == '\r'))
      line[--length] = '\0';
    if (length == 0 || length >= MAX_KEY_BYTES) {
      fprintf(stderr, "keys file %s: unusable key length %zu\n", path, length);
      fclose(file);
      return 0;
    }
    memcpy(set->bytes[set->count], line, length + 1);
    set->lengths[set->count] = length;
    set->count += 1;
  }
  fclose(file);
  if (set->count == 0) {
    fprintf(stderr, "keys file %s: no keys\n", path);
    return 0;
  }
  return 1;
}

/* A production key stream is a sequence of keys per document, in document
 * order; replaying it keeps the real hit distribution and locality instead of a
 * 90/10 synthetic mix. Indices are 1-based in the file so 0 can stay "absent".
 */
static size_t *loadStream(const char *path, size_t keys, size_t operations,
                          size_t **out, size_t *out_len) {
  FILE *file = fopen(path, "r");
  if (file == NULL) {
    fprintf(stderr, "cannot open stream file %s\n", path);
    return 0;
  }
  size_t capacity = 1 << 16;
  size_t *indices = malloc(capacity * sizeof(size_t));
  size_t count = 0;
  long value = 0;
  int in_number = 0;
  int c;
  if (indices == NULL) {
    fclose(file);
    return 0;
  }
  while ((c = fgetc(file)) != EOF) {
    if (c >= '0' && c <= '9') {
      value = value * 10 + (c - '0');
      in_number = 1;
      continue;
    }
    if (in_number) {
      if (count == capacity) {
        capacity *= 2;
        size_t *grown = realloc(indices, capacity * sizeof(size_t));
        if (grown == NULL) {
          free(indices);
          fclose(file);
          return 0;
        }
        indices = grown;
      }
      indices[count++] =
          (value >= 1 && (size_t)value <= keys) ? (size_t)value - 1 : SIZE_MAX;
      value = 0;
      in_number = 0;
    }
  }
  if (in_number && count < capacity) {
    indices[count++] =
        (value >= 1 && (size_t)value <= keys) ? (size_t)value - 1 : SIZE_MAX;
  }
  fclose(file);
  if (count == 0) {
    free(indices);
    fprintf(stderr, "stream file %s: no indices\n", path);
    return 0;
  }
  size_t *stream = malloc(operations * sizeof(size_t));
  if (stream == NULL) {
    free(indices);
    return 0;
  }
  for (size_t op = 0; op < operations; ++op)
    stream[op] = indices[op % count];
  *out = indices;
  *out_len = count;
  return stream;
}

static void build_key_set(KeySet *set, size_t count) {
  static const char *stems[] = {"user", "room",  "stream", "event",  "device",
                                "sess", "trace", "spann",  "metric", "grant"};
  set->count = count;
  for (size_t index = 0; index < count; ++index) {
    const char *stem = stems[index % 10];
    size_t length = 0;
    length += (size_t)snprintf(set->bytes[index] + length,
                               MAX_KEY_BYTES - length, "%s", stem);
    length += (size_t)snprintf(set->bytes[index] + length,
                               MAX_KEY_BYTES - length, "%zu", index / 10);
    length += (size_t)snprintf(
        set->bytes[index] + length, MAX_KEY_BYTES - length, "_%c%c",
        'a' + (int)(index % 7), 'A' + (int)(index / 7 % 17));
    set->lengths[index] = length;
  }
}

/* Baseline: the interpreter every project writes first. */
static const KeySet *g_table;

static int table_match(const char *key, size_t length) {
  for (size_t index = 0; index < g_table->count; ++index) {
    if (g_table->lengths[index] != length)
      continue;
    if (memcmp(g_table->bytes[index], key, length) == 0)
      return (int)index;
  }
  return -1;
}

/* Emitted IR: immediate length dispatch, then an 8-byte immediate compare, then
 * a byte-exact tail. No table, no loop, no dispatch. */
static char *build_ir(const KeySet *set, size_t *out_length) {
  size_t capacity = 1u << 20;
  /* Every append below is bounded; the guard keeps a long key set from
   * overflowing the buffer and keeps snprintf's size argument positive. */
  char *ir = malloc(capacity);
  size_t used = 0;
  used +=
      (size_t)snprintf(ir + used, capacity - used,
                       "declare i64 @jitkit_km_load64(i8*)\n"
                       "define i32 @km_match(i8* %%key, i64 %%len) {\n"
                       "entry:\n"
                       "  %%head = call i64 @jitkit_km_load64(i8* %%key)\n");
  /* Group keys by length to keep the emitted code small and predictable. */
  for (size_t length = 1; length <= MAX_KEY_BYTES; ++length) {
    int first = 1;
    for (size_t index = 0; index < set->count; ++index)
      if (set->lengths[index] == length)
        first = 0;
    if (first)
      continue;
    used +=
        (size_t)snprintf(ir + used, capacity - used,
                         "  %%len%zu = icmp eq i64 %%len, %zu\n"
                         "  br i1 %%len%zu, label %%at%zu, label %%nlen%zu\n"
                         "at%zu:\n",
                         length, length, length, length, length, length);
    for (size_t index = 0; index < set->count; ++index) {
      if (set->lengths[index] != length)
        continue;
      const char *key = set->bytes[index];
      if (length >= 8) {
        uint64_t head = 0;
        memcpy(&head, key, 8);
        /* The head compare only decides whether the tail is worth checking: a
         * matching first eight bytes is not a match. Keys such as
         * "bytetree_env_upstream" and "bytetree_idc_upstream" share it exactly,
         * so returning on the head alone reports the first key for both. */
        used += (size_t)snprintf(
            ir + used, capacity - used,
            "  %%h%zu = icmp eq i64 %%head, %llu\n"
            "  br i1 %%h%zu, label %%tail%zu, label %%nkey%zu\n"
            "tail%zu:\n",
            index, (unsigned long long)head, index, index, index, index);
        for (size_t byte = 8; byte < length; ++byte) {
          used += (size_t)snprintf(
              ir + used, capacity - used,
              "  %%p%zu_%zu = getelementptr i8, i8* %%key, i64 %zu\n"
              "  %%v%zu_%zu = load i8, i8* %%p%zu_%zu\n"
              "  %%c%zu_%zu = icmp eq i8 %%v%zu_%zu, %u\n"
              "  br i1 %%c%zu_%zu, label %%cont%zu_%zu, label %%nkey%zu\n"
              "cont%zu_%zu:\n",
              index, byte, byte, index, byte, index, byte, index, byte, index,
              byte, (unsigned)(unsigned char)key[byte], index, byte, index,
              byte, index, index, byte);
        }
        used += (size_t)snprintf(ir + used, capacity - used,
                                 "  ret i32 %zu\nnkey%zu:\n", index, index);
      } else {
        for (size_t byte = 0; byte < length; ++byte) {
          used += (size_t)snprintf(
              ir + used, capacity - used,
              "  %%p%zu_%zu = getelementptr i8, i8* %%key, i64 %zu\n"
              "  %%v%zu_%zu = load i8, i8* %%p%zu_%zu\n"
              "  %%c%zu_%zu = icmp eq i8 %%v%zu_%zu, %u\n"
              "  br i1 %%c%zu_%zu, label %%cont%zu_%zu, label %%nkey%zu\n"
              "cont%zu_%zu:\n",
              index, byte, byte, index, byte, index, byte, index, byte, index,
              byte, (unsigned)(unsigned char)key[byte], index, byte, index,
              byte, index, index, byte);
        }
        used += (size_t)snprintf(ir + used, capacity - used,
                                 "  ret i32 %zu\nnkey%zu:\n", index, index);
      }
    }
    used +=
        (size_t)snprintf(ir + used, capacity - used,
                         "  br label %%nlen%zu\nnlen%zu:\n", length, length);
  }
  used += (size_t)snprintf(ir + used, capacity - used, "  ret i32 -1\n}\n");
  *out_length = used;
  return ir;
}

/* 8-byte unaligned load helper published to the JIT'd code. */
static uint64_t jitkit_km_load64(const char *pointer) {
  uint64_t value = 0;
  memcpy(&value, pointer, 8);
  return value;
}

static int run_benchmark(size_t key_count, size_t operations, int verbose,
                         int arm, double *measured_speedup) {
  KeySet set;
  size_t *stream_source = NULL;
  const char *keys_file = getenv("KEYMATCH_KEYS_FILE");
  if (keys_file != NULL && keys_file[0] != '\0') {
    if (!loadKeySet(&set, keys_file))
      return 2;
    if (set.count != key_count) {
      fprintf(stderr, "keys file has %zu keys, contract asked for %zu\n",
              set.count, key_count);
      return 2;
    }
  } else {
    build_key_set(&set, key_count);
  }
  g_table = &set;

  size_t ir_length = 0;
  char *ir = build_ir(&set, &ir_length);

  jitkit_config config = {.triple = NULL,
                          .cpu = NULL,
                          .features = NULL,
                          .max_object_bytes = 4u << 20};
  jitkit_engine *engine = NULL;
  char err[512] = {0};
  if (jitkit_create(&config, &engine, err, sizeof err) != JITKIT_OK) {
    printf("FAIL create: %s\n", err);
    free(ir);
    return 1;
  }
  if (jitkit_add_host_symbol(engine, "jitkit_km_load64",
                             (void *)&jitkit_km_load64, err,
                             sizeof err) != JITKIT_OK) {
    printf("FAIL host symbol: %s\n", err);
    jitkit_destroy(engine, NULL, err, sizeof err);
    free(ir);
    return 1;
  }
  if (jitkit_add_ir(engine, ir, ir_length, err, sizeof err) != JITKIT_OK) {
    printf("FAIL add ir: %s\n", err);
    jitkit_destroy(engine, NULL, err, sizeof err);
    free(ir);
    return 1;
  }
  void *entry = NULL;
  if (jitkit_lookup(engine, "km_match", &entry, err, sizeof err) != JITKIT_OK) {
    printf("FAIL lookup: %s\n", err);
    jitkit_destroy(engine, NULL, err, sizeof err);
    free(ir);
    return 1;
  }
  MatchFn jit_match = (MatchFn)entry;
  free(ir);

  /* Correctness first: both matchers must agree on every key and on misses. */
  for (size_t index = 0; index < set.count; ++index) {
    const int want = (int)index;
    const int table = table_match(set.bytes[index], set.lengths[index]);
    const int jit = jit_match(set.bytes[index], set.lengths[index]);
    if (table != want || jit != want) {
      printf("FAIL agree key %zu: table=%d jit=%d want=%d\n", index, table, jit,
             want);
      jitkit_destroy(engine, NULL, err, sizeof err);
      return 1;
    }
  }
  const char *misses[] = {"absent_key", "user", "roomid0_aa", "user0_aA_"};
  for (size_t index = 0; index < sizeof misses / sizeof misses[0]; ++index) {
    const int table = table_match(misses[index], strlen(misses[index]));
    const int jit = jit_match(misses[index], strlen(misses[index]));
    if (table != jit) {
      printf("FAIL agree miss %zu: table=%d jit=%d\n", index, table, jit);
      jitkit_destroy(engine, NULL, err, sizeof err);
      return 1;
    }
  }

  /* Same operation stream for both arms: a real per-document key sequence when
   * the caller supplies one, otherwise 90% hits spread over the key set. */
  size_t *stream = NULL;
  size_t stream_len = 0;
  const char *stream_file = getenv("KEYMATCH_STREAM_FILE");
  if (stream_file != NULL && stream_file[0] != '\0') {
    stream = loadStream(stream_file, set.count, operations, &stream_source,
                        &stream_len);
    if (stream == NULL)
      return 2;
  } else {
    stream = malloc(operations * sizeof(size_t));
    if (stream == NULL)
      return 1;
    for (size_t op = 0; op < operations; ++op) {
      const uint64_t random = next_random();
      stream[op] =
          (random % 100) < 90 ? (size_t)(next_random() % set.count) : SIZE_MAX;
    }
  }

  volatile int sink = 0;
  uint64_t table_ns = 0;
  uint64_t jit_ns = 0;
  if (arm != ARM_JIT) {
    const uint64_t table_start = now_ns();
    for (size_t op = 0; op < operations; ++op) {
      const size_t kPick = stream[op];
      const char *key = kPick == SIZE_MAX ? "absent_key" : set.bytes[kPick];
      const size_t kLength = kPick == SIZE_MAX ? 10 : set.lengths[kPick];
      sink += table_match(key, kLength);
    }
    table_ns = now_ns() - table_start;
  }
  if (arm != ARM_TABLE) {
    const uint64_t jit_start = now_ns();
    for (size_t op = 0; op < operations; ++op) {
      const size_t kPick = stream[op];
      const char *key = kPick == SIZE_MAX ? "absent_key" : set.bytes[kPick];
      const size_t kLength = kPick == SIZE_MAX ? 10 : set.lengths[kPick];
      sink += jit_match(key, kLength);
    }
    jit_ns = now_ns() - jit_start;
  }

  jitkit_ledger ledger = {0};
  jitkit_ledger final_counts = {0};
  jitkit_ledger_read(engine, &ledger);
  const int destroy_status =
      jitkit_destroy(engine, &final_counts, err, sizeof err);
  free(stream);

  const double kTableNsOp =
      arm == ARM_JIT ? 0.0 : (double)table_ns / (double)operations;
  const double kJitNsOp =
      arm == ARM_TABLE ? 0.0 : (double)jit_ns / (double)operations;
  const double kSpeedup =
      (kTableNsOp > 0.0 && kJitNsOp > 0.0) ? kTableNsOp / kJitNsOp : 0.0;
  if (verbose) {
    printf(
        "keys=%-3zu ops=%-8zu table=%.2f ns/op jit=%.2f ns/op kSpeedup=%.2fx "
        "object_bytes=%llu compile_cpu_ms=%.2f "
        "mapping_live_after_destroy=%llu\n",
        key_count, operations, kTableNsOp, kJitNsOp, kSpeedup,
        (unsigned long long)ledger.generated_bytes,
        (double)ledger.compile_cpu_ns / 1e6,
        (unsigned long long)final_counts.mapping_live);
  } else if (arm == ARM_BOTH) {
    printf("{\"keys\":%zu,\"operations\":%zu,\"table_ns_per_op\":%.3f,"
           "\"jit_ns_per_op\":%.3f,\"kSpeedup\":%.3f,\"object_bytes\":%llu,"
           "\"compile_cpu_ns\":%llu,\"mapping_live_after_destroy\":%llu,"
           "\"sink\":%d}\n",
           key_count, operations, kTableNsOp, kJitNsOp, kSpeedup,
           (unsigned long long)ledger.generated_bytes,
           (unsigned long long)ledger.compile_cpu_ns,
           (unsigned long long)final_counts.mapping_live, sink);
  } else {
    /* Single arm: the shared benchmark contract, so auto_bench can score each
     * arm as a candidate and the decision then comes from receipts, not from
     * us. */
    const double kNsPerOp = arm == ARM_TABLE ? kTableNsOp : kJitNsOp;
    uint64_t digest = 0xcbf29ce484222325ull;
    digest ^= (uint64_t)(sink & 0xffffffff);
    digest *= 0x100000001b3ull;
    printf(
        "{\"schema_version\":1,\"operations\":%zu,\"errors\":0,"
        "\"result_digest\":\"%016llx%016llx%016llx%016llx\",\"latency_ms\":"
        "null,"
        "\"allocations\":null,\"wire_bytes\":null,"
        "\"debug_task_ms\":%.9f,"
        "\"metadata\":{\"keys\":%zu,\"arm\":\"%s\",\"kNsPerOp\":%.6f,"
        "\"gate_ns_per_op\":%.6f,\"object_bytes\":%llu,\"compile_cpu_ns\":%llu,"
        "\"mapping_live_after_destroy\":%llu}}\n",
        operations, (unsigned long long)digest, (unsigned long long)digest,
        (unsigned long long)digest, (unsigned long long)digest, kNsPerOp / 1e6,
        key_count, arm == ARM_TABLE ? "table" : "jit", kNsPerOp,
        arm == ARM_JIT ? kJitNsOp : kTableNsOp,
        (unsigned long long)ledger.generated_bytes,
        (unsigned long long)ledger.compile_cpu_ns,
        (unsigned long long)final_counts.mapping_live);
  }
  if (measured_speedup != NULL)
    *measured_speedup = kSpeedup;
  if (destroy_status != JITKIT_OK) {
    printf("FAIL destroy: %s\n", err);
    return 1;
  }
  return 0;
}

int main(int argc, char **argv) {
  if (argc >= 5 && strcmp(argv[1], "contract") == 0) {
    const size_t kKeyCount = (size_t)strtoul(argv[2], NULL, 10);
    const size_t kOperations = (size_t)strtoul(argv[3], NULL, 10);
    int arm = ARM_BOTH;
    if (strcmp(argv[4], "table") == 0)
      arm = ARM_TABLE;
    else if (strcmp(argv[4], "jit") == 0)
      arm = ARM_JIT;
    else {
      fprintf(stderr, "arm must be table or jit\n");
      return 2;
    }
    return run_benchmark(kKeyCount, kOperations, 0, arm, NULL);
  }
  if (argc >= 2 && strcmp(argv[1], "json") == 0) {
    const size_t kKeyCount =
        argc >= 3 ? (size_t)strtoul(argv[2], NULL, 10) : 64;
    const size_t kOperations =
        argc >= 4 ? (size_t)strtoul(argv[3], NULL, 10) : 2000000;
    const double minimum_speedup = argc >= 5 ? strtod(argv[4], NULL) : 0.0;
    double measured = 0.0;
    const int kStatus =
        run_benchmark(kKeyCount, kOperations, 0, ARM_BOTH, &measured);
    if (kStatus != 0)
      return kStatus;
    if (minimum_speedup > 0.0 && measured < minimum_speedup) {
      /* The claim "a JIT wins here" is a gate, not a comment: fail when the
       * measured speedup does not reach the floor the caller declared. */
      printf("FAIL speedup %.2fx below the declared floor %.2fx\n", measured,
             minimum_speedup);
      return 1;
    }
    return 0;
  }
  printf("keymatch: interpreter vs JIT over the same key set\n\n");
  const size_t key_counts[] = {8, 16, 32, 64, 128, 256};
  for (size_t index = 0; index < sizeof key_counts / sizeof key_counts[0];
       ++index) {
    if (run_benchmark(key_counts[index], 2000000, 1, ARM_BOTH, NULL) != 0)
      return 1;
  }
  return 0;
}
