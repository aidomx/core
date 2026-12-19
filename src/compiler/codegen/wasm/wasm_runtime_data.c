/* wasm_runtime_data.c — helper data: object/array/member/index/render + layout string. */
#include "wasm_backend_internal.h"

uint32_t rtAppendString(RtLayout *rt, const char *s, uint32_t *lenOut) {
  uint32_t addr = RUNTIME_BASE + (uint32_t)rt->buffer.len;
  uint32_t len = s ? (uint32_t)strlen(s) : 0;
  if (len) wbBytes(&rt->buffer, s, len);
  if (lenOut) *lenOut = len;
  return addr;
}

void rtInit(RtLayout *rt);
void rtInternKey(RtLayout *rt, const char *name) {
  if (!name) return;
  for (size_t i = 0; i < rt->keyCount; i++)
    if (!strcmp(rt->keys[i].name, name)) return;
  if (rt->keyCount == rt->keyCap) {
    size_t next = rt->keyCap ? rt->keyCap * 2 : 8;
    RtKey *grown = realloc(rt->keys, next * sizeof(*grown));
    if (!grown) return;
    rt->keys = grown;
    rt->keyCap = next;
  }
  RtKey *k = &rt->keys[rt->keyCount++];
  k->name = name;
  k->len = 0;
  k->addr = rtAppendString(rt, name, &k->len);
}

RtKey *rtFindKey(RtLayout *rt, const char *name) {
  if (!name) return NULL;
  for (size_t i = 0; i < rt->keyCount; i++)
    if (!strcmp(rt->keys[i].name, name)) return &rt->keys[i];
  return NULL;
}

void rtInit(RtLayout *rt) {
  memset(rt, 0, sizeof(*rt));
  rt->addrTrue = rtAppendString(rt, "true", NULL);
  rt->addrFalse = rtAppendString(rt, "false", NULL);
  rt->addrNull = rtAppendString(rt, "null", NULL);
  rt->addrUndef = rtAppendString(rt, "undefined", NULL);
  rt->addrNl = rtAppendString(rt, "\n", NULL);
  rt->addrSpace = rtAppendString(rt, " ", NULL);
  rt->addrLength = rtAppendString(rt, "length", NULL);
  rt->addrLBracket = rtAppendString(rt, "[", NULL);
  rt->addrRBracket = rtAppendString(rt, "]", NULL);
  rt->addrCommaSpace = rtAppendString(rt, ", ", NULL);
  rt->addrLBrace = rtAppendString(rt, "{", NULL);
  rt->addrRBrace = rtAppendString(rt, "}", NULL);
  rt->addrColonSpace = rtAppendString(rt, ": ", NULL);
  rt->addrErrNumber =
      rtAppendString(rt, "TypeError: expected number\n", &rt->lenErrNumber);
  rt->addrErrBoolean =
      rtAppendString(rt, "TypeError: expected boolean\n", &rt->lenErrBoolean);
  rt->addrErrString =
      rtAppendString(rt, "TypeError: expected string\n", &rt->lenErrString);
  rt->addrConstErr = rtAppendString(
      rt, "ConstError: cannot reassign const variable\n", &rt->lenConstErr);
}


void emitNullCell(WBuf *b, uint32_t cell) {
  opLocalGet(b, cell); opI32Const(b, TAG_NULL); opStoreI32(b, 0);
  opLocalGet(b, cell); opI32Const(b, 0); opStoreI32(b, 4);
  opLocalGet(b, cell); opI64Const(b, 0); opStoreI64(b, 8);
}

/* H_MEMEQ: (ptrA, ptrB, len)->i32 */
void buildMemEq(WBuf *b) {
  uint32_t i = 3;
  opI32Const(b, 0); opLocalSet(b, i);
  opBlock(b, 0x40);
  opLoop(b, 0x40);
  opLocalGet(b, i); opLocalGet(b, 2); opI32GeU(b); opBrIf(b, 1);
  opLocalGet(b, 0); opLocalGet(b, i); opI32Add(b); opLoad8U(b, 0);
  opLocalGet(b, 1); opLocalGet(b, i); opI32Add(b); opLoad8U(b, 0);
  opI32Ne(b);
  opIf(b, 0x40); opI32Const(b, 0); opReturn(b); opEnd(b);
  opLocalGet(b, i); opI32Const(b, 1); opI32Add(b); opLocalSet(b, i);
  opBr(b, 0);
  opEnd(b);
  opEnd(b);
  opI32Const(b, 1);
}

