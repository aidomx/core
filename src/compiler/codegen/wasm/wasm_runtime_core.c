/* wasm_runtime_core.c — helper runtime inti: nilai, aritmetika, print, alloc. */
#include "wasm_backend_internal.h"

/* Helper H_TRUTHY: (v i32) -> i32 */
void buildTruthy(WBuf *b) {
  uint32_t tag = 1;
  opLocalGet(b, 0);
  opLoadI32(b, 0);
  opLocalTee(b, tag);
  opI32Eqz(b);
  opIf(b, 0x7f);
  opI32Const(b, 0);
  opElse(b);
  opLocalGet(b, tag);
  opI32Const(b, TAG_STR);
  opI32Eq(b);
  opIf(b, 0x7f);
  opLocalGet(b, 0);
  opLoadI32(b, 4);
  opI32Const(b, 0);
  opI32Ne(b);
  opElse(b);
  opLocalGet(b, tag);
  opI32Const(b, TAG_DEC);
  opI32Eq(b);
  opIf(b, 0x7f);
  opLocalGet(b, 0);
  opLoadI64(b, 8);
  opF64ReinterpretI64(b);
  opF64Const(b, 0.0);
  opF64Ne(b);
  opElse(b);
  opLocalGet(b, 0);
  opLoadI64(b, 8);
  opI64Const(b, 0);
  opI64Ne(b);
  opEnd(b);
  opEnd(b);
  opEnd(b);
}

/* Helper H_EQ: (a,b)->i32; struktural untuk array/object. */
void buildEq(WBuf *b) {
  uint32_t tag = 2, i = 3, la = 4, pa = 5, pb = 6, pA = 7, pB = 8,
           lenA = 9, itemsA = 10, itemsB = 11, node = 12, nodeB = 13,
           nA = 14, nB = 15, oA = 16, oB = 17;
  opLocalGet(b, 0); opLoadI32(b, 0); opLocalSet(b, tag);
  opLocalGet(b, 1); opLoadI32(b, 0); opLocalGet(b, tag); opI32Ne(b);
  opIf(b, 0x40); opI32Const(b, 0); opReturn(b); opEnd(b);
  opLocalGet(b, tag); opI32Eqz(b);
  opIf(b, 0x40); opI32Const(b, 1); opReturn(b); opEnd(b);

  /* string */
  opLocalGet(b, tag); opI32Const(b, TAG_STR); opI32Eq(b);
  opIf(b, 0x40);
  opLocalGet(b, 0); opLoadI32(b, 4); opLocalSet(b, la);
  opLocalGet(b, 1); opLoadI32(b, 4); opLocalGet(b, la); opI32Ne(b);
  opIf(b, 0x40); opI32Const(b, 0); opReturn(b); opEnd(b);
  opLocalGet(b, 0); opLoadI64(b, 8); opI32WrapI64(b); opLocalSet(b, pa);
  opLocalGet(b, 1); opLoadI64(b, 8); opI32WrapI64(b); opLocalSet(b, pb);
  opLocalGet(b, pa); opLocalGet(b, pb); opLocalGet(b, la); opCall(b, H_MEMEQ);
  opReturn(b);
  opEnd(b);

  /* decimal: bandingkan nilai f64 (bukan bit, -0.0 == 0.0) */
  opLocalGet(b, tag); opI32Const(b, TAG_DEC); opI32Eq(b);
  opIf(b, 0x40);
  opLocalGet(b, 0); opLoadI64(b, 8); opF64ReinterpretI64(b);
  opLocalGet(b, 1); opLoadI64(b, 8); opF64ReinterpretI64(b);
  opF64Eq(b); opReturn(b);
  opEnd(b);

  /* array */
  opLocalGet(b, tag); opI32Const(b, TAG_ARR); opI32Eq(b);
  opIf(b, 0x40);
  opLocalGet(b, 0); opLoadI64(b, 8); opI32WrapI64(b); opLocalSet(b, pA);
  opLocalGet(b, 1); opLoadI64(b, 8); opI32WrapI64(b); opLocalSet(b, pB);
  opLocalGet(b, pA); opLoadI32(b, 0); opLocalSet(b, lenA);
  opLocalGet(b, pA); opLoadI32(b, 0);
  opLocalGet(b, pB); opLoadI32(b, 0); opI32Ne(b);
  opIf(b, 0x40); opI32Const(b, 0); opReturn(b); opEnd(b);
  opLocalGet(b, pA); opLoadI32(b, 8); opLocalSet(b, itemsA);
  opLocalGet(b, pB); opLoadI32(b, 8); opLocalSet(b, itemsB);
  opI32Const(b, 0); opLocalSet(b, i);
  opBlock(b, 0x40);
  opLoop(b, 0x40);
  opLocalGet(b, i); opLocalGet(b, lenA); opI32GeU(b); opBrIf(b, 1);
  opLocalGet(b, itemsA); opLocalGet(b, i); opI32Const(b, 16); opI32Mul(b); opI32Add(b);
  opLocalGet(b, itemsB); opLocalGet(b, i); opI32Const(b, 16); opI32Mul(b); opI32Add(b);
  opCall(b, H_EQ); opI32Eqz(b);
  opIf(b, 0x40); opI32Const(b, 0); opReturn(b); opEnd(b);
  opLocalGet(b, i); opI32Const(b, 1); opI32Add(b); opLocalSet(b, i);
  opBr(b, 0);
  opEnd(b);
  opEnd(b);
  opI32Const(b, 1); opReturn(b);
  opEnd(b);

  /* object */
  opLocalGet(b, tag); opI32Const(b, TAG_OBJ); opI32Eq(b);
  opIf(b, 0x40);
  opLocalGet(b, 0); opLoadI64(b, 8); opI32WrapI64(b); opLocalSet(b, oA);
  opLocalGet(b, 1); opLoadI64(b, 8); opI32WrapI64(b); opLocalSet(b, oB);
  /* hitung entri A */
  opI32Const(b, 0); opLocalSet(b, nA);
  opLocalGet(b, oA); opLoadI32(b, 0); opLocalSet(b, node);
  opBlock(b, 0x40);
  opLoop(b, 0x40);
  opLocalGet(b, node); opI32Eqz(b); opBrIf(b, 1);
  opLocalGet(b, nA); opI32Const(b, 1); opI32Add(b); opLocalSet(b, nA);
  opLocalGet(b, node); opLoadI32(b, 0); opLocalSet(b, node);
  opBr(b, 0);
  opEnd(b);
  opEnd(b);
  /* hitung entri B */
  opI32Const(b, 0); opLocalSet(b, nB);
  opLocalGet(b, oB); opLoadI32(b, 0); opLocalSet(b, node);
  opBlock(b, 0x40);
  opLoop(b, 0x40);
  opLocalGet(b, node); opI32Eqz(b); opBrIf(b, 1);
  opLocalGet(b, nB); opI32Const(b, 1); opI32Add(b); opLocalSet(b, nB);
  opLocalGet(b, node); opLoadI32(b, 0); opLocalSet(b, node);
  opBr(b, 0);
  opEnd(b);
  opEnd(b);
  opLocalGet(b, nA); opLocalGet(b, nB); opI32Ne(b);
  opIf(b, 0x40); opI32Const(b, 0); opReturn(b); opEnd(b);
  /* cek setiap entri A ada dan sama di B */
  opLocalGet(b, oA); opLoadI32(b, 0); opLocalSet(b, node);
  opBlock(b, 0x40);
  opLoop(b, 0x40);
  opLocalGet(b, node); opI32Eqz(b); opBrIf(b, 1);
  opLocalGet(b, oB);
  opLocalGet(b, node); opLoadI32(b, 4);
  opLocalGet(b, node); opLoadI32(b, 8);
  opCall(b, H_OBJ_FIND); opLocalSet(b, nodeB);
  opLocalGet(b, nodeB); opI32Eqz(b);
  opIf(b, 0x40); opI32Const(b, 0); opReturn(b); opEnd(b);
  opLocalGet(b, node); opI32Const(b, 16); opI32Add(b);
  opLocalGet(b, nodeB); opI32Const(b, 16); opI32Add(b);
  opCall(b, H_EQ); opI32Eqz(b);
  opIf(b, 0x40); opI32Const(b, 0); opReturn(b); opEnd(b);
  opLocalGet(b, node); opLoadI32(b, 0); opLocalSet(b, node);
  opBr(b, 0);
  opEnd(b);
  opEnd(b);
  opI32Const(b, 1); opReturn(b);
  opEnd(b);

  /* number/boolean/lain: payload */
  opLocalGet(b, 0); opLoadI64(b, 8);
  opLocalGet(b, 1); opLoadI64(b, 8);
  opI64Eq(b);
}

