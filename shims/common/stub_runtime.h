// stub_runtime.h - shared helpers for Lockhart shim DLLs.
#pragma once
#include <cstdint>
#include <intrin.h>
#include "../../common/lhlog.h"

namespace lh {
// Called by every not-yet-implemented stub. Logs the function, who called it and the call
// stack, then either stops the game with a message (default) or returns 0 if LH_CONTINUE=1.
// A few DLLs whose failure is harmless (see stub_runtime.cpp) always return 0 and continue.
uint64_t unimplemented(const char* dll, const char* func, void* caller);
}  // namespace lh

// One generated stub. Index keeps internal names unique and C-safe (some exports are C++ mangled).
#define LH_STUB(idx, dll, func) \
    extern "C" uint64_t lh_stub_##idx(void) { return lh::unimplemented(dll, func, _ReturnAddress()); }

// Marks a hand-written implementation for tools/gen_import_map.py:
//   LH_EXPORT(lh_XMemAlloc, "XMemAlloc")
//   extern "C" void* lh_XMemAlloc(size_t size, uint64_t attributes) { ... }
// Expands to nothing; the generator reads it and maps the export in exports.def.
#define LH_EXPORT(ident, exported_name)