/* H_OBJ_FIND: (objHdr, keyPtr, keyLen)->nodePtr (0 = tidak ada) */
void buildObjFind(WBuf *b) {
  uint32_t node = 3;
  opLocalGet(b, 0); opLoadI32(b, 0); opLocalSet(b, node);
  opBlock(b, 0x40);
  opLoop(b, 0x40);
  opLocalGet(b, node); opI32Eqz(b); opBrIf(b, 1);
  opLocalGet(b, node); opLoadI32(b, 8);
  opLocalGet(b, 2); opI32Eq(b);
  opIf(b, 0x40);
  opLocalGet(b, 1); opLocalGet(b, node); opLoadI32(b, 4);
  opLocalGet(b, 2); opCall(b, H_MEMEQ);
  opIf(b, 0x40);
  opLocalGet(b, node); opReturn(b);
  opEnd(b);
  opEnd(b);
  opLocalGet(b, node); opLoadI32(b, 0); opLocalSet(b, node);
  opBr(b, 0);
  opEnd(b);
  opEnd(b);
  opI32Const(b, 0);
}

/* H_OBJ_GET: (dst, objHdr, keyPtr, keyLen)->() */
void buildObjGet(WBuf *b) {
  uint32_t node = 4;
  opLocalGet(b, 1); opLocalGet(b, 2); opLocalGet(b, 3);
  opCall(b, H_OBJ_FIND); opLocalSet(b, node);
  opLocalGet(b, node);
  opIf(b, 0x40);
  opLocalGet(b, 0);
  opLocalGet(b, node); opI32Const(b, 16); opI32Add(b);
  opCall(b, H_COPY);
  opElse(b);
  emitNullCell(b, 0);
  opEnd(b);
}

/* H_OBJ_SET: (objHdr, keyPtr, keyLen, valPtr)->() */
void buildObjSet(WBuf *b) {
  uint32_t node = 4, newnode = 5, tail = 6;
  opLocalGet(b, 0); opLocalGet(b, 1); opLocalGet(b, 2);
  opCall(b, H_OBJ_FIND); opLocalTee(b, node);
  opIf(b, 0x40);
  opLocalGet(b, node); opI32Const(b, 16); opI32Add(b);
  opLocalGet(b, 3); opCall(b, H_COPY);
  opReturn(b);
  opEnd(b);
  opI32Const(b, 32); opCall(b, H_ALLOC); opLocalSet(b, newnode);
  opLocalGet(b, newnode); opI32Const(b, 0); opStoreI32(b, 0);
  opLocalGet(b, newnode); opLocalGet(b, 1); opStoreI32(b, 4);
  opLocalGet(b, newnode); opLocalGet(b, 2); opStoreI32(b, 8);
  opLocalGet(b, newnode); opI32Const(b, 16); opI32Add(b);
  opLocalGet(b, 3); opCall(b, H_COPY);
  opLocalGet(b, 0); opLoadI32(b, 4); opLocalSet(b, tail);
  opLocalGet(b, tail); opI32Eqz(b);
  opIf(b, 0x40);
  opLocalGet(b, 0); opLocalGet(b, newnode); opStoreI32(b, 0);
  opLocalGet(b, 0); opLocalGet(b, newnode); opStoreI32(b, 4);
  opElse(b);
  opLocalGet(b, tail); opLocalGet(b, newnode); opStoreI32(b, 0);
  opLocalGet(b, 0); opLocalGet(b, newnode); opStoreI32(b, 4);
  opEnd(b);
}

