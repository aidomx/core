/* wasm_runtime_dom.c — helper host DOM + konversi nilai ke teks (Track B).
 *
 * Semua helper menerima pointer sel nilai (16 byte) dari frame pemanggil:
 *   {tag i32, len i32, payload i64}
 * Parameter pertama selalu sel tujuan (`dst`, atau SCRATCH_DISCARD untuk
 * builtin tanpa hasil), lalu argumen sesuai urutan panggilan.
 * Node DOM adalah handle integer dari host, disimpan sebagai TAG_NUM.
 * Handler event disimpan di tabel handler di heap; host memanggil export
 * `rupa_dispatch(id)` dengan id tersebut.
 */
#include "wasm_backend_internal.h"

/* Push handle node dari sel vLocal (tag diabaikan). */
static void emitHandle(WBuf *b, uint32_t vLocal) {
  opLocalGet(b, vLocal);
  opLoadI64(b, 8);
  opI32WrapI64(b);
}

/* Push ptr/len teks dari sel vLocal lewat H_TEXT ke pair lokal. */
static void emitTextPair(WBuf *b, uint32_t vLocal, uint32_t pairLocal) {
  opI32Const(b, 8);
  opCall(b, H_ALLOC);
  opLocalSet(b, pairLocal);
  opLocalGet(b, vLocal);
  opLocalGet(b, pairLocal);
  opCall(b, H_TEXT);
}

/* Tulis handle hasil import ke dst (TAG_NUM). */
static void emitNodeResult(WBuf *b, uint32_t dstLocal, uint32_t pairLocal,
                           uint32_t impIdx) {
  opLocalGet(b, dstLocal);
  opI32Const(b, TAG_NUM);
  opStoreI32(b, 0);
  opLocalGet(b, dstLocal);
  opI32Const(b, 0);
  opStoreI32(b, 4);
  opLocalGet(b, dstLocal);
  opLocalGet(b, pairLocal);
  opLoadI32(b, 0);
  opLocalGet(b, pairLocal);
  opLoadI32(b, 4);
  opCall(b, impIdx);
  opI64ExtendI32U(b);
  opStoreI64(b, 8);
}

/* H_TOTEXT: (dst, vCell)->() — salin representasi teks ke dst TAG_STR. */
void buildToText(WBuf *b) {
  uint32_t pair = 2;
  emitTextPair(b, 1, pair);
  opLocalGet(b, 0);
  opI32Const(b, TAG_STR);
  opStoreI32(b, 0);
  opLocalGet(b, 0);
  opLocalGet(b, pair);
  opLoadI32(b, 4);
  opStoreI32(b, 4);
  opLocalGet(b, 0);
  opLocalGet(b, pair);
  opLoadI32(b, 0);
  opI64ExtendI32U(b);
  opStoreI64(b, 8);
}

/* H_DOM_QUERY: (dst, vSelector)->() */
void buildDomQuery(WBuf *b) {
  emitTextPair(b, 1, 2);
  emitNodeResult(b, 0, 2, IMP_DOM_QUERY);
}

/* H_DOM_CREATE: (dst, vTag)->() */
void buildDomCreate(WBuf *b) {
  emitTextPair(b, 1, 2);
  emitNodeResult(b, 0, 2, IMP_DOM_CREATE);
}

/* H_DOM_TEXT: (dst, vText)->() */
void buildDomText(WBuf *b) {
  emitTextPair(b, 1, 2);
  emitNodeResult(b, 0, 2, IMP_DOM_CREATE_TEXT);
}

/* H_DOM_SET_TEXT: (dst, vNode, vText)->() */
void buildDomSetText(WBuf *b) {
  emitTextPair(b, 2, 3);
  emitHandle(b, 1);
  opLocalGet(b, 3);
  opLoadI32(b, 0);
  opLocalGet(b, 3);
  opLoadI32(b, 4);
  opCall(b, IMP_DOM_SET_TEXT);
}

/* H_DOM_SET_ATTR: (dst, vNode, vName, vValue)->(); value null = hapus.
 * Lokal: pairN=4, pairV=5, node=6, nptr=7, nlen=8. */
void buildDomSetAttr(WBuf *b) {
  uint32_t pairN = 4, pairV = 5, node = 6, nptr = 7, nlen = 8;
  emitHandle(b, 1);
  opLocalSet(b, node);
  emitTextPair(b, 2, pairN);
  opLocalGet(b, pairN);
  opLoadI32(b, 0);
  opLocalSet(b, nptr);
  opLocalGet(b, pairN);
  opLoadI32(b, 4);
  opLocalSet(b, nlen);
  opLocalGet(b, 3);
  opLoadI32(b, 0);
  opI32Eqz(b);
  opIf(b, 0x40);
  opLocalGet(b, node);
  opLocalGet(b, nptr);
  opLocalGet(b, nlen);
  opCall(b, IMP_DOM_REMOVE_ATTR);
  opElse(b);
  emitTextPair(b, 3, pairV);
  /* ABI: (node, namePtr, nameLen, pairPtr) — pair berisi {ptr,len} nilai. */
  opLocalGet(b, node);
  opLocalGet(b, nptr);
  opLocalGet(b, nlen);
  opLocalGet(b, pairV);
  opCall(b, IMP_DOM_SET_ATTR);
  opEnd(b);
}