/* Push f64 dari sel pointer di local ptrLocal; NUM -> convert i64, DEC -> reinterpret. */
void emitCellToF64(WBuf *b, uint32_t ptrLocal) {
  opLocalGet(b, ptrLocal); opLoadI32(b, 0);
  opI32Const(b, TAG_NUM); opI32Eq(b);
  opIf(b, 0x7c);
  opLocalGet(b, ptrLocal); opLoadI64(b, 8); opF64ConvertI64S(b);
  opElse(b);
  opLocalGet(b, ptrLocal); opLoadI64(b, 8); opF64ReinterpretI64(b);
  opEnd(b);
}

/* Helper H_CMP: (a,b,op)->i32; op 0=< 1<= 2> 3>=; numeric NUM/DEC f64 */
void buildCmp(WBuf *b) {
  opLocalGet(b, 0); opLoadI32(b, 0); opI32Const(b, TAG_NUM); opI32Eq(b);
  opLocalGet(b, 0); opLoadI32(b, 0); opI32Const(b, TAG_DEC); opI32Eq(b);
  opI32Or(b); opI32Eqz(b);
  opIf(b, 0x40); opI32Const(b, 0); opReturn(b); opEnd(b);
  opLocalGet(b, 1); opLoadI32(b, 0); opI32Const(b, TAG_NUM); opI32Eq(b);
  opLocalGet(b, 1); opLoadI32(b, 0); opI32Const(b, TAG_DEC); opI32Eq(b);
  opI32Or(b); opI32Eqz(b);
  opIf(b, 0x40); opI32Const(b, 0); opReturn(b); opEnd(b);
  opLocalGet(b, 2); opI32Eqz(b);
  opIf(b, 0x40);
  emitCellToF64(b, 0);
  emitCellToF64(b, 1);
  opF64Lt(b); opReturn(b);
  opEnd(b);
  opLocalGet(b, 2); opI32Const(b, 1); opI32Eq(b);
  opIf(b, 0x40);
  emitCellToF64(b, 0);
  emitCellToF64(b, 1);
  opF64Le(b); opReturn(b);
  opEnd(b);
  opLocalGet(b, 2); opI32Const(b, 2); opI32Eq(b);
  opIf(b, 0x40);
  emitCellToF64(b, 0);
  emitCellToF64(b, 1);
  opF64Gt(b); opReturn(b);
  opEnd(b);
  emitCellToF64(b, 0);
  emitCellToF64(b, 1);
  opF64Ge(b);
}

/* Helper H_ALLOC: (size)->i32 */
void buildAlloc(WBuf *b) {
  uint32_t p = 1, need = 2;
  opLocalGet(b, 0); opI32Const(b, 7); opI32Add(b);
  opI32Const(b, -8); opI32And(b); opLocalSet(b, 0);
  opGlobalGet(b, 1); opLocalSet(b, p);
  opLocalGet(b, p); opLocalGet(b, 0); opI32Add(b);
  opMemorySize(b); opI32Const(b, 16); opI32Shl(b);
  opI32GtU(b);
  opIf(b, 0x40);
  opLocalGet(b, p); opLocalGet(b, 0); opI32Add(b);
  opMemorySize(b); opI32Const(b, 16); opI32Shl(b);
  opI32Sub(b);
  opI32Const(b, 65535); opI32Add(b);
  opI32Const(b, 16); opI32ShrU(b);
  opLocalTee(b, need);
  opMemoryGrow(b);
  opI32Const(b, -1); opI32Eq(b);
  opIf(b, 0x40); opUnreachable(b); opEnd(b);
  opEnd(b);
  opLocalGet(b, p); opLocalGet(b, 0); opI32Add(b); opGlobalSet(b, 1);
  opLocalGet(b, p);
}

