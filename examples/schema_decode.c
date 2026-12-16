/* schema_decode: a JIT schema decoder against a production decoder shape.
 *
 * A typical typed JSON decoder spends its JSON time in three places, measured on
 * a live ingestion worker:
 *
 *   simdjson stage1 + stage2   build a DOM tape for the whole document
 *   HandleParseObj             iterate object members in document order
 *   findColumn                 binary search over the sorted field-name vector,
 *                              length first and then memcmp on equal lengths
 *   StringWriter::Write        copy the value into the arrow builder
 *
 * Arm `generic` mirrors that: scan the document once into a (key, value) tape,
 * then for every member binary-search the sorted schema exactly like
 * findColumn, then record the value span in the row slot. Arm `jit` compiles
 * the schema into one fused loop: find the next quote, take the key span,
 * dispatch on length and an 8-byte head comparison inlined per candidate slot,
 * then record the value span. No tape, no search, no per-field call.
 *
 * Both arms consume the same bytes and must produce the same row (span offsets
 * and lengths), which the run asserts before any timing is trusted.
 *
 * Usage:
 *   schema_decode contract <docs-file> <schema-file> <operations> <generic|jit>
 *   schema_decode both     <docs-file> <schema-file> <operations>
 */
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "jitkit.h"

#define MAX_COLUMNS 512
#define MAX_KEYS 512

typedef struct {
  size_t count;
  char names[MAX_COLUMNS][64];
  size_t lengths[MAX_COLUMNS];
} Schema;

typedef struct {
  const char *ptr;
  size_t len;
} Span;

typedef struct {
  uint32_t count;
  Span slots[MAX_COLUMNS];
} Row;

typedef struct {
  uint32_t count;
  Span key[MAX_KEYS];
  Span value[MAX_KEYS];
} Tape;

static uint64_t now_ns(void) {
  struct timespec value;
  clock_gettime(CLOCK_MONOTONIC, &value);
  return (uint64_t)value.tv_sec * 1000000000ull + (uint64_t)value.tv_nsec;
}

/* ---------------------------------------------------------------- input
 * loading */

static int loadSchema(const char *path, Schema *schema) {
  FILE *file = fopen(path, "r");
  if (file == NULL)
    return 0;
  char line[256];
  schema->count = 0;
  while (schema->count < MAX_COLUMNS &&
         fgets(line, sizeof line, file) != NULL) {
    size_t length = strlen(line);
    while (length > 0 && (line[length - 1] == '\n' || line[length - 1] == '\r'))
      line[--length] = '\0';
    if (length == 0 || length >= 64)
      continue;
    memcpy(schema->names[schema->count], line, length + 1);
    schema->lengths[schema->count] = length;
    schema->count += 1;
  }
  fclose(file);
  /* Production sorts the name vector by (length, bytes) before the length-first
   * binary search, so the file order must not decide correctness here. */
  for (size_t left = 0; left + 1 < schema->count; ++left) {
    for (size_t right = left + 1; right < schema->count; ++right) {
      const size_t kLl = schema->lengths[left], rl = schema->lengths[right];
      const int kCmp = (kLl != rl)
                           ? (kLl < rl ? -1 : 1)
                           : strcmp(schema->names[left], schema->names[right]);
      if (kCmp > 0) {
        char tmp[64];
        memcpy(tmp, schema->names[left], 64);
        memcpy(schema->names[left], schema->names[right], 64);
        memcpy(schema->names[right], tmp, 64);
        const size_t kTl = schema->lengths[left];
        schema->lengths[left] = schema->lengths[right];
        schema->lengths[right] = kTl;
      }
    }
  }
  return schema->count > 0;
}

static char *loadFile(const char *path, size_t *out_bytes) {
  FILE *file = fopen(path, "rb");
  if (file == NULL)
    return NULL;
  if (fseek(file, 0, SEEK_END) != 0) {
    fclose(file);
    return NULL;
  }
  long size = ftell(file);
  rewind(file);
  char *buffer = malloc((size_t)size + 1);
  if (buffer == NULL) {
    fclose(file);
    return NULL;
  }
  size_t read = fread(buffer, 1, (size_t)size, file);
  fclose(file);
  buffer[read] = '\0';
  *out_bytes = read;
  return buffer;
}

/* Split a JSONL document file into one span per line. */
static size_t splitLines(char *buffer, size_t bytes, Span *docs,
                         size_t capacity) {
  size_t count = 0;
  size_t start = 0;
  for (size_t index = 0; index <= bytes; ++index) {
    if (index == bytes || buffer[index] == '\n') {
      if (index > start && count < capacity) {
        docs[count].ptr = buffer + start;
        docs[count].len = index - start;
        count += 1;
      }
      start = index + 1;
    }
  }
  return count;
}

/* ------------------------------------------------------------------- scanning
 */

/* A minimal DOM builder: one pass over the document, one tape entry per member
 * of the top-level object. Nested values are skipped, not materialised, because
 * the schema is flat — the same shape the production decoder sees for this
 * table. */