/* H_ARR_NEW: (dst, countCellPtr)->() */
void buildArrNew(WBuf *b) {
  uint32_t n = 2, arr = 3, items = 4;
  opI32Const(b, 0); opLocalSet(b, n);
  opLocalGet(b, 1);
  opIf(b, 0x40);
  opLocalGet(b, 1); opLoadI32(b, 0); opI32Const(b, TAG_NUM); opI32Eq(b);
  opIf(b, 0x40);
  opLocalGet(b, 1); opLoadI64(b, 8); opI32WrapI64(b); opLocalSet(b, n);
  opLocalGet(b, n); opI32Const(b, 0); opI32GtS(b); opI32Eqz(b);
  opIf(b, 0x40); opI32Const(b, 0); opLocalSet(b, n); opEnd(b);
  opEnd(b);
  opEnd(b);
  opI32Const(b, 16); opCall(b, H_ALLOC); opLocalSet(b, arr);
  opLocalGet(b, arr); opLocalGet(b, n); opStoreI32(b, 0);
  opLocalGet(b, arr); opLocalGet(b, n); opStoreI32(b, 4);
  opLocalGet(b, n);
  opIf(b, 0x40);
  opLocalGet(b, n); opI32Const(b, 16); opI32Mul(b);
  opCall(b, H_ALLOC); opLocalSet(b, items);
  opEnd(b);
  opLocalGet(b, arr); opLocalGet(b, items); opStoreI32(b, 8);
  opLocalGet(b, 0); opI32Const(b, TAG_ARR); opStoreI32(b, 0);
  opLocalGet(b, 0); opI32Const(b, 0); opStoreI32(b, 4);
  opLocalGet(b, 0); opLocalGet(b, arr); opI64ExtendI32U(b); opStoreI64(b, 8);
}

/* H_OBJ_NEW: (dst)->() */
void buildObjNew(WBuf *b) {
  uint32_t o = 1;
  opI32Const(b, 16); opCall(b, H_ALLOC); opLocalSet(b, o);
  opLocalGet(b, o); opI32Const(b, 0); opStoreI32(b, 0);
  opLocalGet(b, o); opI32Const(b, 0); opStoreI32(b, 4);
  opLocalGet(b, 0); opI32Const(b, TAG_OBJ); opStoreI32(b, 0);
  opLocalGet(b, 0); opI32Const(b, 0); opStoreI32(b, 4);
  opLocalGet(b, 0); opLocalGet(b, o); opI64ExtendI32U(b); opStoreI64(b, 8);
}

/* H_INDEX_GET: (dst, base, idx)->() */
void buildIndexGet(WBuf *b) {
  uint32_t baseTag = 3, n = 4, arr = 5, items = 6, addr = 7;
  opLocalGet(b, 1); opLoadI32(b, 0); opLocalSet(b, baseTag);
  opLocalGet(b, baseTag); opI32Const(b, TAG_ARR); opI32Eq(b);
  opIf(b, 0x40);
  opLocalGet(b, 2); opLoadI32(b, 0); opI32Const(b, TAG_NUM); opI32Eq(b);
  opIf(b, 0x40);
  opLocalGet(b, 2); opLoadI64(b, 8); opI32WrapI64(b); opLocalSet(b, n);
  opLocalGet(b, 1); opLoadI64(b, 8); opI32WrapI64(b); opLocalSet(b, arr);
  opLocalGet(b, n); opI32Const(b, 0); opI32LtS(b);
  opIf(b, 0x40);
  opElse(b);
  opLocalGet(b, n); opLocalGet(b, arr); opLoadI32(b, 0); opI32LtS(b);
  opIf(b, 0x40);
  opLocalGet(b, arr); opLoadI32(b, 8); opLocalSet(b, items);
  opLocalGet(b, items); opLocalGet(b, n); opI32Const(b, 16); opI32Mul(b);
  opI32Add(b); opLocalSet(b, addr);
  opLocalGet(b, 0); opLocalGet(b, addr); opCall(b, H_COPY);
  opReturn(b);
  opEnd(b);
  opEnd(b);
  opEnd(b);
  opEnd(b);
  opLocalGet(b, baseTag); opI32Const(b, TAG_OBJ); opI32Eq(b);
  opIf(b, 0x40);
  opLocalGet(b, 2); opLoadI32(b, 0); opI32Const(b, TAG_STR); opI32Eq(b);
  opIf(b, 0x40);
  opLocalGet(b, 0);
  opLocalGet(b, 1); opLoadI64(b, 8); opI32WrapI64(b);
  opLocalGet(b, 2); opLoadI64(b, 8); opI32WrapI64(b);
  opLocalGet(b, 2); opLoadI32(b, 4);
  opCall(b, H_OBJ_GET);
  opReturn(b);
  opEnd(b);
  opEnd(b);
  emitNullCell(b, 0);
}

