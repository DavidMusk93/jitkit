/* jitkit IR-level gates: the generator half, written in C.
 *
 * A generator does not emit IR text and does not touch C++: it builds the
 * module with LLVM's C API in ordinary C and hands it to jitkit_add_module.
 * These gates build two real kernels that way -- a scalar reduction and a
 * four-lane vector add -- run them, and check that the lane still refuses a
 * module that references a symbol nobody published. */

#include <llvm-c/Core.h>

#include "jitkit.h"
#include "jitkit_ir.h"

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

typedef int64_t (*SumFn)(int64_t);
typedef void (*VecAddFn)(const void *, const void *, void *, int64_t);
typedef int64_t (*ScalarAddFn)(int64_t, int64_t);
typedef void (*MaskedAddFn)(int64_t *, const int64_t *, const int64_t *,
                            const int64_t *);

static int64_t host_add(int64_t a, int64_t b) { return a + b; }

static LLVMValueRef const_i64(LLVMContextRef context, int64_t value) {
  return LLVMConstInt(LLVMInt64TypeInContext(context), (uint64_t)value, 1);
}

/* define i64 @kernel_sum(i64 %n) */
static void build_sum(LLVMModuleRef module, LLVMContextRef context) {
  LLVMTypeRef i64 = LLVMInt64TypeInContext(context);
  LLVMTypeRef params[1];
  LLVMTypeRef function_type;
  LLVMValueRef function;
  LLVMValueRef n;
  LLVMBasicBlockRef entry;
  LLVMBasicBlockRef loop;
  LLVMBasicBlockRef done;
  LLVMBasicBlockRef loop_block;
  LLVMBuilderRef builder = LLVMCreateBuilderInContext(context);
  LLVMValueRef index;
  LLVMValueRef acc;
  LLVMValueRef plus_one;
  LLVMValueRef next_acc;
  LLVMValueRef more;

  params[0] = i64;
  function_type = LLVMFunctionType(i64, params, 1, 0);
  function = LLVMAddFunction(module, "kernel_sum", function_type);
  n = LLVMGetParam(function, 0);

  entry = LLVMAppendBasicBlockInContext(context, function, "entry");
  loop = LLVMAppendBasicBlockInContext(context, function, "loop");
  done = LLVMAppendBasicBlockInContext(context, function, "done");

  LLVMPositionBuilderAtEnd(builder, entry);
  LLVMBuildBr(builder, loop);

  LLVMPositionBuilderAtEnd(builder, loop);
  index = LLVMBuildPhi(builder, i64, "i");
  acc = LLVMBuildPhi(builder, i64, "acc");
  next_acc = LLVMBuildAdd(builder, acc, index, "acc.next");
  plus_one = LLVMBuildAdd(builder, index, const_i64(context, 1), "i.next");
  more = LLVMBuildICmp(builder, LLVMIntULT, plus_one, n, "more");
  LLVMBuildCondBr(builder, more, loop, done);
  loop_block = loop;
  LLVMAddIncoming(index, &(LLVMValueRef){const_i64(context, 0)}, &entry, 1);
  LLVMAddIncoming(index, &plus_one, &loop_block, 1);
  LLVMAddIncoming(acc, &(LLVMValueRef){const_i64(context, 0)}, &entry, 1);
  LLVMAddIncoming(acc, &next_acc, &loop_block, 1);

  LLVMPositionBuilderAtEnd(builder, done);
  LLVMBuildRet(builder, next_acc);
  LLVMDisposeBuilder(builder);
}