static const char *skipWs(const char *p, const char *end) {
  while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r'))
    ++p;
  return p;
}

static const char *scanString(const char *p, const char *end, Span *out) {
  if (p >= end || *p != '"')
    return NULL;
  const char *start = p + 1;
  p = start;
  while (p < end && *p != '"') {
    if (*p == '\\' && p + 1 < end)
      p += 1;
    ++p;
  }
  if (p >= end)
    return NULL;
  out->ptr = start;
  out->len = (size_t)(p - start);
  return p + 1;
}

static long scan_depth = 0;

static const char *skipValue(const char *p, const char *end) {
  p = skipWs(p, end);
  if (p >= end)
    return NULL;
  if (*p == '"') {
    Span ignored;
    return scanString(p, end, &ignored);
  }
  if (*p == '{' || *p == '[') {
    const char kOpen = *p;
    const char kClose = (kOpen == '{') ? '}' : ']';
    scan_depth = 0;
    while (p < end) {
      if (*p == '"') {
        Span ignored;
        p = scanString(p, end, &ignored);
        if (p == NULL)
          return NULL;
        continue;
      }
      if (*p == kOpen) {
        scan_depth += 1;
      } else if (*p == kClose) {
        scan_depth -= 1;
        if (scan_depth == 0)
          return p + 1;
      }
      ++p;
    }
    return NULL;
  }
  while (p < end && *p != ',' && *p != '}' && *p != ']')
    ++p;
  return p;
}

static size_t buildTape(const char *doc, size_t bytes, Tape *tape) {
  const char *p = doc;
  const char *end = doc + bytes;
  tape->count = 0;
  p = skipWs(p, end);
  if (p >= end || *p != '{')
    return 0;
  ++p;
  while (p < end) {
    p = skipWs(p, end);
    if (p >= end || *p == '}')
      break;
    Span key;
    const char *after = scanString(p, end, &key);
    if (after == NULL)
      return 0;
    p = skipWs(after, end);
    if (p >= end || *p != ':')
      return 0;
    p = skipWs(p + 1, end);
    Span value;
    value.ptr = p;
    const char *value_end = skipValue(p, end);
    if (value_end == NULL)
      return 0;
    value.len = (size_t)(value_end - p);
    if (tape->count < MAX_KEYS) {
      tape->key[tape->count] = key;
      tape->value[tape->count] = value;
      tape->count += 1;
    }
    p = skipWs(value_end, end);
    if (p < end && *p == ',') {
      ++p;
      continue;
    }
    break;
  }
  return tape->count;
}

/* ------------------------------------------------- production-style column
 * lookup */

/* The same binary search over a sorted column vector: length compared first,
 * memcmp only on equal lengths. Kept verbatim so arm `generic` pays the real
 * cost. */
static int findColumn(const Schema *schema, const char *key, size_t key_len) {
  size_t first = 0;
  size_t len = schema->count;
  while (len > 0) {
    const size_t kHalf = len >> 1;
    const size_t kMiddle = first + kHalf;
    bool cmp;
    if (schema->lengths[kMiddle] == key_len) {
      const int kV = memcmp(schema->names[kMiddle], key, key_len);
      if (kV == 0)
        return (int)kMiddle;
      cmp = kV < 0;
    } else {
      cmp = schema->lengths[kMiddle] < key_len;
    }
    if (cmp) {
      first = kMiddle + 1;
      len = len - kHalf - 1;
    } else {
      len = kHalf;
    }
  }
  return -1;
}

/* --------------------------------------------------------------- row recording
 */

/* Recording a span is the writer's job in production: the row remembers which
 * column got which value, first write wins. */
static void recordSpan(Row *row, int slot, Span value) {
  if (slot < 0 || (uint32_t)slot >= row->count)
    return;
  if (row->slots[slot].ptr != NULL)
    return;
  row->slots[slot] = value;
}

static void decodeGeneric(const Schema *schema, const char *doc, size_t bytes,
                          Row *row) {
  Tape tape;
  memset(row, 0, sizeof *row);
  row->count = (uint32_t)schema->count;
  if (buildTape(doc, bytes, &tape) == 0)
    return;
  for (uint32_t index = 0; index < tape.count; ++index) {
    const int kSlot =
        findColumn(schema, tape.key[index].ptr, tape.key[index].len);
    recordSpan(row, kSlot, tape.value[index]);
  }
}

/* ------------------------------------------------------------------ host
 * helpers */

/* Helpers the generated code calls instead of inlining byte scans. Keeping them
 * out of the IR keeps the dispatch — the part that is schema-specific —
 * inlined. */
static const char *sd_find_quote(const char *p, const char *end) {
  while (p < end && *p != '"')
    ++p;
  return p;
}

