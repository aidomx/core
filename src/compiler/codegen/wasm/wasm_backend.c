#include "wasm_backend_internal.h"

/* Offset import aktif untuk build ini: 2 (WASI saja) atau IMP_COUNT
 * (WASI + import host DOM/platform). Diset di awal emitWholeModule. */
uint32_t gWasmImportBase = IMP_WASI_COUNT;

static bool isHostBuiltinName(const char *n) {
  if (!n) return false;
  static const char *const names[] = {
      "domQuery", "domCreate", "domText", "domSetText", "domSetAttr",
      "domAppend", "domOn", "domSetProp", "domInsertBefore", "domRemove",
      "domMove", "domOff", "domFocus", "domScrollIntoView", "domBatchBegin",
      "domBatchEnd", "logWrite", "storageGet", "storageSet", "navPush",
      "navReplace", "navCurrent", "nowMs", "random", "timerSet",
      "timerClear", "queueMicrotask", "netFetch", "netAbort"};
  for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
    if (!strcmp(n, names[i])) return true;
  return false;
}

static bool irUsesHostImports(IRModule *ir) {
  for (IRFunction *f = ir->first_function; f; f = f->next) {
    for (IRBlock *bl = f->first_block; bl; bl = bl->next) {
      for (IRInstruction *i = bl->first; i; i = i->next) {
        if (i->op != IR_CALL) continue;
        IRValue *c = i->data.call.callee;
        if (c && (c->kind == IR_VALUE_FUNCTION ||
                  c->kind == IR_VALUE_GLOBAL ||
                  c->kind == IR_VALUE_LOCAL ||
                  c->kind == IR_VALUE_PARAM) &&
            isHostBuiltinName(c->data.name))
          return true;
      }
    }
  }
  return false;
}

/* ==================== Module assembly ==================== */

static void addFixedTypes(WBuf *s) {
  /* type 0: fd_write (i32,i32,i32,i32)->i32 */
  wbByte(s, 0x60); wbU32(s, 4);
  for (int i = 0; i < 4; i++) wbByte(s, 0x7f);
  wbU32(s, 1); wbByte(s, 0x7f);
  /* type 1: proc_exit (i32)->() */
  wbByte(s, 0x60); wbU32(s, 1); wbByte(s, 0x7f); wbU32(s, 0);
  /* type 2: (i32)->i32 */
  wbByte(s, 0x60); wbU32(s, 1); wbByte(s, 0x7f);
  wbU32(s, 1); wbByte(s, 0x7f);
  /* type 3: (i32,i32)->i32 */
  wbByte(s, 0x60); wbU32(s, 2); wbByte(s, 0x7f); wbByte(s, 0x7f);
  wbU32(s, 1); wbByte(s, 0x7f);
  /* type 4: (i32,i32,i32)->i32 */
  wbByte(s, 0x60); wbU32(s, 3);
  wbByte(s, 0x7f); wbByte(s, 0x7f); wbByte(s, 0x7f);
  wbU32(s, 1); wbByte(s, 0x7f);
  /* type 5: (i32,i32)->() */
  wbByte(s, 0x60); wbU32(s, 2); wbByte(s, 0x7f); wbByte(s, 0x7f);
  wbU32(s, 0);
  /* type 6: (i32,i32,i32)->() */
  wbByte(s, 0x60); wbU32(s, 3);
  wbByte(s, 0x7f); wbByte(s, 0x7f); wbByte(s, 0x7f);
  wbU32(s, 0);
  /* type 7: (i32)->() */
  wbByte(s, 0x60); wbU32(s, 1); wbByte(s, 0x7f); wbU32(s, 0);
  /* type 8: ()->() */
  wbByte(s, 0x60); wbU32(s, 0); wbU32(s, 0);
  /* type 9: ()->i32 */
  wbByte(s, 0x60); wbU32(s, 0); wbU32(s, 1); wbByte(s, 0x7f);
  /* type 10: (i32,i32,i32,i32)->() */
  wbByte(s, 0x60); wbU32(s, 4);
  for (int i = 0; i < 4; i++) wbByte(s, 0x7f);
  wbU32(s, 0);
  /* type 11: (i32,i32,i32,i32,i32,i32)->() */
  wbByte(s, 0x60); wbU32(s, 6);
  for (int i = 0; i < 6; i++) wbByte(s, 0x7f);
  wbU32(s, 0);
  /* type 12: ()->f64 */
  wbByte(s, 0x60); wbU32(s, 0);
  wbU32(s, 1); wbByte(s, 0x7c);
}

static void wbSection(WBuf *out, uint8_t id, WBuf *content) {
  wbByte(out, id);
  wbU32(out, (uint32_t)content->len);
  wbBytes(out, content->data, content->len);
  wbFree(content);
}

static void addCodeBodyF(WBuf *code, WBuf *body, uint32_t nI32Locals,
                         uint32_t nI64Locals, uint32_t nF64Locals) {
  WBuf full;
  wbInit(&full);
  uint32_t groups = (nI32Locals ? 1 : 0) + (nI64Locals ? 1 : 0) +
                    (nF64Locals ? 1 : 0);
  wbU32(&full, groups);
  if (nI32Locals) { wbU32(&full, nI32Locals); wbByte(&full, 0x7f); }
  if (nI64Locals) { wbU32(&full, nI64Locals); wbByte(&full, 0x7e); }
  if (nF64Locals) { wbU32(&full, nF64Locals); wbByte(&full, 0x7c); }
  if (body->len) wbBytes(&full, body->data, body->len);
  opEnd(&full);
  wbU32(code, (uint32_t)full.len);
  wbBytes(code, full.data, full.len);
  wbFree(&full);
}

static void addCodeBody(WBuf *code, WBuf *body, uint32_t nI32Locals,
                        uint32_t nI64Locals) {
  addCodeBodyF(code, body, nI32Locals, nI64Locals, 0);
}