/* define void @kernel_vec_add(i8* %a, i8* %b, i8* %out, i64 %lanes) */
static void build_vec_add(LLVMModuleRef module, LLVMContextRef context) {
  LLVMTypeRef i8ptr = LLVMPointerType(LLVMInt8TypeInContext(context), 0);
  LLVMTypeRef i64 = LLVMInt64TypeInContext(context);
  LLVMTypeRef vector = LLVMVectorType(LLVMDoubleTypeInContext(context), 4);
  LLVMTypeRef vector_ptr = LLVMPointerType(vector, 0);
  LLVMTypeRef params[4];
  LLVMTypeRef function_type;
  LLVMValueRef function;
  LLVMValueRef a;
  LLVMValueRef b;
  LLVMValueRef out;
  LLVMValueRef lanes;
  LLVMBasicBlockRef entry;
  LLVMBasicBlockRef cond;
  LLVMBasicBlockRef body;
  LLVMBasicBlockRef done;
  LLVMBuilderRef builder = LLVMCreateBuilderInContext(context);
  LLVMValueRef index;
  LLVMValueRef more;
  LLVMValueRef next;
  LLVMValueRef byte_offset;
  LLVMValueRef a_ptr;
  LLVMValueRef b_ptr;
  LLVMValueRef out_ptr;
  LLVMValueRef a_value;
  LLVMValueRef b_value;
  LLVMValueRef sum;

  params[0] = i8ptr;
  params[1] = i8ptr;
  params[2] = i8ptr;
  params[3] = i64;
  function_type =
      LLVMFunctionType(LLVMVoidTypeInContext(context), params, 4, 0);
  function = LLVMAddFunction(module, "kernel_vec_add", function_type);
  a = LLVMGetParam(function, 0);
  b = LLVMGetParam(function, 1);
  out = LLVMGetParam(function, 2);
  lanes = LLVMGetParam(function, 3);

  entry = LLVMAppendBasicBlockInContext(context, function, "entry");
  cond = LLVMAppendBasicBlockInContext(context, function, "cond");
  body = LLVMAppendBasicBlockInContext(context, function, "body");
  done = LLVMAppendBasicBlockInContext(context, function, "done");

  LLVMPositionBuilderAtEnd(builder, entry);
  LLVMBuildBr(builder, cond);

  LLVMPositionBuilderAtEnd(builder, cond);
  index = LLVMBuildPhi(builder, i64, "i");
  more = LLVMBuildICmp(builder, LLVMIntULT, index, lanes, "more");
  LLVMBuildCondBr(builder, more, body, done);

  LLVMPositionBuilderAtEnd(builder, body);
  byte_offset = LLVMBuildMul(builder, index, const_i64(context, 8), "offset");
  a_ptr = LLVMBuildInBoundsGEP2(builder, LLVMInt8TypeInContext(context), a,
                                &byte_offset, 1, "a.slot");
  b_ptr = LLVMBuildInBoundsGEP2(builder, LLVMInt8TypeInContext(context), b,
                                &byte_offset, 1, "b.slot");
  out_ptr = LLVMBuildInBoundsGEP2(builder, LLVMInt8TypeInContext(context), out,
                                  &byte_offset, 1, "out.slot");
  a_value = LLVMBuildLoad2(builder, vector,
                           LLVMBuildBitCast(builder, a_ptr, vector_ptr, ""),
                           "a.value");
  b_value = LLVMBuildLoad2(builder, vector,
                           LLVMBuildBitCast(builder, b_ptr, vector_ptr, ""),
                           "b.value");
  sum = LLVMBuildFAdd(builder, a_value, b_value, "sum");
  LLVMSetAlignment(a_value, 32);
  LLVMSetAlignment(b_value, 32);
  LLVMSetAlignment(
      LLVMBuildStore(builder, sum,
                     LLVMBuildBitCast(builder, out_ptr, vector_ptr, "")),
      32);
  next = LLVMBuildAdd(builder, index, const_i64(context, 4), "i.next");
  LLVMBuildBr(builder, cond);
  LLVMAddIncoming(index, &(LLVMValueRef){const_i64(context, 0)}, &entry, 1);
  LLVMAddIncoming(index, &next, &body, 1);

  LLVMPositionBuilderAtEnd(builder, done);
  LLVMBuildRetVoid(builder);
  LLVMDisposeBuilder(builder);
}