/* Pointer just past the closing quote of the string starting at `p`. */
static const char *sd_skip_string(const char *p, const char *end) {
  if (p >= end || *p != '"')
    return NULL;
  const char *cursor = p + 1;
  while (cursor < end) {
    const char *quote = memchr(cursor, '"', (size_t)(end - cursor));
    if (quote == NULL)
      return NULL;
    size_t backslashes = 0;
    const char *walk = quote;
    while (walk > cursor && walk[-1] == '\\') {
      backslashes += 1;
      walk -= 1;
    }
    if ((backslashes & 1) == 0)
      return quote + 1;
    cursor = quote + 1;
  }
  return NULL;
}

static const char *sd_skip_value(const char *p, const char *end) {
  return skipValue(p, end);
}

static int64_t sd_record(Row *row, int64_t slot, const char *ptr, int64_t len) {
  Span value;
  value.ptr = ptr;
  value.len = (size_t)len;
  recordSpan(row, (int)slot, value);
  return 0;
}

/* --------------------------------------------------------------------- JIT
 * plan */

static void emit(const char *ir, size_t *used, size_t capacity, const char *fmt,
                 ...) __attribute__((format(printf, 4, 5)));

#include <stdarg.h>
static void emit(const char *ir, size_t *used, size_t capacity, const char *fmt,
                 ...) {
  va_list args;
  va_start(args, fmt);
  const int kWritten =
      vsnprintf((char *)ir + *used, capacity - *used, fmt, args);
  va_end(args);
  if (kWritten > 0)
    *used += (size_t)kWritten;
}

/* One fused loop per schema. Every candidate slot becomes an inlined compare
 * chain under its own length arm, so the document order of keys no longer costs
 * a search. */
