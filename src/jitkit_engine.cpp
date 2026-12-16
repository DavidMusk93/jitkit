// jitkit: LLVM ORC v2 lane. See include/jitkit.h for the contract.
//
// Practices this file encodes, in the order the code applies them:
//   * ORC v2 (LLJIT) with JITLink, not MCJIT/RuntimeDyld.
//   * one JITDylib per lane, so a lane's mappings can be released and counted.
//   * a memory manager wrapper that delegates mapping to LLVM's in-process
//     manager and keeps the ledger, so "destroy returns to zero" is measured.
//   * target triple/CPU/features supplied by the caller, and the object emitted
//     by a TargetMachine built from the same description, so the JIT arm is
//     comparable with a static arm built from that description.
//   * module verification, an object size bound and an object identity hash
//     before anything is mapped.
//   * an explicit symbol surface: only jitkit_add_host_symbol entries resolve.

#include "jitkit.h"

#include <llvm/ADT/SmallVector.h>
#include <llvm/Config/llvm-config.h>
#include <llvm/ExecutionEngine/JITLink/JITLinkMemoryManager.h>
#include <llvm/ExecutionEngine/Orc/ExecutionUtils.h>
#include <llvm/ExecutionEngine/Orc/JITTargetMachineBuilder.h>
#include <llvm/ExecutionEngine/Orc/LLJIT.h>
#include <llvm/ExecutionEngine/Orc/ObjectLinkingLayer.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/GlobalValue.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/LegacyPassManager.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Verifier.h>
#include <llvm/IRReader/IRReader.h>
#include <llvm/MC/TargetRegistry.h>
#include <llvm/Support/Host.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/SourceMgr.h>
#include <llvm/Support/TargetSelect.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/Target/TargetMachine.h>

#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

using namespace llvm;
using namespace llvm::orc;

namespace {

void setError(char *err, size_t errlen, const std::string &message) {
  if (err == nullptr || errlen == 0)
    return;
  std::snprintf(err, errlen, "%s", message.c_str());
}

void setError(char *err, size_t errlen, Error error) {
  setError(err, errlen, toString(std::move(error)));
}

uint64_t fnv1a64Hash(const char *data, size_t length) {
  uint64_t hash = 0xcbf29ce484222325ULL;
  for (size_t index = 0; index < length; ++index) {
    hash ^= static_cast<unsigned char>(data[index]);
    hash *= 0x100000001b3ULL;
  }
  return hash;
}

uint64_t processCpuNs() {
  timespec value{};
  clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &value);
  return static_cast<uint64_t>(value.tv_sec) * 1000000000ULL +
         static_cast<uint64_t>(value.tv_nsec);
}

// Counters live outside the memory manager so that teardown can still be
// measured after the manager itself is gone. A wrapper is used instead of a
// hand-written page mapper: LLVM's in-process manager already applies W^X at
// finalization, and re-implementing it would add risk without adding evidence.
struct MappingCounters {
  std::mutex mutex;
  uint64_t live = 0;
  uint64_t bytes = 0;
  // Finalized allocations are identified by their base address; the ledger
  // needs the size to subtract on deallocation, because deallocate hands back
  // only the handle.
  std::unordered_map<uint64_t, uint64_t> sizes;
};

// Delegates mapping to LLVM's in-process manager and keeps the ledger. A
// wrapper is used instead of a hand-written page mapper: LLVM's in-process
// manager already applies W^X at finalization, and re-implementing it would add
// risk without adding evidence.
class LedgerMemoryManager : public jitlink::JITLinkMemoryManager {
public:
  LedgerMemoryManager(std::unique_ptr<jitlink::JITLinkMemoryManager> inner,
                      std::shared_ptr<MappingCounters> counters)
      : inner_(std::move(inner)), counters_(std::move(counters)) {}

  void allocate(const jitlink::JITLinkDylib *dylib, jitlink::LinkGraph &graph,
                OnAllocatedFunction on_allocated) override {
    uint64_t bytes = 0;
    for (auto &section : graph.sections())
      for (auto &block : section.blocks())
        bytes += block->getSize();
    inner_->allocate(dylib, graph,
                     [this, on_allocated = std::move(on_allocated),
                      bytes](AllocResult result) mutable {
                       if (!result) {
                         on_allocated(std::move(result));
                         return;
                       }
                       auto wrapped = std::make_unique<CountingInFlightAlloc>(
                           std::move(*result), counters_, bytes);
                       on_allocated(AllocResult(std::move(wrapped)));
                     });
  }

