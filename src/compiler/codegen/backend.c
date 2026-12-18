#include "rupa.h"

/* Dispatch backend IR. Backend C memakai codegen C yang sudah ada;
 * backend WASM memakai Track B (wasm/wasm_backend.c). Backend ASM belum
 * diimplementasikan dan ditolak dengan pesan jelas. */

const char *backendKindName(BackendKind kind) {
  switch (kind) {
  case BACKEND_C: return "c";
  case BACKEND_ASM: return "asm";
  case BACKEND_WASM: return "wasm";
  case BACKEND_WASM_C: return "wasm-c";
  default: return "unknown";
  }
}

BackendKind backendKindFromTarget(const char *target, bool *ok) {
  if (ok) *ok = true;
  if (!target || !*target) return BACKEND_C;
  if (!strcmp(target, "c") || !strcmp(target, "native")) return BACKEND_C;
  if (!strcmp(target, "asm")) return BACKEND_ASM;
  if (!strcmp(target, "wasm") || !strcmp(target, "wasm32")) return BACKEND_WASM;
  if (!strcmp(target, "wasm-c") || !strcmp(target, "wasm32-c"))
    return BACKEND_WASM_C;
  if (ok) *ok = false;
  return BACKEND_C;
}

int compileIRWithBackend(IRModule *ir, Node *ast, const char *sourcePath,
                         const char *output, BackendKind kind) {
  switch (kind) {
  case BACKEND_C:
    return compileIRWithFlags(ir, ast, sourcePath, output, NULL);
  case BACKEND_WASM:
    return compileIRWasm(ir, ast, sourcePath, output);
  case BACKEND_WASM_C:
    return compileIRWasmC(ir, ast, sourcePath, output);
  case BACKEND_ASM:
  default:
    fprintf(stderr, "rupa: backend '%s' belum diimplementasikan\n",
            backendKindName(kind));
    return 1;
  }
}
