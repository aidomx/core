/* wasm_codegen.c — codegen fungsi IR + closure/environment. */
#include "wasm_backend_internal.h"

/* ==================== Codegen ==================== */

void cgErrSet(CgErr *e, const char *fmt, ...) {
  if (!e || !e->msg || e->cap == 0 || e->msg[0]) return;
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(e->msg, e->cap, fmt, ap);
  va_end(ap);
}

const char *irOpName2(IROpcode op) {
  switch (op) {
  case IR_NOP: return "nop";
  case IR_CONST: return "const";
  case IR_LOAD: return "load";
  case IR_STORE: return "store";
  case IR_ADD: return "add";
  case IR_SUB: return "sub";
  case IR_MUL: return "mul";
  case IR_DIV: return "div";
  case IR_MOD: return "mod";
  case IR_NEG: return "neg";
  case IR_EQ: return "eq";
  case IR_NE: return "ne";
  case IR_LT: return "lt";
  case IR_LE: return "le";
  case IR_GT: return "gt";
  case IR_GE: return "ge";
  case IR_NOT: return "not";
  case IR_AND: return "and";
  case IR_OR: return "or";
  case IR_MEMBER_GET: return "member_get";
  case IR_MEMBER_SET: return "member_set";
  case IR_INDEX_GET: return "index_get";
  case IR_INDEX_SET: return "index_set";
  case IR_CALL: return "call";
  case IR_RETURN: return "return";
  case IR_INTERP: return "interp";
  case IR_CHECK: return "check";
  case IR_JUMP: return "jump";
  case IR_BRANCH: return "branch";
  case IR_ALLOC: return "alloc";
  case IR_REALLOC: return "realloc";
  case IR_FREE: return "free";
  case IR_STRSLOT_GET: return "strslot_get";
  case IR_STRSLOT_SET: return "strslot_set";
  case IR_PROBE_ABSENT: return "probe_absent";
  case IR_UNBIND: return "unbind";
  case IR_MARK_PUB: return "mark_pub";
  case IR_CAST: return "cast";
  default: return "unknown";
  }
}

bool findFn(Cg *cg, const char *name, uint32_t *idxOut) {
  uint32_t idx = 0;
  for (IRFunction *f = cg->ir->first_function; f; f = f->next, idx++) {
    if (f->name && name && !strcmp(f->name, name)) {
      *idxOut = idx;
      return true;
    }
  }
  return false;
}

/* Push pointer sel nilai ke operand wasm. dst=true untuk target tulis
 * (selalu sel lokal/non-entry atau sel global entry); dst=false untuk
 * baca dengan fallback ke sel global bila binding lokal belum present. */
Var *fmVarOf(FrameMap *m, IRValue *v) {
  if (!m || !v) return NULL;
  for (size_t i = 0; i < m->count; i++)
    if (m->vars[i].v == v) return &m->vars[i];
  return NULL;
}

bool emitValPtrMode(Cg *cg, WBuf *b, FrameMap *fm,
                           uint32_t baseLocal, IRValue *v, CgErr *err,
                           const char *fnName, bool dst) {
  if (!v) {
    opI32Const(b, SCRATCH_DISCARD);
    return true;
  }
  if (v->kind == IR_VALUE_CONSTANT) {
    Const *c = constFind(&cg->consts, v);
    if (!c) {
      cgErrSet(err, "wasm backend: konstanta tidak ditemukan di fungsi '%s'",
               fnName);
      opI32Const(b, SCRATCH_DISCARD);
      return false;
    }
    opI32Const(b, (int32_t)c->cell);
    return true;
  }
  if (v->kind == IR_VALUE_FUNCTION || v->kind == IR_VALUE_NONE) {
    cgErrSet(err,
             "wasm backend: nilai fungsi 'fn:%s' belum didukung sebagai "
             "operand di fungsi '%s'",
             v->data.name ? v->data.name : "?", fnName);
    opI32Const(b, SCRATCH_DISCARD);
    return false;
  }
  bool namedVar = (v->kind == IR_VALUE_LOCAL || v->kind == IR_VALUE_GLOBAL ||
                   v->kind == IR_VALUE_PARAM);
  Var *fvar = namedVar ? fmVarOf(fm, v) : NULL;
  if (fvar && fvar->envIdx >= 0) {
    if (!fvar->envGlobal) {
      opLocalGet(b, baseLocal + 3);
      uint32_t eoff = (uint32_t)fvar->envIdx * 16;
      if (eoff) { opI32Const(b, (int32_t)eoff); opI32Add(b); }
      return true;
    }
    if (!dst) {
      uint32_t off = fmOff(fm, v);
      uint32_t eoff = (uint32_t)fvar->envIdx * 16;
      int pi = v->data.name ? fmPresIdx(fm, v->data.name) : -1;
      if (pi >= 0 && off != UINT32_MAX) {
        uint32_t po = fm->presBase + (uint32_t)pi * 4;
        opLocalGet(b, baseLocal);
        if (po) { opI32Const(b, (int32_t)po); opI32Add(b); }
        opLoadI32(b, 0);
        opIf(b, 0x7f);
        opLocalGet(b, baseLocal);
        if (off) { opI32Const(b, (int32_t)off); opI32Add(b); }
        opElse(b);
        opGlobalGet(b, 2);
        if (eoff) { opI32Const(b, (int32_t)eoff); opI32Add(b); }
        opEnd(b);
        return true;
      }
      opGlobalGet(b, 2);
      if (eoff) { opI32Const(b, (int32_t)eoff); opI32Add(b); }
      return true;
    }
    /* Tulis ke sel lokal (presence menandai binding lokal per call). */
  }
  int gov = namedVar && v->data.name ? globalOffsetOf(cg, v->data.name) : -1;
  uint32_t off = fmOff(fm, v);
  if (gov >= 0) {
    if (fm->isEntry) {
      opI32Const(b, gov);
      return true;
    }
    if (!dst && off != UINT32_MAX) {
      int pi = v->data.name ? fmPresIdx(fm, v->data.name) : -1;
      if (pi >= 0) {
        /* presence != 0 -> sel lokal; selain itu baca sel global modul */
        opLocalGet(b, baseLocal);
        if (off) {
          opI32Const(b, (int32_t)off);
          opI32Add(b);
        }
        opI32Const(b, gov);
        uint32_t po = fm->presBase + (uint32_t)pi * 4;
        opLocalGet(b, baseLocal);
        if (po) {
          opI32Const(b, (int32_t)po);
          opI32Add(b);
        }
        opLoadI32(b, 0);
        opSelect(b);
        return true;
      }
    }
  }
  if (off == UINT32_MAX) {
    cgErrSet(err, "wasm backend: nilai '%s' tidak dikenal di fungsi '%s'",
             v->data.name ? v->data.name : "?", fnName);
    opI32Const(b, SCRATCH_DISCARD);
    return false;
  }
  opLocalGet(b, baseLocal);
  if (off) {
    opI32Const(b, (int32_t)off);
    opI32Add(b);
  }
  return true;
}

bool emitValPtr(Cg *cg, WBuf *b, FrameMap *fm, uint32_t baseLocal,
                       IRValue *v, CgErr *err, const char *fnName) {
  return emitValPtrMode(cg, b, fm, baseLocal, v, err, fnName, false);
}

bool emitDstPtr(Cg *cg, WBuf *b, FrameMap *fm, uint32_t baseLocal,
                       IRValue *v, CgErr *err, const char *fnName) {
  return emitValPtrMode(cg, b, fm, baseLocal, v, err, fnName, true);
}

/* Tulis null ke sel (ptr di stack? tidak; ptrExpr diemisi lewat callback).
 * Implementasi: emitPtr(dst) -> i32.const TAG_NULL -> store tag. */
