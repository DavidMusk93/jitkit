/* jitkit: the lane, in C. See include/jitkit.h for the contract.
 *
 * Practices this file encodes, in the order the code applies them:
 *   * ORC v2 LLJIT through the LLVM C API only. No C++ in this repository.
 *   * one LLJIT per lane, so a lane's mappings are released together.
 *   * the object's target triple and data layout are attached before any pass
 *     runs, and the declared optimization pipeline runs before codegen.
 *   * module verification, an object size bound and an object identity hash
 *     before anything is mapped.
 *   * an explicit symbol surface: only jitkit_add_host_symbol entries resolve.
 *   * a mapping ledger read from /proc/self/maps, so "teardown returned the
 *     pages" is observed by the kernel rather than asserted by the lane.
 */
#include "jitkit.h"
#include "jitkit_core.h"
#include "jitkit_ir.h"

#include <llvm-c/Analysis.h>
#include <llvm-c/Core.h>
#include <llvm-c/Error.h>
#include <llvm-c/IRReader.h>
#include <llvm-c/LLJIT.h>
#include <llvm-c/Orc.h>
#include <llvm-c/Target.h>
#include <llvm-c/TargetMachine.h>
#include <llvm-c/Transforms/PassBuilder.h>

/* Version macros only; this header defines no types and needs no C++. */
#include <llvm/Config/llvm-config.h>

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define JITKIT_PAGE_BYTES 4096u
#define JITKIT_TRIPLE_MAX JITKIT_TARGET_TRIPLE_BYTES
#define JITKIT_FEATURES_MAX JITKIT_TARGET_FEATURE_BYTES

struct jitkit_engine {
  LLVMOrcLLJITRef jit;
  LLVMTargetMachineRef machine;
  char triple[JITKIT_TRIPLE_MAX];
  char cpu[JITKIT_TARGET_CPU_BYTES];
  char features[JITKIT_FEATURES_MAX];
  /* Published host symbols. The lane resolves nothing else. */
  char **symbols;
  size_t symbol_count;
  size_t symbol_capacity;
  uint64_t max_object_bytes;
  int opt_level;
  int has_pipeline;
  char pipeline[JITKIT_PIPELINE_BYTES];
  /* Kernel-observed executable mapping totals, in bytes. */
  uint64_t mapping_baseline;
  uint64_t mapping_peak;
  jitkit_ledger counters;
};

static void set_error(char *err, size_t errlen, const char *message) {
  if (err == NULL || errlen == 0)
    return;
  snprintf(err, errlen, "%s", message);
}

/* Consumes the error reference and reports it. */
static jitkit_status report_error(LLVMErrorRef error, char *err,
                                  size_t errlen) {
  char *message = LLVMGetErrorMessage(error);
  if (message != NULL) {
    set_error(err, errlen, message);
    LLVMDisposeErrorMessage(message);
  } else {
    set_error(err, errlen, "llvm reported an error without a message");
  }
  return JITKIT_LLVM_ERROR;
}

static uint64_t process_cpu_ns(void) {
  struct timespec value;
  clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &value);
  return (uint64_t)value.tv_sec * 1000000000ull + (uint64_t)value.tv_nsec;
}

static uint64_t fnv1a64(const char *data, size_t length) {
  uint64_t hash = 0xcbf29ce484222325ull;
  size_t index;
  for (index = 0; index < length; ++index) {
    hash ^= (uint64_t)(unsigned char)data[index];
    hash *= 0x100000001b3ull;
  }
  return hash;
}

/* ---------------------------------------------------------------- mapping
 *
 * The ledger reads the process's own mapping table. JITLink maps generated code
 * as anonymous executable pages, so the sum of those pages is the lane's code
 * footprint as the kernel reports it. That is deliberately not a hook inside
 * the allocator: a wrapper can only prove that the path it wraps ran, while
 * this reads the same table the kernel would use to decide whether the pages
 * are still there.
 *
 * Boundary: the counter is process-wide. Two lanes mapping code at the same
 * time are attributed to whichever lane measures the difference, and a lane
 * that leaves pages behind shows up as net growth against its own baseline.
 */