/* define i64 @kernel_call_host(i64 %x) { ret host_add(x, 42) } */
static void build_call_host(LLVMModuleRef module, LLVMContextRef context) {
  LLVMTypeRef i64 = LLVMInt64TypeInContext(context);
  LLVMTypeRef host_params[2];
  LLVMTypeRef host_type;
  LLVMTypeRef params[1];
  LLVMValueRef function;
  LLVMBasicBlockRef entry;
  LLVMBuilderRef builder;
  LLVMValueRef arguments[2];
  LLVMValueRef call;

  host_params[0] = i64;
  host_params[1] = i64;
  host_type = LLVMFunctionType(i64, host_params, 2, 0);
  LLVMAddFunction(module, "host_add", host_type);

  params[0] = i64;
  function = LLVMAddFunction(module, "kernel_call_host",
                             LLVMFunctionType(i64, params, 1, 0));
  entry = LLVMAppendBasicBlockInContext(context, function, "entry");
  builder = LLVMCreateBuilderInContext(context);
  LLVMPositionBuilderAtEnd(builder, entry);
  arguments[0] = LLVMGetParam(function, 0);
  arguments[1] = const_i64(context, 42);
  call = LLVMBuildCall2(builder, host_type,
                        LLVMGetNamedFunction(module, "host_add"), arguments, 2,
                        "sum");
  LLVMBuildRet(builder, call);
  LLVMDisposeBuilder(builder);
}

/* define void @kernel_masked_add(i64* out, i64* acc, i64* atom, i64* mask) */
static void build_masked_add(LLVMModuleRef module, LLVMContextRef context) {
  LLVMTypeRef i64 = LLVMInt64TypeInContext(context);
  LLVMTypeRef vector = LLVMVectorType(i64, 4);
  LLVMTypeRef vector_ptr = LLVMPointerType(vector, 0);
  LLVMTypeRef params[4];
  LLVMValueRef function;
  LLVMValueRef out;
  LLVMValueRef acc;
  LLVMValueRef atom;
  LLVMValueRef mask;
  LLVMBasicBlockRef entry;
  LLVMBuilderRef builder = LLVMCreateBuilderInContext(context);
  LLVMValueRef zero;
  LLVMValueRef condition;
  LLVMValueRef result;

  params[0] = LLVMPointerType(i64, 0);
  params[1] = params[0];
  params[2] = params[0];
  params[3] = params[0];
  function = LLVMAddFunction(
      module, "kernel_masked_add",
      LLVMFunctionType(LLVMVoidTypeInContext(context), params, 4, 0));
  out = LLVMGetParam(function, 0);
  acc = LLVMGetParam(function, 1);
  atom = LLVMGetParam(function, 2);
  mask = LLVMGetParam(function, 3);
  entry = LLVMAppendBasicBlockInContext(context, function, "entry");
  LLVMPositionBuilderAtEnd(builder, entry);
  zero = LLVMConstNull(vector);
  condition = LLVMBuildICmp(
      builder, LLVMIntNE,
      LLVMBuildLoad2(builder, vector,
                     LLVMBuildBitCast(builder, mask, vector_ptr, ""), "mask"),
      zero, "active");
  result = jitkit_ir_masked_add(
      builder, condition,
      LLVMBuildLoad2(builder, vector,
                     LLVMBuildBitCast(builder, acc, vector_ptr, ""), "acc"),
      LLVMBuildLoad2(builder, vector,
                     LLVMBuildBitCast(builder, atom, vector_ptr, ""), "atom"));
  LLVMBuildStore(builder, result,
                 LLVMBuildBitCast(builder, out, vector_ptr, ""));
  LLVMBuildRetVoid(builder);
  LLVMDisposeBuilder(builder);
}