void emitSetNullAt(WBuf *b, Cg *cg, FrameMap *fm, uint32_t baseLocal,
                          IRValue *dst, CgErr *err, const char *fnName) {
  if (!dst) return;
  emitDstPtr(cg, b, fm, baseLocal, dst, err, fnName);
  opI32Const(b, TAG_NULL);
  opStoreI32(b, 0);
}

/* Cek lock const untuk target bernama; jika terkunci -> die. */
void emitCheckLock(Cg *cg, WBuf *b, FrameMap *fm, uint32_t baseLocal,
                          IRValue *target, CgErr *err, const char *fnName) {
  if (!target || target->kind == IR_VALUE_TEMP ||
      target->kind == IR_VALUE_CONSTANT || target->kind == IR_VALUE_FUNCTION)
    return;
  uint32_t lo = fmLockOff(fm, target);
  if (lo == UINT32_MAX) return;
  opLocalGet(b, baseLocal);
  if (lo) { opI32Const(b, (int32_t)lo); opI32Add(b); }
  opLoadI32(b, 0);
  opIf(b, 0x40);
  opI32Const(b, (int32_t)cg->rt.addrConstErr);
  opI32Const(b, (int32_t)cg->rt.lenConstErr);
  opCall(b, H_DIE);
  opEnd(b);
  (void)err;
  (void)fnName;
}

void emitSetLock(WBuf *b, FrameMap *fm, uint32_t baseLocal,
                        IRValue *target) {
  if (!target || target->kind == IR_VALUE_TEMP ||
      target->kind == IR_VALUE_CONSTANT || target->kind == IR_VALUE_FUNCTION)
    return;
  uint32_t lo = fmLockOff(fm, target);
  if (lo == UINT32_MAX) return;
  opLocalGet(b, baseLocal);
  if (lo) { opI32Const(b, (int32_t)lo); opI32Add(b); }
  opI32Const(b, 1);
  opStoreI32(b, 0);
}

/* Tandai status present binding bernama (dipakai store/result & unbind). */
void emitPresenceSet(WBuf *b, FrameMap *fm, uint32_t baseLocal,
                            const char *name, int present) {
  int pi = fmPresIdx(fm, name);
  if (pi < 0) return;
  uint32_t po = fm->presBase + (uint32_t)pi * 4;
  opLocalGet(b, baseLocal);
  if (po) { opI32Const(b, (int32_t)po); opI32Add(b); }
  opI32Const(b, present);
  opStoreI32(b, 0);
}

void emitPresenceMark(WBuf *b, FrameMap *fm, uint32_t baseLocal,
                             IRValue *v) {
  if (!v || !v->data.name) return;
  if (v->kind == IR_VALUE_TEMP || v->kind == IR_VALUE_CONSTANT ||
      v->kind == IR_VALUE_FUNCTION)
    return;
  emitPresenceSet(b, fm, baseLocal, v->data.name, 1);
}

/* Salin sel src -> dst memakai load/store i64 dengan base ekspresi
 * yang dievaluasi ulang. */
void emitCopyCell(WBuf *b, Cg *cg, FrameMap *fm, uint32_t baseLocal,
                         IRValue *dst, IRValue *src, CgErr *err,
                         const char *fnName) {
  if (!dst) return;
  for (int word = 0; word < 2; word++) {
    uint32_t off = (uint32_t)(word * 8);
    emitDstPtr(cg, b, fm, baseLocal, dst, err, fnName);
    emitValPtr(cg, b, fm, baseLocal, src, err, fnName);
    opLoadI64(b, off);
    opStoreI64(b, off);
  }
}

uint32_t frameSizeOf(FrameMap *fm) {
  uint32_t cells = (uint32_t)(fm->count * 16);
  uint32_t locks = (uint32_t)(fm->count * 4);
  uint32_t pres = (uint32_t)(fm->presCount * 4);
  uint32_t scratch = fm->maxCallArgs * 4;
  uint32_t scratchOff = (cells + locks + pres + 7u) & ~7u;
  uint32_t total = scratchOff + scratch + 8; /* +8 cadangan alignment */
  return (total + 15u) & ~15u;
}

int blockIdxOf(IRBlock **blocks, size_t n, IRBlock *target) {
  for (size_t i = 0; i < n; i++)
    if (blocks[i] == target) return (int)i;
  return -1;
}

/* Closure (langkah 2): indeks tabel = indeks fungsi user dalam urutan module.
 * Mengembalikan -1 bila nama tidak ditemukan. */
int32_t closureTableIndex(Cg *cg, const char *name) {
  int32_t k = 0;
  for (IRFunction *f = cg->ir->first_function; f; f = f->next, k++)
    if (f->name && strcmp(f->name, name) == 0) return k;
  return -1;
}

IRFunction *functionByTableIndex(Cg *cg, int32_t tableIdx) {
  int32_t k = 0;
  for (IRFunction *f = cg->ir->first_function; f; f = f->next, k++)
    if (k == tableIdx) return f;
  return NULL;
}

int fnCaptureEnvIndex(Cg *cg, IRFunction *fn, const char *name);

IRFunction *findFunctionByName(Cg *cg, const char *name) {
  if (!cg || !name) return NULL;
  for (IRFunction *f = cg->ir->first_function; f; f = f->next)
    if (f->name && !strcmp(f->name, name)) return f;
  return NULL;
}

void capSetFree(CapSet *cs) {
  if (!cs) return;
  free(cs->names);
  cs->names = NULL;
  cs->count = cs->cap = 0;
}

void capSetAdd(CapSet *cs, const char *name) {
  if (!cs || !name) return;
  for (size_t i = 0; i < cs->count; i++)
    if (!strcmp(cs->names[i], name)) return;
  if (cs->count == cs->cap) {
    size_t next = cs->cap ? cs->cap * 2 : 4;
    const char **grown = realloc(cs->names, next * sizeof(*grown));
    if (!grown) return;
    cs->names = grown;
    cs->cap = next;
  }
  cs->names[cs->count++] = name;
}

int capSetIndex(const CapSet *cs, const char *name) {
  if (!cs || !name) return -1;
  for (size_t i = 0; i < cs->count; i++)
    if (!strcmp(cs->names[i], name)) return (int)i;
  return -1;
}

/* Daftar capture lokal (non-global) dari semua closure yang dibuat di fn,
 * dalam urutan kemunculan. Dipakai sebagai layout environment bersama. */
CapSet functionCaptureEnvNames(Cg *cg, IRFunction *fn) {
  CapSet cs;
  memset(&cs, 0, sizeof(cs));
  if (!cg || !fn) return cs;
  for (IRBlock *b = fn->first_block; b; b = b->next) {
    for (IRInstruction *i = b->first; i; i = i->next) {
      if (i->op != IR_INTERP) continue;
      char cname[32];
      snprintf(cname, sizeof(cname), "__closure_%d", (int)i->data.call.count);
      IRFunction *tf = findFunctionByName(cg, cname);
      if (!tf) continue;
      for (size_t k = 0; k < tf->capture_count; k++) {
        const char *cn = tf->captures[k];
        if (!cn || globalOffsetOf(cg, cn) >= 0) continue;
        capSetAdd(&cs, cn);
      }
    }
  }
  return cs;
}

/* Indeks slot environment untuk capture di body closure: ikuti layout
 * environment fungsi induk agar sel dipakai bersama (bukan salinan). */
