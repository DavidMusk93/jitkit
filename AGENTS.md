# AGENTS.md -- jitkit

Repo-local contract. It extends the machine-wide rules; it never relaxes them.

## 1. Language and toolchain

| Rule                   | Detail                                                                                                                                                                                             |
| ---------------------- | -------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| Pure C11               | The lane is C calling LLVM's C API. No C++ translation unit, no wrapper builder language. A C++ file here is a regression.                                                                         |
| LLVM surface           | `llvm-c/` only: `LLJIT`, `LLVMRunPasses`, target machine, module, IR reader.                                                                                                                       |
| Development gate       | `make test-filc` runs Fil-C 0.686 over every file that does not call LLVM (`jitkit_ledger.c`, `jitkit_plan.c`) and re-probes the LLVM boundary. The probe's count is evidence; a paragraph is not. |
| Release                | `make release` uses Zig's bundled Clang (`zig cc`).                                                                                                                                                |
| Measured configuration | `-DNDEBUG` and `opt_level` are part of what a receipt describes. Without `-DNDEBUG` a measurement describes a library nobody ships.                                                                |

## 2. Measurement contract

| Rule                         | Detail                                                                                                                                                                                                                     |
| ---------------------------- | -------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| The ledger is the leak proof | `mapping_live == 0` after `jitkit_destroy`, read from `/proc/self/maps`, is the claim. Do not assert teardown without it.                                                                                                  |
| A floor is an assertion      | A gate that reports a number must fail when the number is not reached. A floor that is a property of the host or of the baseline compiler belongs in `make test-floor` and in `docs/receipts/`, not in the portable suite. |
| Record the host              | Every number in `docs/` names the CPU, compiler and LLVM version it came from.                                                                                                                                             |

## 3. Change discipline

| Rule                        | Detail                                                                                                                                                     |
| --------------------------- | ---------------------------------------------------------------------------------------------------------------------------------------------------------- |
| Feedback note per decision  | `feedback/NNNN-slug.md` with Summary / Architecture / Code targets / Verification gates / Decision log. A rejected idea keeps its file and flips `status`. |
| Gates before commit         | `make test`, `make test-filc`, `make test-asan`, `make lint-docs`, `make lint-public`.                                                                     |
| No C++ "for expressiveness" | A generator that wants more expressiveness writes more C or emits more IR. The lane never grows a second language.                                         |

## 4. Where experience lives

| Layer                            | What goes there                                                                                  |
| -------------------------------- | ------------------------------------------------------------------------------------------------ |
| `feedback/`                      | why a decision was made, with the numbers                                                        |
| `docs/demo.md`, `docs/receipts/` | recorded runs and host identity                                                                  |
| nmem                             | the durable cross-session summary: decisions, the law a measurement established, the next target |
| this file                        | rules that must hold for any agent working here                                                  |