static uint64_t read_executable_mappings(void) {
  FILE *maps = fopen("/proc/self/maps", "re");
  char *text = NULL;
  size_t used = 0;
  size_t capacity = 0;
  uint64_t total;

  if (maps == NULL)
    return 0;
  for (;;) {
    size_t read;
    if (used == capacity) {
      size_t grown = capacity == 0 ? 65536 : capacity * 2;
      char *next = realloc(text, grown);
      if (next == NULL)
        break;
      text = next;
      capacity = grown;
    }
    read = fread(text + used, 1, capacity - used, maps);
    used += read;
    if (read == 0)
      break;
  }
  fclose(maps);
  total = jitkit_maps_executable_bytes(text, used);
  free(text);
  return total;
}

static void mapping_observe(jitkit_engine *engine) {
  uint64_t current = read_executable_mappings();
  if (current > engine->mapping_peak)
    engine->mapping_peak = current;
  jitkit_ledger_footprint(engine->mapping_baseline, current, JITKIT_PAGE_BYTES,
                          &engine->counters);
}

/* ------------------------------------------------------------- symbol surface
 */

static int is_published(const jitkit_engine *engine, const char *name) {
  size_t index;
  for (index = 0; index < engine->symbol_count; ++index)
    if (strcmp(engine->symbols[index], name) == 0)
      return 1;
  return 0;
}

static int remember_symbol(jitkit_engine *engine, const char *name, char *err,
                           size_t errlen) {
  if (engine->symbol_count == engine->symbol_capacity) {
    size_t capacity =
        engine->symbol_capacity == 0 ? 8 : engine->symbol_capacity * 2;
    char **grown = realloc(engine->symbols, capacity * sizeof *grown);
    if (grown == NULL) {
      set_error(err, errlen, "out of memory while recording a host symbol");
      return 0;
    }
    engine->symbols = grown;
    engine->symbol_capacity = capacity;
  }
  engine->symbols[engine->symbol_count] = strdup(name);
  if (engine->symbols[engine->symbol_count] == NULL) {
    set_error(err, errlen, "out of memory while recording a host symbol");
    return 0;
  }
  engine->symbol_count += 1;
  return 1;
}

/* ------------------------------------------------------------ compilation */

/* Attach the engine's triple and data layout: the optimizer needs both, and a
 * module parsed from text usually carries neither. */
static void apply_module_target(jitkit_engine *engine, LLVMModuleRef module) {
  LLVMTargetDataRef layout = LLVMCreateTargetDataLayout(engine->machine);
  char *layout_text = LLVMCopyStringRepOfTargetData(layout);
  LLVMSetTarget(module, engine->triple);
  if (layout_text != NULL) {
    LLVMSetDataLayout(module, layout_text);
    LLVMDisposeMessage(layout_text);
  }
  LLVMDisposeTargetData(layout);
}

static int symbol_surface_is_clean(jitkit_engine *engine, LLVMModuleRef module,
                                   char *err, size_t errlen) {
  LLVMValueRef function = LLVMGetFirstFunction(module);
  while (function != NULL) {
    const char *name = LLVMGetValueName(function);
    if (LLVMIsDeclaration(function) && LLVMGetFirstUse(function) != NULL &&
        name != NULL && strncmp(name, "llvm.", 5) != 0 &&
        !is_published(engine, name)) {
      if (err != NULL && errlen > 0)
        snprintf(err, errlen,
                 "unpublished symbol referenced: %s; publish it with "
                 "jitkit_add_host_symbol first",
                 name);
      return 0;
    }
    function = LLVMGetNextFunction(function);
  }
  LLVMValueRef global = LLVMGetFirstGlobal(module);
  while (global != NULL) {
    const char *name = LLVMGetValueName(global);
    if (LLVMIsDeclaration(global) && LLVMGetFirstUse(global) != NULL &&
        name != NULL && !is_published(engine, name)) {
      if (err != NULL && errlen > 0)
        snprintf(err, errlen,
                 "unpublished global referenced: %s; publish it with "
                 "jitkit_add_host_symbol first",
                 name);
      return 0;
    }
    global = LLVMGetNextGlobal(global);
  }
  return 1;
}