/* Helper H_TEXT: (v, outPairPtr)->(); outPair berisi {ptr i32, len i32} */
void buildText(WBuf *b, RtLayout *rt) {
  /* params 0,1; i32 locals: tag=2, buf=3, pos=4, neg=5, dst=6; i64: n=7, u=8 */
  uint32_t tag = 2, buf = 3, pos = 4, neg = 5, dst = 6, n = 7, u = 8;
  opLocalGet(b, 0); opLoadI32(b, 0); opLocalTee(b, tag);
  opI32Const(b, TAG_STR); opI32Eq(b);
  opIf(b, 0x40);
  opLocalGet(b, 1);
  opLocalGet(b, 0); opLoadI64(b, 8); opI32WrapI64(b);
  opStoreI32(b, 0);
  opLocalGet(b, 1);
  opLocalGet(b, 0); opLoadI32(b, 4);
  opStoreI32(b, 4);
  opReturn(b);
  opEnd(b);

  opLocalGet(b, tag); opI32Const(b, TAG_NUM); opI32Eq(b);
  opIf(b, 0x40);
  opLocalGet(b, 0); opLoadI64(b, 8); opLocalSet(b, n);
  opI32Const(b, 32); opCall(b, H_ALLOC); opLocalSet(b, buf);
  opI32Const(b, 32); opLocalSet(b, pos);
  opLocalGet(b, n); opI64Const(b, 0); opI64LtS(b);
  opIf(b, 0x40);
  opI32Const(b, 1); opLocalSet(b, neg);
  opI64Const(b, 0); opLocalGet(b, n); opI64Sub(b); opLocalSet(b, u);
  opElse(b);
  opLocalGet(b, n); opLocalSet(b, u);
  opEnd(b);
  opLoop(b, 0x40);
  opLocalGet(b, pos); opI32Const(b, 1); opI32Sub(b); opLocalSet(b, pos);
  opLocalGet(b, buf); opLocalGet(b, pos); opI32Add(b);
  opLocalGet(b, u); opI64Const(b, 10); opI64RemU(b);
  opI32WrapI64(b); opI32Const(b, 48); opI32Add(b);
  opStore8(b, 0);
  opLocalGet(b, u); opI64Const(b, 10); opI64DivU(b);
  opLocalTee(b, u); opI64Const(b, 0); opI64Ne(b);
  opBrIf(b, 0);
  opEnd(b);
  opLocalGet(b, neg);
  opIf(b, 0x40);
  opLocalGet(b, pos); opI32Const(b, 1); opI32Sub(b); opLocalSet(b, pos);
  opLocalGet(b, buf); opLocalGet(b, pos); opI32Add(b);
  opI32Const(b, 45); opStore8(b, 0);
  opEnd(b);
  opLocalGet(b, 1);
  opLocalGet(b, buf); opLocalGet(b, pos); opI32Add(b);
  opStoreI32(b, 0);
  opLocalGet(b, 1);
  opI32Const(b, 32); opLocalGet(b, pos); opI32Sub(b);
  opStoreI32(b, 4);
  opReturn(b);
  opEnd(b);

  /* decimal: %g 6 significant digits */
  opLocalGet(b, tag); opI32Const(b, TAG_DEC); opI32Eq(b);
  opIf(b, 0x40);
  opLocalGet(b, 0); opLocalGet(b, 1); opCall(b, H_DECTEXT);
  opReturn(b);
  opEnd(b);

  opLocalGet(b, tag); opI32Const(b, TAG_BOOL); opI32Eq(b);
  opIf(b, 0x40);
  opLocalGet(b, 1);
  opLocalGet(b, 0); opLoadI64(b, 8); opI64Const(b, 0); opI64Ne(b);
  opIf(b, 0x7f);
  opI32Const(b, (int32_t)rt->addrTrue);
  opElse(b);
  opI32Const(b, (int32_t)rt->addrFalse);
  opEnd(b);
  opStoreI32(b, 0);
  opLocalGet(b, 1);
  opLocalGet(b, 0); opLoadI64(b, 8); opI64Const(b, 0); opI64Ne(b);
  opIf(b, 0x7f);
  opI32Const(b, 4);
  opElse(b);
  opI32Const(b, 5);
  opEnd(b);
  opStoreI32(b, 4);
  opReturn(b);
  opEnd(b);

  /* array/object: render teks (mode teks, null -> null) */
  opLocalGet(b, tag); opI32Const(b, TAG_ARR); opI32Eq(b);
  opLocalGet(b, tag); opI32Const(b, TAG_OBJ); opI32Eq(b);
  op(b, 0x72); /* i32.or */
  opIf(b, 0x40);
  opI32Const(b, 16); opCall(b, H_ALLOC); opLocalSet(b, dst);
  opLocalGet(b, dst); opLocalGet(b, 0); opI32Const(b, 0); opCall(b, H_RENDER);
  opLocalGet(b, 1);
  opLocalGet(b, dst); opLoadI64(b, 8); opI32WrapI64(b);
  opStoreI32(b, 0);
  opLocalGet(b, 1);
  opLocalGet(b, dst); opLoadI32(b, 4);
  opStoreI32(b, 4);
  opReturn(b);
  opEnd(b);

  opLocalGet(b, tag); opI32Eqz(b);
  opIf(b, 0x40);
  opLocalGet(b, 1); opI32Const(b, (int32_t)rt->addrNull); opStoreI32(b, 0);
  opLocalGet(b, 1); opI32Const(b, 4); opStoreI32(b, 4);
  opReturn(b);
  opEnd(b);

  opLocalGet(b, 1);
  opI32Const(b, (int32_t)rt->addrUndef);
  opStoreI32(b, 0);
  opLocalGet(b, 1);
  opI32Const(b, 9);
  opStoreI32(b, 4);
}

/* Push i32 (1/0) apakah sel di local numerik (number/decimal). */
void emitIsNumericLocal(WBuf *b, uint32_t local) {
  opLocalGet(b, local); opLoadI32(b, 0); opI32Const(b, TAG_NUM); opI32Eq(b);
  opLocalGet(b, local); opLoadI32(b, 0); opI32Const(b, TAG_DEC); opI32Eq(b);
  opI32Or(b);
}

/* Helper H_ADD: (dst,a,b)->() termasuk numeric f64 + concat string. */
void buildAdd(WBuf *b) {
  uint32_t tmp = 3, ap = 4, al = 5, bp = 6, bl = 7, p = 8, total = 9, i = 10;
  emitIsNumericLocal(b, 1); emitIsNumericLocal(b, 2); opI32And(b);
  opIf(b, 0x40);
  opLocalGet(b, 0);
  emitCellToF64(b, 1);
  emitCellToF64(b, 2);
  opF64Add(b);
  opI64ReinterpretF64(b);
  opStoreI64(b, 8);
  opLocalGet(b, 0); opLocalGet(b, 1); opLocalGet(b, 2);
  opCall(b, H_NUMRES);
  opReturn(b);
  opEnd(b);

  opI32Const(b, 16); opCall(b, H_ALLOC); opLocalSet(b, tmp);
  opLocalGet(b, 1); opLocalGet(b, tmp); opCall(b, H_TEXT);
  opLocalGet(b, 2); opLocalGet(b, tmp); opI32Const(b, 8); opI32Add(b);
  opCall(b, H_TEXT);
  opLocalGet(b, tmp); opLoadI32(b, 0); opLocalSet(b, ap);
  opLocalGet(b, tmp); opLoadI32(b, 4); opLocalSet(b, al);
  opLocalGet(b, tmp); opLoadI32(b, 8); opLocalSet(b, bp);
  opLocalGet(b, tmp); opLoadI32(b, 12); opLocalSet(b, bl);
  opLocalGet(b, al); opLocalGet(b, bl); opI32Add(b); opLocalSet(b, total);
  opLocalGet(b, total); opCall(b, H_ALLOC); opLocalSet(b, p);
  /* copy a */
  opI32Const(b, 0); opLocalSet(b, i);
  opBlock(b, 0x40);
  opLoop(b, 0x40);
  opLocalGet(b, i); opLocalGet(b, al); opI32GeU(b); opBrIf(b, 1);
  opLocalGet(b, p); opLocalGet(b, i); opI32Add(b);
  opLocalGet(b, ap); opLocalGet(b, i); opI32Add(b); opLoad8U(b, 0);
  opStore8(b, 0);
  opLocalGet(b, i); opI32Const(b, 1); opI32Add(b); opLocalSet(b, i);
  opBr(b, 0);
  opEnd(b);
  opEnd(b);
  /* copy b */
  opI32Const(b, 0); opLocalSet(b, i);
  opBlock(b, 0x40);
  opLoop(b, 0x40);
  opLocalGet(b, i); opLocalGet(b, bl); opI32GeU(b); opBrIf(b, 1);
  opLocalGet(b, p); opLocalGet(b, al); opI32Add(b); opLocalGet(b, i); opI32Add(b);
  opLocalGet(b, bp); opLocalGet(b, i); opI32Add(b); opLoad8U(b, 0);
  opStore8(b, 0);
  opLocalGet(b, i); opI32Const(b, 1); opI32Add(b); opLocalSet(b, i);
  opBr(b, 0);
  opEnd(b);
  opEnd(b);
  opLocalGet(b, 0); opI32Const(b, TAG_STR); opStoreI32(b, 0);
  opLocalGet(b, 0); opLocalGet(b, total); opStoreI32(b, 4);
  opLocalGet(b, 0); opLocalGet(b, p); opI64ExtendI32U(b); opStoreI64(b, 8);
}