static bool emitWholeModule(Cg *cg, CgErr *err, const char *sourcePath) {
  (void)sourcePath;
  IRModule *ir = cg->ir;
  gWasmImportBase = irUsesHostImports(ir) ? IMP_COUNT : IMP_WASI_COUNT;
  /* kumpulkan konstanta & global modul */
  collectGlobals(cg);
  for (IRFunction *f = ir->first_function; f; f = f->next)
    collectConstsFunc(&cg->consts, f);

  /* layout data statis setelah runtime strings */
  rtInit(&cg->rt);
  /* kumpulkan nama member untuk data segment key */
  for (IRFunction *f = ir->first_function; f; f = f->next) {
    for (IRBlock *bl = f->first_block; bl; bl = bl->next) {
      for (IRInstruction *i = bl->first; i; i = i->next) {
        if (i->op == IR_MEMBER_GET)
          rtInternKey(&cg->rt, i->data.member_get.member);
        else if (i->op == IR_MEMBER_SET)
          rtInternKey(&cg->rt, i->data.member_set.member);
      }
    }
  }
  uint32_t cursor = RUNTIME_BASE + (uint32_t)cg->rt.buffer.len;
  cursor = (cursor + 7u) & ~7u;
  cg->staticBase = cursor;
  for (size_t i = 0; i < cg->consts.count; i++) {
    cg->consts.items[i].cell = cursor;
    cursor += 16;
  }
  cursor = (cursor + 7u) & ~7u;
  for (size_t i = 0; i < cg->consts.count; i++) {
    Const *c = &cg->consts.items[i];
    if (c->v->data.constant.kind != IR_CONST_STRING) continue;
    c->ptr = cursor;
    cursor += c->len;
  }
  /* sel global modul (16 byte, nol = tag null) */
  cursor = (cursor + 7u) & ~7u;
  for (size_t i = 0; i < cg->globalCount; i++) {
    cg->globals[i].off = cursor;
    cursor += 16;
  }
  uint32_t dataEnd = cursor;
  uint32_t dataLen = dataEnd - RUNTIME_BASE;
  unsigned char *data = calloc(1, dataLen ? dataLen : 1);
  if (!data) {
    cgErrSet(err, "wasm backend: kehabisan memori");
    return false;
  }
  if (cg->rt.buffer.len)
    memcpy(data, cg->rt.buffer.data, cg->rt.buffer.len);
  for (size_t i = 0; i < cg->consts.count; i++) {
    Const *c = &cg->consts.items[i];
    uint32_t off = c->cell - RUNTIME_BASE;
    uint32_t tag = 0;
    uint32_t len = 0;
    uint64_t payload = 0;
    switch (c->v->data.constant.kind) {
    case IR_CONST_NUMBER:
      tag = TAG_NUM;
      payload = (uint64_t)c->v->data.constant.as.number;
      break;
    case IR_CONST_BOOLEAN:
      tag = TAG_BOOL;
      payload = c->v->data.constant.as.boolean ? 1 : 0;
      break;
    case IR_CONST_DECIMAL: {
      tag = TAG_DEC;
      double dv = c->v->data.constant.as.decimal;
      memcpy(&payload, &dv, sizeof(payload));
      break;
    }
    case IR_CONST_STRING:
      tag = TAG_STR;
      len = c->len;
      payload = c->ptr;
      if (c->len) memcpy(data + (c->ptr - RUNTIME_BASE), c->bytes, c->len);
      break;
    case IR_CONST_NULL:
      tag = TAG_NULL;
      break;
    default:
      cgErrSet(err,
               "wasm backend: konstanta tidak didukung");
      free(data);
      return false;
    }
    data[off + 0] = (unsigned char)(tag & 0xff);
    data[off + 1] = (unsigned char)((tag >> 8) & 0xff);
    data[off + 2] = 0; data[off + 3] = 0;
    data[off + 4] = (unsigned char)(len & 0xff);
    data[off + 5] = (unsigned char)((len >> 8) & 0xff);
    data[off + 6] = 0; data[off + 7] = 0;
    for (int k = 0; k < 8; k++)
      data[off + 8 + k] = (unsigned char)((payload >> (8 * k)) & 0xff);
  }

  /* User function type mapping: satu tipe per jumlah param (0..16). */
  uint32_t userTypes[17];
  for (int i = 0; i < 17; i++) userTypes[i] = UINT32_MAX;
  uint32_t fnCount = 0, entryIdx = UINT32_MAX;
  int scan = 0;
  for (IRFunction *f = ir->first_function; f; f = f->next, scan++) {
    fnCount++;
    if (f->name && !strcmp(f->name, "__program")) entryIdx = (uint32_t)scan;
  }
  if (entryIdx == UINT32_MAX) {
    free(data);
    cgErrSet(err, "wasm backend: fungsi '__program' tidak ditemukan");
    return false;
  }

  /* code bodies helper */
  WBuf code;
  wbInit(&code);
  wbU32(&code, HELPER_COUNT + fnCount + 7);
  {
    WBuf b;
    wbInit(&b); buildTruthy(&b);
    addCodeBody(&code, &b, 1, 0); wbFree(&b);
  }
  {
    WBuf b; wbInit(&b); buildEq(&b);
    addCodeBody(&code, &b, 16, 0); wbFree(&b);
  }
  {
    WBuf b; wbInit(&b); buildCmp(&b);
    addCodeBody(&code, &b, 0, 0); wbFree(&b);
  }
  {
    WBuf b; wbInit(&b); buildAlloc(&b);
    addCodeBody(&code, &b, 2, 0); wbFree(&b);
  }
  {
    WBuf b; wbInit(&b); buildText(&b, &cg->rt);
    addCodeBody(&code, &b, 5, 2); wbFree(&b);
  }
  {
    WBuf b; wbInit(&b); buildAdd(&b);
    addCodeBody(&code, &b, 8, 0); wbFree(&b);
  }
  {
    WBuf b; wbInit(&b); buildWrite(&b);
    addCodeBody(&code, &b, 0, 0); wbFree(&b);
  }
  {
    WBuf b; wbInit(&b); buildDie(&b);
    addCodeBody(&code, &b, 0, 0); wbFree(&b);
  }
  {
    WBuf b; wbInit(&b); buildPutVal(&b, &cg->rt);
    addCodeBody(&code, &b, 1, 0); wbFree(&b);
  }
  {
    WBuf b; wbInit(&b); buildPrintFn(&b, &cg->rt);
    addCodeBody(&code, &b, 15, 0); wbFree(&b);
  }
  {
    WBuf b; wbInit(&b); buildSubMul(&b, false);
    addCodeBody(&code, &b, 0, 0); wbFree(&b);
  }
  {
    WBuf b; wbInit(&b); buildSubMul(&b, true);
    addCodeBody(&code, &b, 0, 0); wbFree(&b);
  }
  {
    WBuf b; wbInit(&b); buildNeg(&b);
    addCodeBody(&code, &b, 0, 0); wbFree(&b);
  }
  {
    WBuf b; wbInit(&b); buildNot(&b);
    addCodeBody(&code, &b, 0, 0); wbFree(&b);
  }
  {
    WBuf b; wbInit(&b); buildSetBool(&b);
    addCodeBody(&code, &b, 0, 0); wbFree(&b);
  }
  {
    WBuf b; wbInit(&b); buildArrNew(&b);
    addCodeBody(&code, &b, 3, 0); wbFree(&b);
  }
  {
    WBuf b; wbInit(&b); buildObjNew(&b);
    addCodeBody(&code, &b, 1, 0); wbFree(&b);
  }
  {
    WBuf b; wbInit(&b); buildMemEq(&b);
    addCodeBody(&code, &b, 1, 0); wbFree(&b);
  }
  {
    WBuf b; wbInit(&b); buildObjFind(&b);
    addCodeBody(&code, &b, 1, 0); wbFree(&b);
  }
  {
    WBuf b; wbInit(&b); buildObjGet(&b);
    addCodeBody(&code, &b, 1, 0); wbFree(&b);
  }
  {
    WBuf b; wbInit(&b); buildObjSet(&b);
    addCodeBody(&code, &b, 3, 0); wbFree(&b);
  }
  {
    WBuf b; wbInit(&b); buildIndexGet(&b);
    addCodeBody(&code, &b, 5, 0); wbFree(&b);
  }
  {
    WBuf b; wbInit(&b); buildIndexSet(&b);
    addCodeBody(&code, &b, 9, 0); wbFree(&b);
  }
  {
    WBuf b; wbInit(&b); buildMemberGet(&b, &cg->rt);
    addCodeBody(&code, &b, 2, 0); wbFree(&b);
  }
  {
    WBuf b; wbInit(&b); buildMemberSet(&b);
    addCodeBody(&code, &b, 0, 0); wbFree(&b);
  }
  {
    WBuf b; wbInit(&b); buildRender(&b, &cg->rt);
    addCodeBody(&code, &b, 13, 0); wbFree(&b);
  }
  {
    WBuf b; wbInit(&b); buildCopy(&b);
    addCodeBody(&code, &b, 0, 0); wbFree(&b);
  }
  {
    WBuf b; wbInit(&b); buildSetStr(&b);
    addCodeBody(&code, &b, 0, 0); wbFree(&b);
  }
  {
    WBuf b; wbInit(&b); buildNumRes(&b);
    addCodeBody(&code, &b, 1, 0); wbFree(&b);
  }
  {
    WBuf b; wbInit(&b); buildDivMod(&b, false);
    addCodeBody(&code, &b, 0, 0); wbFree(&b);
  }
  {
    WBuf b; wbInit(&b); buildDivMod(&b, true);
    addCodeBody(&code, &b, 0, 0); wbFree(&b);
  }
  {
    WBuf b; wbInit(&b); buildDecText(&b);
    addCodeBodyF(&code, &b, 12, 1, 1); wbFree(&b);
  }
  {
    WBuf b; wbInit(&b); buildFmtStr(&b);
    addCodeBody(&code, &b, 9, 0); wbFree(&b);
  }
  {
    WBuf b; wbInit(&b); buildFmtInt(&b);
    addCodeBodyF(&code, &b, 18, 3, 0); wbFree(&b);
  }
  {
    WBuf b; wbInit(&b); buildFmtFlt(&b);
    addCodeBodyF(&code, &b, 21, 0, 4); wbFree(&b);
  }
  {
    WBuf b; wbInit(&b); buildToText(&b);
    addCodeBody(&code, &b, 1, 0); wbFree(&b);
  }
  /* Helper DOM: hanya berisi call import saat import DOM aktif; selain itu
   * body `unreachable` agar indeks helper tetap dan module WASI valid. */
  {
    WBuf b; wbInit(&b);
    if (gWasmImportBase > IMP_WASI_COUNT) buildDomQuery(&b); else opUnreachable(&b);
    addCodeBody(&code, &b, 1, 0); wbFree(&b);
  }
  {
    WBuf b; wbInit(&b);
    if (gWasmImportBase > IMP_WASI_COUNT) buildDomCreate(&b); else opUnreachable(&b);
    addCodeBody(&code, &b, 1, 0); wbFree(&b);
  }
  {
    WBuf b; wbInit(&b);
    if (gWasmImportBase > IMP_WASI_COUNT) buildDomText(&b); else opUnreachable(&b);
    addCodeBody(&code, &b, 1, 0); wbFree(&b);
  }
  {
    WBuf b; wbInit(&b);
    if (gWasmImportBase > IMP_WASI_COUNT) buildDomSetText(&b); else opUnreachable(&b);
    addCodeBody(&code, &b, 1, 0); wbFree(&b);
  }
  {
    WBuf b; wbInit(&b);
    if (gWasmImportBase > IMP_WASI_COUNT) buildDomSetAttr(&b); else opUnreachable(&b);
    addCodeBody(&code, &b, 5, 0); wbFree(&b);
  }
  {
    WBuf b; wbInit(&b);
    if (gWasmImportBase > IMP_WASI_COUNT) buildDomAppend(&b); else opUnreachable(&b);
    addCodeBody(&code, &b, 0, 0); wbFree(&b);
  }
  {
    WBuf b; wbInit(&b);
    if (gWasmImportBase > IMP_WASI_COUNT) buildDomOn(&b); else opUnreachable(&b);
    addCodeBody(&code, &b, 3, 0); wbFree(&b);
  }
  /* Helper host platform + DOM lanjutan (urutan harus sama dengan macro
   * H_* dan daftar tipe di function section). */
  {
    WBuf b; wbInit(&b);
    if (gWasmImportBase > IMP_WASI_COUNT) buildLogWrite(&b); else opUnreachable(&b);
    addCodeBody(&code, &b, 1, 0); wbFree(&b);
  }
  {
    WBuf b; wbInit(&b);
    if (gWasmImportBase > IMP_WASI_COUNT) buildStorageGet(&b); else opUnreachable(&b);
    addCodeBody(&code, &b, 3, 0); wbFree(&b);
  }
  {
    WBuf b; wbInit(&b);
    if (gWasmImportBase > IMP_WASI_COUNT) buildStorageSet(&b); else opUnreachable(&b);
    addCodeBody(&code, &b, 2, 0); wbFree(&b);
  }
  {
    WBuf b; wbInit(&b);
    if (gWasmImportBase > IMP_WASI_COUNT) buildNavPush(&b); else opUnreachable(&b);
    addCodeBody(&code, &b, 1, 0); wbFree(&b);
  }
  {
    WBuf b; wbInit(&b);
    if (gWasmImportBase > IMP_WASI_COUNT) buildNavReplace(&b); else opUnreachable(&b);
    addCodeBody(&code, &b, 1, 0); wbFree(&b);
  }
  {
    WBuf b; wbInit(&b);
    if (gWasmImportBase > IMP_WASI_COUNT) buildNavCurrent(&b); else opUnreachable(&b);
    addCodeBody(&code, &b, 2, 0); wbFree(&b);
  }
  {
    WBuf b; wbInit(&b);
    if (gWasmImportBase > IMP_WASI_COUNT) buildNowMs(&b); else opUnreachable(&b);
    addCodeBody(&code, &b, 0, 0); wbFree(&b);
  }
  {
    WBuf b; wbInit(&b);
    if (gWasmImportBase > IMP_WASI_COUNT) buildRandom(&b); else opUnreachable(&b);
    addCodeBody(&code, &b, 0, 0); wbFree(&b);
  }
  {
    WBuf b; wbInit(&b);
    if (gWasmImportBase > IMP_WASI_COUNT) buildTimerSet(&b); else opUnreachable(&b);
    addCodeBody(&code, &b, 2, 0); wbFree(&b);
  }
  {
    WBuf b; wbInit(&b);
    if (gWasmImportBase > IMP_WASI_COUNT) buildTimerClear(&b); else opUnreachable(&b);
    addCodeBody(&code, &b, 0, 0); wbFree(&b);
  }
  {
    WBuf b; wbInit(&b);
    if (gWasmImportBase > IMP_WASI_COUNT) buildQueueMicrotask(&b); else opUnreachable(&b);
    addCodeBody(&code, &b, 2, 0); wbFree(&b);
  }
  {
    WBuf b; wbInit(&b);
    if (gWasmImportBase > IMP_WASI_COUNT) buildDomSetProp(&b); else opUnreachable(&b);
    addCodeBody(&code, &b, 5, 0); wbFree(&b);
  }
  {
    WBuf b; wbInit(&b);
    if (gWasmImportBase > IMP_WASI_COUNT) buildDomInsertBefore(&b); else opUnreachable(&b);
    addCodeBody(&code, &b, 0, 0); wbFree(&b);
  }
  {
    WBuf b; wbInit(&b);
    if (gWasmImportBase > IMP_WASI_COUNT) buildDomRemove(&b); else opUnreachable(&b);
    addCodeBody(&code, &b, 0, 0); wbFree(&b);
  }
  {
    WBuf b; wbInit(&b);
    if (gWasmImportBase > IMP_WASI_COUNT) buildDomMove(&b); else opUnreachable(&b);
    addCodeBody(&code, &b, 0, 0); wbFree(&b);
  }
  {
    WBuf b; wbInit(&b);
    if (gWasmImportBase > IMP_WASI_COUNT) buildDomOff(&b); else opUnreachable(&b);
    addCodeBody(&code, &b, 1, 0); wbFree(&b);
  }
  {
    WBuf b; wbInit(&b);
    if (gWasmImportBase > IMP_WASI_COUNT) buildDomFocus(&b); else opUnreachable(&b);
    addCodeBody(&code, &b, 0, 0); wbFree(&b);
  }
  {
    WBuf b; wbInit(&b);
    if (gWasmImportBase > IMP_WASI_COUNT) buildDomScrollIntoView(&b); else opUnreachable(&b);
    addCodeBody(&code, &b, 0, 0); wbFree(&b);
  }
  {
    WBuf b; wbInit(&b);
    if (gWasmImportBase > IMP_WASI_COUNT) buildDomBatchBegin(&b); else opUnreachable(&b);
    addCodeBody(&code, &b, 0, 0); wbFree(&b);
  }
  {
    WBuf b; wbInit(&b);
    if (gWasmImportBase > IMP_WASI_COUNT) buildDomBatchEnd(&b); else opUnreachable(&b);
    addCodeBody(&code, &b, 0, 0); wbFree(&b);
  }
  {
    WBuf b; wbInit(&b);
    if (gWasmImportBase > IMP_WASI_COUNT) buildNetFetch(&b); else opUnreachable(&b);
    addCodeBody(&code, &b, 3, 0); wbFree(&b);
  }
  {
    WBuf b; wbInit(&b);
    if (gWasmImportBase > IMP_WASI_COUNT) buildNetAbort(&b); else opUnreachable(&b);
    addCodeBody(&code, &b, 0, 0); wbFree(&b);
  }
  {
    WBuf b; wbInit(&b); buildToNum(&b);
    addCodeBody(&code, &b, 8, 2); wbFree(&b);
  }
  {
    WBuf b; wbInit(&b); buildToStr(&b);
    addCodeBody(&code, &b, 1, 0); wbFree(&b);
  }

  /* Tabel tipe user dihitung di sini (sebelum code) agar call_indirect closure
   * bisa memakai indeks tipe yang sama dengan section type. */
  for (int t = 0; t < 17; t++) cg->userTypes[t] = UINT32_MAX;
  {
    bool usedT[17] = {false};
    for (IRFunction *f = ir->first_function; f; f = f->next)
      if (f->param_count <= 16) usedT[f->param_count] = true;
    uint32_t tc = TY_FIXED_COUNT;
    for (uint32_t np = 0; np <= 16; np++)
      if (usedT[np]) cg->userTypes[np] = tc++;
  }

  /* user functions */
  uint32_t codeBeforeUser = code.len;
  (void)codeBeforeUser;
  uint32_t fidx = 0;
  for (IRFunction *f = ir->first_function; f; f = f->next, fidx++) {
    uint32_t before = code.len;
    size_t beforeLen = code.len;
    (void)before; (void)beforeLen;
    emitFunction(cg, f, fidx, fidx == entryIdx, err);
    if (err->msg && err->msg[0]) {
      wbFree(&code);
      free(data);
      return false;
    }
  }
  /* Catatan: emitFunction menulis langsung body ke cg->code yang belum
   * dipindah; kita salin setelah ini. */
  if (cg->code.len) {
    wbBytes(&code, cg->code.data, cg->code.len);
    wbFree(&cg->code);
  }

  /* wrapper functions */
  uint32_t progWasm = USER_BASE + entryIdx;
  {
    WBuf b; wbInit(&b);
    opI32Const(&b, SCRATCH_DISCARD);
    opCall(&b, progWasm);
    addCodeBody(&code, &b, 0, 0); wbFree(&b);
  }
  {
    WBuf b; wbInit(&b);
    opI32Const(&b, SCRATCH_DISCARD);
    opCall(&b, progWasm);
    opI32Const(&b, 0);
    addCodeBody(&code, &b, 0, 0); wbFree(&b);
  }
  {
    /* rupa_alloc(size)->i32 */
    WBuf b; wbInit(&b);
    opLocalGet(&b, 0);
    opCall(&b, H_ALLOC);
    addCodeBody(&code, &b, 0, 0); wbFree(&b);
  }
  {
    /* rupa_free(ptr)->() */
    WBuf b; wbInit(&b);
    addCodeBody(&code, &b, 0, 0); wbFree(&b);
  }
  {
    /* rupa_gc()->() */
    WBuf b; wbInit(&b);
    addCodeBody(&code, &b, 0, 0); wbFree(&b);
  }
  {
    /* rupa_dispatch(handler_id)->(): panggil handler event dari host. */
    WBuf b; wbInit(&b);
    uint32_t cell = 1, hid = 2, payload = 3; /* saklar: lokal 1..2 i32 */
    uint32_t base = 1, idx = 2, pl = 3;
    opLocalGet(&b, 0);
    opGlobalGet(&b, 4);
    opI32GeU(&b);
    opIf(&b, 0x40);
    opReturn(&b);
    opEnd(&b);
    opGlobalGet(&b, 3);
    opLocalGet(&b, 0);
    opI32Const(&b, 16);
    opI32Mul(&b);
    opI32Add(&b);
    opLocalSet(&b, cell);
    opLocalGet(&b, cell);
    opLoadI32(&b, 0);
    opI32Const(&b, TAG_FN);
    opI32Ne(&b);
    opIf(&b, 0x40);
    opReturn(&b);
    opEnd(&b);
    (void)base; (void)idx; (void)payload; (void)hid; (void)pl;
    opLocalGet(&b, cell);
    opLoadI64(&b, 8);
    opLocalSet(&b, pl);
    /* g_env = envPtr (32 bit atas) */
    opLocalGet(&b, pl);
    opI64Const(&b, 32);
    opI64ShrU(&b);
    opI32WrapI64(&b);
    opGlobalSet(&b, 2);
    /* indeks tabel (32 bit bawah) */
    opLocalGet(&b, pl);
    opI32WrapI64(&b);
    opLocalSet(&b, idx);
    opI32Const(&b, SCRATCH_DISCARD);
    opLocalGet(&b, idx);
    if (cg->userTypes[0] == UINT32_MAX) {
      opUnreachable(&b);
    } else {
      opCallIndirect(&b, cg->userTypes[0]);
    }
    addCodeBodyF(&code, &b, 2, 1, 0); wbFree(&b);
  }
  {
    /* rupa_resume(handler_id, status, ptr, len)->(): panggil handler fetch
     * dengan dua argumen sel: status (number) dan body (string).
     * Param 0..3; lokal i32: cell=4, idx=5, cells=6; i64: pl=7. */
    WBuf b; wbInit(&b);
    uint32_t cell = 4, idx = 5, cells = 6, pl = 7;
    opLocalGet(&b, 0);
    opGlobalGet(&b, 4);
    opI32GeU(&b);
    opIf(&b, 0x40);
    opReturn(&b);
    opEnd(&b);
    opGlobalGet(&b, 3);
    opLocalGet(&b, 0);
    opI32Const(&b, 16);
    opI32Mul(&b);
    opI32Add(&b);
    opLocalSet(&b, cell);
    opLocalGet(&b, cell);
    opLoadI32(&b, 0);
    opI32Const(&b, TAG_FN);
    opI32Ne(&b);
    opIf(&b, 0x40);
    opReturn(&b);
    opEnd(&b);
    opLocalGet(&b, cell);
    opLoadI64(&b, 8);
    opLocalSet(&b, pl);
    opLocalGet(&b, pl);
    opI64Const(&b, 32);
    opI64ShrU(&b);
    opI32WrapI64(&b);
    opGlobalSet(&b, 2);
    opLocalGet(&b, pl);
    opI32WrapI64(&b);
    opLocalSet(&b, idx);
    /* dua sel argumen di heap: status {TAG_NUM}, body {TAG_STR} */
    opI32Const(&b, 32);
    opCall(&b, H_ALLOC);
    opLocalSet(&b, cells);
    opLocalGet(&b, cells);
    opI32Const(&b, TAG_NUM);
    opStoreI32(&b, 0);
    opLocalGet(&b, cells);
    opI32Const(&b, 0);
    opStoreI32(&b, 4);
    opLocalGet(&b, cells);
    opLocalGet(&b, 1);
    opI64ExtendI32U(&b);
    opStoreI64(&b, 8);
    opLocalGet(&b, cells);
    opI32Const(&b, TAG_STR);
    opStoreI32(&b, 16);
    opLocalGet(&b, cells);
    opLocalGet(&b, 3);
    opStoreI32(&b, 20);
    opLocalGet(&b, cells);
    opLocalGet(&b, 2);
    opI64ExtendI32U(&b);
    opStoreI64(&b, 24);
    opI32Const(&b, SCRATCH_DISCARD);
    opLocalGet(&b, cells);
    opI32Const(&b, 16);
    opLocalGet(&b, cells);
    opI32Add(&b);
    opLocalGet(&b, idx);
    if (cg->userTypes[2] == UINT32_MAX) {
      opUnreachable(&b);
    } else {
      opCallIndirect(&b, cg->userTypes[2]);
    }
    addCodeBodyF(&code, &b, 3, 1, 0); wbFree(&b);
  }

  /* ===== emit sections ===== */
  WBuf *out = &cg->out;
  static const unsigned char header[8] = {0x00, 0x61, 0x73, 0x6d,
                                          0x01, 0x00, 0x00, 0x00};
  wbBytes(out, header, sizeof(header));

  /* type section */
  {
    WBuf s; wbInit(&s);
    uint32_t typeCount = TY_FIXED_COUNT;
    /* assign user type indices menurut urutan emit (np menaik) */
    bool usedType[17] = {false};
    for (IRFunction *f = ir->first_function; f; f = f->next) {
      uint32_t np = (uint32_t)f->param_count;
      if (np > 16) {
        wbFree(&s); wbFree(&code); free(data);
        cgErrSet(err, "wasm backend: fungsi '%s' punya lebih dari 16 parameter",
                 f->name ? f->name : "?");
        return false;
      }
      usedType[np] = true;
    }
    for (uint32_t np = 0; np <= 16; np++)
      if (usedType[np]) userTypes[np] = typeCount++;
    /* build type section: count = typeCount, fixed then user types */
    /* But addUserType writes directly; easier rebuild manually. */
    WBuf ts; wbInit(&ts);
    wbU32(&ts, typeCount);
    addFixedTypes(&ts);
    for (uint32_t np = 0; np <= 16; np++) {
      if (userTypes[np] == UINT32_MAX) continue;
      wbByte(&ts, 0x60);
      wbU32(&ts, np + 1);
      for (uint32_t k = 0; k < np + 1; k++) wbByte(&ts, 0x7f);
      wbU32(&ts, 0);
    }
    wbSection(out, 1, &ts);
    wbFree(&s);
  }

  /* import section */
  {
    WBuf s; wbInit(&s);
    wbU32(&s, gWasmImportBase);
    wbStr(&s, "wasi_snapshot_preview1"); wbStr(&s, "fd_write");
    wbByte(&s, 0x00); wbU32(&s, TY_FD_WRITE);
    wbStr(&s, "wasi_snapshot_preview1"); wbStr(&s, "proc_exit");
    wbByte(&s, 0x00); wbU32(&s, TY_PROC_EXIT);
    if (gWasmImportBase <= IMP_WASI_COUNT) {
      wbSection(out, 2, &s);
    } else {
    wbStr(&s, "rupa_host"); wbStr(&s, "dom_query");
    wbByte(&s, 0x00); wbU32(&s, TY_TWO_I32_RET);
    wbStr(&s, "rupa_host"); wbStr(&s, "dom_create");
    wbByte(&s, 0x00); wbU32(&s, TY_TWO_I32_RET);
    wbStr(&s, "rupa_host"); wbStr(&s, "dom_create_text");
    wbByte(&s, 0x00); wbU32(&s, TY_TWO_I32_RET);
    wbStr(&s, "rupa_host"); wbStr(&s, "dom_set_text");
    wbByte(&s, 0x00); wbU32(&s, TY_THREE_I32_VOID);
    wbStr(&s, "rupa_host"); wbStr(&s, "dom_set_attr");
    wbByte(&s, 0x00); wbU32(&s, TY_FOUR_I32_VOID);
    wbStr(&s, "rupa_host"); wbStr(&s, "dom_remove_attr");
    wbByte(&s, 0x00); wbU32(&s, TY_THREE_I32_VOID);
    wbStr(&s, "rupa_host"); wbStr(&s, "dom_append");
    wbByte(&s, 0x00); wbU32(&s, TY_TWO_I32_VOID);
    wbStr(&s, "rupa_host"); wbStr(&s, "dom_add_event");
    wbByte(&s, 0x00); wbU32(&s, TY_FOUR_I32_VOID);
    wbStr(&s, "rupa_host"); wbStr(&s, "dom_set_prop");
    wbByte(&s, 0x00); wbU32(&s, TY_FOUR_I32_VOID);
    wbStr(&s, "rupa_host"); wbStr(&s, "dom_insert_before");
    wbByte(&s, 0x00); wbU32(&s, TY_THREE_I32_VOID);
    wbStr(&s, "rupa_host"); wbStr(&s, "dom_remove");
    wbByte(&s, 0x00); wbU32(&s, TY_ONE_I32_VOID);
    wbStr(&s, "rupa_host"); wbStr(&s, "dom_move");
    wbByte(&s, 0x00); wbU32(&s, TY_THREE_I32_VOID);
    wbStr(&s, "rupa_host"); wbStr(&s, "dom_remove_event");
    wbByte(&s, 0x00); wbU32(&s, TY_THREE_I32_VOID);
    wbStr(&s, "rupa_host"); wbStr(&s, "dom_focus");
    wbByte(&s, 0x00); wbU32(&s, TY_ONE_I32_VOID);
    wbStr(&s, "rupa_host"); wbStr(&s, "dom_scroll_into_view");
    wbByte(&s, 0x00); wbU32(&s, TY_ONE_I32_VOID);
    wbStr(&s, "rupa_host"); wbStr(&s, "dom_batch_begin");
    wbByte(&s, 0x00); wbU32(&s, TY_VOID_VOID);
    wbStr(&s, "rupa_host"); wbStr(&s, "dom_batch_end");
    wbByte(&s, 0x00); wbU32(&s, TY_VOID_VOID);
    wbStr(&s, "rupa_host"); wbStr(&s, "log_write");
    wbByte(&s, 0x00); wbU32(&s, TY_THREE_I32_VOID);
    wbStr(&s, "rupa_host"); wbStr(&s, "storage_get");
    wbByte(&s, 0x00); wbU32(&s, TY_FD_WRITE);
    wbStr(&s, "rupa_host"); wbStr(&s, "storage_set");
    wbByte(&s, 0x00); wbU32(&s, TY_FOUR_I32_VOID);
    wbStr(&s, "rupa_host"); wbStr(&s, "nav_push");
    wbByte(&s, 0x00); wbU32(&s, TY_TWO_I32_VOID);
    wbStr(&s, "rupa_host"); wbStr(&s, "nav_replace");
    wbByte(&s, 0x00); wbU32(&s, TY_TWO_I32_VOID);
    wbStr(&s, "rupa_host"); wbStr(&s, "nav_current");
    wbByte(&s, 0x00); wbU32(&s, TY_TWO_I32_RET);
    wbStr(&s, "rupa_host"); wbStr(&s, "env_now_ms");
    wbByte(&s, 0x00); wbU32(&s, TY_VOID_RET_F64);
    wbStr(&s, "rupa_host"); wbStr(&s, "env_random");
    wbByte(&s, 0x00); wbU32(&s, TY_VOID_RET_F64);
    wbStr(&s, "rupa_host"); wbStr(&s, "timer_set");
    wbByte(&s, 0x00); wbU32(&s, TY_TWO_I32_RET);
    wbStr(&s, "rupa_host"); wbStr(&s, "timer_clear");
    wbByte(&s, 0x00); wbU32(&s, TY_ONE_I32_VOID);
    wbStr(&s, "rupa_host"); wbStr(&s, "queue_microtask");
    wbByte(&s, 0x00); wbU32(&s, TY_ONE_I32_VOID);
    wbStr(&s, "rupa_host"); wbStr(&s, "net_fetch");
    wbByte(&s, 0x00); wbU32(&s, TY_THREE_I32_RET);
    wbStr(&s, "rupa_host"); wbStr(&s, "net_abort");
    wbByte(&s, 0x00); wbU32(&s, TY_ONE_I32_VOID);
    wbSection(out, 2, &s);
    }
  }

  /* function section */
  {
    WBuf s; wbInit(&s);
    wbU32(&s, HELPER_COUNT + fnCount + 7);
    /* helpers */
    wbU32(&s, TY_ONE_I32_RET);   /* truthy */
    wbU32(&s, TY_TWO_I32_RET);   /* eq */
    wbU32(&s, TY_THREE_I32_RET); /* cmp */
    wbU32(&s, TY_ONE_I32_RET);   /* alloc */
    wbU32(&s, TY_TWO_I32_VOID);  /* text */
    wbU32(&s, TY_THREE_I32_VOID);/* add */
    wbU32(&s, TY_TWO_I32_VOID);  /* write */
    wbU32(&s, TY_TWO_I32_VOID);  /* die */
    wbU32(&s, TY_ONE_I32_VOID);  /* putval */
    wbU32(&s, TY_THREE_I32_VOID);/* print */
    wbU32(&s, TY_THREE_I32_VOID);/* sub */
    wbU32(&s, TY_THREE_I32_VOID);/* mul */
    wbU32(&s, TY_TWO_I32_VOID);  /* neg */
    wbU32(&s, TY_TWO_I32_VOID);  /* not */
    wbU32(&s, TY_TWO_I32_VOID);  /* setbool */
    wbU32(&s, TY_TWO_I32_VOID);  /* arr_new */
    wbU32(&s, TY_ONE_I32_VOID);  /* obj_new */
    wbU32(&s, TY_THREE_I32_RET); /* memeq */
    wbU32(&s, TY_THREE_I32_RET); /* obj_find */
    wbU32(&s, TY_FOUR_I32_VOID); /* obj_get */
    wbU32(&s, TY_FOUR_I32_VOID); /* obj_set */
    wbU32(&s, TY_THREE_I32_VOID);/* index_get */
    wbU32(&s, TY_THREE_I32_VOID);/* index_set */
    wbU32(&s, TY_FOUR_I32_VOID); /* member_get */
    wbU32(&s, TY_FOUR_I32_VOID); /* member_set */
    wbU32(&s, TY_THREE_I32_VOID);/* render */
    wbU32(&s, TY_TWO_I32_VOID);  /* copy */
    wbU32(&s, TY_THREE_I32_VOID);/* setstr */
    wbU32(&s, TY_THREE_I32_VOID);/* numres */
    wbU32(&s, TY_THREE_I32_VOID);/* div */
    wbU32(&s, TY_THREE_I32_VOID);/* mod */
    wbU32(&s, TY_TWO_I32_VOID);  /* dectext */
    wbU32(&s, TY_SIX_I32_VOID);  /* fmtstr */
    wbU32(&s, TY_SIX_I32_VOID);  /* fmtint */
    wbU32(&s, TY_SIX_I32_VOID);  /* fmtflt */
    wbU32(&s, TY_TWO_I32_VOID);  /* totext: (dst, v) */
    wbU32(&s, TY_TWO_I32_VOID);  /* dom_query: (dst, sel) */
    wbU32(&s, TY_TWO_I32_VOID);  /* dom_create: (dst, tag) */
    wbU32(&s, TY_TWO_I32_VOID);  /* dom_text: (dst, text) */
    wbU32(&s, TY_THREE_I32_VOID);/* dom_set_text: (dst, node, text) */
    wbU32(&s, TY_FOUR_I32_VOID); /* dom_set_attr: (dst, node, name, val) */
    wbU32(&s, TY_THREE_I32_VOID);/* dom_append: (dst, parent, child) */
    wbU32(&s, TY_FOUR_I32_VOID); /* dom_on: (dst, node, event, handler) */
    wbU32(&s, TY_THREE_I32_VOID);/* log_write: (dst, level, text) */
    wbU32(&s, TY_TWO_I32_VOID);  /* storage_get: (dst, key) */
    wbU32(&s, TY_THREE_I32_VOID);/* storage_set: (dst, key, value) */
    wbU32(&s, TY_TWO_I32_VOID);  /* nav_push: (dst, path) */
    wbU32(&s, TY_TWO_I32_VOID);  /* nav_replace: (dst, path) */
    wbU32(&s, TY_ONE_I32_VOID);  /* nav_current: (dst) */
    wbU32(&s, TY_ONE_I32_VOID);  /* now_ms: (dst) */
    wbU32(&s, TY_ONE_I32_VOID);  /* random: (dst) */
    wbU32(&s, TY_THREE_I32_VOID);/* timer_set: (dst, delay, handler) */
    wbU32(&s, TY_TWO_I32_VOID);  /* timer_clear: (dst, timer) */
    wbU32(&s, TY_TWO_I32_VOID);  /* queue_microtask: (dst, handler) */
    wbU32(&s, TY_FOUR_I32_VOID); /* dom_set_prop: (dst,node,name,value) */
    wbU32(&s, TY_FOUR_I32_VOID); /* dom_insert_before: (dst,p,c,ref) */
    wbU32(&s, TY_TWO_I32_VOID);  /* dom_remove: (dst, node) */
    wbU32(&s, TY_FOUR_I32_VOID); /* dom_move: (dst,parent,node,ref) */
    wbU32(&s, TY_THREE_I32_VOID);/* dom_off: (dst, node, event) */
    wbU32(&s, TY_TWO_I32_VOID);  /* dom_focus: (dst, node) */
    wbU32(&s, TY_TWO_I32_VOID);  /* dom_scroll_into_view: (dst, node) */
    wbU32(&s, TY_ONE_I32_VOID);  /* dom_batch_begin: (dst) */
    wbU32(&s, TY_ONE_I32_VOID);  /* dom_batch_end: (dst) */
    wbU32(&s, TY_THREE_I32_VOID);/* net_fetch: (dst, url, handler) */
    wbU32(&s, TY_ONE_I32_VOID);  /* net_abort: (reqId) */
    wbU32(&s, TY_TWO_I32_VOID);  /* tonum: (v, dst) */
    wbU32(&s, TY_TWO_I32_VOID);  /* tostr: (v, dst) */
    fidx = 0;
    for (IRFunction *f = ir->first_function; f; f = f->next, fidx++)
      wbU32(&s, userTypes[(uint32_t)f->param_count]);
    /* wrappers: _start (()->()), rupa_start (()->i32), rupa_alloc
     * ((i32)->i32), rupa_free ((i32)->()), rupa_gc (()->()) */
    wbU32(&s, TY_VOID_VOID);
    wbU32(&s, TY_VOID_RET_I32);
    wbU32(&s, TY_ONE_I32_RET);
    wbU32(&s, TY_ONE_I32_VOID);
    wbU32(&s, TY_VOID_VOID);
    wbU32(&s, TY_ONE_I32_VOID); /* rupa_dispatch */
    wbU32(&s, TY_FOUR_I32_VOID); /* rupa_resume */
    wbSection(out, 3, &s);
  }

  /* table section (id 4): satu tabel funcref berisi semua fungsi user.
   * Indeks tabel k = fungsi user ke-k (index wasm = USER_BASE + k). */
  if (fnCount > 0) {
    WBuf s; wbInit(&s);
    wbU32(&s, 1);
    wbByte(&s, 0x70);   /* funcref */
    wbByte(&s, 0x00);   /* limits: min saja */
    wbU32(&s, fnCount);
    wbSection(out, 4, &s);
  }

  /* memory section */
  {
    WBuf s; wbInit(&s);
    wbU32(&s, 1); wbByte(&s, 0x00); wbU32(&s, INITIAL_PAGES);
    wbSection(out, 5, &s);
  }

  /* global section: g_sp, g_heap, g_env (environment closure aktif) */
  {
    WBuf s; wbInit(&s);
    wbU32(&s, 6);
    wbByte(&s, 0x7f); wbByte(&s, 0x01);
    opI32Const(&s, STACK_BASE); opEnd(&s);
    wbByte(&s, 0x7f); wbByte(&s, 0x01);
    opI32Const(&s, HEAP_BASE); opEnd(&s);
    wbByte(&s, 0x7f); wbByte(&s, 0x01);
    opI32Const(&s, 0); opEnd(&s);
    /* 3: tabel handler (0 = belum dialokasikan), 4: jumlah handler */
    wbByte(&s, 0x7f); wbByte(&s, 0x01);
    opI32Const(&s, 0); opEnd(&s);
    wbByte(&s, 0x7f); wbByte(&s, 0x01);
    opI32Const(&s, 0); opEnd(&s);
    /* 5: fd tujuan print (1=stdout, 2=stderr) — di-set sebelum H_PRINT */
    wbByte(&s, 0x7f); wbByte(&s, 0x01);
    opI32Const(&s, 1); opEnd(&s);
    wbSection(out, 6, &s);
  }

  /* export section */
  {
    uint32_t startIdx = USER_BASE + fnCount;
    uint32_t rupaStartIdx = startIdx + 1;
    uint32_t allocIdx = startIdx + 2;
    uint32_t freeIdx = startIdx + 3;
    uint32_t gcIdx = startIdx + 4;
    uint32_t dispatchIdx = startIdx + 5;
    uint32_t resumeIdx = startIdx + 6;
    WBuf s; wbInit(&s);
    wbU32(&s, 8);
    wbStr(&s, "memory"); wbByte(&s, 0x02); wbU32(&s, 0);
    wbStr(&s, "_start"); wbByte(&s, 0x00); wbU32(&s, startIdx);
    wbStr(&s, "rupa_start"); wbByte(&s, 0x00); wbU32(&s, rupaStartIdx);
    wbStr(&s, "rupa_alloc"); wbByte(&s, 0x00); wbU32(&s, allocIdx);
    wbStr(&s, "rupa_free"); wbByte(&s, 0x00); wbU32(&s, freeIdx);
    wbStr(&s, "rupa_gc"); wbByte(&s, 0x00); wbU32(&s, gcIdx);
    wbStr(&s, "rupa_dispatch"); wbByte(&s, 0x00); wbU32(&s, dispatchIdx);
    wbStr(&s, "rupa_resume"); wbByte(&s, 0x00); wbU32(&s, resumeIdx);
    wbSection(out, 7, &s);
  }

  /* element section (id 9): segmen aktif tabel 0 offset 0 -> fungsi user */
  if (fnCount > 0) {
    WBuf s; wbInit(&s);
    wbU32(&s, 1);
    wbU32(&s, 0);       /* flags 0: aktif, tabel 0, offset expr */
    opI32Const(&s, 0); opEnd(&s);
    wbU32(&s, fnCount);
    for (uint32_t k = 0; k < fnCount; k++) wbU32(&s, USER_BASE + k);
    wbSection(out, 9, &s);
  }

  /* code section */
  wbSection(out, 10, &code);

  /* data section: satu segmen di RUNTIME_BASE */
  {
    WBuf s; wbInit(&s);
    wbU32(&s, 1);
    wbU32(&s, 0);
    opI32Const(&s, RUNTIME_BASE);
    opEnd(&s);
    wbU32(&s, dataLen);
    if (dataLen) wbBytes(&s, data, dataLen);
    wbSection(out, 11, &s);
  }

  /* custom section "name": nama fungsi user + wrapper agar stack trace
   * wasmtime/browser menyebut nama Rupa, bukan hanya indeks fungsi. */
  {
    static const char *wrapperNames[7] = {
        "_start", "rupa_start", "rupa_alloc", "rupa_free",
        "rupa_gc", "rupa_dispatch", "rupa_resume"};
    WBuf sub; wbInit(&sub);
    wbU32(&sub, fnCount + 7);
    uint32_t k = 0;
    for (IRFunction *f = ir->first_function; f; f = f->next, k++) {
      wbU32(&sub, USER_BASE + k);
      wbStr(&sub, f->name ? f->name : "__anon");
    }
    for (uint32_t w = 0; w < 7; w++) {
      wbU32(&sub, USER_BASE + fnCount + w);
      wbStr(&sub, wrapperNames[w]);
    }
    WBuf s; wbInit(&s);
    wbStr(&s, "name");
    wbByte(&s, 1); /* subsection: function names */
    wbU32(&s, (uint32_t)sub.len);
    wbBytes(&s, sub.data, sub.len);
    wbFree(&sub);
    wbSection(out, 0, &s);
  }

  free(data);
  return !out->oom;
}