static int case_kernels(void) {
  char err[512] = {0};
  jitkit_config config = {.triple = NULL,
                          .cpu = NULL,
                          .features = NULL,
                          .max_object_bytes = 1u << 20,
                          .opt_level = 3};
  jitkit_engine *engine = NULL;
  LLVMContextRef context;
  LLVMModuleRef module;
  jitkit_ledger ledger = {0};
  jitkit_ledger final_counts = {0};
  void *address = NULL;
  _Alignas(32) double a[8];
  _Alignas(32) double b[8];
  _Alignas(32) double out[8];
  int index;

  CHECK(jitkit_create(&config, &engine, err, sizeof err) == JITKIT_OK, err);
  CHECK(jitkit_add_host_symbol(engine, "host_add", (void *)&host_add, err,
                               sizeof err) == JITKIT_OK,
        err);

  context = LLVMContextCreate();
  module = LLVMModuleCreateWithNameInContext("jitkit-generator", context);
  build_sum(module, context);
  build_vec_add(module, context);
  build_call_host(module, context);
  build_masked_add(module, context);
  {
    char *ir = LLVMPrintModuleToString(module);
    CHECK(ir != NULL && strstr(ir, "freeze") != NULL &&
              strstr(ir, "select") != NULL,
          "masked accumulation keeps the freeze passthru and select");
    LLVMDisposeMessage(ir);
  }
  CHECK(jitkit_add_module(engine, module, err, sizeof err) == JITKIT_OK, err);
  LLVMDisposeModule(module);
  LLVMContextDispose(context);

  CHECK(jitkit_ledger_read(engine, &ledger) == JITKIT_OK, "ledger read");
  CHECK(ledger.objects == 1 && ledger.generated_bytes > 0,
        "one module became one object");

  CHECK(jitkit_lookup(engine, "kernel_sum", &address, err, sizeof err) ==
            JITKIT_OK,
        err);
  CHECK(((SumFn)address)(10) == 45, "module-built loop computes the sum");
  CHECK(jitkit_lookup(engine, "kernel_call_host", &address, err, sizeof err) ==
            JITKIT_OK,
        err);
  CHECK(((ScalarAddFn)address)(8, 42) == 50,
        "module-built code calls the published host symbol");

  CHECK(jitkit_lookup(engine, "kernel_vec_add", &address, err, sizeof err) ==
            JITKIT_OK,
        err);
  for (index = 0; index < 8; ++index) {
    a[index] = (double)index;
    b[index] = 100.0 * (double)index;
  }
  ((VecAddFn)address)(a, b, out, 8);
  for (index = 0; index < 8; ++index)
    CHECK(out[index] == a[index] + b[index],
          "module-built vector kernel adds every lane");

  CHECK(jitkit_lookup(engine, "kernel_masked_add", &address, err, sizeof err) ==
            JITKIT_OK,
        err);
  {
    int64_t acc_values[4] = {10, 20, 30, 40};
    int64_t atom_values[4] = {1, 2, 3, 4};
    int64_t mask_values[4] = {1, 0, 2, 0};
    int64_t masked_out[4] = {0, 0, 0, 0};
    ((MaskedAddFn)address)(masked_out, acc_values, atom_values, mask_values);
    CHECK(masked_out[0] == 11 && masked_out[1] == 20 && masked_out[2] == 33 &&
              masked_out[3] == 40,
          "masked add updates only active lanes through the freeze passthru");
  }

  CHECK(jitkit_destroy(engine, &final_counts, err, sizeof err) == JITKIT_OK,
        err);
  CHECK(final_counts.mapping_live == 0,
        "destroy leaves no executable page above the baseline");
  return 0;
}

static int case_symbol_surface(void) {
  char err[512] = {0};
  jitkit_config config = {.triple = NULL,
                          .cpu = NULL,
                          .features = NULL,
                          .max_object_bytes = 0,
                          .opt_level = 2};
  jitkit_engine *engine = NULL;
  LLVMContextRef context;
  LLVMModuleRef module;
  jitkit_ledger ledger = {0};
  jitkit_ledger final_counts = {0};

  CHECK(jitkit_create(&config, &engine, err, sizeof err) == JITKIT_OK, err);
  context = LLVMContextCreate();
  module = LLVMModuleCreateWithNameInContext("jitkit-unpublished", context);
  build_call_host(module, context); /* host_add is declared, not published */
  CHECK(jitkit_add_module(engine, module, err, sizeof err) == JITKIT_REJECTED,
        "module referencing an unpublished symbol is rejected");
  CHECK(strstr(err, "unpublished") != NULL, "rejection names the reason");
  LLVMDisposeModule(module);
  LLVMContextDispose(context);

  CHECK(jitkit_ledger_read(engine, &ledger) == JITKIT_OK, "ledger read");
  CHECK(ledger.objects == 0, "a rejected module emits no object");
  CHECK(jitkit_destroy(engine, &final_counts, err, sizeof err) == JITKIT_OK,
        err);
  CHECK(final_counts.mapping_live == 0, "rejected lane released everything");
  return 0;
}

int main(void) {
  int failures = 0;
  printf("jitkit IR-level gates (llvm %s)\n", jitkit_llvm_version());
  failures += case_kernels();
  failures += case_symbol_surface();
  if (failures != 0) {
    printf("jitkit IR-level gates FAILED: %d case(s)\n", failures);
    return 1;
  }
  printf("{\"status\":\"passed\",\"cases\":2}\n");
  return 0;
}