/* Helper H_WRITE: (ptr,len)->() ke fd global 5 (stdout/stderr) */
void buildWrite(WBuf *b) {
  opI32Const(b, SCRATCH_IOVEC);
  opLocalGet(b, 0);
  opStoreI32(b, 0);
  opI32Const(b, SCRATCH_IOVEC);
  opLocalGet(b, 1);
  opStoreI32(b, 4);
  opGlobalGet(b, 5);             /* fd target: 1 stdout / 2 stderr */
  opI32Const(b, SCRATCH_IOVEC);
  opI32Const(b, 1);
  opI32Const(b, SCRATCH_NWRITTEN);
  opCall(b, IMP_FD_WRITE);
  opDrop(b);
}

/* Helper H_DIE: (ptr,len)->() tulis ke stderr lalu proc_exit(1) */
void buildDie(WBuf *b) {
  opI32Const(b, SCRATCH_IOVEC); opLocalGet(b, 0); opStoreI32(b, 0);
  opI32Const(b, SCRATCH_IOVEC); opLocalGet(b, 1); opStoreI32(b, 4);
  opI32Const(b, 2); /* stderr */
  opI32Const(b, SCRATCH_IOVEC);
  opI32Const(b, 1);
  opI32Const(b, SCRATCH_NWRITTEN);
  opCall(b, IMP_FD_WRITE);
  opDrop(b);
  opI32Const(b, 1);
  opCall(b, IMP_PROC_EXIT);
}

/* Helper H_PUTVAL: (vptr)->() dengan mode print (null -> undefined). */
void buildPutVal(WBuf *b, RtLayout *rt) {
  (void)rt;
  uint32_t dst = 1;
  opI32Const(b, 16); opCall(b, H_ALLOC); opLocalSet(b, dst);
  opLocalGet(b, dst); opLocalGet(b, 0); opI32Const(b, 1);
  opCall(b, H_RENDER);
  opLocalGet(b, dst); opLoadI64(b, 8); opI32WrapI64(b);
  opLocalGet(b, dst); opLoadI32(b, 4);
  opCall(b, H_WRITE);
}

void emitPrintConstChar(WBuf *b, int32_t c) {
  opI32Const(b, SCRATCH_DISCARD);
  opI32Const(b, c);
  opStore8(b, 0);
  opI32Const(b, SCRATCH_DISCARD);
  opI32Const(b, 1);
  opCall(b, H_WRITE);
}

void emitPrintCharLocal(WBuf *b, uint32_t chLocal) {
  opI32Const(b, SCRATCH_DISCARD);
  opLocalGet(b, chLocal);
  opStore8(b, 0);
  opI32Const(b, SCRATCH_DISCARD);
  opI32Const(b, 1);
  opCall(b, H_WRITE);
}

void emitIsSpecChar(WBuf *b, uint32_t specLocal) {
  static const char specs[] = "sd iuxXofFeEgGc%";
  bool first = true;
  for (const char *p = specs; *p; p++) {
    if (*p == ' ') continue;
    opLocalGet(b, specLocal);
    opI32Const(b, *p);
    opI32Eq(b);
    if (!first) opI32Or(b);
    first = false;
  }
}

/* Helper H_PRINT: (argc,argsArr,newline)->(); multi-arg polos + format
 * string printf-style (%s/%d/%i/%u/%x/%X/%o/%f/%F/%e/%E/%g/%G/%c/%%). */