int closureCaptureEnvIndex(Cg *cg, IRFunction *closureFn,
                                  const char *name) {
  if (!cg || !closureFn || !name) return -1;
  if (closureFn->name && !strncmp(closureFn->name, "__closure_", 10)) {
    int id = atoi(closureFn->name + 10);
    for (IRFunction *p = cg->ir->first_function; p; p = p->next) {
      bool parent = false;
      for (IRBlock *b = p->first_block; b && !parent; b = b->next)
        for (IRInstruction *i = b->first; i; i = i->next)
          if (i->op == IR_INTERP && (int)i->data.call.count == id) {
            parent = true;
            break;
          }
      if (!parent) continue;
      CapSet cs = functionCaptureEnvNames(cg, p);
      int idx = capSetIndex(&cs, name);
      capSetFree(&cs);
      if (idx >= 0) return idx;
    }
  }
  return fnCaptureEnvIndex(cg, closureFn, name);
}

bool fnCaptureIsGlobal(Cg *cg, IRFunction *fn, const char *name) {
  if (!cg || !fn || !name) return false;
  for (size_t i = 0; i < fn->capture_count; i++)
    if (fn->captures[i] && !strcmp(fn->captures[i], name))
      return globalOffsetOf(cg, name) >= 0;
  return false;
}

/* Capture lokal (bukan sel global modul) dipetakan ke slot environment. */
int fnCaptureEnvIndex(Cg *cg, IRFunction *fn, const char *name) {
  if (!cg || !fn || !name) return -1;
  int idx = 0;
  for (size_t i = 0; i < fn->capture_count; i++) {
    const char *cn = fn->captures[i];
    if (!cn || globalOffsetOf(cg, cn) >= 0) continue;
    if (!strcmp(cn, name)) return idx;
    idx++;
  }
  return -1;
}

uint32_t fnCaptureEnvCount(Cg *cg, IRFunction *fn) {
  if (!cg || !fn) return 0;
  uint32_t n = 0;
  for (size_t i = 0; i < fn->capture_count; i++) {
    const char *cn = fn->captures[i];
    if (cn && globalOffsetOf(cg, cn) < 0) n++;
  }
  return n;
}

/* Tulis nilai closure ke dst: tag TAG_FN, len 0, payload = (env<<32)|idx. */
void emitSetClosureAt(WBuf *b, Cg *cg, FrameMap *fm, uint32_t baseLocal,
                             IRValue *dst, uint32_t tableIdx,
                             uint32_t envLocal, CgErr *err,
                             const char *fnName) {
  if (!dst) return;
  emitDstPtr(cg, b, fm, baseLocal, dst, err, fnName);
  opI32Const(b, TAG_FN);
  opStoreI32(b, 0);
  emitDstPtr(cg, b, fm, baseLocal, dst, err, fnName);
  opI32Const(b, 0);
  opStoreI32(b, 4);
  emitDstPtr(cg, b, fm, baseLocal, dst, err, fnName);
  if (envLocal != UINT32_MAX) {
    opLocalGet(b, envLocal);
    opI64ExtendI32U(b);
    opI64Const(b, 32);
    opI64Shl(b);
    opI64Const(b, (int64_t)tableIdx);
    opI64Or(b);
  } else {
    opI64Const(b, (int64_t)tableIdx);
  }
  opStoreI64(b, 8);
}

/* len(x) dan isNull(x) sebagai builtin wasm. len: string/array -> panjang
 * dari field len sel (offset 4); selain itu null. isNull: true bila null. */
static void emitBuiltinLen(Cg *cg, WBuf *b, FrameMap *fm, uint32_t baseLocal,
                           IRInstruction *i, CgErr *err, const char *fnName) {
  IRValue *arg = i->data.call.args[0];
  /* string: panjang di field len sel (offset 4). */
  emitValPtr(cg, b, fm, baseLocal, arg, err, fnName);
  opLoadI32(b, 0);
  opI32Const(b, TAG_STR);
  opI32Eq(b);
  opIf(b, 0x40);
  emitDstPtr(cg, b, fm, baseLocal, i->result, err, fnName);
  opI32Const(b, TAG_NUM);
  opStoreI32(b, 0);
  emitDstPtr(cg, b, fm, baseLocal, i->result, err, fnName);
  opI32Const(b, 0);
  opStoreI32(b, 4);
  emitDstPtr(cg, b, fm, baseLocal, i->result, err, fnName);
  emitValPtr(cg, b, fm, baseLocal, arg, err, fnName);
  opLoadI32(b, 4);
  opI64ExtendI32U(b);
  opStoreI64(b, 8);
  opElse(b);
  /* array: panjang ada di header array (payload -> +4), bukan di field len sel. */
  emitValPtr(cg, b, fm, baseLocal, arg, err, fnName);
  opLoadI32(b, 0);
  opI32Const(b, TAG_ARR);
  opI32Eq(b);
  opIf(b, 0x40);
  emitDstPtr(cg, b, fm, baseLocal, i->result, err, fnName);
  opI32Const(b, TAG_NUM);
  opStoreI32(b, 0);
  emitDstPtr(cg, b, fm, baseLocal, i->result, err, fnName);
  opI32Const(b, 0);
  opStoreI32(b, 4);
  emitDstPtr(cg, b, fm, baseLocal, i->result, err, fnName);
  emitValPtr(cg, b, fm, baseLocal, arg, err, fnName);
  opLoadI64(b, 8);
  opI32WrapI64(b);
  opLoadI32(b, 4);
  opI64ExtendI32U(b);
  opStoreI64(b, 8);
  opElse(b);
  emitSetNullAt(b, cg, fm, baseLocal, i->result, err, fnName);
  opEnd(b);
  opEnd(b);
}

static void emitBuiltinIsNull(Cg *cg, WBuf *b, FrameMap *fm, uint32_t baseLocal,
                              IRInstruction *i, CgErr *err, const char *fnName) {
  IRValue *arg = i->data.call.args[0];
  emitDstPtr(cg, b, fm, baseLocal, i->result, err, fnName);
  opI32Const(b, TAG_BOOL);
  opStoreI32(b, 0);
  emitDstPtr(cg, b, fm, baseLocal, i->result, err, fnName);
  opI32Const(b, 0);
  opStoreI32(b, 4);
  emitDstPtr(cg, b, fm, baseLocal, i->result, err, fnName);
  emitValPtr(cg, b, fm, baseLocal, arg, err, fnName);
  opLoadI32(b, 0);
  opI32Const(b, TAG_NULL);
  opI32Eq(b);
  opI64ExtendI32U(b);
  opStoreI64(b, 8);
}

/* Nama builtin fungsi dari bade/src/builtins.c. Panggilan ke nama ini bukan
 * pemanggilan closure: backend wasm belum mendukungnya dan harus menolak
 * dengan pesan yang menyebut nama builtin itu. */
static bool isRupaBuiltinName(const char *n) {
  static const char *const names[] = {
    "_events", "_runtimeScript", "ctrl", "input", "isNull", "len", "modhelp",
    "random", "type"};
  for (size_t k = 0; k < sizeof(names) / sizeof(names[0]); k++)
    if (strcmp(n, names[k]) == 0) return true;
  return false;
}

/* Pemanggilan closure lewat variabel (langkah 3). Sel callee harus TAG_FN
 * (selain itu trap). Stack call_indirect: dst, args..., indeks tabel (32 bit
 * rendah payload). Tipe = userTypes[argc]; arity tidak cocok = trap runtime. */