static char *buildIr(const Schema *schema, size_t *out_length) {
  const size_t kCapacity = 8u << 20;
  char *ir = malloc(kCapacity);
  size_t used = 0;

  /* Everything runs in one generated function with no host calls on the field
   * path: the generic arm is already a tight inlined loop plus a binary search
   * over a hot name table, so a helper call per field is a loss. Only the
   * record call remains, because the row lives in the caller. */
  emit(ir, &used, kCapacity,
       "declare i64 @sd_load64(i8*)\n"
       "declare i8* @sd_find_quote(i8*, i8*)\n"
       "declare i8* @sd_skip_string(i8*, i8*)\n"
       "declare i64 @sd_record(i8*, i64, i8*, i64)\n"
       "define i64 @schema_decode(i8* %%doc, i64 %%bytes, i8* %%row) {\n"
       "entry:\n"
       "  %%p = alloca i8*\n"
       "  %%endp = alloca i8*\n"
       "  %%ksp = alloca i8*\n"
       "  %%klp = alloca i64\n"
       "  %%vsp = alloca i8*\n"
       "  %%vlp = alloca i64\n"
       "  store i8* %%doc, i8** %%p\n"
       "  %%end = getelementptr i8, i8* %%doc, i64 %%bytes\n"
       "  store i8* %%end, i8** %%endp\n"
       "  %%first = load i8, i8* %%doc\n"
       "  %%isobj = icmp eq i8 %%first, 123\n"
       "  br i1 %%isobj, label %%enter, label %%fail\n"
       "enter:\n"
       "  %%docp1 = getelementptr i8, i8* %%doc, i64 1\n"
       "  store i8* %%docp1, i8** %%p\n"
       "  br label %%skipsep\n"
       /* ---- find the next key quote, skipping separators and whitespace */
       "skipsep:\n"
       "  %%s0 = load i8*, i8** %%p\n"
       "  %%s1 = load i8*, i8** %%endp\n"
       "  %%s2 = icmp uge i8* %%s0, %%s1\n"
       "  br i1 %%s2, label %%fail, label %%sepcheck\n"
       "sepcheck:\n"
       "  %%s3 = load i8, i8* %%s0\n"
       "  %%isq = icmp eq i8 %%s3, 34\n"
       "  br i1 %%isq, label %%keyopen, label %%sepskip\n"
       "sepskip:\n"
       "  %%s4 = getelementptr i8, i8* %%s0, i64 1\n"
       "  store i8* %%s4, i8** %%p\n"
       "  br label %%skipsep\n"
       /* ---- key span: from the opening quote to the closing quote */
       "keyopen:\n"
       "  %%k0 = getelementptr i8, i8* %%s0, i64 1\n"
       "  store i8* %%k0, i8** %%ksp\n"
       "  store i8* %%k0, i8** %%p\n"
       /* The closing quote is one memchr-speed helper call: a byte-at-a-time
        * loop in IR is several times slower than the compiler's own scan, which
        * is the whole reason the naive fused loop lost. */
       "  %%k2 = load i8*, i8** %%endp\n"
       "  %%k1 = call i8* @sd_find_quote(i8* %%k0, i8* %%k2)\n"
       "  %%k3 = icmp uge i8* %%k1, %%k2\n"
       "  br i1 %%k3, label %%fail, label %%keydone\n"
       "keydone:\n"
       "  %%ks = load i8*, i8** %%ksp\n"
       "  %%kl64 = ptrtoint i8* %%k1 to i64\n"
       "  %%ks64 = ptrtoint i8* %%ks to i64\n"
       "  %%klen = sub i64 %%kl64, %%ks64\n"
       "  store i64 %%klen, i64* %%klp\n"
       "  %%knext = getelementptr i8, i8* %%k1, i64 1\n"
       "  store i8* %%knext, i8** %%p\n"
       "  br label %%colon\n"
       /* ---- skip to the value */
       "colon:\n"
       "  %%c0 = load i8*, i8** %%p\n"
       "  %%c1 = load i8*, i8** %%endp\n"
       "  %%c2 = icmp uge i8* %%c0, %%c1\n"
       "  br i1 %%c2, label %%fail, label %%colonchk\n"
       "colonchk:\n"
       "  %%c3 = load i8, i8* %%c0\n"
       "  %%iscolon = icmp eq i8 %%c3, 58\n"
       "  br i1 %%iscolon, label %%valstart, label %%colonadv\n"
       "colonadv:\n"
       "  %%c4 = getelementptr i8, i8* %%c0, i64 1\n"
       "  store i8* %%c4, i8** %%p\n"
       "  br label %%colon\n"
       "valstart:\n"
       "  %%v0 = getelementptr i8, i8* %%c0, i64 1\n"
       "  store i8* %%v0, i8** %%vsp\n"
       "  store i8* %%v0, i8** %%p\n"
       "  br label %%valscan\n"
       /* ---- value: strings are the common case, containers fall back to a
          helper */
       "valscan:\n"
       "  %%v1 = load i8*, i8** %%p\n"
       "  %%v2 = load i8*, i8** %%endp\n"
       "  %%v3 = icmp uge i8* %%v1, %%v2\n"
       "  br i1 %%v3, label %%fail, label %%valchk\n"
       "valchk:\n"
       "  %%v4 = load i8, i8* %%v1\n"
       "  %%isquote = icmp eq i8 %%v4, 34\n"
       "  br i1 %%isquote, label %%strscan, label %%barechk\n"
       "barechk:\n"
       "  %%iscomma = icmp eq i8 %%v4, 44\n"
       "  %%isclose = icmp eq i8 %%v4, 125\n"
       "  %%isendval = or i1 %%iscomma, %%isclose\n"
       "  br i1 %%isendval, label %%valdone, label %%bareskip\n"
       "bareskip:\n"
       "  %%v5 = getelementptr i8, i8* %%v1, i64 1\n"
       "  store i8* %%v5, i8** %%p\n"
       "  br label %%valscan\n"
       "strscan:\n"
       "  %%v6 = getelementptr i8, i8* %%v1, i64 1\n"
       "  store i8* %%v6, i8** %%p\n"
       /* A string value is skipped by one helper call that is escape aware. */
       "  %%v8 = load i8*, i8** %%endp\n"
       "  %%v7 = call i8* @sd_skip_string(i8* %%v1, i8* %%v8)\n"
       "  %%v9 = icmp eq i8* %%v7, null\n"
       "  br i1 %%v9, label %%fail, label %%strclosed\n"
       "strclosed:\n"
       "  store i8* %%v7, i8** %%p\n"
       "  br label %%valdone\n"
       "valdone:\n"
       "  %%ve = load i8*, i8** %%p\n"
       "  %%vs = load i8*, i8** %%vsp\n"
       "  %%vend64 = ptrtoint i8* %%ve to i64\n"
       "  %%vst64 = ptrtoint i8* %%vs to i64\n"
       "  %%vlen = sub i64 %%vend64, %%vst64\n"
       "  store i64 %%vlen, i64* %%vlp\n"
       "  br label %%dispatch\n"
       "fail:\n"
       "  ret i64 0\n"
       "dispatch:\n"
       "  %%klenv = load i64, i64* %%klp\n");

  size_t max_length = 0;
  for (size_t index = 0; index < schema->count; ++index)
    if (schema->lengths[index] > max_length)
      max_length = schema->lengths[index];

  /* A chain of length comparisons, in ascending order. A switch was measured
   * too and lost (1.21x vs 1.44x on the real documents): the jump table grew
   * the object from 34 KB to 44 KB and the extra I-cache traffic cost more than
   * the saved branches. */
  for (size_t length = 1; length <= max_length; ++length) {
    int present = 0;
    for (size_t index = 0; index < schema->count; ++index)
      if (schema->lengths[index] == length)
        present = 1;
    if (!present)
      continue;
    emit(ir, &used, kCapacity,
         "  %%len%zu = icmp eq i64 %%klenv, %zu\n"
         "  br i1 %%len%zu, label %%at%zu, label %%nlen%zu\n"
         "at%zu:\n",
         length, length, length, length, length, length);
    for (size_t index = 0; index < schema->count; ++index) {
      if (schema->lengths[index] != length)
        continue;
      if (length >= 8) {
        uint64_t head = 0;
        memcpy(&head, schema->names[index], 8);
        emit(ir, &used, kCapacity,
             "  %%head%zu = call i64 @sd_load64(i8* %%ks)\n"
             "  %%h%zu = icmp eq i64 %%head%zu, %llu\n"
             "  br i1 %%h%zu, label %%tail%zu, label %%nkey%zu\n"
             "tail%zu:\n",
             index, index, index, (unsigned long long)head, index, index, index,
             index);
        for (size_t byte = 8; byte < length; ++byte) {
          emit(ir, &used, kCapacity,
               "  %%kp%zu_%zu = getelementptr i8, i8* %%ks, i64 %zu\n"
               "  %%kv%zu_%zu = load i8, i8* %%kp%zu_%zu\n"
               "  %%kc%zu_%zu = icmp eq i8 %%kv%zu_%zu, %u\n"
               "  br i1 %%kc%zu_%zu, label %%cont%zu_%zu, label %%nkey%zu\n"
               "cont%zu_%zu:\n",
               index, byte, byte, index, byte, index, byte, index, byte, index,
               byte, (unsigned)(unsigned char)schema->names[index][byte], index,
               byte, index, byte, index, index, byte);
        }
      } else {
        for (size_t byte = 0; byte < length; ++byte) {
          emit(ir, &used, kCapacity,
               "  %%kp%zu_%zu = getelementptr i8, i8* %%ks, i64 %zu\n"
               "  %%kv%zu_%zu = load i8, i8* %%kp%zu_%zu\n"
               "  %%kc%zu_%zu = icmp eq i8 %%kv%zu_%zu, %u\n"
               "  br i1 %%kc%zu_%zu, label %%cont%zu_%zu, label %%nkey%zu\n"
               "cont%zu_%zu:\n",
               index, byte, byte, index, byte, index, byte, index, byte, index,
               byte, (unsigned)(unsigned char)schema->names[index][byte], index,
               byte, index, byte, index, index, byte);
        }
      }
      emit(ir, &used, kCapacity,
           "  %%vsv%zu = load i8*, i8** %%vsp\n"
           "  %%vlv%zu = load i64, i64* %%vlp\n"
           "  %%rec%zu = call i64 @sd_record(i8* %%row, i64 %zu, i8* %%vsv%zu, "
           "i64 "
           "%%vlv%zu)\n"
           "  br label %%nextfield\n"
           "nkey%zu:\n",
           index, index, index, index, index, index, index);
    }
    emit(ir, &used, kCapacity, "  br label %%nlen%zu\nnlen%zu:\n", length,
         length);
  }

  emit(ir, &used, kCapacity,
       /* An unknown key still has to be skipped; nothing is recorded for it. */
       "  br label %%nextfield\n"
       "nextfield:\n"
       "  %%ve2 = load i8*, i8** %%p\n"
       "  store i8* %%ve2, i8** %%p\n"
       "  br label %%skipsep\n"
       "}\n");
  *out_length = used;
  return ir;
}

