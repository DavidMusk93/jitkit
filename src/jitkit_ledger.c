// The lane's plan-independent C core: map parsing and ledger arithmetic.
//
// Nothing in this file includes an LLVM header, so the development toolchain
// (Fil-C) compiles and runs it, and the ledger's arithmetic is gated by a test
// that does not need libLLVM.

#include "jitkit_core.h"

#include <string.h>

/* One /proc/<pid>/maps line looks like:
 *
 *   7f2c1a000000-7f2c1a001000 r-xp 00000000 00:00 0
 *   55d3f0e3d000-55d3f0e5e000 r-xp 00000000 fd:01 1234567  /usr/bin/tool
 *
 * The address range is hex, the fourth character of the permission field says
 * whether the mapping is executable, and a path (if any) starts after the
 * inode column. Generated code is anonymous: it has no path.
 */
uint64_t jitkit_maps_executable_bytes(const char *text, size_t length) {
  uint64_t total = 0;
  size_t cursor = 0;

  if (text == NULL)
    return 0;

  while (cursor < length) {
    size_t line_end = cursor;
    size_t field = cursor;
    uint64_t start = 0;
    uint64_t end = 0;
    int digits = 0;
    int executable = 0;
    int has_path = 0;

    while (line_end < length && text[line_end] != '\n')
      line_end += 1;

    /* start (hex) */
    while (field < line_end && text[field] != '-') {
      const char c = text[field];
      uint64_t digit;
      if (c >= '0' && c <= '9')
        digit = (uint64_t)(c - '0');
      else if (c >= 'a' && c <= 'f')
        digit = (uint64_t)(c - 'a' + 10);
      else if (c >= 'A' && c <= 'F')
        digit = (uint64_t)(c - 'A' + 10);
      else
        break;
      start = start * 16u + digit;
      digits += 1;
      field += 1;
    }
    if (digits == 0 || field >= line_end || text[field] != '-') {
      cursor = line_end + 1;
      continue;
    }
    field += 1;

    /* end (hex) */
    digits = 0;
    while (field < line_end && text[field] != ' ') {
      const char c = text[field];
      uint64_t digit;
      if (c >= '0' && c <= '9')
        digit = (uint64_t)(c - '0');
      else if (c >= 'a' && c <= 'f')
        digit = (uint64_t)(c - 'a' + 10);
      else if (c >= 'A' && c <= 'F')
        digit = (uint64_t)(c - 'A' + 10);
      else
        break;
      end = end * 16u + digit;
      digits += 1;
      field += 1;
    }
    if (digits == 0 || end <= start) {
      cursor = line_end + 1;
      continue;
    }

    /* permission field: r w x p */
    while (field < line_end && text[field] == ' ')
      field += 1;
    if (field + 2 < line_end && text[field + 2] == 'x')
      executable = 1;

    /* The path column, when present, starts after the inode column. Anything
     * after the permission field that begins with '/' is file-backed text. */
    {
      size_t probe = field;
      while (probe + 1 < line_end) {
        if (text[probe] == ' ' && text[probe + 1] == '/') {
          has_path = 1;
          break;
        }
        probe += 1;
      }
    }

    if (executable && !has_path)
      total += end - start;

    cursor = line_end + 1;
  }
  return total;
}

void jitkit_ledger_footprint(uint64_t before, uint64_t after,
                             uint64_t page_bytes, jitkit_ledger *out) {
  if (out == NULL)
    return;
  if (page_bytes == 0)
    page_bytes = 4096;
  if (after > before) {
    const uint64_t growth = after - before;
    out->mapping_bytes = growth;
    out->mapping_live = (growth + page_bytes - 1) / page_bytes;
  } else {
    out->mapping_bytes = 0;
    out->mapping_live = 0;
  }
}
