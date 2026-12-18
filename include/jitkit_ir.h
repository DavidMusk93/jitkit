/* jitkit IR-level entry point: hand the lane an LLVM module.
 *
 * This header is separate from jitkit.h on purpose. Callers that only feed IR
 * text never need LLVM's headers; a generator that builds a module in C does,
 * and it builds it with LLVM-C directly (LLVMModuleCreateWithName,
 * LLVMAddFunction, LLVMBuildAdd, LLVMBuildLoad2, ...). jitkit adds no builder
 * of its own: the generator's own C code is the builder, and this is only the
 * door into the lane.
 */
#ifndef JITKIT_IR_H
#define JITKIT_IR_H

#include <llvm-c/Core.h>

#include "jitkit.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Verify, attach the engine's target description, run the declared
 * optimization pipeline, emit an object, apply the size bound and add it to
 * this lane. The module stays owned by the caller, who disposes it and its
 * context after this call returns. */
jitkit_status jitkit_add_module(jitkit_engine *engine, LLVMModuleRef module,
                                char *err, size_t errlen);

/* Emit a merge-masked accumulation step:
 *     added    = acc + atom
 *     passthru = freeze(acc)
 *     next     = select(mask, added, passthru)
 * The freeze passthru keeps LLVM's O3 InstCombine from sinking the select into
 * the atom, which would replace one merge-masked vector add with a masked
 * materialization plus an unconditional add. The helper is ordinary LLVM-C IR
 * and works for scalar or vector values with matching mask shape. */
LLVMValueRef jitkit_ir_masked_add(LLVMBuilderRef builder, LLVMValueRef mask,
                                  LLVMValueRef acc, LLVMValueRef atom);

#ifdef __cplusplus
}
#endif

#endif /* JITKIT_IR_H */