/* H_INDEX_SET: (base, idx, val)->() */
void buildIndexSet(WBuf *b) {
  uint32_t baseTag = 3, n = 4, arr = 5, len = 6, cap = 7, items = 8,
           newcap = 9, newitems = 10, i = 11;
  opLocalGet(b, 0); opLoadI32(b, 0); opLocalSet(b, baseTag);
  opLocalGet(b, baseTag); opI32Const(b, TAG_ARR); opI32Eq(b);
  opLocalGet(b, 1); opLoadI32(b, 0); opI32Const(b, TAG_NUM); opI32Eq(b);
  opI32And(b);
  opIf(b, 0x40);
  opLocalGet(b, 1); opLoadI64(b, 8); opI32WrapI64(b); opLocalSet(b, n);
  opLocalGet(b, n); opI32Const(b, 0); opI32LtS(b);
  opIf(b, 0x40);
  opElse(b);
  opLocalGet(b, 0); opLoadI64(b, 8); opI32WrapI64(b); opLocalSet(b, arr);
  opLocalGet(b, arr); opLoadI32(b, 0); opLocalSet(b, len);
  opLocalGet(b, n); opLocalGet(b, len); opI32LtS(b);
  opIf(b, 0x40);
  opLocalGet(b, arr); opLoadI32(b, 8); opLocalSet(b, items);
  opLocalGet(b, items); opLocalGet(b, n); opI32Const(b, 16); opI32Mul(b);
  opI32Add(b); opLocalGet(b, 2); opCall(b, H_COPY);
  opReturn(b);
  opEnd(b);
  opLocalGet(b, n); opLocalGet(b, len); opI32Eq(b);
  opIf(b, 0x40);
  opLocalGet(b, arr); opLoadI32(b, 4); opLocalSet(b, cap);
  opLocalGet(b, len); opLocalGet(b, cap); opI32Eq(b);
  opIf(b, 0x40);
  opI32Const(b, 4); opLocalSet(b, newcap);
  opLocalGet(b, cap);
  opIf(b, 0x40);
  opLocalGet(b, cap); opI32Const(b, 2); opI32Mul(b); opLocalSet(b, newcap);
  opEnd(b);
  opLocalGet(b, newcap); opI32Const(b, 16); opI32Mul(b);
  opCall(b, H_ALLOC); opLocalSet(b, newitems);
  opLocalGet(b, arr); opLoadI32(b, 8); opLocalSet(b, items);
  opI32Const(b, 0); opLocalSet(b, i);
  opBlock(b, 0x40);
  opLoop(b, 0x40);
  opLocalGet(b, i); opLocalGet(b, len); opI32GeU(b); opBrIf(b, 1);
  opLocalGet(b, newitems); opLocalGet(b, i); opI32Const(b, 16); opI32Mul(b);
  opI32Add(b);
  opLocalGet(b, items); opLocalGet(b, i); opI32Const(b, 16); opI32Mul(b);
  opI32Add(b);
  opCall(b, H_COPY);
  opLocalGet(b, i); opI32Const(b, 1); opI32Add(b); opLocalSet(b, i);
  opBr(b, 0);
  opEnd(b);
  opEnd(b);
  opLocalGet(b, arr); opLocalGet(b, newcap); opStoreI32(b, 4);
  opLocalGet(b, arr); opLocalGet(b, newitems); opStoreI32(b, 8);
  opEnd(b);
  opLocalGet(b, arr); opLoadI32(b, 8); opLocalSet(b, items);
  opLocalGet(b, items); opLocalGet(b, n); opI32Const(b, 16); opI32Mul(b);
  opI32Add(b); opLocalGet(b, 2); opCall(b, H_COPY);
  opLocalGet(b, arr); opLocalGet(b, n); opI32Const(b, 1); opI32Add(b);
  opStoreI32(b, 0);
  opEnd(b);
  opEnd(b);
  opEnd(b);
  opLocalGet(b, baseTag); opI32Const(b, TAG_OBJ); opI32Eq(b);
  opLocalGet(b, 1); opLoadI32(b, 0); opI32Const(b, TAG_STR); opI32Eq(b);
  opI32And(b);
  opIf(b, 0x40);
  opLocalGet(b, 0); opLoadI64(b, 8); opI32WrapI64(b);
  opLocalGet(b, 1); opLoadI64(b, 8); opI32WrapI64(b);
  opLocalGet(b, 1); opLoadI32(b, 4);
  opLocalGet(b, 2);
  opCall(b, H_OBJ_SET);
  opEnd(b);
}