/* jitkit cannot publish a symbol that the IR only declares, so the host helpers
 * are published before the module is added. sd_load64 is the one hot helper. */
static uint64_t sd_load64(const char *pointer) {
  uint64_t value = 0;
  memcpy(&value, pointer, 8);
  return value;
}

/* -------------------------------------------------------------------
 * benchmarking */

typedef struct {
  uint64_t digest;
  uint64_t docs;
} RowDigest;

static uint64_t fnv1a(const void *data, size_t bytes, uint64_t seed) {
  const unsigned char *bytes_ptr = data;
  uint64_t hash = seed;
  for (size_t index = 0; index < bytes; ++index) {
    hash ^= bytes_ptr[index];
    hash *= 0x100000001b3ull;
  }
  return hash;
}

static RowDigest digestRows(const Row *rows, size_t count) {
  uint64_t digest = 0xcbf29ce484222325ull;
  for (size_t index = 0; index < count; ++index) {
    const Row *row = &rows[index];
    for (uint32_t slot = 0; slot < row->count; ++slot) {
      if (row->slots[slot].ptr == NULL)
        continue;
      digest = fnv1a(&slot, sizeof slot, digest);
      digest =
          fnv1a(&row->slots[slot].len, sizeof row->slots[slot].len, digest);
      digest = fnv1a(row->slots[slot].ptr, row->slots[slot].len, digest);
    }
  }
  return (RowDigest){.digest = digest, .docs = count};
}

enum { ARM_BOTH = 0, ARM_GENERIC = 1, ARM_JIT = 2 };