  void deallocate(std::vector<FinalizedAlloc> allocs,
                  OnDeallocatedFunction on_deallocated) override {
    std::vector<uint64_t> addresses;
    addresses.reserve(allocs.size());
    for (auto &alloc : allocs)
      addresses.push_back(alloc.getAddress().getValue());

    inner_->deallocate(std::move(allocs),
                       [this, on_deallocated = std::move(on_deallocated),
                        addresses = std::move(addresses)](Error error) mutable {
                         if (!error) {
                           std::lock_guard<std::mutex> lock(counters_->mutex);
                           for (uint64_t address : addresses) {
                             auto found = counters_->sizes.find(address);
                             if (found != counters_->sizes.end()) {
                               counters_->bytes -= found->second;
                               counters_->sizes.erase(found);
                               counters_->live -= 1;
                             }
                           }
                         }
                         on_deallocated(std::move(error));
                       });
  }

private:
  // Intercepts finalization so a size can be recorded against the handle that
  // deallocation will present later.
  class CountingInFlightAlloc : public InFlightAlloc {
  public:
    CountingInFlightAlloc(std::unique_ptr<InFlightAlloc> inner,
                          std::shared_ptr<MappingCounters> counters,
                          uint64_t bytes)
        : inner_(std::move(inner)), counters_(std::move(counters)),
          bytes_(bytes) {}

    void abandon(OnAbandonedFunction on_abandoned) override {
      inner_->abandon(std::move(on_abandoned));
    }

    void finalize(OnFinalizedFunction on_finalized) override {
      inner_->finalize([this, on_finalized = std::move(on_finalized)](
                           Expected<FinalizedAlloc> result) mutable {
        if (result) {
          std::lock_guard<std::mutex> lock(counters_->mutex);
          counters_->sizes[result->getAddress().getValue()] = bytes_;
          counters_->bytes += bytes_;
          counters_->live += 1;
        }
        on_finalized(std::move(result));
      });
    }

  private:
    std::unique_ptr<InFlightAlloc> inner_;
    std::shared_ptr<MappingCounters> counters_;
    uint64_t bytes_;
  };

  std::unique_ptr<jitlink::JITLinkMemoryManager> inner_;
  std::shared_ptr<MappingCounters> counters_;
};

} // namespace

struct jitkit_engine {
  std::unique_ptr<LLVMContext> context;
  std::unique_ptr<TargetMachine> target_machine;
  std::unique_ptr<LedgerMemoryManager> memory_manager;
  std::unique_ptr<LLJIT> jit;
  std::shared_ptr<MappingCounters> mappings;
  std::vector<std::string> symbol_names;
  jitkit_ledger counters{};

  bool isPublished(const std::string &name) const {
    for (const std::string &published : symbol_names)
      if (published == name)
        return true;
    return false;
  }
  size_t max_object_bytes = 0;
};

const char *jitkit_llvm_version(void) { return LLVM_VERSION_STRING; }