/* H_DOM_APPEND: (dst, vParent, vChild)->() */
void buildDomAppend(WBuf *b) {
  emitHandle(b, 1);
  emitHandle(b, 2);
  opCall(b, IMP_DOM_APPEND);
}

/* H_DOM_ON: (dst, vNode, vEvent, vHandler)->(); simpan sel handler lalu
 * daftarkan. Lokal: pair=4, cell=5, hid=6. */
void buildDomOn(WBuf *b) {
  uint32_t pair = 4, cell = 5, hid = 6;
  opGlobalGet(b, 3);
  opI32Eqz(b);
  opIf(b, 0x40);
  opI32Const(b, HANDLER_POOL_BYTES);
  opCall(b, H_ALLOC);
  opGlobalSet(b, 3);
  opEnd(b);
  opGlobalGet(b, 3);
  opGlobalGet(b, 4);
  opI32Const(b, 16);
  opI32Mul(b);
  opI32Add(b);
  opLocalSet(b, cell);
  opGlobalGet(b, 4);
  opLocalSet(b, hid);

  /* salin 16 byte sel handler */
  opLocalGet(b, cell);
  opLocalGet(b, 3);
  opLoadI64(b, 0);
  opStoreI64(b, 0);
  opLocalGet(b, cell);
  opLocalGet(b, 3);
  opLoadI64(b, 8);
  opStoreI64(b, 8);

  opLocalGet(b, hid);
  opI32Const(b, 1);
  opI32Add(b);
  opGlobalSet(b, 4);

  emitTextPair(b, 2, pair);
  emitHandle(b, 1);
  opLocalGet(b, pair);
  opLoadI32(b, 0);
  opLocalGet(b, pair);
  opLoadI32(b, 4);
  opLocalGet(b, hid);
  opCall(b, IMP_DOM_ADD_EVENT);
}

/* H_DOM_SET_PROP: (dst, vNode, vName, vValue)->(); properti DOM
 * (checked/value/disabled) memakai konversi teks; host menyesuaikan tipe. */
void buildDomSetProp(WBuf *b) {
  uint32_t pairN = 4, pairV = 5, node = 6, nptr = 7, nlen = 8;
  emitHandle(b, 1);
  opLocalSet(b, node);
  emitTextPair(b, 2, pairN);
  opLocalGet(b, pairN);
  opLoadI32(b, 0);
  opLocalSet(b, nptr);
  opLocalGet(b, pairN);
  opLoadI32(b, 4);
  opLocalSet(b, nlen);
  emitTextPair(b, 3, pairV);
  opLocalGet(b, node);
  opLocalGet(b, nptr);
  opLocalGet(b, nlen);
  opLocalGet(b, pairV);
  opCall(b, IMP_DOM_SET_PROP);
}

/* H_DOM_INSERT_BEFORE: (dst, vParent, vChild, vRef)->(). */
void buildDomInsertBefore(WBuf *b) {
  emitHandle(b, 1);
  emitHandle(b, 2);
  emitHandle(b, 3);
  opCall(b, IMP_DOM_INSERT_BEFORE);
}

/* H_DOM_REMOVE: (dst, vNode)->(). */
void buildDomRemove(WBuf *b) {
  emitHandle(b, 1);
  opCall(b, IMP_DOM_REMOVE);
}

/* H_DOM_MOVE: (dst, vParent, vNode, vRef)->(); pindah node yang ada. */
void buildDomMove(WBuf *b) {
  emitHandle(b, 1);
  emitHandle(b, 2);
  emitHandle(b, 3);
  opCall(b, IMP_DOM_MOVE);
}

/* H_DOM_OFF: (dst, vNode, vEvent)->(); lepas listener event pada node. */
void buildDomOff(WBuf *b) {
  uint32_t pair = 3;
  emitTextPair(b, 2, pair);
  emitHandle(b, 1);
  opLocalGet(b, pair);
  opLoadI32(b, 0);
  opLocalGet(b, pair);
  opLoadI32(b, 4);
  opCall(b, IMP_DOM_REMOVE_EVENT);
}

void buildDomFocus(WBuf *b) {
  emitHandle(b, 1);
  opCall(b, IMP_DOM_FOCUS);
}

void buildDomScrollIntoView(WBuf *b) {
  emitHandle(b, 1);
  opCall(b, IMP_DOM_SCROLL_INTO_VIEW);
}

void buildDomBatchBegin(WBuf *b) {
  opCall(b, IMP_DOM_BATCH_BEGIN);
}

void buildDomBatchEnd(WBuf *b) {
  opCall(b, IMP_DOM_BATCH_END);
}
