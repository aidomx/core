/* wasm_runtime_host.c — helper host platform (log/storage/nav/timer/random).
 *
 * Semua helper menerima pointer sel nilai 16 byte di linear memory:
 *   {tag i32, len i32, payload i64}
 * Parameter pertama selalu sel tujuan (`dst`), lalu argumen builtin.
 * String host ditulis ke buffer WASM yang dialokasikan helper; host
 * menyalin byte lalu mengembalikan panjang (atau -1 bila tidak ada).
 */
#include "wasm_backend_internal.h"

static void emitHandle(WBuf *b, uint32_t vLocal) {
  opLocalGet(b, vLocal);
  opLoadI64(b, 8);
  opI32WrapI64(b);
}

static void hostTextPair(WBuf *b, uint32_t vLocal, uint32_t pairLocal) {
  opI32Const(b, 8);
  opCall(b, H_ALLOC);
  opLocalSet(b, pairLocal);
  opLocalGet(b, vLocal);
  opLocalGet(b, pairLocal);
  opCall(b, H_TEXT);
}

static void hostSetNull(WBuf *b, uint32_t dstLocal) {
  opLocalGet(b, dstLocal);
  opI32Const(b, TAG_NULL);
  opStoreI32(b, 0);
  opLocalGet(b, dstLocal);
  opI32Const(b, 0);
  opStoreI32(b, 4);
  opLocalGet(b, dstLocal);
  opI64Const(b, 0);
  opStoreI64(b, 8);
}

static void hostSetStr(WBuf *b, uint32_t dstLocal, uint32_t ptrLocal,
                       uint32_t lenLocal) {
  opLocalGet(b, dstLocal);
  opI32Const(b, TAG_STR);
  opStoreI32(b, 0);
  opLocalGet(b, dstLocal);
  opLocalGet(b, lenLocal);
  opStoreI32(b, 4);
  opLocalGet(b, dstLocal);
  opLocalGet(b, ptrLocal);
  opI64ExtendI32U(b);
  opStoreI64(b, 8);
}

/* Simpan sel closure handler ke tabel handler heap lalu kembalikan id. */
static void hostStoreHandler(WBuf *b, uint32_t handlerParam,
                             uint32_t cellLocal, uint32_t hidLocal) {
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
  opLocalSet(b, cellLocal);
  opGlobalGet(b, 4);
  opLocalSet(b, hidLocal);
  opLocalGet(b, cellLocal);
  opLocalGet(b, handlerParam);
  opLoadI64(b, 0);
  opStoreI64(b, 0);
  opLocalGet(b, cellLocal);
  opLocalGet(b, handlerParam);
  opLoadI64(b, 8);
  opStoreI64(b, 8);
  opLocalGet(b, hidLocal);
  opI32Const(b, 1);
  opI32Add(b);
  opGlobalSet(b, 4);
}

/* H_LOG_WRITE: (dst, vLevel, vText)->(). */
void buildLogWrite(WBuf *b) {
  uint32_t pair = 3;
  emitHandle(b, 1);
  hostTextPair(b, 2, pair);
  opLocalGet(b, pair);
  opLoadI32(b, 0);
  opLocalGet(b, pair);
  opLoadI32(b, 4);
  opCall(b, IMP_LOG_WRITE);
}

/* H_STORAGE_GET: (dst, vKey)->(); string atau null bila key tidak ada. */
void buildStorageGet(WBuf *b) {
  uint32_t pair = 2, buf = 3, len = 4;
  hostTextPair(b, 1, pair);
  opI32Const(b, 4096);
  opCall(b, H_ALLOC);
  opLocalSet(b, buf);
  opLocalGet(b, pair);
  opLoadI32(b, 0);
  opLocalGet(b, pair);
  opLoadI32(b, 4);
  opLocalGet(b, buf);
  opI32Const(b, 4096);
  opCall(b, IMP_STORAGE_GET);
  opLocalTee(b, len);
  opI32Const(b, 0);
  opI32LtS(b);
  opIf(b, 0x40);
  hostSetNull(b, 0);
  opElse(b);
  hostSetStr(b, 0, buf, len);
  opEnd(b);
}

/* H_STORAGE_SET: (dst, vKey, vValue)->(). */
void buildStorageSet(WBuf *b) {
  uint32_t pairK = 3, pairV = 4;
  hostTextPair(b, 1, pairK);
  hostTextPair(b, 2, pairV);
  opLocalGet(b, pairK);
  opLoadI32(b, 0);
  opLocalGet(b, pairK);
  opLoadI32(b, 4);
  opLocalGet(b, pairV);
  opLoadI32(b, 0);
  opLocalGet(b, pairV);
  opLoadI32(b, 4);
  opCall(b, IMP_STORAGE_SET);
}