void buildPrintFn(WBuf *b, RtLayout *rt) {
  /* params 0..2; i32 locals 3..17 */
  uint32_t p = 3, q = 4, argi = 5, ptr = 6, len = 7, end = 8, ch = 9,
           flags = 10, width = 11, prec = 12, spec = 13, dst = 14, argp = 15,
           tmp = 16;

  /* format mode bila argc > 1 dan arg pertama string */
  opLocalGet(b, 0); opI32Const(b, 1); opI32GtS(b);
  opLocalGet(b, 1); opLoadI32(b, 0); opLoadI32(b, 0);
  opI32Const(b, TAG_STR); opI32Eq(b);
  opI32And(b);
  opIf(b, 0x40);
  opLocalGet(b, 1); opLoadI32(b, 0); opLocalSet(b, ptr);
  opLocalGet(b, ptr); opLoadI64(b, 8); opI32WrapI64(b); opLocalSet(b, ptr);
  opLocalGet(b, 1); opLoadI32(b, 0); opLoadI32(b, 4); opLocalSet(b, len);
  opLocalGet(b, ptr); opLocalGet(b, len); opI32Add(b); opLocalSet(b, end);
  opI32Const(b, 1); opLocalSet(b, argi);
  opLocalGet(b, ptr); opLocalSet(b, p);

  opBlock(b, 0x40); opLoop(b, 0x40);
  opLocalGet(b, p); opLocalGet(b, end); opI32GeU(b); opBrIf(b, 1);
  opLocalGet(b, p); opLoad8U(b, 0); opLocalSet(b, ch);
  opLocalGet(b, ch); opI32Const(b, '%'); opI32Eq(b);
  opIf(b, 0x40);
  opI32Const(b, 0); opLocalSet(b, tmp);
  opLocalGet(b, p); opI32Const(b, 1); opI32Add(b); opLocalSet(b, q);

  opLocalGet(b, q); opLocalGet(b, end); opI32LtU(b);
  opIf(b, 0x40);
  /* flags */
  opI32Const(b, 0); opLocalSet(b, flags);
  opBlock(b, 0x40); opLoop(b, 0x40);
  opLocalGet(b, q); opLocalGet(b, end); opI32GeU(b); opBrIf(b, 1);
  opLocalGet(b, q); opLoad8U(b, 0); opLocalSet(b, ch);
  opI32Const(b, 0); opLocalSet(b, dst);
  opLocalGet(b, ch); opI32Const(b, '-'); opI32Eq(b);
  opIf(b, 0x40);
  opLocalGet(b, flags); opI32Const(b, 1); opI32Or(b); opLocalSet(b, flags);
  opI32Const(b, 1); opLocalSet(b, dst);
  opEnd(b);
  opLocalGet(b, ch); opI32Const(b, '+'); opI32Eq(b);
  opIf(b, 0x40);
  opLocalGet(b, flags); opI32Const(b, 2); opI32Or(b); opLocalSet(b, flags);
  opI32Const(b, 1); opLocalSet(b, dst);
  opEnd(b);
  opLocalGet(b, ch); opI32Const(b, '0'); opI32Eq(b);
  opIf(b, 0x40);
  opLocalGet(b, flags); opI32Const(b, 4); opI32Or(b); opLocalSet(b, flags);
  opI32Const(b, 1); opLocalSet(b, dst);
  opEnd(b);
  opLocalGet(b, ch); opI32Const(b, ' '); opI32Eq(b);
  opIf(b, 0x40);
  opLocalGet(b, flags); opI32Const(b, 8); opI32Or(b); opLocalSet(b, flags);
  opI32Const(b, 1); opLocalSet(b, dst);
  opEnd(b);
  opLocalGet(b, ch); opI32Const(b, '#'); opI32Eq(b);
  opIf(b, 0x40);
  opLocalGet(b, flags); opI32Const(b, 16); opI32Or(b); opLocalSet(b, flags);
  opI32Const(b, 1); opLocalSet(b, dst);
  opEnd(b);
  opLocalGet(b, dst); opI32Eqz(b); opBrIf(b, 1);
  opLocalGet(b, q); opI32Const(b, 1); opI32Add(b); opLocalSet(b, q);
  opBr(b, 0);
  opEnd(b); opEnd(b);
  /* width */
  opI32Const(b, 0); opLocalSet(b, width);
  opBlock(b, 0x40); opLoop(b, 0x40);
  opLocalGet(b, q); opLocalGet(b, end); opI32GeU(b); opBrIf(b, 1);
  opLocalGet(b, q); opLoad8U(b, 0); opLocalSet(b, ch);
  opLocalGet(b, ch); opI32Const(b, '0'); opI32LtS(b);
  opLocalGet(b, ch); opI32Const(b, '9'); opI32GtS(b); opI32Or(b);
  opBrIf(b, 1);
  opLocalGet(b, width); opI32Const(b, 10); opI32Mul(b);
  opLocalGet(b, ch); opI32Const(b, 48); opI32Sub(b); opI32Add(b);
  opLocalSet(b, width);
  opLocalGet(b, q); opI32Const(b, 1); opI32Add(b); opLocalSet(b, q);
  opBr(b, 0);
  opEnd(b); opEnd(b);
  /* precision */
  opI32Const(b, -1); opLocalSet(b, prec);
  opLocalGet(b, q); opLocalGet(b, end); opI32LtU(b);
  opIf(b, 0x40);
  opLocalGet(b, q); opLoad8U(b, 0); opI32Const(b, '.'); opI32Eq(b);
  opIf(b, 0x40);
  opI32Const(b, 0); opLocalSet(b, prec);
  opLocalGet(b, q); opI32Const(b, 1); opI32Add(b); opLocalSet(b, q);
  opBlock(b, 0x40); opLoop(b, 0x40);
  opLocalGet(b, q); opLocalGet(b, end); opI32GeU(b); opBrIf(b, 1);
  opLocalGet(b, q); opLoad8U(b, 0); opLocalSet(b, ch);
  opLocalGet(b, ch); opI32Const(b, '0'); opI32LtS(b);
  opLocalGet(b, ch); opI32Const(b, '9'); opI32GtS(b); opI32Or(b);
  opBrIf(b, 1);
  opLocalGet(b, prec); opI32Const(b, 10); opI32Mul(b);
  opLocalGet(b, ch); opI32Const(b, 48); opI32Sub(b); opI32Add(b);
  opLocalSet(b, prec);
  opLocalGet(b, q); opI32Const(b, 1); opI32Add(b); opLocalSet(b, q);
  opBr(b, 0);
  opEnd(b); opEnd(b);
  opEnd(b);
  opEnd(b);

  /* spec */
  opLocalGet(b, q); opLocalGet(b, end); opI32LtU(b);
  opIf(b, 0x40);
  opLocalGet(b, q); opLoad8U(b, 0); opLocalSet(b, spec);
  opLocalGet(b, spec); opI32Const(b, '%'); opI32Eq(b);
  opIf(b, 0x40);
  emitPrintConstChar(b, '%');
  opLocalGet(b, q); opI32Const(b, 1); opI32Add(b); opLocalSet(b, p);
  opI32Const(b, 1); opLocalSet(b, tmp);
  opElse(b);
  emitIsSpecChar(b, spec);
  opIf(b, 0x40);
  /* ambil arg pointer */
  opLocalGet(b, argi); opLocalGet(b, 0); opI32LtS(b);
  opIf(b, 0x40);
  opLocalGet(b, 1); opLocalGet(b, argi); opI32Const(b, 4); opI32Mul(b);
  opI32Add(b); opLoadI32(b, 0); opLocalSet(b, argp);
  opElse(b);
  opI32Const(b, 16); opCall(b, H_ALLOC); opLocalSet(b, argp);
  opLocalGet(b, argp); opI32Const(b, TAG_NULL); opStoreI32(b, 0);
  opLocalGet(b, argp); opI32Const(b, 0); opStoreI32(b, 4);
  opLocalGet(b, argp); opI64Const(b, 0); opStoreI64(b, 8);
  opEnd(b);
  opI32Const(b, 16); opCall(b, H_ALLOC); opLocalSet(b, dst);
  /* dispatch s/c vs integer vs float */
  opLocalGet(b, spec); opI32Const(b, 's'); opI32Eq(b);
  opLocalGet(b, spec); opI32Const(b, 'c'); opI32Eq(b); opI32Or(b);
  opIf(b, 0x40);
  opLocalGet(b, dst); opLocalGet(b, argp); opLocalGet(b, spec);
  opLocalGet(b, flags); opLocalGet(b, width); opLocalGet(b, prec);
  opCall(b, H_FMTSTR);
  opElse(b);
  opLocalGet(b, spec); opI32Const(b, 'd'); opI32Eq(b);
  opLocalGet(b, spec); opI32Const(b, 'i'); opI32Eq(b); opI32Or(b);
  opLocalGet(b, spec); opI32Const(b, 'u'); opI32Eq(b); opI32Or(b);
  opLocalGet(b, spec); opI32Const(b, 'x'); opI32Eq(b); opI32Or(b);
  opLocalGet(b, spec); opI32Const(b, 'X'); opI32Eq(b); opI32Or(b);
  opLocalGet(b, spec); opI32Const(b, 'o'); opI32Eq(b); opI32Or(b);
  opIf(b, 0x40);
  opLocalGet(b, dst); opLocalGet(b, argp); opLocalGet(b, spec);
  opLocalGet(b, flags); opLocalGet(b, width); opLocalGet(b, prec);
  opCall(b, H_FMTINT);
  opElse(b);
  opLocalGet(b, dst); opLocalGet(b, argp); opLocalGet(b, spec);
  opLocalGet(b, flags); opLocalGet(b, width); opLocalGet(b, prec);
  opCall(b, H_FMTFLT);
  opEnd(b);
  opEnd(b);
  /* tulis hasil format */
  opLocalGet(b, dst); opLoadI64(b, 8); opI32WrapI64(b);
  opLocalGet(b, dst); opLoadI32(b, 4);
  opCall(b, H_WRITE);
  opLocalGet(b, argi); opI32Const(b, 1); opI32Add(b); opLocalSet(b, argi);
  opLocalGet(b, q); opI32Const(b, 1); opI32Add(b); opLocalSet(b, p);
  opI32Const(b, 1); opLocalSet(b, tmp);
  opEnd(b);
  opEnd(b);
  opEnd(b); /* q<end */
  opEnd(b); /* tmp */

  opLocalGet(b, tmp); opI32Eqz(b);
  opIf(b, 0x40);
  emitPrintConstChar(b, '%');
  opLocalGet(b, p); opI32Const(b, 1); opI32Add(b); opLocalSet(b, p);
  opEnd(b);
  opElse(b);
  emitPrintCharLocal(b, ch);
  opLocalGet(b, p); opI32Const(b, 1); opI32Add(b); opLocalSet(b, p);
  opEnd(b);
  opBr(b, 0);
  opEnd(b); opEnd(b);

  /* arg berlebih: spasi + render polos */
  opBlock(b, 0x40); opLoop(b, 0x40);
  opLocalGet(b, argi); opLocalGet(b, 0); opI32GeS(b); opBrIf(b, 1);
  emitPrintConstChar(b, ' ');
  opLocalGet(b, 1); opLocalGet(b, argi); opI32Const(b, 4); opI32Mul(b);
  opI32Add(b); opLoadI32(b, 0); opCall(b, H_PUTVAL);
  opLocalGet(b, argi); opI32Const(b, 1); opI32Add(b); opLocalSet(b, argi);
  opBr(b, 0);
  opEnd(b); opEnd(b);

  opElse(b); /* plain mode */
  opI32Const(b, 0); opLocalSet(b, argi);
  opBlock(b, 0x40); opLoop(b, 0x40);
  opLocalGet(b, argi); opLocalGet(b, 0); opI32GeS(b); opBrIf(b, 1);
  opLocalGet(b, argi); opI32Const(b, 0); opI32GtS(b);
  opIf(b, 0x40);
  opI32Const(b, (int32_t)rt->addrSpace);
  opI32Const(b, 1);
  opCall(b, H_WRITE);
  opEnd(b);
  opLocalGet(b, 1);
  opLocalGet(b, argi); opI32Const(b, 4); opI32Mul(b); opI32Add(b);
  opLoadI32(b, 0);
  opCall(b, H_PUTVAL);
  opLocalGet(b, argi); opI32Const(b, 1); opI32Add(b); opLocalSet(b, argi);
  opBr(b, 0);
  opEnd(b); opEnd(b);
  opEnd(b);

  opLocalGet(b, 2);
  opIf(b, 0x40);
  opI32Const(b, (int32_t)rt->addrNl);
  opI32Const(b, 1);
  opCall(b, H_WRITE);
  opEnd(b);
}