/* H_MEMBER_GET: (dst, base, keyPtr, keyLen)->() */
void buildMemberGet(WBuf *b, RtLayout *rt) {
  uint32_t baseTag = 4, arr = 5;
  opLocalGet(b, 1); opLoadI32(b, 0); opLocalSet(b, baseTag);
  opLocalGet(b, baseTag); opI32Const(b, TAG_OBJ); opI32Eq(b);
  opIf(b, 0x40);
  opLocalGet(b, 0);
  opLocalGet(b, 1); opLoadI64(b, 8); opI32WrapI64(b);
  opLocalGet(b, 2); opLocalGet(b, 3);
  opCall(b, H_OBJ_GET);
  opReturn(b);
  opEnd(b);
  opLocalGet(b, baseTag); opI32Const(b, TAG_ARR); opI32Eq(b);
  opLocalGet(b, 3); opI32Const(b, 6); opI32Eq(b);
  opI32And(b);
  opIf(b, 0x40);
  opLocalGet(b, 2); opI32Const(b, (int32_t)rt->addrLength); opI32Const(b, 6);
  opCall(b, H_MEMEQ);
  opIf(b, 0x40);
  opLocalGet(b, 1); opLoadI64(b, 8); opI32WrapI64(b); opLocalSet(b, arr);
  opLocalGet(b, 0); opI32Const(b, TAG_NUM); opStoreI32(b, 0);
  opLocalGet(b, 0); opI32Const(b, 0); opStoreI32(b, 4);
  opLocalGet(b, 0);
  opLocalGet(b, arr); opLoadI32(b, 0); opI64ExtendI32U(b);
  opStoreI64(b, 8);
  opReturn(b);
  opEnd(b);
  opEnd(b);
  emitNullCell(b, 0);
}

/* H_MEMBER_SET: (base, keyPtr, keyLen, val)->() */
void buildMemberSet(WBuf *b) {
  opLocalGet(b, 0); opLoadI32(b, 0); opI32Const(b, TAG_OBJ); opI32Eq(b);
  opIf(b, 0x40);
  opLocalGet(b, 0); opLoadI64(b, 8); opI32WrapI64(b);
  opLocalGet(b, 1); opLocalGet(b, 2); opLocalGet(b, 3);
  opCall(b, H_OBJ_SET);
  opEnd(b);
}