void emitClosureCall(Cg *cg, WBuf *b, FrameMap *fm, uint32_t baseLocal,
                            IRInstruction *i, CgErr *err, const char *fnName) {
  size_t argc = i->data.call.count;
  uint32_t typeIdx = argc <= 16 ? cg->userTypes[argc] : UINT32_MAX;
  if (typeIdx == UINT32_MAX) {
    cgErrSet(err,
             "wasm backend: closure dengan %zu argumen tidak punya tipe "
             "(fungsi '%s')", argc, fnName);
    return;
  }
  IRValue *callee = i->data.call.callee;
  uint32_t auxLocal = baseLocal + 2;
  /* Simpan g_env lama, pasang environment closure dari payload (env<<32|idx). */
  opGlobalGet(b, 2);
  opLocalSet(b, auxLocal);
  emitValPtr(cg, b, fm, baseLocal, callee, err, fnName);
  opLoadI64(b, 8);
  opI64Const(b, 32);
  opI64ShrU(b);
  opI32WrapI64(b);
  opGlobalSet(b, 2);
  emitValPtr(cg, b, fm, baseLocal, callee, err, fnName);
  opLoadI32(b, 0);
  opI32Const(b, TAG_FN);
  opI32Ne(b);
  opIf(b, 0x40);
  opUnreachable(b);
  opEnd(b);
  if (i->result) emitDstPtr(cg, b, fm, baseLocal, i->result, err, fnName);
  else opI32Const(b, SCRATCH_DISCARD);
  for (size_t a = 0; a < argc; a++)
    emitValPtr(cg, b, fm, baseLocal, i->data.call.args[a], err, fnName);
  emitValPtr(cg, b, fm, baseLocal, callee, err, fnName);
  opLoadI64(b, 8);
  opI32WrapI64(b);
  opCallIndirect(b, typeIdx);
  opLocalGet(b, auxLocal);
  opGlobalSet(b, 2);
  if (i->result) emitPresenceMark(b, fm, baseLocal, i->result);
}

/* Builtin yang dipetakan langsung ke helper host (Track B saja).
 * Nama ini tidak ada di interpreter/native; lihat maps/host-abi.md. */
typedef struct HostBuiltin {
  const char *name;
  uint32_t helperOffset; /* relatif terhadap gWasmImportBase */
  size_t argc;
  bool hasResult;
} HostBuiltin;

static const HostBuiltin hostBuiltins[] = {
    {"toString", 35, 1, true},
    {"domQuery", 36, 1, true},
    {"domCreate", 37, 1, true},
    {"domText", 38, 1, true},
    {"domSetText", 39, 2, false},
    {"domSetAttr", 40, 3, false},
    {"domAppend", 41, 2, false},
    {"domOn", 42, 3, false},
    {"logWrite", 43, 2, false},
    {"storageGet", 44, 1, true},
    {"storageSet", 45, 2, false},
    {"nowMs", 49, 0, true},
    {"random", 50, 0, true},
    {"timerSet", 51, 2, true},
    {"timerClear", 52, 1, false},
    {"queueMicrotask", 53, 1, false},
    {"domSetProp", 54, 3, false},
    {"domInsertBefore", 55, 3, false},
    {"domRemove", 56, 1, false},
    {"domMove", 57, 3, false},
    {"domOff", 58, 2, false},
    {"domFocus", 59, 1, false},
    {"domScrollIntoView", 60, 1, false},
    {"domBatchBegin", 61, 0, false},
    {"domBatchEnd", 62, 0, false},
    {"netFetch", 63, 2, true},
    {"netAbort", 64, 1, false},
    {"navPush", 46, 1, false},
    {"navReplace", 47, 1, false},
    {"navCurrent", 48, 0, true},
};

static bool isHostBuiltin(const char *name, size_t argc, uint32_t *helperOut,
                          bool *hasResultOut) {
  if (!name) return false;
  for (size_t i = 0; i < sizeof(hostBuiltins) / sizeof(hostBuiltins[0]); i++) {
    const HostBuiltin *h = &hostBuiltins[i];
    if (strcmp(h->name, name) != 0) continue;
    if (h->argc != argc) return false;
    if (helperOut) *helperOut = gWasmImportBase + h->helperOffset;
    if (hasResultOut) *hasResultOut = h->hasResult;
    return true;
  }
  return false;
}

/* Apakah fungsi pernah men-store ke nama ini? Dipakai untuk membedakan
 * binding `stdout`/`stderr` bawaan host dari variabel pengguna bernama sama. */
static bool fnAssignsName(IRFunction *fn, const char *name) {
  if (!fn || !name) return false;
  for (IRBlock *bl = fn->first_block; bl; bl = bl->next)
    for (IRInstruction *in = bl->first; in; in = in->next) {
      if (in->op != IR_STORE) continue;
      IRValue *t = in->data.store.target;
      if (t && t->data.name && !strcmp(t->data.name, name)) return true;
    }
  return false;
}