void buildSubMul(WBuf *b, bool isMul) {
  emitIsNumericLocal(b, 1); emitIsNumericLocal(b, 2); opI32And(b);
  opIf(b, 0x40);
  opLocalGet(b, 0);
  emitCellToF64(b, 1);
  emitCellToF64(b, 2);
  if (isMul) opF64Mul(b); else opF64Sub(b);
  opI64ReinterpretF64(b);
  opStoreI64(b, 8);
  opLocalGet(b, 0); opLocalGet(b, 1); opLocalGet(b, 2);
  opCall(b, H_NUMRES);
  opElse(b);
  emitNullCell(b, 0);
  opEnd(b);
}

/* Helper H_DIV/H_MOD: (dst,a,b)->() */
void buildDivMod(WBuf *b, bool isMod) {
  emitIsNumericLocal(b, 1); emitIsNumericLocal(b, 2); opI32And(b);
  opI32Eqz(b);
  opIf(b, 0x40); emitNullCell(b, 0); opReturn(b); opEnd(b);
  emitCellToF64(b, 2);
  opF64Const(b, 0.0); opF64Eq(b);
  opIf(b, 0x40); emitNullCell(b, 0); opReturn(b); opEnd(b);
  opLocalGet(b, 0);
  if (!isMod) {
    emitCellToF64(b, 1);
    emitCellToF64(b, 2);
    opF64Div(b);
  } else {
    emitCellToF64(b, 1);
    emitCellToF64(b, 1);
    emitCellToF64(b, 2);
    opF64Div(b); opF64Trunc(b);
    emitCellToF64(b, 2);
    opF64Mul(b);
    opF64Sub(b);
  }
  opI64ReinterpretF64(b);
  opStoreI64(b, 8);
  opLocalGet(b, 0); opLocalGet(b, 1); opLocalGet(b, 2);
  opCall(b, H_NUMRES);
}

void buildNeg(WBuf *b) {
  opLocalGet(b, 1); opLoadI32(b, 0); opI32Const(b, TAG_NUM); opI32Eq(b);
  opIf(b, 0x40);
  opLocalGet(b, 0); opI32Const(b, TAG_NUM); opStoreI32(b, 0);
  opLocalGet(b, 0); opI32Const(b, 0); opStoreI32(b, 4);
  opLocalGet(b, 0);
  opI64Const(b, 0); opLocalGet(b, 1); opLoadI64(b, 8); opI64Sub(b);
  opStoreI64(b, 8);
  opReturn(b);
  opEnd(b);
  opLocalGet(b, 1); opLoadI32(b, 0); opI32Const(b, TAG_DEC); opI32Eq(b);
  opIf(b, 0x40);
  opLocalGet(b, 0); opI32Const(b, TAG_DEC); opStoreI32(b, 0);
  opLocalGet(b, 0); opI32Const(b, 0); opStoreI32(b, 4);
  opLocalGet(b, 0);
  opLocalGet(b, 1); opLoadI64(b, 8); opF64ReinterpretI64(b);
  opF64Neg(b); opI64ReinterpretF64(b);
  opStoreI64(b, 8);
  opReturn(b);
  opEnd(b);
  /* salin nilai apa adanya (sejajar interpreter: non-number tetap) */
  opLocalGet(b, 0);
  opLocalGet(b, 1); opLoadI64(b, 0);
  opStoreI64(b, 0);
  opLocalGet(b, 0);
  opLocalGet(b, 1); opLoadI64(b, 8);
  opStoreI64(b, 8);
}