/* H_NAV_PUSH / H_NAV_REPLACE: (dst, vPath)->(). */
static void buildNavWrite(WBuf *b, uint32_t impIdx) {
  uint32_t pair = 2;
  hostTextPair(b, 1, pair);
  opLocalGet(b, pair);
  opLoadI32(b, 0);
  opLocalGet(b, pair);
  opLoadI32(b, 4);
  opCall(b, impIdx);
}

void buildNavPush(WBuf *b) { buildNavWrite(b, IMP_NAV_PUSH); }
void buildNavReplace(WBuf *b) { buildNavWrite(b, IMP_NAV_REPLACE); }

/* H_NAV_CURRENT: (dst)->(); string path saat ini atau null. */
void buildNavCurrent(WBuf *b) {
  uint32_t buf = 1, len = 2;
  opI32Const(b, 4096);
  opCall(b, H_ALLOC);
  opLocalSet(b, buf);
  opLocalGet(b, buf);
  opI32Const(b, 4096);
  opCall(b, IMP_NAV_CURRENT);
  opLocalTee(b, len);
  opI32Const(b, 0);
  opI32LtS(b);
  opIf(b, 0x40);
  hostSetNull(b, 0);
  opElse(b);
  hostSetStr(b, 0, buf, len);
  opEnd(b);
}

/* H_NOW_MS: (dst)->(); number milidetik Unix. */
void buildNowMs(WBuf *b) {
  opLocalGet(b, 0);
  opI32Const(b, TAG_NUM);
  opStoreI32(b, 0);
  opLocalGet(b, 0);
  opI32Const(b, 0);
  opStoreI32(b, 4);
  opLocalGet(b, 0);
  opI32Const(b, 8);
  opI32Add(b);
  opCall(b, IMP_ENV_NOW_MS);
  opI64TruncF64S(b);
  opStoreI64(b, 0);
}

/* H_RANDOM: (dst)->(); decimal 0 <= x < 1. */
void buildRandom(WBuf *b) {
  opLocalGet(b, 0);
  opI32Const(b, TAG_DEC);
  opStoreI32(b, 0);
  opLocalGet(b, 0);
  opI32Const(b, 0);
  opStoreI32(b, 4);
  opLocalGet(b, 0);
  opI32Const(b, 8);
  opI32Add(b);
  opCall(b, IMP_ENV_RANDOM);
  opI64ReinterpretF64(b);
  opStoreI64(b, 0);
}

/* H_TIMER_SET: (dst, vDelayMs, vHandler)->(); number id timer. */
void buildTimerSet(WBuf *b) {
  uint32_t cell = 3, hid = 4;
  hostStoreHandler(b, 2, cell, hid);
  opLocalGet(b, 0);
  opI32Const(b, TAG_NUM);
  opStoreI32(b, 0);
  opLocalGet(b, 0);
  opI32Const(b, 0);
  opStoreI32(b, 4);
  opLocalGet(b, 0);
  opI32Const(b, 8);
  opI32Add(b);
  emitHandle(b, 1);
  opLocalGet(b, hid);
  opCall(b, IMP_TIMER_SET);
  opI64ExtendI32U(b);
  opStoreI64(b, 0);
}

/* H_TIMER_CLEAR: (dst, vTimerId)->(). */
void buildTimerClear(WBuf *b) {
  emitHandle(b, 1);
  opCall(b, IMP_TIMER_CLEAR);
}

/* H_QUEUE_MICROTASK: (dst, vHandler)->(). */
void buildQueueMicrotask(WBuf *b) {
  uint32_t cell = 2, hid = 3;
  hostStoreHandler(b, 1, cell, hid);
  opLocalGet(b, hid);
  opCall(b, IMP_QUEUE_MICROTASK);
}

/* H_NET_FETCH: (dst, vUrl, vHandler)->(); number request id.
 * Handler dipanggil host lewat export `rupa_resume(id, status, ptr, len)`
 * dengan dua argumen: status HTTP (number) dan body (string). */
void buildNetFetch(WBuf *b) {
  uint32_t pair = 3, cell = 4, hid = 5;
  hostTextPair(b, 1, pair);
  hostStoreHandler(b, 2, cell, hid);
  opLocalGet(b, 0);
  opI32Const(b, TAG_NUM);
  opStoreI32(b, 0);
  opLocalGet(b, 0);
  opI32Const(b, 0);
  opStoreI32(b, 4);
  opLocalGet(b, 0);
  opI32Const(b, 8);
  opI32Add(b);
  opLocalGet(b, pair);
  opLoadI32(b, 0);
  opLocalGet(b, pair);
  opLoadI32(b, 4);
  opLocalGet(b, hid);
  opCall(b, IMP_NET_FETCH);
  opI64ExtendI32U(b);
  opStoreI64(b, 0);
}

/* H_NET_ABORT: (vRequestId)->(); batalkan request net_fetch aktif. */
void buildNetAbort(WBuf *b) {
  emitHandle(b, 0);
  opCall(b, IMP_NET_ABORT);
}