static jitkit_status verify_module(jitkit_engine *engine, LLVMModuleRef module,
                                   char *err, size_t errlen) {
  char *reason = NULL;
  if (LLVMVerifyModule(module, LLVMReturnStatusAction, &reason)) {
    if (reason != NULL) {
      set_error(err, errlen, reason);
      LLVMDisposeMessage(reason);
    } else {
      set_error(err, errlen, "module failed verification");
    }
    return JITKIT_LLVM_ERROR;
  }
  if (reason != NULL)
    LLVMDisposeMessage(reason);
  apply_module_target(engine, module);
  return JITKIT_OK;
}

/* LLVM's default per-module pipeline. Level 0 is a deliberate no-op: callers
 * that measured unoptimized IR keep measuring it, and a receipt says which
 * level produced the object. */
static jitkit_status optimize_module(jitkit_engine *engine,
                                     LLVMModuleRef module, char *err,
                                     size_t errlen) {
  const char *pipeline = "default<O2>";
  LLVMPassBuilderOptionsRef options;
  if (engine->has_pipeline)
    pipeline = engine->pipeline;
  else if (engine->opt_level <= 0)
    return JITKIT_OK;
  else if (engine->opt_level == 1)
    pipeline = "default<O1>";
  else if (engine->opt_level >= 3)
    pipeline = "default<O3>";
  options = LLVMCreatePassBuilderOptions();
  if (options == NULL) {
    set_error(err, errlen, "cannot create pass builder options");
    return JITKIT_LLVM_ERROR;
  }
  LLVMErrorRef error =
      LLVMRunPasses(module, pipeline, engine->machine, options);
  LLVMDisposePassBuilderOptions(options);
  if (error != LLVMErrorSuccess)
    return report_error(error, err, errlen);
  return JITKIT_OK;
}

static jitkit_status compile_module(jitkit_engine *engine, LLVMModuleRef module,
                                    char *err, size_t errlen) {
  const uint64_t started = process_cpu_ns();
  jitkit_status status;
  LLVMMemoryBufferRef object = NULL;
  LLVMErrorRef error;

  if (engine == NULL || module == NULL) {
    set_error(err, errlen, "engine and module are required");
    return JITKIT_INVALID_ARGUMENT;
  }

  status = verify_module(engine, module, err, errlen);
  if (status != JITKIT_OK)
    return status;

  if (!symbol_surface_is_clean(engine, module, err, errlen))
    return JITKIT_REJECTED;

  status = optimize_module(engine, module, err, errlen);
  if (status != JITKIT_OK)
    return status;

  /* Verify again: a pass pipeline is code, and a module that a pass damaged
   * must be refused before it is mapped, not debugged in generated code. */
  status = verify_module(engine, module, err, errlen);
  if (status != JITKIT_OK)
    return status;

  {
    char *message = NULL;
    if (LLVMTargetMachineEmitToMemoryBuffer(
            engine->machine, module, LLVMObjectFile, &message, &object) != 0) {
      set_error(err, errlen,
                message != NULL ? message : "target cannot emit an object");
      if (message != NULL)
        LLVMDisposeMessage(message);
      return JITKIT_LLVM_ERROR;
    }
    if (message != NULL)
      LLVMDisposeMessage(message);
  }

  {
    size_t size = LLVMGetBufferSize(object);
    const char *bytes = LLVMGetBufferStart(object);
    uint64_t hash = fnv1a64(bytes, size);
    if (engine->max_object_bytes != 0 && size > engine->max_object_bytes) {
      LLVMDisposeMemoryBuffer(object);
      set_error(err, errlen, "generated object exceeds the declared bound");
      return JITKIT_REJECTED;
    }
    /* Ownership of the buffer moves into the lane on this call, including on
     * failure, so it is not disposed here. */
    error = LLVMOrcLLJITAddObjectFile(
        engine->jit, LLVMOrcLLJITGetMainJITDylib(engine->jit), object);
    if (error != LLVMErrorSuccess)
      return report_error(error, err, errlen);
    engine->counters.objects += 1;
    engine->counters.generated_bytes += size;
    engine->counters.generated_hash = hash;
  }

  engine->counters.compile_cpu_ns += process_cpu_ns() - started;
  mapping_observe(engine);
  return JITKIT_OK;
}