jitkit_status jitkit_create(const jitkit_config *config, jitkit_engine **out,
                            char *err, size_t errlen) {
  if (out == nullptr) {
    setError(err, errlen, "out pointer is null");
    return JITKIT_INVALID_ARGUMENT;
  }
  *out = nullptr;

  InitializeNativeTarget();
  InitializeNativeTargetAsmPrinter();
  InitializeNativeTargetAsmParser();

  auto engine = std::make_unique<jitkit_engine>();
  engine->max_object_bytes = config != nullptr ? config->max_object_bytes : 0;

  std::string triple = (config != nullptr && config->triple != nullptr)
                           ? config->triple
                           : sys::getDefaultTargetTriple();
  auto builder = JITTargetMachineBuilder(Triple(triple));
  if (config != nullptr && config->cpu != nullptr)
    builder.setCPU(config->cpu);
  if (config != nullptr && config->features != nullptr)
    builder.setFeatures(config->features);

  auto target_machine = builder.createTargetMachine();
  if (!target_machine) {
    setError(err, errlen, target_machine.takeError());
    return JITKIT_LLVM_ERROR;
  }
  engine->target_machine = std::move(*target_machine);

  auto inner = jitlink::InProcessMemoryManager::Create();
  if (!inner) {
    setError(err, errlen, inner.takeError());
    return JITKIT_LLVM_ERROR;
  }
  engine->mappings = std::make_shared<MappingCounters>();
  engine->memory_manager = std::make_unique<LedgerMemoryManager>(
      std::move(*inner), engine->mappings);

  LedgerMemoryManager *memory_manager = engine->memory_manager.get();
  LLJITBuilder jit_builder;
  jit_builder.setJITTargetMachineBuilder(std::move(builder));
  jit_builder.setObjectLinkingLayerCreator(
      [memory_manager](ExecutionSession &session, const Triple &)
          -> Expected<std::unique_ptr<ObjectLayer>> {
        return std::make_unique<ObjectLinkingLayer>(session, *memory_manager);
      });

  auto jit = jit_builder.create();
  if (!jit) {
    setError(err, errlen, jit.takeError());
    return JITKIT_LLVM_ERROR;
  }
  engine->jit = std::move(*jit);
  engine->context = std::make_unique<LLVMContext>();

  *out = engine.release();
  return JITKIT_OK;
}

jitkit_status jitkit_add_ir(jitkit_engine *engine, const char *ir,
                            size_t length, char *err, size_t errlen) {
  if (engine == nullptr || ir == nullptr) {
    setError(err, errlen, "engine and ir are required");
    return JITKIT_INVALID_ARGUMENT;
  }
  const uint64_t started = processCpuNs();

  SMDiagnostic diagnostic;
  auto buffer =
      MemoryBuffer::getMemBufferCopy(StringRef(ir, length), "jitkit-ir");
  auto module =
      parseIR(buffer->getMemBufferRef(), diagnostic, *engine->context);
  if (!module) {
    std::string text;
    raw_string_ostream stream(text);
    diagnostic.print("jitkit", stream, false);
    setError(err, errlen, stream.str());
    return JITKIT_LLVM_ERROR;
  }

  std::string reason;
  raw_string_ostream reason_stream(reason);
  if (verifyModule(*module, &reason_stream)) {
    setError(err, errlen, "module failed verification: " + reason_stream.str());
    return JITKIT_LLVM_ERROR;
  }

  // Audited symbol surface enforced before linking. A declaration that the
  // module actually references must already be published, otherwise a lookup
  // would fail later and leave the lane's JITDylib in a failed state that LLVM
  // 14 cannot tear down safely. Rejecting here keeps that state unreachable.
  for (Function &function : *module) {
    if (!function.isDeclaration() || function.use_empty())
      continue;
    StringRef symbol_name = function.getName();
    if (symbol_name.startswith("llvm."))
      continue; // LLVM intrinsics are provided by the JIT itself
    if (!engine->isPublished(symbol_name.str())) {
      setError(err, errlen,
               "unpublished symbol referenced: " + symbol_name.str() +
                   "; publish it with jitkit_add_host_symbol first");
      return JITKIT_REJECTED;
    }
  }
  for (GlobalValue &global : module->globals()) {
    if (!global.isDeclaration() || global.use_empty())
      continue;
    StringRef symbol_name = global.getName();
    if (!engine->isPublished(symbol_name.str())) {
      setError(err, errlen,
               "unpublished global referenced: " + symbol_name.str() +
                   "; publish it with jitkit_add_host_symbol first");
      return JITKIT_REJECTED;
    }
  }

  SmallVector<char, 0> bytes;
  raw_svector_ostream object_stream(bytes);
  legacy::PassManager passes;
  if (engine->target_machine->addPassesToEmitFile(
          passes, object_stream, nullptr, CodeGenFileType::CGFT_ObjectFile)) {
    setError(err, errlen, "target does not support emitting an object file");
    return JITKIT_LLVM_ERROR;
  }
  passes.run(*module);

  if (engine->max_object_bytes != 0 &&
      bytes.size() > engine->max_object_bytes) {
    setError(err, errlen, "generated object exceeds the declared bound");
    return JITKIT_REJECTED;
  }

  const uint64_t hash = fnv1a64Hash(bytes.data(), bytes.size());
  auto object = MemoryBuffer::getMemBufferCopy(
      StringRef(bytes.data(), bytes.size()), "jitkit-object");
  if (Error error = engine->jit->addObjectFile(std::move(object))) {
    setError(err, errlen, std::move(error));
    return JITKIT_LLVM_ERROR;
  }

  engine->counters.objects += 1;
  engine->counters.generated_bytes += bytes.size();
  engine->counters.generated_hash = hash;
  engine->counters.compile_cpu_ns += processCpuNs() - started;
  return JITKIT_OK;
}