void buildNot(WBuf *b) {
  opLocalGet(b, 0); opI32Const(b, TAG_BOOL); opStoreI32(b, 0);
  opLocalGet(b, 0); opI32Const(b, 0); opStoreI32(b, 4);
  opLocalGet(b, 0);
  opLocalGet(b, 1); opCall(b, H_TRUTHY); opI32Eqz(b);
  opI64ExtendI32U(b);
  opStoreI64(b, 8);
}

void buildSetBool(WBuf *b) {
  opLocalGet(b, 0); opI32Const(b, TAG_BOOL); opStoreI32(b, 0);
  opLocalGet(b, 0); opI32Const(b, 0); opStoreI32(b, 4);
  opLocalGet(b, 0);
  opLocalGet(b, 1); opI64ExtendI32U(b);
  opStoreI64(b, 8);
}

void buildCopy(WBuf *b) {
  opLocalGet(b, 0); opLocalGet(b, 1); opLoadI64(b, 0); opStoreI64(b, 0);
  opLocalGet(b, 0); opLocalGet(b, 1); opLoadI64(b, 8); opStoreI64(b, 8);
}

void buildSetStr(WBuf *b) {
  opLocalGet(b, 0); opI32Const(b, TAG_STR); opStoreI32(b, 0);
  opLocalGet(b, 0); opLocalGet(b, 2); opStoreI32(b, 4);
  opLocalGet(b, 0); opLocalGet(b, 1); opI64ExtendI32U(b); opStoreI64(b, 8);
}

/* Helper H_NUMRES: (dst,a,b)->(); dst payload sudah berisi f64 hasil.
 * number+number integral -> TAG_NUM i64; selain itu TAG_DEC.
 * Kondisi dihitung SEBELUM menulis tag/payload dst, karena dst bisa saja
 * alias dengan operand kiri (mis. `a = a + 2`). */
void buildNumRes(WBuf *b) {
  uint32_t cond = 3;
  opLocalGet(b, 1); opLoadI32(b, 0); opI32Const(b, TAG_NUM); opI32Eq(b);
  opLocalGet(b, 2); opLoadI32(b, 0); opI32Const(b, TAG_NUM); opI32Eq(b);
  opI32And(b);
  opLocalGet(b, 0); opLoadI64(b, 8); opF64ReinterpretI64(b); opF64Floor(b);
  opLocalGet(b, 0); opLoadI64(b, 8); opF64ReinterpretI64(b);
  opF64Eq(b);
  opI32And(b);
  opLocalGet(b, 0); opLoadI64(b, 8); opF64ReinterpretI64(b);
  opF64Const(b, -9223372036854775808.0); opF64Ge(b);
  opI32And(b);
  opLocalGet(b, 0); opLoadI64(b, 8); opF64ReinterpretI64(b);
  opF64Const(b, 9223372036854775808.0); opF64Lt(b);
  opI32And(b);
  opLocalSet(b, cond);
  opLocalGet(b, 0); opI32Const(b, TAG_DEC); opStoreI32(b, 0);
  opLocalGet(b, 0); opI32Const(b, 0); opStoreI32(b, 4);
  opLocalGet(b, cond);
  opIf(b, 0x40);
  opLocalGet(b, 0); opI32Const(b, TAG_NUM); opStoreI32(b, 0);
  opLocalGet(b, 0);
  opLocalGet(b, 0); opLoadI64(b, 8); opF64ReinterpretI64(b);
  opI64TruncF64S(b);
  opStoreI64(b, 8);
  opEnd(b);
}

/* Utilitas emit untuk H_DECTEXT: tulis char ke buf[pos], pos++. */

/* H_TOSTR: (v, dst)->() — teks lewat H_TEXT lalu dibungkus sebagai TAG_STR.
 * Buffer teks dialokasikan (H_ALLOC), jadi hasilnya aman disimpan. */
void buildToStr(WBuf *b) {
  uint32_t pair = 2;
  opI32Const(b, 8); opCall(b, H_ALLOC); opLocalSet(b, pair);
  opLocalGet(b, 0); opLocalGet(b, pair); opCall(b, H_TEXT);
  opLocalGet(b, 1); opI32Const(b, TAG_STR); opStoreI32(b, 0);
  opLocalGet(b, 1); opLocalGet(b, pair); opLoadI32(b, 4); opStoreI32(b, 4);
  opLocalGet(b, 1); opLocalGet(b, pair); opLoadI32(b, 0); opI64ExtendI32U(b); opStoreI64(b, 8);
}

/* H_TONUM: (v, dst)->() — mengikuti toNumber interpreter untuk subset:
 * NUM/DEC disalin; BOOL -> 0/1; STR -> [spasi][+-]digit[.0*] (prefix boleh,
 * bagian desimal non-nol / eksponen / hex tidak didukung -> 0); lainnya -> 0.
 * i32 locals: 2 tag, 3 p, 4 n, 5 i, 6 neg, 7 c, 8 ok, 9 bad. i64: 10 acc, 11 d. */