/* ------------------------------------------------------------- public API */

const char *jitkit_llvm_version(void) { return LLVM_VERSION_STRING; }

jitkit_status jitkit_target_host(jitkit_target_info *out, char *err,
                                 size_t errlen) {
  if (out == NULL) {
    set_error(err, errlen, "target out pointer is null");
    return JITKIT_INVALID_ARGUMENT;
  }
  memset(out, 0, sizeof *out);
  if (LLVMInitializeNativeTarget() != 0) {
    set_error(err, errlen, "cannot initialize the native target");
    return JITKIT_LLVM_ERROR;
  }
  char *triple = LLVMGetDefaultTargetTriple();
  char *cpu = LLVMGetHostCPUName();
  char *features = LLVMGetHostCPUFeatures();
  jitkit_status status = JITKIT_LLVM_ERROR;
  if (triple == NULL || cpu == NULL || features == NULL) {
    set_error(err, errlen, "cannot detect the host target description");
  } else if (strlen(triple) >= sizeof out->triple ||
             strlen(cpu) >= sizeof out->cpu ||
             strlen(features) >= sizeof out->features) {
    set_error(err, errlen,
              "host target description exceeds its bounded storage");
  } else {
    memcpy(out->triple, triple, strlen(triple) + 1);
    memcpy(out->cpu, cpu, strlen(cpu) + 1);
    memcpy(out->features, features, strlen(features) + 1);
    status = JITKIT_OK;
  }
  LLVMDisposeMessage(triple);
  LLVMDisposeMessage(cpu);
  LLVMDisposeMessage(features);
  return status;
}

int jitkit_target_has_feature(const jitkit_target_info *target,
                              const char *feature) {
  const char *want;
  size_t want_length;
  const char *cursor;
  if (target == NULL || feature == NULL || feature[0] == '\0' ||
      feature[0] == '-')
    return 0;
  want = feature[0] == '+' ? feature + 1 : feature;
  want_length = strlen(want);
  if (want_length == 0)
    return 0;
  cursor = target->features;
  while (*cursor != '\0') {
    const char *start;
    const char *end;
    int enabled = 1;
    while (*cursor == ',' || *cursor == ' ' || *cursor == '\t')
      ++cursor;
    start = cursor;
    while (*cursor != '\0' && *cursor != ',')
      ++cursor;
    end = cursor;
    while (end > start && (end[-1] == ' ' || end[-1] == '\t'))
      --end;
    if (start < end && (*start == '+' || *start == '-')) {
      if (*start == '-')
        enabled = 0;
      ++start;
    }
    if (enabled && (size_t)(end - start) == want_length &&
        strncmp(start, want, want_length) == 0)
      return 1;
  }
  return 0;
}

jitkit_status jitkit_target_read(const jitkit_engine *engine,
                                 jitkit_target_info *out) {
  if (out == NULL)
    return JITKIT_INVALID_ARGUMENT;
  memset(out, 0, sizeof *out);
  if (engine == NULL)
    return JITKIT_INVALID_ARGUMENT;
  memcpy(out->triple, engine->triple, sizeof out->triple);
  memcpy(out->cpu, engine->cpu, sizeof out->cpu);
  memcpy(out->features, engine->features, sizeof out->features);
  return JITKIT_OK;
}

