// Plan emitters. Plain C, no LLVM headers: the development toolchain gates it.

#include "jitkit_plan.h"

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define JITKIT_PLAN_MAX_KEY_BYTES 64u

typedef struct {
  char *buffer;
  size_t capacity;
  size_t used;
  int overflow;
} PlanWriter;

static void write_text(PlanWriter *writer, const char *format, ...) {
  va_list arguments;
  int written;
  if (writer->overflow)
    return;
  va_start(arguments, format);
  written = vsnprintf(writer->buffer + writer->used,
                      writer->capacity - writer->used, format, arguments);
  va_end(arguments);
  if (written < 0 || (size_t)written >= writer->capacity - writer->used) {
    writer->overflow = 1;
    return;
  }
  writer->used += (size_t)written;
}

/* Emit the byte-exact tail of a key: one load, one compare and one branch per
 * byte, so a shared 8-byte head cannot report a false match. */
static void write_tail(PlanWriter *writer, size_t index, const char *bytes,
                       size_t length, size_t first) {
  size_t byte;
  for (byte = first; byte < length; ++byte) {
    write_text(writer,
               "  %%p%zu_%zu = getelementptr i8, i8* %%key, i64 %zu\n"
               "  %%v%zu_%zu = load i8, i8* %%p%zu_%zu\n"
               "  %%c%zu_%zu = icmp eq i8 %%v%zu_%zu, %u\n"
               "  br i1 %%c%zu_%zu, label %%cont%zu_%zu, label %%nkey%zu\n"
               "cont%zu_%zu:\n",
               index, byte, byte, index, byte, index, byte, index, byte, index,
               byte, (unsigned)(unsigned char)bytes[byte], index, byte, index,
               byte, index, index, byte);
  }
}

size_t jitkit_plan_emit_keymatch(const jitkit_plan_key *keys, size_t count,
                                 char *out, size_t capacity) {
  PlanWriter writer = {.buffer = out, .capacity = capacity, .used = 0,
                       .overflow = 0};
  size_t length;
  size_t index;

  if (keys == NULL || count == 0 || out == NULL || capacity == 0)
    return 0;
  for (index = 0; index < count; ++index) {
    if (keys[index].bytes == NULL || keys[index].length == 0 ||
        keys[index].length > JITKIT_PLAN_MAX_KEY_BYTES)
      return 0;
  }

  write_text(&writer,
             "declare i64 @jitkit_km_load64(i8*)\n"
             "define i32 @km_match(i8* %%key, i64 %%len) {\n"
             "entry:\n"
             "  %%head = call i64 @jitkit_km_load64(i8* %%key)\n");

  for (length = 1; length <= JITKIT_PLAN_MAX_KEY_BYTES; ++length) {
    int present = 0;
    for (index = 0; index < count; ++index)
      if (keys[index].length == length)
        present = 1;
    if (!present)
      continue;
    write_text(&writer,
               "  %%len%zu = icmp eq i64 %%len, %zu\n"
               "  br i1 %%len%zu, label %%at%zu, label %%nlen%zu\n"
               "at%zu:\n",
               length, length, length, length, length, length);
    for (index = 0; index < count; ++index) {
      if (keys[index].length != length)
        continue;
      if (length >= 8) {
        uint64_t head = 0;
        memcpy(&head, keys[index].bytes, 8);
        /* The head compare only decides whether the tail is worth checking: a
         * matching first eight bytes is not a match. Two keys can share it. */
        write_text(&writer,
                   "  %%h%zu = icmp eq i64 %%head, %llu\n"
                   "  br i1 %%h%zu, label %%tail%zu, label %%nkey%zu\n"
                   "tail%zu:\n",
                   index, (unsigned long long)head, index, index, index, index);
        write_tail(&writer, index, keys[index].bytes, length, 8);
      } else {
        write_tail(&writer, index, keys[index].bytes, length, 0);
      }
      write_text(&writer, "  ret i32 %zu\nnkey%zu:\n", index, index);
    }
    write_text(&writer, "  br label %%nlen%zu\nnlen%zu:\n", length, length);
  }
  write_text(&writer, "  ret i32 -1\n}\n");

  if (writer.overflow) {
    /* Report the failure, not a truncated plan: a caller that compiled the
     * truncated text would get a matcher that rejects real keys. */
    if (capacity > 0)
      out[capacity - 1] = '\0';
    return 0;
  }
  return writer.used;
}
