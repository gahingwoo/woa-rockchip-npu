# Third-party code

This repository is GPL-2.0-only ([LICENSE](LICENSE)).

| What | Where | Licence |
|---|---|---|
| [charsiu](https://github.com/gahingwoo/charsiu), by the same author | `external/charsiu`; `charsiu_*.exe` | GPL-2.0-only |
| Arm optimized-routines (math functions) | `port/libm`; `charsiu_*.exe` | MIT OR Apache-2.0 WITH LLVM-exception, used as MIT ([text](port/libm/LICENSE.optimized-routines)) |
| MinGW-w64 and LLVM runtimes, linked by llvm-mingw | `charsiu_*.exe` | [LICENSES-RUNTIME.txt](LICENSES-RUNTIME.txt) |

The drivers follow mainline Linux's rocket NPU driver (GPL-2.0-only). The source of a package is this
repository, with its submodule, at the commits in the package's `VERSION`.

## Downloaded

The `charsiu` command downloads the models `zoo.txt` names from Hugging Face or ModelScope. Each
model has its own licence, on its page there; Llama and Gemma models have
terms of use of their own. No model is in this repository or its packages.