jitkit_status jitkit_create(const jitkit_config *config, jitkit_engine **out,
                            char *err, size_t errlen) {
  jitkit_engine *engine = NULL;
  LLVMOrcJITTargetMachineBuilderRef builder = NULL;
  LLVMOrcLLJITBuilderRef jit_builder = NULL;
  LLVMTargetMachineRef machine = NULL;
  LLVMTargetRef target = NULL;
  LLVMErrorRef error;
  char *message = NULL;
  char *detected = NULL;
  const char *cpu = "generic";
  const char *features = "";
  const char *triple = NULL;

  if (out == NULL) {
    set_error(err, errlen, "out pointer is null");
    return JITKIT_INVALID_ARGUMENT;
  }
  *out = NULL;

  LLVMInitializeNativeTarget();
  LLVMInitializeNativeAsmPrinter();
  LLVMInitializeNativeAsmParser();

  if (config != NULL && config->cpu != NULL)
    cpu = config->cpu;
  if (config != NULL && config->features != NULL)
    features = config->features;

  if (config != NULL && config->triple != NULL) {
    triple = config->triple;
  } else {
    detected = LLVMGetDefaultTargetTriple();
    if (detected == NULL) {
      set_error(err, errlen, "cannot detect the host target triple");
      return JITKIT_LLVM_ERROR;
    }
    triple = detected;
  }

  if (strlen(triple) + 1 > JITKIT_TRIPLE_MAX) {
    set_error(err, errlen, "target triple is too long");
    LLVMDisposeMessage(detected);
    return JITKIT_INVALID_ARGUMENT;
  }
  if (strlen(features) + 1 > JITKIT_FEATURES_MAX) {
    set_error(err, errlen, "target feature string is too long");
    LLVMDisposeMessage(detected);
    return JITKIT_INVALID_ARGUMENT;
  }
  if (strlen(cpu) >= JITKIT_TARGET_CPU_BYTES) {
    set_error(err, errlen, "target CPU name is too long");
    LLVMDisposeMessage(detected);
    return JITKIT_INVALID_ARGUMENT;
  }
  if (config != NULL && config->pipeline != NULL &&
      (config->pipeline[0] == '\0' ||
       strlen(config->pipeline) >= JITKIT_PIPELINE_BYTES)) {
    set_error(err, errlen, "pass pipeline is empty or too long");
    LLVMDisposeMessage(detected);
    return JITKIT_INVALID_ARGUMENT;
  }

  if (LLVMGetTargetFromTriple(triple, &target, &message) != 0) {
    set_error(err, errlen, message != NULL ? message : "unknown target triple");
    if (message != NULL)
      LLVMDisposeMessage(message);
    LLVMDisposeMessage(detected);
    return JITKIT_LLVM_ERROR;
  }
  if (message != NULL) {
    LLVMDisposeMessage(message);
    message = NULL;
  }

  /* Two target machines from one description: one is used for passes and
   * codegen, the other is owned by the JIT builder. Sharing one would hand its
   * ownership to ORC and leave the lane optimizing with a dangling handle. */
  machine = LLVMCreateTargetMachine(target, triple, cpu, features,
                                    LLVMCodeGenLevelDefault, LLVMRelocDefault,
                                    LLVMCodeModelJITDefault);
  if (machine == NULL) {
    LLVMDisposeMessage(detected);
    set_error(err, errlen, "cannot create a target machine");
    return JITKIT_LLVM_ERROR;
  }
  builder = LLVMOrcJITTargetMachineBuilderCreateFromTargetMachine(
      LLVMCreateTargetMachine(target, triple, cpu, features,
                              LLVMCodeGenLevelDefault, LLVMRelocDefault,
                              LLVMCodeModelJITDefault));
  if (builder == NULL) {
    LLVMDisposeTargetMachine(machine);
    LLVMDisposeMessage(detected);
    set_error(err, errlen, "cannot create a JIT target machine builder");
    return JITKIT_LLVM_ERROR;
  }
  jit_builder = LLVMOrcCreateLLJITBuilder();
  if (jit_builder == NULL) {
    LLVMOrcDisposeJITTargetMachineBuilder(builder);
    LLVMDisposeTargetMachine(machine);
    LLVMDisposeMessage(detected);
    set_error(err, errlen, "cannot create an LLJIT builder");
    return JITKIT_LLVM_ERROR;
  }
  LLVMOrcLLJITBuilderSetJITTargetMachineBuilder(jit_builder, builder);

  engine = calloc(1, sizeof *engine);
  if (engine == NULL) {
    LLVMOrcDisposeLLJITBuilder(jit_builder);
    LLVMDisposeTargetMachine(machine);
    LLVMDisposeMessage(detected);
    set_error(err, errlen, "out of memory");
    return JITKIT_LLVM_ERROR;
  }
  snprintf(engine->triple, sizeof engine->triple, "%s", triple);
  snprintf(engine->cpu, sizeof engine->cpu, "%s", cpu);
  snprintf(engine->features, sizeof engine->features, "%s", features);
  engine->machine = machine;
  engine->max_object_bytes =
      config != NULL ? (uint64_t)config->max_object_bytes : 0;
  engine->opt_level = config != NULL ? config->opt_level : 0;
  if (engine->opt_level < 0)
    engine->opt_level = 0;
  if (engine->opt_level > 3)
    engine->opt_level = 3;
  if (config != NULL && config->pipeline != NULL) {
    snprintf(engine->pipeline, sizeof engine->pipeline, "%s", config->pipeline);
    engine->has_pipeline = 1;
  }

  /* LLVMOrcCreateLLJIT takes ownership of jit_builder, including on error. */
  error = LLVMOrcCreateLLJIT(&engine->jit, jit_builder);
  LLVMDisposeMessage(detected);
  if (error != LLVMErrorSuccess) {
    jitkit_status status = report_error(error, err, errlen);
    LLVMDisposeTargetMachine(machine);
    free(engine);
    return status;
  }

  engine->mapping_baseline = read_executable_mappings();
  engine->mapping_peak = engine->mapping_baseline;
  *out = engine;
  return JITKIT_OK;
}