/* H_RENDER: (dst, vptr, printMode)->() */
void buildRender(WBuf *b, RtLayout *rt) {
  uint32_t tag = 3, ptrObj = 4, acc = 5, tmp = 6, next = 7, i = 8,
           len = 9, items = 10, elem = 11, node = 12, first = 13,
           pair = 14, valstr = 15;
  opLocalGet(b, 1); opLoadI32(b, 0); opLocalSet(b, tag);

  /* string */
  opLocalGet(b, tag); opI32Const(b, TAG_STR); opI32Eq(b);
  opIf(b, 0x40);
  opLocalGet(b, 0); opLocalGet(b, 1); opCall(b, H_COPY);
  opReturn(b);
  opEnd(b);

  /* null */
  opLocalGet(b, tag); opI32Eqz(b);
  opIf(b, 0x40);
  opLocalGet(b, 2);
  opIf(b, 0x40);
  opLocalGet(b, 0); opI32Const(b, (int32_t)rt->addrUndef); opI32Const(b, 9);
  opCall(b, H_SETSTR);
  opElse(b);
  opLocalGet(b, 0); opI32Const(b, (int32_t)rt->addrNull); opI32Const(b, 4);
  opCall(b, H_SETSTR);
  opEnd(b);
  opReturn(b);
  opEnd(b);

  /* number / decimal / boolean */
  opLocalGet(b, tag); opI32Const(b, TAG_NUM); opI32Eq(b);
  opLocalGet(b, tag); opI32Const(b, TAG_DEC); opI32Eq(b);
  opI32Or(b);
  opLocalGet(b, tag); opI32Const(b, TAG_BOOL); opI32Eq(b);
  opI32Or(b);
  opIf(b, 0x40);
  opI32Const(b, 8); opCall(b, H_ALLOC); opLocalSet(b, pair);
  opLocalGet(b, 1); opLocalGet(b, pair); opCall(b, H_TEXT);
  opLocalGet(b, 0); opI32Const(b, TAG_STR); opStoreI32(b, 0);
  opLocalGet(b, 0); opLocalGet(b, pair); opLoadI32(b, 4); opStoreI32(b, 4);
  opLocalGet(b, 0);
  opLocalGet(b, pair); opLoadI32(b, 0); opI64ExtendI32U(b);
  opStoreI64(b, 8);
  opReturn(b);
  opEnd(b);

  /* array */
  opLocalGet(b, tag); opI32Const(b, TAG_ARR); opI32Eq(b);
  opIf(b, 0x40);
  opLocalGet(b, 1); opLoadI64(b, 8); opI32WrapI64(b); opLocalSet(b, ptrObj);
  opI32Const(b, 16); opCall(b, H_ALLOC); opLocalSet(b, acc);
  opI32Const(b, 16); opCall(b, H_ALLOC); opLocalSet(b, tmp);
  opLocalGet(b, acc); opI32Const(b, (int32_t)rt->addrLBracket); opI32Const(b, 1);
  opCall(b, H_SETSTR);
  opLocalGet(b, ptrObj); opLoadI32(b, 0); opLocalSet(b, len);
  opLocalGet(b, ptrObj); opLoadI32(b, 8); opLocalSet(b, items);
  opI32Const(b, 0); opLocalSet(b, i);
  opBlock(b, 0x40);
  opLoop(b, 0x40);
  opLocalGet(b, i); opLocalGet(b, len); opI32GeU(b); opBrIf(b, 1);
  opLocalGet(b, i); opI32Const(b, 0); opI32GtS(b);
  opIf(b, 0x40);
  opLocalGet(b, tmp); opI32Const(b, (int32_t)rt->addrCommaSpace); opI32Const(b, 2);
  opCall(b, H_SETSTR);
  opI32Const(b, 16); opCall(b, H_ALLOC); opLocalSet(b, next);
  opLocalGet(b, next); opLocalGet(b, acc); opLocalGet(b, tmp); opCall(b, H_ADD);
  opLocalGet(b, next); opLocalSet(b, acc);
  opEnd(b);
  opLocalGet(b, items); opLocalGet(b, i); opI32Const(b, 16); opI32Mul(b);
  opI32Add(b); opLocalSet(b, elem);
  opI32Const(b, 16); opCall(b, H_ALLOC); opLocalSet(b, valstr);
  opLocalGet(b, valstr); opLocalGet(b, elem); opLocalGet(b, 2);
  opCall(b, H_RENDER);
  opI32Const(b, 16); opCall(b, H_ALLOC); opLocalSet(b, next);
  opLocalGet(b, next); opLocalGet(b, acc); opLocalGet(b, valstr); opCall(b, H_ADD);
  opLocalGet(b, next); opLocalSet(b, acc);
  opLocalGet(b, i); opI32Const(b, 1); opI32Add(b); opLocalSet(b, i);
  opBr(b, 0);
  opEnd(b);
  opEnd(b);
  opLocalGet(b, tmp); opI32Const(b, (int32_t)rt->addrRBracket); opI32Const(b, 1);
  opCall(b, H_SETSTR);
  opI32Const(b, 16); opCall(b, H_ALLOC); opLocalSet(b, next);
  opLocalGet(b, next); opLocalGet(b, acc); opLocalGet(b, tmp); opCall(b, H_ADD);
  opLocalGet(b, next); opLocalSet(b, acc);
  opLocalGet(b, 0); opLocalGet(b, acc); opCall(b, H_COPY);
  opReturn(b);
  opEnd(b);

  /* object */
  opLocalGet(b, tag); opI32Const(b, TAG_OBJ); opI32Eq(b);
  opIf(b, 0x40);
  opLocalGet(b, 1); opLoadI64(b, 8); opI32WrapI64(b); opLocalSet(b, ptrObj);
  opI32Const(b, 16); opCall(b, H_ALLOC); opLocalSet(b, acc);
  opI32Const(b, 16); opCall(b, H_ALLOC); opLocalSet(b, tmp);
  opLocalGet(b, acc); opI32Const(b, (int32_t)rt->addrLBrace); opI32Const(b, 1);
  opCall(b, H_SETSTR);
  opLocalGet(b, ptrObj); opLoadI32(b, 0); opLocalSet(b, node);
  opI32Const(b, 1); opLocalSet(b, first);
  opBlock(b, 0x40);
  opLoop(b, 0x40);
  opLocalGet(b, node); opI32Eqz(b); opBrIf(b, 1);
  opLocalGet(b, first); opI32Eqz(b);
  opIf(b, 0x40);
  opLocalGet(b, tmp); opI32Const(b, (int32_t)rt->addrCommaSpace); opI32Const(b, 2);
  opCall(b, H_SETSTR);
  opI32Const(b, 16); opCall(b, H_ALLOC); opLocalSet(b, next);
  opLocalGet(b, next); opLocalGet(b, acc); opLocalGet(b, tmp); opCall(b, H_ADD);
  opLocalGet(b, next); opLocalSet(b, acc);
  opEnd(b);
  opI32Const(b, 0); opLocalSet(b, first);
  opLocalGet(b, tmp);
  opLocalGet(b, node); opLoadI32(b, 4);
  opLocalGet(b, node); opLoadI32(b, 8);
  opCall(b, H_SETSTR);
  opI32Const(b, 16); opCall(b, H_ALLOC); opLocalSet(b, next);
  opLocalGet(b, next); opLocalGet(b, acc); opLocalGet(b, tmp); opCall(b, H_ADD);
  opLocalGet(b, next); opLocalSet(b, acc);
  opLocalGet(b, tmp); opI32Const(b, (int32_t)rt->addrColonSpace); opI32Const(b, 2);
  opCall(b, H_SETSTR);
  opI32Const(b, 16); opCall(b, H_ALLOC); opLocalSet(b, next);
  opLocalGet(b, next); opLocalGet(b, acc); opLocalGet(b, tmp); opCall(b, H_ADD);
  opLocalGet(b, next); opLocalSet(b, acc);
  opI32Const(b, 16); opCall(b, H_ALLOC); opLocalSet(b, valstr);
  opLocalGet(b, valstr);
  opLocalGet(b, node); opI32Const(b, 16); opI32Add(b);
  opLocalGet(b, 2);
  opCall(b, H_RENDER);
  opI32Const(b, 16); opCall(b, H_ALLOC); opLocalSet(b, next);
  opLocalGet(b, next); opLocalGet(b, acc); opLocalGet(b, valstr); opCall(b, H_ADD);
  opLocalGet(b, next); opLocalSet(b, acc);
  opLocalGet(b, node); opLoadI32(b, 0); opLocalSet(b, node);
  opBr(b, 0);
  opEnd(b);
  opEnd(b);
  opLocalGet(b, tmp); opI32Const(b, (int32_t)rt->addrRBrace); opI32Const(b, 1);
  opCall(b, H_SETSTR);
  opI32Const(b, 16); opCall(b, H_ALLOC); opLocalSet(b, next);
  opLocalGet(b, next); opLocalGet(b, acc); opLocalGet(b, tmp); opCall(b, H_ADD);
  opLocalGet(b, next); opLocalSet(b, acc);
  opLocalGet(b, 0); opLocalGet(b, acc); opCall(b, H_COPY);
  opReturn(b);
  opEnd(b);

  /* fallback */
  opLocalGet(b, 0); opI32Const(b, (int32_t)rt->addrUndef); opI32Const(b, 9);
  opCall(b, H_SETSTR);
}