int compileIRWasm(IRModule *ir, Node *ast, const char *sourcePath,
                  const char *output) {
  (void)ast;
  if (!ir || !output || !*output) {
    fprintf(stderr, "rupa: wasm: IR dan output wajib diisi\n");
    return 1;
  }

  Cg cg;
  memset(&cg, 0, sizeof(cg));
  wbInit(&cg.out);
  wbInit(&cg.code);
  cg.ir = ir;

  CgErr err = {0};
  char errBuf[512] = {0};
  err.msg = errBuf;
  err.cap = sizeof(errBuf);

  bool ok = emitWholeModule(&cg, &err, sourcePath);
  for (size_t i = 0; i < cg.consts.count; i++)
    free(cg.consts.items[i].bytes);
  free(cg.consts.items);
  free(cg.globals);
  free(cg.rt.keys);
  wbFree(&cg.rt.buffer);
  wbFree(&cg.code);

  if (!ok || err.msg[0] || cg.out.oom) {
    if (!err.msg[0])
      snprintf(err.msg, err.cap, "wasm backend: gagal membangun module");
    if (sourcePath && *sourcePath)
      fprintf(stderr, "%s: %s\n", sourcePath, err.msg);
    else
      fprintf(stderr, "%s\n", err.msg);
    wbFree(&cg.out);
    return 1;
  }

  FILE *fp = fopen(output, "wb");
  if (!fp) {
    fprintf(stderr, "rupa: wasm: tidak bisa menulis %s\n", output);
    wbFree(&cg.out);
    return 1;
  }
  size_t wrote = cg.out.len ? fwrite(cg.out.data, 1, cg.out.len, fp) : 0;
  bool wroteOk = (wrote == cg.out.len) && (fclose(fp) == 0);
  wbFree(&cg.out);
  if (!wroteOk) {
    fprintf(stderr, "rupa: wasm: gagal menulis %s\n", output);
    return 1;
  }
  return 0;
}