jitkit_status jitkit_add_ir(jitkit_engine *engine, const char *ir,
                            size_t length, char *err, size_t errlen) {
  LLVMContextRef context;
  LLVMMemoryBufferRef buffer;
  LLVMModuleRef module = NULL;
  char *message = NULL;
  jitkit_status status;

  if (engine == NULL || ir == NULL) {
    set_error(err, errlen, "engine and ir are required");
    return JITKIT_INVALID_ARGUMENT;
  }

  buffer = LLVMCreateMemoryBufferWithMemoryRangeCopy(ir, length, "jitkit-ir");
  if (buffer == NULL) {
    set_error(err, errlen, "cannot copy the IR text into a buffer");
    return JITKIT_LLVM_ERROR;
  }
  context = LLVMContextCreate();
  if (context == NULL) {
    LLVMDisposeMemoryBuffer(buffer);
    set_error(err, errlen, "cannot create an LLVM context");
    return JITKIT_LLVM_ERROR;
  }
  /* LLVMParseIRInContext takes ownership of the buffer. */
  if (LLVMParseIRInContext(context, buffer, &module, &message) != 0) {
    set_error(err, errlen, message != NULL ? message : "cannot parse the IR");
    if (message != NULL)
      LLVMDisposeMessage(message);
    LLVMContextDispose(context);
    return JITKIT_LLVM_ERROR;
  }
  if (message != NULL)
    LLVMDisposeMessage(message);

  status = compile_module(engine, module, err, errlen);
  LLVMDisposeModule(module);
  LLVMContextDispose(context);
  return status;
}

jitkit_status jitkit_add_module(jitkit_engine *engine, LLVMModuleRef module,
                                char *err, size_t errlen) {
  return compile_module(engine, module, err, errlen);
}

LLVMValueRef jitkit_ir_masked_add(LLVMBuilderRef builder, LLVMValueRef mask,
                                  LLVMValueRef acc, LLVMValueRef atom) {
  LLVMValueRef added = LLVMBuildAdd(builder, acc, atom, "jitkit.masked.add");
  LLVMValueRef passthru = LLVMBuildFreeze(builder, acc, "jitkit.masked.acc");
  return LLVMBuildSelect(builder, mask, added, passthru, "jitkit.masked.next");
}