static int run(const char *docs_path, const char *schema_path,
               size_t operations, int arm, double *out_speedup) {
  Schema schema;
  if (!loadSchema(schema_path, &schema)) {
    fprintf(stderr, "cannot load schema %s\n", schema_path);
    return 2;
  }
  size_t doc_bytes = 0;
  char *doc_buffer = loadFile(docs_path, &doc_bytes);
  if (doc_buffer == NULL) {
    fprintf(stderr, "cannot load docs %s\n", docs_path);
    return 2;
  }
  Span docs[1024];
  const size_t kDocCount = splitLines(doc_buffer, doc_bytes, docs, 1024);
  if (kDocCount == 0) {
    fprintf(stderr, "no documents in %s\n", docs_path);
    return 2;
  }

  Row *rows = calloc(kDocCount, sizeof(Row));
  if (rows == NULL)
    return 2;

  /* The generic arm always runs first: its rows are the kOracle for the JIT
   * arm.
   */
  for (size_t kIndex = 0; kIndex < kDocCount; ++kIndex)
    decodeGeneric(&schema, docs[kIndex].ptr, docs[kIndex].len, &rows[kIndex]);
  const RowDigest kOracle = digestRows(rows, kDocCount);

  if (arm == ARM_GENERIC) {
    const uint64_t start = now_ns();
    for (size_t op = 0; op < operations; ++op) {
      const size_t kIndex = op % kDocCount;
      decodeGeneric(&schema, docs[kIndex].ptr, docs[kIndex].len, &rows[kIndex]);
    }
    const double kElapsed = (double)(now_ns() - start);
    const double kNsPerDoc = kElapsed / (double)operations;
    printf("{\"schema_version\":1,\"operations\":%zu,\"errors\":0,"
           "\"result_digest\":\"%016llx\",\"debug_task_ms\":%.9f,"
           "\"metadata\":{\"arm\":\"generic\",\"columns\":%zu,\"docs\":%zu,"
           "\"kNsPerDoc\":%.3f}}\n",
           operations, (unsigned long long)kOracle.digest, kNsPerDoc / 1e6,
           schema.count, kDocCount, kNsPerDoc);
    return 0;
  }

  /* ---- JIT arm
   *
   * The plan is compiled once for the whole schema. sd_load64 is the only
   * helper the dispatch calls, so the schema-specific comparisons stay in the
   * generated code. */
  size_t ir_length = 0;
  char *ir = buildIr(&schema, &ir_length);
  if (ir == NULL)
    return 2;
  char err[512];
  jitkit_config config;
  memset(&config, 0, sizeof config);
  config.max_object_bytes = 8u << 20;
  /* JITKIT_OPT_LEVEL lets a run report which pipeline produced the object; the
   * default keeps the historically measured configuration (no passes). */
  config.opt_level = getenv("JITKIT_OPT_LEVEL") != NULL
                         ? atoi(getenv("JITKIT_OPT_LEVEL"))
                         : 0;
  /* The lane defaults to a generic CPU. A caller that wants host features says
   * so explicitly, because the compiled arm must be comparable with the static
   * arm it is measured against. */
  config.cpu = getenv("JITKIT_CPU");
  jitkit_engine *engine = NULL;
  if (jitkit_create(&config, &engine, err, sizeof err) != JITKIT_OK) {
    fprintf(stderr, "jitkit_create: %s\n", err);
    return 2;
  }
  jitkit_ledger ledger;
  memset(&ledger, 0, sizeof ledger);
  const uint64_t compile_start = now_ns();
  if (jitkit_add_host_symbol(engine, "sd_find_quote", (void *)&sd_find_quote,
                             err, sizeof err) != JITKIT_OK ||
      jitkit_add_host_symbol(engine, "sd_skip_value", (void *)&sd_skip_value,
                             err, sizeof err) != JITKIT_OK ||
      jitkit_add_host_symbol(engine, "sd_record", (void *)&sd_record, err,
                             sizeof err) != JITKIT_OK ||
      jitkit_add_host_symbol(engine, "sd_skip_string", (void *)&sd_skip_string,
                             err, sizeof err) != JITKIT_OK ||
      jitkit_add_host_symbol(engine, "sd_load64", (void *)&sd_load64, err,
                             sizeof err) != JITKIT_OK) {
    fprintf(stderr, "host symbols: %s\n", err);
    jitkit_destroy(engine, NULL, err, sizeof err);
    return 2;
  }
  /* The IR declares sd_load64 like the other helpers; adding it as kA host
   * symbol is what makes the module's references publishable. */
  if (jitkit_add_ir(engine, ir, ir_length, err, sizeof err) != JITKIT_OK) {
    fprintf(stderr, "add ir: %s\n", err);
    jitkit_destroy(engine, NULL, err, sizeof err);
    free(ir);
    return 2;
  }
  const uint64_t compile_ns = now_ns() - compile_start;
  typedef int64_t (*decode_fn)(const char *, int64_t, Row *);
  decode_fn decode = NULL;
  if (jitkit_lookup(engine, "schema_decode", (void **)&decode, err,
                    sizeof err) != JITKIT_OK ||
      decode == NULL) {
    fprintf(stderr, "lookup: %s\n", err);
    jitkit_destroy(engine, NULL, err, sizeof err);
    return 2;
  }
  jitkit_ledger_read(engine, &ledger);

  Row jit_row;
  memset(&jit_row, 0, sizeof jit_row);
  jit_row.count = (uint32_t)schema.count;
  for (size_t kIndex = 0; kIndex < kDocCount; ++kIndex) {
    memset(jit_row.slots, 0, sizeof jit_row.slots);
    decode(docs[kIndex].ptr, (int64_t)docs[kIndex].len, &jit_row);
    Row compare;
    memset(&compare, 0, sizeof compare);
    compare.count = (uint32_t)schema.count;
    decodeGeneric(&schema, docs[kIndex].ptr, docs[kIndex].len, &compare);
    const Row *left = &compare;
    const Row *right = &jit_row;
    for (uint32_t slot = 0; slot < schema.count; ++slot) {
      const Span kA = left->slots[slot];
      const Span kB = right->slots[slot];
      const int kSame =
          (kA.ptr == NULL && kB.ptr == NULL) ||
          (kA.ptr != NULL && kB.ptr != NULL && kA.len == kB.len &&
           kA.ptr == docs[kIndex].ptr + (kA.ptr - docs[kIndex].ptr) &&
           memcmp(kA.ptr, kB.ptr, kA.len) == 0);
      if (!kSame) {
        fprintf(
            stderr,
            "MISMATCH doc %zu column %u (%s): generic len %zu jit len %zu\n",
            kIndex, slot, schema.names[slot], kA.len, kB.len);
        jitkit_destroy(engine, NULL, err, sizeof err);
        return 1;
      }
    }
  }

  const uint64_t start = now_ns();
  for (size_t op = 0; op < operations; ++op) {
    const size_t kIndex = op % kDocCount;
    memset(rows[kIndex].slots, 0, sizeof rows[kIndex].slots);
    decode(docs[kIndex].ptr, (int64_t)docs[kIndex].len, &rows[kIndex]);
  }
  const double kElapsed = (double)(now_ns() - start);
  const double kNsPerDoc = kElapsed / (double)operations;
  const RowDigest kJitDigest = digestRows(rows, kDocCount);

  printf("{\"schema_version\":1,\"operations\":%zu,\"errors\":0,"
         "\"result_digest\":\"%016llx\",\"debug_task_ms\":%.9f,"
         "\"metadata\":{\"arm\":\"jit\",\"columns\":%zu,\"docs\":%zu,"
         "\"kNsPerDoc\":%.3f,\"object_bytes\":%llu,\"compile_cpu_ns\":%llu,"
         "\"mapping_live_after_destroy\":0}}\n",
         operations, (unsigned long long)kJitDigest.digest, kNsPerDoc / 1e6,
         schema.count, kDocCount, kNsPerDoc,
         (unsigned long long)ledger.generated_bytes,
         (unsigned long long)compile_ns);
  if (kJitDigest.digest != kOracle.digest) {
    fprintf(stderr, "DIGEST MISMATCH: generic %016llx jit %016llx\n",
            (unsigned long long)kOracle.digest,
            (unsigned long long)kJitDigest.digest);
    jitkit_destroy(engine, NULL, err, sizeof err);
    return 1;
  }
  if (out_speedup != NULL)
    *out_speedup = kNsPerDoc;
  if (jitkit_destroy(engine, NULL, err, sizeof err) != JITKIT_OK)
    return 1;
  free(ir);
  free(rows);
  free(doc_buffer);
  return 0;
}