void buildToNum(WBuf *b) {
  const uint32_t tag = 2, p = 3, n = 4, i = 5, neg = 6, c = 7, ok = 8, bad = 9;
  const uint32_t acc = 10, d = 11;
  opLocalGet(b, 0); opLoadI32(b, 0); opLocalSet(b, tag);
  /* NUM atau DEC: salin sel */
  opLocalGet(b, tag); opI32Const(b, TAG_NUM); opI32Eq(b);
  opLocalGet(b, tag); opI32Const(b, TAG_DEC); opI32Eq(b); opI32Or(b);
  opIf(b, 0x40);
    opLocalGet(b, 1); opLocalGet(b, tag); opStoreI32(b, 0);
    opLocalGet(b, 1); opLocalGet(b, 0); opLoadI32(b, 4); opStoreI32(b, 4);
    opLocalGet(b, 1); opLocalGet(b, 0); opLoadI64(b, 8); opStoreI64(b, 8);
  opElse(b);
  /* BOOL: 0/1 */
  opLocalGet(b, tag); opI32Const(b, TAG_BOOL); opI32Eq(b);
  opIf(b, 0x40);
    opLocalGet(b, 1); opI32Const(b, TAG_NUM); opStoreI32(b, 0);
    opLocalGet(b, 1); opI32Const(b, 0); opStoreI32(b, 4);
    opLocalGet(b, 1);
    opLocalGet(b, 0); opLoadI32(b, 8); opI32Eqz(b); opI32Eqz(b);
    opI64ExtendI32U(b); opStoreI64(b, 8);
  opElse(b);
  /* STR: parse */
  opLocalGet(b, tag); opI32Const(b, TAG_STR); opI32Eq(b);
  opIf(b, 0x40);
    opLocalGet(b, 0); opLoadI64(b, 8); opI32WrapI64(b); opLocalSet(b, p);
    opLocalGet(b, 0); opLoadI32(b, 4); opLocalSet(b, n);
    opI32Const(b, 0); opLocalSet(b, i);
    opI32Const(b, 0); opLocalSet(b, neg);
    opI32Const(b, 0); opLocalSet(b, ok);
    opI32Const(b, 0); opLocalSet(b, bad);
    opI64Const(b, 0); opLocalSet(b, acc);
    /* lewati spasi: 32 atau 9..13 */
    opBlock(b, 0x40); opLoop(b, 0x40);
      opLocalGet(b, i); opLocalGet(b, n); opI32GeU(b); opBrIf(b, 1);
      opLocalGet(b, p); opLocalGet(b, i); opI32Add(b); opLoad8U(b, 0); opLocalSet(b, c);
      opLocalGet(b, c); opI32Const(b, 32); opI32Eq(b);
      opLocalGet(b, c); opI32Const(b, 9); opI32GeU(b);
      opLocalGet(b, c); opI32Const(b, 13); opI32LeU(b); opI32And(b); opI32Or(b);
      opI32Eqz(b); opBrIf(b, 1);
      opLocalGet(b, i); opI32Const(b, 1); opI32Add(b); opLocalSet(b, i);
      opBr(b, 0);
    opEnd(b); opEnd(b);
    /* tanda */
    opLocalGet(b, i); opLocalGet(b, n); opI32LtU(b);
    opIf(b, 0x40);
      opLocalGet(b, p); opLocalGet(b, i); opI32Add(b); opLoad8U(b, 0); opLocalSet(b, c);
      opLocalGet(b, c); opI32Const(b, 45); opI32Eq(b);
      opIf(b, 0x40);
        opI32Const(b, 1); opLocalSet(b, neg);
        opLocalGet(b, i); opI32Const(b, 1); opI32Add(b); opLocalSet(b, i);
      opElse(b);
        opLocalGet(b, c); opI32Const(b, 43); opI32Eq(b);
        opIf(b, 0x40);
          opLocalGet(b, i); opI32Const(b, 1); opI32Add(b); opLocalSet(b, i);
        opEnd(b);
      opEnd(b);
    opEnd(b);
    /* digit: bagian bilangan bulat */
    opBlock(b, 0x40); opLoop(b, 0x40);
      opLocalGet(b, i); opLocalGet(b, n); opI32GeU(b); opBrIf(b, 1);
      opLocalGet(b, p); opLocalGet(b, i); opI32Add(b); opLoad8U(b, 0); opLocalSet(b, c);
      opLocalGet(b, c); opI32Const(b, 48); opI32GeU(b);
      opLocalGet(b, c); opI32Const(b, 57); opI32LeU(b); opI32And(b);
      opI32Eqz(b); opBrIf(b, 1);
      opLocalGet(b, c); opI32Const(b, 48); opI32Sub(b); opI64ExtendI32U(b); opLocalSet(b, d);
      /* overflow: acc > 922337203685477580 atau (== dan d > 7) */
      opLocalGet(b, acc); opI64Const(b, 922337203685477580LL); opI64GtS(b);
      opLocalGet(b, acc); opI64Const(b, 922337203685477580LL); opI64Eq(b);
      opLocalGet(b, d); opI64Const(b, 7); opI64GtS(b); opI32And(b);
      opI32Or(b);
      opIf(b, 0x40); opI32Const(b, 1); opLocalSet(b, bad); opEnd(b);
      opLocalGet(b, acc); opI64Const(b, 10); opI64Mul(b); opLocalGet(b, d); opI64Add(b); opLocalSet(b, acc);
      opI32Const(b, 1); opLocalSet(b, ok);
      opLocalGet(b, i); opI32Const(b, 1); opI32Add(b); opLocalSet(b, i);
      opBr(b, 0);
    opEnd(b); opEnd(b);
    /* bagian desimal: hanya nol yang boleh */
    opLocalGet(b, i); opLocalGet(b, n); opI32LtU(b);
    opIf(b, 0x40);
      opLocalGet(b, p); opLocalGet(b, i); opI32Add(b); opLoad8U(b, 0); opLocalSet(b, c);
      opLocalGet(b, c); opI32Const(b, 46); opI32Eq(b);
      opIf(b, 0x40);
        opLocalGet(b, i); opI32Const(b, 1); opI32Add(b); opLocalSet(b, i);
        opBlock(b, 0x40); opLoop(b, 0x40);
          opLocalGet(b, i); opLocalGet(b, n); opI32GeU(b); opBrIf(b, 1);
          opLocalGet(b, p); opLocalGet(b, i); opI32Add(b); opLoad8U(b, 0); opLocalSet(b, c);
          opLocalGet(b, c); opI32Const(b, 48); opI32GeU(b);
          opLocalGet(b, c); opI32Const(b, 57); opI32LeU(b); opI32And(b);
          opI32Eqz(b); opBrIf(b, 1);
          opLocalGet(b, c); opI32Const(b, 48); opI32Ne(b);
          opIf(b, 0x40); opI32Const(b, 1); opLocalSet(b, bad); opEnd(b);
          opLocalGet(b, i); opI32Const(b, 1); opI32Add(b); opLocalSet(b, i);
          opBr(b, 0);
        opEnd(b); opEnd(b);
      opEnd(b);
    opEnd(b);
    /* sisa input setelah bagian bilangan bulat (termasuk desimal/eksponen/hex
     * yang belum didukung) dianggap tidak valid. Hasil: valid -> number, selain
     * itu null. Ini mengikuti kontrak rupa.io toNumber. */
    opLocalGet(b, i); opLocalGet(b, n); opI32Ne(b);
    opLocalGet(b, bad); opI32Or(b); opLocalSet(b, bad);
    opLocalGet(b, ok); opLocalGet(b, bad); opI32Eqz(b); opI32And(b);
    opIf(b, 0x40);
      opLocalGet(b, 1); opI32Const(b, TAG_NUM); opStoreI32(b, 0);
      opLocalGet(b, 1); opI32Const(b, 0); opStoreI32(b, 4);
      opLocalGet(b, 1);
      opLocalGet(b, neg);
      opIf(b, 0x7e);
        opI64Const(b, 0); opLocalGet(b, acc); opI64Sub(b);
      opElse(b);
        opLocalGet(b, acc);
      opEnd(b);
      opStoreI64(b, 8);
    opElse(b);
      opLocalGet(b, 1); opI32Const(b, TAG_NULL); opStoreI32(b, 0);
      opLocalGet(b, 1); opI32Const(b, 0); opStoreI32(b, 4);
      opLocalGet(b, 1); opI64Const(b, 0); opStoreI64(b, 8);
    opEnd(b);
  opElse(b);
  /* lainnya (null, dst, dll.): 0 */
  opLocalGet(b, 1); opI32Const(b, TAG_NUM); opStoreI32(b, 0);
  opLocalGet(b, 1); opI32Const(b, 0); opStoreI32(b, 4);
  opLocalGet(b, 1); opI64Const(b, 0); opStoreI64(b, 8);
  opEnd(b);
  opEnd(b);
  opEnd(b);
}