jitkit_status jitkit_add_host_symbol(jitkit_engine *engine, const char *name,
                                     void *address, char *err, size_t errlen) {
  LLVMOrcSymbolStringPoolEntryRef entry;
  LLVMOrcCSymbolMapPairs pairs;
  LLVMOrcMaterializationUnitRef unit;
  LLVMErrorRef error;

  if (engine == NULL || name == NULL || address == NULL) {
    set_error(err, errlen, "engine, name and address are required");
    return JITKIT_INVALID_ARGUMENT;
  }
  if (is_published(engine, name))
    return JITKIT_OK;

  entry = LLVMOrcLLJITMangleAndIntern(engine->jit, name);
  if (entry == NULL) {
    set_error(err, errlen, "cannot intern a host symbol name");
    return JITKIT_LLVM_ERROR;
  }
  pairs = calloc(1, sizeof *pairs);
  if (pairs == NULL) {
    LLVMOrcReleaseSymbolStringPoolEntry(entry);
    set_error(err, errlen, "out of memory");
    return JITKIT_LLVM_ERROR;
  }
  pairs[0].Name = entry;
  pairs[0].Sym.Address = (uint64_t)(uintptr_t)address;
  pairs[0].Sym.Flags.GenericFlags = LLVMJITSymbolGenericFlagsExported;
  pairs[0].Sym.Flags.TargetFlags = 0;

  /* LLVMOrcAbsoluteSymbols takes ownership of the array elements. */
  unit = LLVMOrcAbsoluteSymbols(pairs, 1);
  free(pairs);
  if (unit == NULL) {
    set_error(err, errlen, "cannot create a symbol definition unit");
    return JITKIT_LLVM_ERROR;
  }
  error = LLVMOrcJITDylibDefine(LLVMOrcLLJITGetMainJITDylib(engine->jit), unit);
  if (error != LLVMErrorSuccess)
    return report_error(error, err, errlen);
  if (!remember_symbol(engine, name, err, errlen))
    return JITKIT_LLVM_ERROR;
  return JITKIT_OK;
}

jitkit_status jitkit_lookup(jitkit_engine *engine, const char *symbol,
                            void **address, char *err, size_t errlen) {
  LLVMOrcExecutorAddress found = 0;
  LLVMErrorRef error;

  if (engine == NULL || symbol == NULL || address == NULL) {
    set_error(err, errlen, "engine, symbol and address are required");
    return JITKIT_INVALID_ARGUMENT;
  }
  *address = NULL;
  error = LLVMOrcLLJITLookup(engine->jit, &found, symbol);
  if (error != LLVMErrorSuccess) {
    char *message = LLVMGetErrorMessage(error);
    set_error(err, errlen, message != NULL ? message : "cannot resolve symbol");
    if (message != NULL)
      LLVMDisposeErrorMessage(message);
    return JITKIT_NOT_FOUND;
  }
  *address = (void *)(uintptr_t)found;
  mapping_observe(engine);
  return JITKIT_OK;
}

jitkit_status jitkit_ledger_read(const jitkit_engine *engine,
                                 jitkit_ledger *out) {
  if (engine == NULL || out == NULL)
    return JITKIT_INVALID_ARGUMENT;
  *out = engine->counters;
  /* Re-read the kernel's view so a caller that never looked a symbol up still
   * sees zero, and a caller that did sees the pages it materialized. */
  {
    jitkit_engine *mutable_engine = (jitkit_engine *)engine;
    mapping_observe(mutable_engine);
    *out = mutable_engine->counters;
  }
  return JITKIT_OK;
}

jitkit_status jitkit_destroy(jitkit_engine *engine, jitkit_ledger *final_ledger,
                             char *err, size_t errlen) {
  size_t index;
  LLVMErrorRef error;

  if (engine == NULL) {
    set_error(err, errlen, "engine is null");
    return JITKIT_INVALID_ARGUMENT;
  }
  error = LLVMOrcDisposeLLJIT(engine->jit);
  engine->jit = NULL;
  if (error != LLVMErrorSuccess) {
    jitkit_status status = report_error(error, err, errlen);
    LLVMDisposeTargetMachine(engine->machine);
    for (index = 0; index < engine->symbol_count; ++index)
      free(engine->symbols[index]);
    free(engine->symbols);
    free(engine);
    return status;
  }
  LLVMDisposeTargetMachine(engine->machine);
  for (index = 0; index < engine->symbol_count; ++index)
    free(engine->symbols[index]);
  free(engine->symbols);

  mapping_observe(engine);
  if (final_ledger != NULL)
    *final_ledger = engine->counters;
  if (engine->counters.mapping_live != 0) {
    if (err != NULL && errlen > 0)
      snprintf(err, errlen,
               "mapping leak: %llu anonymous executable page(s) survived "
               "teardown (%llu bytes above the lane's baseline)",
               (unsigned long long)engine->counters.mapping_live,
               (unsigned long long)engine->counters.mapping_bytes);
    free(engine);
    return JITKIT_LLVM_ERROR;
  }
  free(engine);
  return JITKIT_OK;
}