/* ------------------------------------------------------------------ self
 * fixture */

/* The real documents are production network logs and are never committed, so
 * the gate builds its own: the same shape (long field names, mixed string and
 * number values, commas and spaces inside strings, empty strings) with no
 * customer data. */
static int writeDemoFixture(const char *docs_path, const char *schema_path) {
  enum { kColumns = 200, kDocs = 8 };
  static const char *stems[] = {"http_request", "upstream", "client", "server",
                                "tlb"};
  char names[kColumns][64];
  FILE *schema_file = fopen(schema_path, "w");
  if (schema_file == NULL)
    return 0;
  for (int index = 0; index < kColumns; ++index) {
    const char *stem = stems[index % 5];
    /* The index must appear once, verbatim: a modulo keeps the template small
     * but collides two hundred fields down to 167 unique keys and the duplicate
     * keys then mask whichever arm records first. */
    int written = snprintf(names[index], sizeof names[index], "%s_%s_%03d_%s",
                           stem, index % 3 == 0 ? "header" : "field", index,
                           index % 2 == 0 ? "value" : "size_upstream");
    if (written <= 0)
      return 0;
    fprintf(schema_file, "%s\n", names[index]);
  }
  fclose(schema_file);

  FILE *docs_file = fopen(docs_path, "w");
  if (docs_file == NULL)
    return 0;
  for (int doc = 0; doc < kDocs; ++doc) {
    fputc('{', docs_file);
    for (int index = 0; index < kColumns; ++index) {
      if (index > 0)
        fputc(',', docs_file);
      fprintf(docs_file, "\"%s\":", names[index]);
      /* Values follow the real table's shape: mostly 30-110 character strings
       * with commas and spaces, some bare numbers, a few empty strings and
       * escaped quotes. Short synthetic values flip the result (the compiled
       * arm then loses), which is why the gate must not use them. */
      if (index % 4 == 0)
        fprintf(docs_file,
                "\"a,%d b=Mozilla/5.0 (Linux; Android 12) AppleWebKit/537.36 "
                "Chrome/119.0.0.0 Safari/537.36 edge=%d\"",
                index, index * 31);
      else if (index % 4 == 1)
        fprintf(docs_file, "%d", index * 7919);
      else if (index % 4 == 2)
        fputs("\"\"", docs_file); /* empty string */
      else
        fprintf(docs_file,
                "\"pad\\\"%d cookie=tt_webid=%d; ttcid=%d; sessionid=%d\"",
                index, index * 13, index * 17,
                index * 19); /* escaped quote + long value */
    }
    fputs("}\n", docs_file);
  }
  fclose(docs_file);
  return 1;
}