void emitFunction(Cg *cg, IRFunction *fn, uint32_t fnIdx, bool isEntry,
                         CgErr *err) {
  (void)fnIdx;
  const char *fnName = fn->name ? fn->name : "?";
  FrameMap fm;
  fmInit(&fm);
  bool ok = true;
  collectFrameFunc(&fm, fn, &ok);
  fm.isEntry = isEntry;
  CapSet ownCaps = functionCaptureEnvNames(cg, fn);
  bool closureFn = fn->capture_count > 0;
  for (size_t vi = 0; vi < fm.count; vi++) {
    Var *var = &fm.vars[vi];
    IRValue *v = var->v;
    if (!v || !v->data.name) continue;
    if (v->kind != IR_VALUE_LOCAL && v->kind != IR_VALUE_GLOBAL &&
        v->kind != IR_VALUE_PARAM)
      continue;
    if (closureFn) {
      for (size_t k = 0; k < fn->capture_count; k++) {
        if (!fn->captures[k] || strcmp(fn->captures[k], v->data.name) != 0)
          continue;
        /* Capture top-level: fallback global saat baca, tulis lokal.
         * Capture lokal: baca dari g_env, tulis lokal (presence). */
        if (!fnCaptureIsGlobal(cg, fn, v->data.name)) {
          var->envIdx = closureCaptureEnvIndex(cg, fn, v->data.name);
          var->envGlobal = true;
        }
        break;
      }
    }
    if (var->envIdx < 0) {
      int li = capSetIndex(&ownCaps, v->data.name);
      if (li >= 0) {
        var->envIdx = li;
        var->envGlobal = false;
      }
    }
  }
  if (!ok) {
    capSetFree(&ownCaps);
    cgErrSet(err, "wasm backend: kehabisan memori");
    fmFree(&fm);
    return;
  }
  /* Blok berurutan */
  IRBlock **blocks = NULL;
  size_t nb = 0;
  for (IRBlock *bl = fn->first_block; bl; bl = bl->next) {
    IRBlock **grown = realloc(blocks, (nb + 1) * sizeof(*blocks));
    if (!grown) {
      cgErrSet(err, "wasm backend: kehabisan memori");
      free(blocks);
      capSetFree(&ownCaps);
      fmFree(&fm);
      return;
    }
    blocks = grown;
    blocks[nb++] = bl;
  }
  if (nb == 0) {
    cgErrSet(err, "wasm backend: fungsi '%s' tanpa blok", fnName);
    free(blocks);
    capSetFree(&ownCaps);
    fmFree(&fm);
    return;
  }

  uint32_t nParams = (uint32_t)fn->param_count;
  uint32_t retLocal = 0;
  uint32_t baseLocal = 1 + nParams;
  uint32_t pcLocal = baseLocal + 1;
  uint32_t envLocal = baseLocal + 3;
  uint32_t ownEnvCount = (uint32_t)ownCaps.count;
  fm.lockBase = (uint32_t)(fm.count * 16);
  fm.presBase = fm.lockBase + (uint32_t)(fm.count * 4);
  uint32_t lockBase = fm.lockBase;
  uint32_t presBase = fm.presBase;
  uint32_t scratchOff =
      (presBase + (uint32_t)(fm.presCount * 4) + 7u) & ~7u;
  uint32_t frameSize = frameSizeOf(&fm);

  WBuf b;
  wbInit(&b);

  /* alokasi frame */
  opGlobalGet(&b, 0);
  opLocalTee(&b, baseLocal);
  if (frameSize) {
    opI32Const(&b, (int32_t)frameSize);
    opI32Add(&b);
  }
  opGlobalSet(&b, 0);

  /* environment bersama untuk variabel lokal yang di-capture closure */
  if (ownEnvCount > 0) {
    opI32Const(&b, (int32_t)(ownEnvCount * 16));
    opCall(&b, H_ALLOC);
    opLocalSet(&b, envLocal);
    for (uint32_t ei = 0; ei < ownEnvCount; ei++) {
      uint32_t eoff = ei * 16;
      opLocalGet(&b, envLocal);
      if (eoff) { opI32Const(&b, (int32_t)eoff); opI32Add(&b); }
      opI32Const(&b, TAG_NULL);
      opStoreI32(&b, 0);
      opLocalGet(&b, envLocal);
      if (eoff) { opI32Const(&b, (int32_t)eoff); opI32Add(&b); }
      opI32Const(&b, 0);
      opStoreI32(&b, 4);
      opLocalGet(&b, envLocal);
      if (eoff) { opI32Const(&b, (int32_t)eoff); opI32Add(&b); }
      opI64Const(&b, 0);
      opStoreI64(&b, 8);
    }
  }

  /* inisialisasi sel (tag null) + lock (0) + presence */
  for (size_t v = 0; v < fm.count; v++) {
    uint32_t cellOff = (uint32_t)(v * 16);
    opLocalGet(&b, baseLocal);
    if (cellOff) { opI32Const(&b, (int32_t)cellOff); opI32Add(&b); }
    opI32Const(&b, TAG_NULL);
    opStoreI32(&b, 0);
    uint32_t lo = lockBase + (uint32_t)(v * 4);
    opLocalGet(&b, baseLocal);
    if (lo) { opI32Const(&b, (int32_t)lo); opI32Add(&b); }
    opI32Const(&b, 0);
    opStoreI32(&b, 0);
  }
  for (size_t p = 0; p < fm.presCount; p++) {
    uint32_t po = presBase + (uint32_t)(p * 4);
    opLocalGet(&b, baseLocal);
    if (po) { opI32Const(&b, (int32_t)po); opI32Add(&b); }
    opI32Const(&b, fm.pres[p].isParam ? 1 : 0);
    opStoreI32(&b, 0);
  }

  /* salin param dari argptr ke sel param (atau environment jika di-capture) */
  for (uint32_t p = 0; p < nParams; p++) {
    IRValue *pv = fn->params[p];
    uint32_t off = pv ? fmOff(&fm, pv) : UINT32_MAX;
    if (off == UINT32_MAX) continue;
    Var *pvar = fmVarOf(&fm, pv);
    bool pEnv = pvar && pvar->envIdx >= 0 && !pvar->envGlobal;
    uint32_t argLocal = 1 + p;
    for (int word = 0; word < 2; word++) {
      uint32_t wo = (uint32_t)(word * 8);
      if (pEnv) {
        opLocalGet(&b, envLocal);
        uint32_t eoff = (uint32_t)pvar->envIdx * 16;
        if (eoff) { opI32Const(&b, (int32_t)eoff); opI32Add(&b); }
      } else {
        opLocalGet(&b, baseLocal);
        if (off) { opI32Const(&b, (int32_t)off); opI32Add(&b); }
      }
      opLocalGet(&b, argLocal);
      opLoadI64(&b, wo);
      opStoreI64(&b, wo);
    }
  }

  /* pc = 0, loop CFG */
  opI32Const(&b, 0);
  opLocalSet(&b, pcLocal);
  opLoop(&b, 0x40);

  for (size_t bi = 0; bi < nb; bi++) {
    IRBlock *bl = blocks[bi];
    opLocalGet(&b, pcLocal);
    opI32Const(&b, (int32_t)bi);
    opI32Eq(&b);
    opIf(&b, 0x40);

    bool terminated = false;
    for (IRInstruction *i = bl->first; i; i = i->next) {
      if (err->msg && err->msg[0]) break;
      switch (i->op) {
      case IR_NOP:
        break;
      case IR_CONST:
      case IR_LOAD:
        emitCopyCell(&b, cg, &fm, baseLocal, i->result,
                     i->data.unary.value, err, fnName);
        emitPresenceMark(&b, &fm, baseLocal, i->result);
        break;
      case IR_STORE: {
        IRValue *t = i->data.store.target;
        if (t && t->kind == IR_VALUE_FUNCTION) break;
        if (!i->data.store.isConst)
          emitCheckLock(cg, &b, &fm, baseLocal, t, err, fnName);
        emitCopyCell(&b, cg, &fm, baseLocal, t, i->data.store.value, err,
                     fnName);
        emitPresenceMark(&b, &fm, baseLocal, t);
        if (i->data.store.isConst) emitSetLock(&b, &fm, baseLocal, t);
        break;
      }
      case IR_ADD:
      case IR_SUB:
      case IR_MUL:
      case IR_DIV:
      case IR_MOD: {
        if (i->checkedStore)
          emitCheckLock(cg, &b, &fm, baseLocal, i->result, err, fnName);
        emitDstPtr(cg, &b, &fm, baseLocal, i->result, err, fnName);
        emitValPtr(cg, &b, &fm, baseLocal, i->data.binary.left, err, fnName);
        emitValPtr(cg, &b, &fm, baseLocal, i->data.binary.right, err, fnName);
        uint32_t hidx = i->op == IR_ADD ? H_ADD : i->op == IR_SUB ? H_SUB
                        : i->op == IR_MUL ? H_MUL : i->op == IR_DIV ? H_DIV
                        : H_MOD;
        opCall(&b, hidx);
        emitPresenceMark(&b, &fm, baseLocal, i->result);
        break;
      }
      case IR_EQ:
      case IR_NE:
      case IR_LT:
      case IR_LE:
      case IR_GT:
      case IR_GE: {
        if (i->checkedStore)
          emitCheckLock(cg, &b, &fm, baseLocal, i->result, err, fnName);
        emitDstPtr(cg, &b, &fm, baseLocal, i->result, err, fnName);
        if (i->op == IR_EQ || i->op == IR_NE) {
          emitValPtr(cg, &b, &fm, baseLocal, i->data.binary.left, err, fnName);
          emitValPtr(cg, &b, &fm, baseLocal, i->data.binary.right, err, fnName);
          opCall(&b, H_EQ);
          if (i->op == IR_NE) opI32Eqz(&b);
        } else {
          emitValPtr(cg, &b, &fm, baseLocal, i->data.binary.left, err, fnName);
          emitValPtr(cg, &b, &fm, baseLocal, i->data.binary.right, err, fnName);
          int32_t cop = i->op == IR_LT ? 0 : i->op == IR_LE ? 1
                        : i->op == IR_GT ? 2 : 3;
          opI32Const(&b, cop);
          opCall(&b, H_CMP);
        }
        opCall(&b, H_SETBOOL);
        emitPresenceMark(&b, &fm, baseLocal, i->result);
        break;
      }
      case IR_AND:
      case IR_OR: {
        emitDstPtr(cg, &b, &fm, baseLocal, i->result, err, fnName);
        emitValPtr(cg, &b, &fm, baseLocal, i->data.binary.left, err, fnName);
        opCall(&b, H_TRUTHY);
        emitValPtr(cg, &b, &fm, baseLocal, i->data.binary.right, err, fnName);
        opCall(&b, H_TRUTHY);
        if (i->op == IR_AND) opI32And(&b); else opI32Or(&b);
        opCall(&b, H_SETBOOL);
        emitPresenceMark(&b, &fm, baseLocal, i->result);
        break;
      }
      case IR_NEG: {
        emitDstPtr(cg, &b, &fm, baseLocal, i->result, err, fnName);
        emitValPtr(cg, &b, &fm, baseLocal, i->data.unary.value, err, fnName);
        opCall(&b, H_NEG);
        emitPresenceMark(&b, &fm, baseLocal, i->result);
        break;
      }
      case IR_NOT: {
        emitDstPtr(cg, &b, &fm, baseLocal, i->result, err, fnName);
        emitValPtr(cg, &b, &fm, baseLocal, i->data.unary.value, err, fnName);
        opCall(&b, H_NOT);
        emitPresenceMark(&b, &fm, baseLocal, i->result);
        break;
      }
      case IR_CHECK: {
        const char *tn = i->data.check.type ? i->data.check.type : "";
        uint32_t expected = 0, msgAddr = 0, msgLen = 0;
        bool isNumber = false;
        if (!strcmp(tn, "number")) {
          isNumber = true;
          expected = TAG_NUM; msgAddr = cg->rt.addrErrNumber;
          msgLen = cg->rt.lenErrNumber;
        } else if (!strcmp(tn, "decimal")) {
          expected = TAG_DEC; msgAddr = cg->rt.addrErrNumber;
          msgLen = cg->rt.lenErrNumber;
        } else if (!strcmp(tn, "boolean")) {
          expected = TAG_BOOL; msgAddr = cg->rt.addrErrBoolean;
          msgLen = cg->rt.lenErrBoolean;
        } else if (!strcmp(tn, "string")) {
          expected = TAG_STR; msgAddr = cg->rt.addrErrString;
          msgLen = cg->rt.lenErrString;
        } else if (!strcmp(tn, "object")) {
          expected = TAG_OBJ; msgAddr = cg->rt.addrErrString;
          msgLen = cg->rt.lenErrString;
        } else {
          cgErrSet(err,
                   "wasm backend: check tipe '%s' di fungsi '%s' belum "
                   "didukung",
                   tn, fnName);
          break;
        }
        if (isNumber) {
          emitValPtr(cg, &b, &fm, baseLocal, i->data.check.value, err, fnName);
          opLoadI32(&b, 0);
          opI32Const(&b, TAG_NUM);
          opI32Eq(&b);
          emitValPtr(cg, &b, &fm, baseLocal, i->data.check.value, err, fnName);
          opLoadI32(&b, 0);
          opI32Const(&b, TAG_DEC);
          opI32Eq(&b);
          opI32Or(&b);
        } else {
          emitValPtr(cg, &b, &fm, baseLocal, i->data.check.value, err, fnName);
          opLoadI32(&b, 0);
          opI32Const(&b, (int32_t)expected);
          opI32Eq(&b);
        }
        opIf(&b, 0x40);
        opElse(&b);
        opI32Const(&b, (int32_t)msgAddr);
        opI32Const(&b, (int32_t)msgLen);
        opCall(&b, H_DIE);
        opEnd(&b);
        break;
      }
      case IR_CALL: {
        IRValue *callee = i->data.call.callee;
        const char *cname = NULL;
        if (callee && (callee->kind == IR_VALUE_FUNCTION ||
                       callee->kind == IR_VALUE_GLOBAL ||
                       callee->kind == IR_VALUE_LOCAL ||
                       callee->kind == IR_VALUE_PARAM))
          cname = callee->data.name;
        if (!cname) {
          cgErrSet(err,
                   "wasm backend: call ke callee non-nama di fungsi '%s' "
                   "belum didukung",
                   fnName);
          break;
        }
        size_t argc = i->data.call.count;
        uint32_t helperIdx = 0;
        bool hasResult = false;
        if (!strcmp(cname, "print") || !strcmp(cname, "println")) {
          /* Pola 4 stream target: print(stdout, ...) / print(stderr, ...).
           * Binding bawaan tidak pernah di-store di fungsi; arg pertama
           * stream dikonsumsi sebagai fd dan sisanya jadi arg print. */
          size_t firstArg = 0;
          int32_t fd = 1;
          if (argc >= 1) {
            IRValue *a0 = i->data.call.args[0];
            if (a0 && a0->data.name &&
                (a0->kind == IR_VALUE_LOCAL ||
                 a0->kind == IR_VALUE_GLOBAL ||
                 a0->kind == IR_VALUE_PARAM) &&
                (!strcmp(a0->data.name, "stdout") ||
                 !strcmp(a0->data.name, "stderr")) &&
                !fnAssignsName(fn, a0->data.name)) {
              firstArg = 1;
              fd = !strcmp(a0->data.name, "stderr") ? 2 : 1;
            }
          }
          size_t msgc = argc - firstArg;
          if (msgc > fm.maxCallArgs) {
            cgErrSet(err,
                     "wasm backend: call '%s' dengan %zu argumen melebihi "
                     "batas frame di fungsi '%s'",
                     cname, msgc, fnName);
            break;
          }
          for (size_t a = 0; a < msgc; a++) {
            opLocalGet(&b, baseLocal);
            opI32Const(&b, (int32_t)(scratchOff + a * 4));
            opI32Add(&b);
            emitValPtr(cg, &b, &fm, baseLocal,
                       i->data.call.args[firstArg + a], err, fnName);
            opStoreI32(&b, 0);
          }
          opI32Const(&b, fd);
          opGlobalSet(&b, 5);
          opI32Const(&b, (int32_t)msgc);
          opLocalGet(&b, baseLocal);
          opI32Const(&b, (int32_t)scratchOff);
          opI32Add(&b);
          opI32Const(&b, !strcmp(cname, "println") ? 1 : 0);
          opCall(&b, H_PRINT);
          if (i->result) {
            emitSetNullAt(&b, cg, &fm, baseLocal, i->result, err, fnName);
            emitPresenceMark(&b, &fm, baseLocal, i->result);
          }
        } else if (isHostBuiltin(cname, argc, &helperIdx, &hasResult)) {
          if (!hasResult)
            opI32Const(&b, SCRATCH_DISCARD);
          else if (i->result)
            emitDstPtr(cg, &b, &fm, baseLocal, i->result, err, fnName);
          else
            opI32Const(&b, SCRATCH_DISCARD);
          for (size_t a = 0; a < argc; a++)
            emitValPtr(cg, &b, &fm, baseLocal, i->data.call.args[a], err,
                       fnName);
          opCall(&b, helperIdx);
          if (hasResult) {
            if (i->result) emitPresenceMark(&b, &fm, baseLocal, i->result);
          } else if (i->result) {
            emitSetNullAt(&b, cg, &fm, baseLocal, i->result, err, fnName);
            emitPresenceMark(&b, &fm, baseLocal, i->result);
          }
        } else {
          uint32_t userIdx = 0;
          if (!findFn(cg, cname, &userIdx)) {
            if (callee->kind != IR_VALUE_FUNCTION && i->data.call.count == 1 && i->result &&
                strcmp(cname, "len") == 0) {
              emitBuiltinLen(cg, &b, &fm, baseLocal, i, err, fnName);
              emitPresenceMark(&b, &fm, baseLocal, i->result);
              break;
            }
            if (callee->kind != IR_VALUE_FUNCTION && i->data.call.count == 1 && i->result &&
                strcmp(cname, "isNull") == 0) {
              emitBuiltinIsNull(cg, &b, &fm, baseLocal, i, err, fnName);
              emitPresenceMark(&b, &fm, baseLocal, i->result);
              break;
            }
            if (callee->kind != IR_VALUE_FUNCTION && i->data.call.count == 1 &&
                (strcmp(cname, "toNumber") == 0 || strcmp(cname, "toString") == 0)) {
              uint32_t hid = strcmp(cname, "toNumber") == 0 ? H_TONUM : H_TOSTR;
              emitValPtr(cg, &b, &fm, baseLocal, i->data.call.args[0], err, fnName);
              if (i->result) emitDstPtr(cg, &b, &fm, baseLocal, i->result, err, fnName);
              else opI32Const(&b, SCRATCH_DISCARD);
              opCall(&b, hid);
              if (i->result) emitPresenceMark(&b, &fm, baseLocal, i->result);
              break;
            }
            if (callee->kind == IR_VALUE_FUNCTION || isRupaBuiltinName(cname)) {
              cgErrSet(err,
                       "wasm backend: call '%s' di fungsi '%s' belum didukung",
                       cname, fnName);
              break;
            }
            emitClosureCall(cg, &b, &fm, baseLocal, i, err, fnName);
            break;
          }
          IRFunction *target = NULL;
          uint32_t n = 0;
          for (IRFunction *f = cg->ir->first_function; f; f = f->next, n++)
            if (n == userIdx) { target = f; break; }
          if (target && argc != target->param_count) {
            cgErrSet(err,
                     "wasm backend: call '%s' butuh %zu argumen, diberi %zu "
                     "(fungsi '%s')",
                     cname, target->param_count, argc, fnName);
            break;
          }
          if (i->result)
            emitDstPtr(cg, &b, &fm, baseLocal, i->result, err, fnName);
          else
            opI32Const(&b, SCRATCH_DISCARD);
          for (size_t a = 0; a < argc; a++)
            emitValPtr(cg, &b, &fm, baseLocal, i->data.call.args[a], err,
                       fnName);
          opCall(&b, USER_BASE + userIdx);
          if (i->result) emitPresenceMark(&b, &fm, baseLocal, i->result);
        }
        break;
      }
      case IR_JUMP: {
        int ti = blockIdxOf(blocks, nb, i->data.jump.target);
        if (ti < 0) {
          cgErrSet(err, "wasm backend: jump ke blok tak dikenal di fungsi '%s'",
                   fnName);
          break;
        }
        opI32Const(&b, ti);
        opLocalSet(&b, pcLocal);
        opBr(&b, 1);
        terminated = true;
        break;
      }
      case IR_BRANCH: {
        int ti = blockIdxOf(blocks, nb, i->data.branch.then_block);
        int ei = i->data.branch.else_block
                     ? blockIdxOf(blocks, nb, i->data.branch.else_block)
                     : (int)bi + 1;
        if (ti < 0 || ei < 0) {
          cgErrSet(err, "wasm backend: branch ke blok tak dikenal di fungsi '%s'",
                   fnName);
          break;
        }
        opI32Const(&b, ti);
        opI32Const(&b, ei);
        emitValPtr(cg, &b, &fm, baseLocal, i->data.branch.condition, err,
                   fnName);
        opCall(&b, H_TRUTHY);
        opSelect(&b);
        opLocalSet(&b, pcLocal);
        opBr(&b, 1);
        terminated = true;
        break;
      }
      case IR_RETURN: {
        if (i->data.return_value.value) {
          /* copy ke retptr (local 0) */
          for (int word = 0; word < 2; word++) {
            uint32_t wo = (uint32_t)(word * 8);
            opLocalGet(&b, retLocal);
            emitValPtr(cg, &b, &fm, baseLocal,
                       i->data.return_value.value, err, fnName);
            opLoadI64(&b, wo);
            opStoreI64(&b, wo);
          }
        } else {
          opLocalGet(&b, retLocal);
          opI32Const(&b, TAG_NULL);
          opStoreI32(&b, 0);
        }
        opLocalGet(&b, baseLocal);
        opGlobalSet(&b, 0);
        opReturn(&b);
        terminated = true;
        break;
      }
      case IR_ALLOC: {
        IRTypeKind kind =
            i->data.alloc.type ? i->data.alloc.type->kind : IR_TYPE_NULL;
        if (kind == IR_TYPE_ARRAY) {
          if (i->result)
            emitDstPtr(cg, &b, &fm, baseLocal, i->result, err, fnName);
          else
            opI32Const(&b, SCRATCH_DISCARD);
          emitValPtr(cg, &b, &fm, baseLocal, i->data.alloc.count, err, fnName);
          opCall(&b, H_ARR_NEW);
        } else if (kind == IR_TYPE_OBJECT) {
          if (i->result)
            emitDstPtr(cg, &b, &fm, baseLocal, i->result, err, fnName);
          else
            opI32Const(&b, SCRATCH_DISCARD);
          opCall(&b, H_OBJ_NEW);
        } else {
          cgErrSet(err,
                   "wasm backend: alloc tipe non-array/object di fungsi '%s' "
                   "belum didukung",
                   fnName);
        }
        emitPresenceMark(&b, &fm, baseLocal, i->result);
        break;
      }
      case IR_MEMBER_GET: {
        RtKey *k = rtFindKey(&cg->rt, i->data.member_get.member);
        if (!k) {
          cgErrSet(err,
                   "wasm backend: kunci member '%s' tidak ditemukan di "
                   "fungsi '%s'",
                   i->data.member_get.member ? i->data.member_get.member : "?",
                   fnName);
          break;
        }
        if (i->result)
          emitDstPtr(cg, &b, &fm, baseLocal, i->result, err, fnName);
        else
          opI32Const(&b, SCRATCH_DISCARD);
        emitValPtr(cg, &b, &fm, baseLocal, i->data.member_get.object, err,
                   fnName);
        opI32Const(&b, (int32_t)k->addr);
        opI32Const(&b, (int32_t)k->len);
        opCall(&b, H_MEMBER_GET);
        emitPresenceMark(&b, &fm, baseLocal, i->result);
        break;
      }
      case IR_MEMBER_SET: {
        RtKey *k = rtFindKey(&cg->rt, i->data.member_set.member);
        if (!k) {
          cgErrSet(err,
                   "wasm backend: kunci member '%s' tidak ditemukan di "
                   "fungsi '%s'",
                   i->data.member_set.member ? i->data.member_set.member : "?",
                   fnName);
          break;
        }
        emitValPtr(cg, &b, &fm, baseLocal, i->data.member_set.object, err,
                   fnName);
        opI32Const(&b, (int32_t)k->addr);
        opI32Const(&b, (int32_t)k->len);
        emitValPtr(cg, &b, &fm, baseLocal, i->data.member_set.value, err,
                   fnName);
        opCall(&b, H_MEMBER_SET);
        break;
      }
      case IR_INDEX_GET: {
        if (i->result)
          emitDstPtr(cg, &b, &fm, baseLocal, i->result, err, fnName);
        else
          opI32Const(&b, SCRATCH_DISCARD);
        emitValPtr(cg, &b, &fm, baseLocal, i->data.index_get.array, err,
                   fnName);
        emitValPtr(cg, &b, &fm, baseLocal, i->data.index_get.index, err,
                   fnName);
        opCall(&b, H_INDEX_GET);
        emitPresenceMark(&b, &fm, baseLocal, i->result);
        break;
      }
      case IR_INDEX_SET:
        emitValPtr(cg, &b, &fm, baseLocal, i->data.index_set.array, err,
                   fnName);
        emitValPtr(cg, &b, &fm, baseLocal, i->data.index_set.index, err,
                   fnName);
        emitValPtr(cg, &b, &fm, baseLocal, i->data.index_set.value, err,
                   fnName);
        opCall(&b, H_INDEX_SET);
        break;
      case IR_PROBE_ABSENT: {
        IRValue *pt = i->data.probe.target;
        int pi = pt && pt->data.name ? fmPresIdx(&fm, pt->data.name) : -1;
        if (i->result)
          emitDstPtr(cg, &b, &fm, baseLocal, i->result, err, fnName);
        else
          opI32Const(&b, SCRATCH_DISCARD);
        if (pi >= 0) {
          uint32_t po = presBase + (uint32_t)pi * 4;
          opLocalGet(&b, baseLocal);
          if (po) { opI32Const(&b, (int32_t)po); opI32Add(&b); }
          opLoadI32(&b, 0);
          opI32Eqz(&b);
        } else {
          opI32Const(&b, 1);
        }
        opCall(&b, H_SETBOOL);
        emitPresenceMark(&b, &fm, baseLocal, i->result);
        break;
      }
      case IR_UNBIND: {
        IRValue *ut = i->data.unbind.target;
        if (!ut) break;
        if (i->data.unbind.condition) {
          emitValPtr(cg, &b, &fm, baseLocal, i->data.unbind.condition, err,
                     fnName);
          opCall(&b, H_TRUTHY);
        } else {
          opI32Const(&b, 1);
        }
        opIf(&b, 0x40);
        uint32_t cellOff = UINT32_MAX, lockOff = UINT32_MAX;
        uint32_t foff = fmOff(&fm, ut);
        if (foff != UINT32_MAX) {
          cellOff = foff;
          uint32_t lo = fmLockOff(&fm, ut);
          if (lo != UINT32_MAX) lockOff = lo;
        } else if (ut->data.name) {
          int vi = fmIndexByName(&fm, ut->data.name);
          if (vi >= 0) {
            cellOff = (uint32_t)vi * 16;
            lockOff = lockBase + (uint32_t)vi * 4;
          }
        }
        int gov = (fm.isEntry && ut->data.name)
                      ? globalOffsetOf(cg, ut->data.name)
                      : -1;
        if (gov >= 0) {
          opI32Const(&b, gov);
          opI32Const(&b, TAG_NULL);
          opStoreI32(&b, 0);
          opI32Const(&b, gov);
          opI32Const(&b, 0);
          opStoreI32(&b, 4);
          opI32Const(&b, gov);
          opI64Const(&b, 0);
          opStoreI64(&b, 8);
        } else if (cellOff != UINT32_MAX) {
          opLocalGet(&b, baseLocal);
          if (cellOff) { opI32Const(&b, (int32_t)cellOff); opI32Add(&b); }
          opI32Const(&b, TAG_NULL);
          opStoreI32(&b, 0);
          opLocalGet(&b, baseLocal);
          if (cellOff) { opI32Const(&b, (int32_t)cellOff); opI32Add(&b); }
          opI32Const(&b, 0);
          opStoreI32(&b, 4);
          opLocalGet(&b, baseLocal);
          if (cellOff) { opI32Const(&b, (int32_t)cellOff); opI32Add(&b); }
          opI64Const(&b, 0);
          opStoreI64(&b, 8);
        }
        if (lockOff != UINT32_MAX) {
          opLocalGet(&b, baseLocal);
          if (lockOff) { opI32Const(&b, (int32_t)lockOff); opI32Add(&b); }
          opI32Const(&b, 0);
          opStoreI32(&b, 0);
        }
        if (ut->data.name)
          emitPresenceSet(&b, &fm, baseLocal, ut->data.name, 0);
        opEnd(&b);
        break;
      }
      case IR_CAST:
        emitCopyCell(&b, cg, &fm, baseLocal, i->result, i->data.cast.value,
                     err, fnName);
        emitPresenceMark(&b, &fm, baseLocal, i->result);
        break;
      case IR_MARK_PUB:
        /* Metadata export surface; standalone WASM tidak mengekspor
         * binding per nama. */
        break;
      case IR_INTERP: {
        /* Closure: node NODE_FUNCTION_DECL yang sudah di-lower ke
         * "__closure_<id>" menjadi nilai TAG_FN. Capture lokal disalin ke
         * blok environment (payload env<<32|idx); capture top-level tetap
         * memakai sel global modul. Selain closure ditolak jelas. */
        char cname[32];
        snprintf(cname, sizeof(cname), "__closure_%d", (int)i->data.call.count);
        int32_t tix = closureTableIndex(cg, cname);
        if (tix < 0) {
          cgErrSet(err,
                   "wasm backend: opcode 'interp' di fungsi '%s' belum didukung "
                   "(di luar subset IR murni: sizeof/try/async/destructure/stdlib)",
                   fnName);
          break;
        }
        IRFunction *tf = functionByTableIndex(cg, tix);
        uint32_t envCount = fnCaptureEnvCount(cg, tf);
        emitSetClosureAt(&b, cg, &fm, baseLocal, i->result, (uint32_t)tix,
                         envCount > 0 ? envLocal : UINT32_MAX, err, fnName);
        break;
      }
      case IR_STRSLOT_GET:
        /* Read-through string slot: di Track B string adalah nilai TAG_STR
         * langsung (tanpa handle GC), jadi baca slot = salin nilainya. */
        emitCopyCell(&b, cg, &fm, baseLocal, i->result,
                     i->data.strslot_get.pointer, err, fnName);
        emitPresenceMark(&b, &fm, baseLocal, i->result);
        break;
      case IR_STRSLOT_SET:
        /* Write-through slot: di Track B string adalah nilai langsung,
         * jadi tulis nilai ke sel variabel (jika handle tidak ada). */
        emitCopyCell(&b, cg, &fm, baseLocal,
                     i->data.strslot_set.pointer,
                     i->data.strslot_set.value, err, fnName);
        emitPresenceMark(&b, &fm, baseLocal,
                         i->data.strslot_set.pointer);
        break;
      case IR_REALLOC: case IR_FREE:
        cgErrSet(err,
                 "wasm backend: opcode '%s' di fungsi '%s' belum didukung",
                 irOpName2(i->op), fnName);
        break;
      default:
        cgErrSet(err,
                 "wasm backend: opcode '%s' di fungsi '%s' belum didukung",
                 irOpName2(i->op), fnName);
        break;
      }
    }
    if (err->msg && err->msg[0]) break;
    if (!terminated) {
      /* fallthrough ke blok berikutnya */
      opI32Const(&b, (int32_t)(bi + 1));
      opLocalSet(&b, pcLocal);
      opBr(&b, 1);
    }
    opEnd(&b); /* if pc==bi */
  }
  if (err->msg && err->msg[0]) {
    wbFree(&b);
    free(blocks);
    capSetFree(&ownCaps);
    fmFree(&fm);
    return;
  }
  opEnd(&b); /* loop */
  /* setelah loop (tak tercapai normal): return null */
  opLocalGet(&b, retLocal);
  opI32Const(&b, TAG_NULL);
  opStoreI32(&b, 0);
  opLocalGet(&b, baseLocal);
  opGlobalSet(&b, 0);
  opReturn(&b);

  /* Encode body: locals 4 i32 (base, pc, aux, env), params sudah ada. */
  WBuf fnBody;
  wbInit(&fnBody);
  wbU32(&fnBody, 1);
  wbU32(&fnBody, 4);
  wbByte(&fnBody, 0x7f);
  wbBytes(&fnBody, b.data, b.len);
  opEnd(&fnBody);

  wbU32(&cg->code, (uint32_t)fnBody.len);
  wbBytes(&cg->code, fnBody.data, fnBody.len);
  wbFree(&fnBody);
  wbFree(&b);
  free(blocks);
  capSetFree(&ownCaps);
  fmFree(&fm);
  (void)isEntry;
}