jitkit_status jitkit_add_host_symbol(jitkit_engine *engine, const char *name,
                                     void *address, char *err, size_t errlen) {
  if (engine == nullptr || name == nullptr || address == nullptr) {
    setError(err, errlen, "engine, name and address are required");
    return JITKIT_INVALID_ARGUMENT;
  }
  MangleAndInterner intern(engine->jit->getExecutionSession(),
                           engine->jit->getDataLayout());
  SymbolMap symbols;
  symbols[intern(name)] = JITEvaluatedSymbol(pointerToJITTargetAddress(address),
                                             JITSymbolFlags::Exported);
  if (Error error = engine->jit->getMainJITDylib().define(
          absoluteSymbols(std::move(symbols)))) {
    setError(err, errlen, std::move(error));
    return JITKIT_LLVM_ERROR;
  }
  engine->symbol_names.emplace_back(name);
  return JITKIT_OK;
}

jitkit_status jitkit_lookup(jitkit_engine *engine, const char *symbol,
                            void **address, char *err, size_t errlen) {
  if (engine == nullptr || symbol == nullptr || address == nullptr) {
    setError(err, errlen, "engine, symbol and address are required");
    return JITKIT_INVALID_ARGUMENT;
  }
  auto found = engine->jit->lookup(symbol);
  if (!found) {
    setError(err, errlen, found.takeError());
    return JITKIT_NOT_FOUND;
  }
  *address =
      reinterpret_cast<void *>(static_cast<uintptr_t>(found->getAddress()));
  return JITKIT_OK;
}

jitkit_status jitkit_ledger_read(const jitkit_engine *engine,
                                 jitkit_ledger *out) {
  if (engine == nullptr || out == nullptr)
    return JITKIT_INVALID_ARGUMENT;
  jitkit_ledger ledger = engine->counters;
  std::shared_ptr<MappingCounters> live_mappings = engine->mappings;
  std::lock_guard<std::mutex> lock(live_mappings->mutex);
  ledger.mapping_live = live_mappings->live;
  ledger.mapping_bytes = live_mappings->bytes;
  *out = ledger;
  return JITKIT_OK;
}

jitkit_status jitkit_destroy(jitkit_engine *engine, jitkit_ledger *final_ledger,
                             char *err, size_t errlen) {
  if (engine == nullptr) {
    setError(err, errlen, "engine is null");
    return JITKIT_INVALID_ARGUMENT;
  }
  std::unique_ptr<jitkit_engine> owned(engine);
  std::shared_ptr<MappingCounters> live_mappings = owned->mappings;
  jitkit_ledger before;
  (void)jitkit_ledger_read(engine, &before);

  owned->jit.reset(); // releases every mapping through the manager
  owned->memory_manager.reset();
  owned->target_machine.reset();
  owned->context.reset();

  jitkit_ledger after = owned->counters;
  {
    std::lock_guard<std::mutex> lock(live_mappings->mutex);
    after.mapping_live = live_mappings->live;
    after.mapping_bytes = live_mappings->bytes;
  }
  if (final_ledger != nullptr)
    *final_ledger = after;

  if (after.mapping_live != 0) {
    setError(err, errlen,
             "mapping leak: " + std::to_string(after.mapping_live) +
                 " allocation(s) survived teardown (" +
                 std::to_string(before.mapping_live) + " were live before)");
    return JITKIT_LLVM_ERROR;
  }
  return JITKIT_OK;
}