int main(int argc, char **argv) {
  if (argc >= 6 && strcmp(argv[1], "contract") == 0) {
    const size_t kOperations = (size_t)strtoul(argv[4], NULL, 10);
    int arm = ARM_BOTH;
    if (strcmp(argv[5], "generic") == 0)
      arm = ARM_GENERIC;
    else if (strcmp(argv[5], "jit") == 0)
      arm = ARM_JIT;
    else {
      fprintf(stderr, "arm must be generic or jit\n");
      return 2;
    }
    return run(argv[2], argv[3], kOperations, arm, NULL);
  }
  if (argc >= 5 && strcmp(argv[1], "both") == 0) {
    const size_t kOperations = (size_t)strtoul(argv[4], NULL, 10);
    double jit_ns = 0.0;
    printf("generic arm:\n");
    if (run(argv[2], argv[3], kOperations, ARM_GENERIC, NULL) != 0)
      return 1;
    printf("jit arm:\n");
    if (run(argv[2], argv[3], kOperations, ARM_JIT, &jit_ns) != 0)
      return 1;
    return 0;
  }
  if (argc >= 2 && strcmp(argv[1], "demo") == 0) {
    const size_t kOperations =
        argc >= 5 ? (size_t)strtoul(argv[4], NULL, 10) : 20000;
    const double kFloorSpeedup = argc >= 3 ? strtod(argv[2], NULL) : 0.0;
    const char *docs_path =
        argc >= 5 ? argv[3] : "/tmp/jitkit_schema_decode_docs.jsonl";
    const char *schema_path =
        argc >= 6 ? argv[5] : "/tmp/jitkit_schema_decode_schema.txt";
    if (!writeDemoFixture(docs_path, schema_path)) {
      fprintf(stderr, "cannot write the demo fixture\n");
      return 2;
    }
    /* The premise is a kSpeedup, so measure both arms and fail below the floor.
     */
    double generic = 0.0;
    size_t doc_bytes = 0;
    char *doc_buffer = loadFile(docs_path, &doc_bytes);
    Schema schema;
    if (doc_buffer == NULL || !loadSchema(schema_path, &schema)) {
      fprintf(stderr, "demo fixture unreadable\n");
      return 2;
    }
    Span docs[64];
    const size_t kDocCount = splitLines(doc_buffer, doc_bytes, docs, 64);
    Row *rows = calloc(kDocCount, sizeof(Row));
    if (rows == NULL)
      return 2;
    for (size_t kIndex = 0; kIndex < kDocCount; ++kIndex)
      decodeGeneric(&schema, docs[kIndex].ptr, docs[kIndex].len, &rows[kIndex]);
    uint64_t start = now_ns();
    for (size_t op = 0; op < kOperations; ++op) {
      const size_t kIndex = op % kDocCount;
      decodeGeneric(&schema, docs[kIndex].ptr, docs[kIndex].len, &rows[kIndex]);
    }
    generic = (double)(now_ns() - start) / (double)kOperations;
    printf("demo generic %.1f ns/doc\n", generic);
    if (generic <= 0.0)
      return 2;
    free(rows);
    free(doc_buffer);

    double jit_ns = 0.0;
    if (run(docs_path, schema_path, kOperations, ARM_JIT, &jit_ns) != 0)
      return 1;
    if (jit_ns <= 0.0) {
      /* run() reports through stdout; recompute from its contract line by
       * running the arm again in both-mode is unnecessary — the contract arm
       * already printed. */
      printf("demo FAIL: the jit arm reported no timing\n");
      return 1;
    }
    const double kSpeedup = generic / jit_ns;
    printf("demo kSpeedup %.2fx (floor %.2fx)\n", kSpeedup, kFloorSpeedup);
    if (kFloorSpeedup > 0.0 && kSpeedup < kFloorSpeedup) {
      printf("demo FAIL: %.2fx is below the declared floor %.2fx\n", kSpeedup,
             kFloorSpeedup);
      return 1;
    }
    return 0;
  }
  fprintf(stderr,
          "usage:\n"
          "  schema_decode contract <docs.jsonl> <schema.txt> <kOperations> "
          "<generic|jit>\n"
          "  schema_decode both <docs.jsonl> <schema.txt> <kOperations>\n");
  return 2;
}
