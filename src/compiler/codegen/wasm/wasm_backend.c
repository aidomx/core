#include "rupa.h"

#include <math.h>
#include <stdint.h>
#include <stdarg.h>

/* Backend WASM Track B: IR subset -> binary .wasm langsung (tanpa clang).
 *
 * Model nilai: sel 16 byte di linear memory
 *   [tag i32][len i32][payload i64]
 *   tag 0=null, 1=number (i64), 2=boolean (i64 0/1), 3=string (ptr+len),
 *   4=array, 5=object, 6=decimal (bit f64 di payload).
 * Setiap IRValue lokal/temp/param menjadi sel di frame fungsi (shadow
 * stack global g_sp) dengan area presence per nama (PresVar/presBase).
 * Konstanta menjadi sel statis di data segment. Fungsi:
 * (retptr, argptr...) -> () dengan frame dialokasikan di stack.
 * Output ke stdout lewat import WASI fd_write (export _start/rupa_start).
 *
 * Subset: nilai null/number/decimal/boolean/string, array/object dasar
 * (alloc/member/index/length/equality struktural/render), variabel +
 * const guard, aritmetika + - * / % (modulo decimal/mixed memakai
 * fmod), unary -, perbandingan, logika, branch/jump/return, fungsi +
 * rekursi, IR_PROBE_ABSENT/IR_UNBIND (binding implisit loop for/rev),
 * print/println multi-arg + format string printf-style, check tipe,
 * IR_MARK_PUB (no-op metadata), IR_CAST (salin nilai), dan variabel
 * top-level modul yang dibaca/ditulis dari fungsi (sel global statis;
 * assignment di fungsi tetap lokal bila binding belum present).
 * Opcode lain (realloc/free/strslot/interp, alloc selain array/object)
 * ditolak dengan error jelas supaya tidak menghasilkan kode salah. */

#define PAGE_SIZE 65536
#define INITIAL_PAGES 16
#define STACK_BASE 65536
#define HEAP_BASE 262144
#define SCRATCH_IOVEC 0
#define SCRATCH_NWRITTEN 8
#define SCRATCH_DISCARD 64
#define SCRATCH_PAIR 80
#define RUNTIME_BASE 1024

#define TAG_NULL 0
#define TAG_NUM 1
#define TAG_BOOL 2
#define TAG_STR 3
#define TAG_ARR 4
#define TAG_OBJ 5
#define TAG_DEC 6

/* Imported function indices. */
#define IMP_FD_WRITE 0
#define IMP_PROC_EXIT 1

/* Helper function indices (setelah 2 import). */
#define H_TRUTHY 2
#define H_EQ 3
#define H_CMP 4
#define H_ALLOC 5
#define H_TEXT 6
#define H_ADD 7
#define H_WRITE 8
#define H_DIE 9
#define H_PUTVAL 10
#define H_PRINT 11
#define H_SUB 12
#define H_MUL 13
#define H_NEG 14
#define H_NOT 15
#define H_SETBOOL 16
#define H_ARR_NEW 17
#define H_OBJ_NEW 18
#define H_MEMEQ 19
#define H_OBJ_FIND 20
#define H_OBJ_GET 21
#define H_OBJ_SET 22
#define H_INDEX_GET 23
#define H_INDEX_SET 24
#define H_MEMBER_GET 25
#define H_MEMBER_SET 26
#define H_RENDER 27
#define H_COPY 28
#define H_SETSTR 29
#define H_NUMRES 30
#define H_DIV 31
#define H_MOD 32
#define H_DECTEXT 33
#define H_FMTSTR 34
#define H_FMTINT 35
#define H_FMTFLT 36
#define HELPER_COUNT 35
#define USER_BASE (2 + HELPER_COUNT)

typedef struct WBuf {
  unsigned char *data;
  size_t len;
  size_t cap;
  bool oom;
} WBuf;

static void wbInit(WBuf *b) { memset(b, 0, sizeof(*b)); }

static void wbFree(WBuf *b) {
  free(b->data);
  memset(b, 0, sizeof(*b));
}

static bool wbReserve(WBuf *b, size_t extra) {
  if (b->oom) return false;
  if (b->len + extra <= b->cap) return true;
  size_t next = b->cap ? b->cap * 2 : 512;
  while (next < b->len + extra) next *= 2;
  unsigned char *grown = realloc(b->data, next);
  if (!grown) {
    b->oom = true;
    return false;
  }
  b->data = grown;
  b->cap = next;
  return true;
}

static void wbByte(WBuf *b, unsigned char c) {
  if (!wbReserve(b, 1)) return;
  b->data[b->len++] = c;
}

static void wbBytes(WBuf *b, const void *data, size_t len) {
  if (!len || !wbReserve(b, len)) return;
  memcpy(b->data + b->len, data, len);
  b->len += len;
}

static void wbU32(WBuf *b, uint32_t v) {
  do {
    unsigned char byte = (unsigned char)(v & 0x7f);
    v >>= 7;
    if (v) byte |= 0x80;
    wbByte(b, byte);
  } while (v);
}

static void wbI32(WBuf *b, int32_t v) {
  bool more = true;
  while (more) {
    unsigned char byte = (unsigned char)(v & 0x7f);
    v >>= 7;
    bool sign = (byte & 0x40) != 0;
    if ((v == 0 && !sign) || (v == -1 && sign))
      more = false;
    else
      byte |= 0x80;
    wbByte(b, byte);
  }
}

static void wbI64(WBuf *b, int64_t v) {
  bool more = true;
  while (more) {
    unsigned char byte = (unsigned char)(v & 0x7f);
    v >>= 7;
    bool sign = (byte & 0x40) != 0;
    if ((v == 0 && !sign) || (v == -1 && sign))
      more = false;
    else
      byte |= 0x80;
    wbByte(b, byte);
  }
}

static void wbStr(WBuf *b, const char *s) {
  size_t n = s ? strlen(s) : 0;
  wbU32(b, (uint32_t)n);
  if (n) wbBytes(b, s, n);
}

/* ==================== Instruction builder ==================== */

static void op(WBuf *b, unsigned char code) { wbByte(b, code); }

static void opBlock(WBuf *b, unsigned char resultType) {
  wbByte(b, 0x02);
  wbByte(b, resultType); /* 0x40 void, 0x7f i32, 0x7e i64 */
}

static void opLoop(WBuf *b, unsigned char resultType) {
  wbByte(b, 0x03);
  wbByte(b, resultType);
}

static void opIf(WBuf *b, unsigned char resultType) {
  wbByte(b, 0x04);
  wbByte(b, resultType);
}

static void opElse(WBuf *b) { wbByte(b, 0x05); }
static void opEnd(WBuf *b) { wbByte(b, 0x0b); }
static void opReturn(WBuf *b) { wbByte(b, 0x0f); }
static void opDrop(WBuf *b) { wbByte(b, 0x1a); }
static void opUnreachable(WBuf *b) { wbByte(b, 0x00); }

static void opBr(WBuf *b, uint32_t depth) {
  wbByte(b, 0x0c);
  wbU32(b, depth);
}

static void opBrIf(WBuf *b, uint32_t depth) {
  wbByte(b, 0x0d);
  wbU32(b, depth);
}

static void opCall(WBuf *b, uint32_t idx) {
  wbByte(b, 0x10);
  wbU32(b, idx);
}

static void opLocalGet(WBuf *b, uint32_t idx) {
  wbByte(b, 0x20);
  wbU32(b, idx);
}

static void opLocalSet(WBuf *b, uint32_t idx) {
  wbByte(b, 0x21);
  wbU32(b, idx);
}

static void opLocalTee(WBuf *b, uint32_t idx) {
  wbByte(b, 0x22);
  wbU32(b, idx);
}

static void opGlobalGet(WBuf *b, uint32_t idx) {
  wbByte(b, 0x23);
  wbU32(b, idx);
}

static void opGlobalSet(WBuf *b, uint32_t idx) {
  wbByte(b, 0x24);
  wbU32(b, idx);
}

static void opI32Const(WBuf *b, int32_t v) {
  wbByte(b, 0x41);
  wbI32(b, v);
}

static void opI64Const(WBuf *b, int64_t v) {
  wbByte(b, 0x42);
  wbI64(b, v);
}

static void opF64Const(WBuf *b, double v) {
  uint64_t bits = 0;
  memcpy(&bits, &v, sizeof(bits));
  wbByte(b, 0x44);
  for (int i = 0; i < 8; i++)
    wbByte(b, (unsigned char)((bits >> (8 * i)) & 0xff));
}

static void opMem(WBuf *b, unsigned char code, unsigned alignLog2, uint32_t off) {
  wbByte(b, code);
  wbU32(b, alignLog2);
  wbU32(b, off);
}

static void opLoadI32(WBuf *b, uint32_t off) { opMem(b, 0x28, 2, off); }
static void opLoadI64(WBuf *b, uint32_t off) { opMem(b, 0x29, 3, off); }
static void opLoad8U(WBuf *b, uint32_t off) { opMem(b, 0x2d, 0, off); }
static void opStoreI32(WBuf *b, uint32_t off) { opMem(b, 0x36, 2, off); }
static void opStoreI64(WBuf *b, uint32_t off) { opMem(b, 0x37, 3, off); }
static void opStore8(WBuf *b, uint32_t off) { opMem(b, 0x3a, 0, off); }

static void opI32Eqz(WBuf *b) { op(b, 0x45); }
static void opI32Eq(WBuf *b) { op(b, 0x46); }
static void opI32Ne(WBuf *b) { op(b, 0x47); }
static void opI32LtS(WBuf *b) { op(b, 0x48); }
static void opI32LtU(WBuf *b) { op(b, 0x49); }
static void opI32GtS(WBuf *b) { op(b, 0x4a); }
static void opI32GtU(WBuf *b) { op(b, 0x4b); }
static void opI32LeS(WBuf *b) { op(b, 0x4c); }
static void opI32LeU(WBuf *b) { op(b, 0x4d); }
static void opI32GeS(WBuf *b) { op(b, 0x4e); }
static void opI32GeU(WBuf *b) { op(b, 0x4f); }

static void opI64Eq(WBuf *b) { op(b, 0x51); }
static void opI64Ne(WBuf *b) { op(b, 0x52); }
static void opI64LtS(WBuf *b) { op(b, 0x53); }
static void opI64GtS(WBuf *b) { op(b, 0x55); }
static void opI64LeS(WBuf *b) { op(b, 0x57); }
static void opI64GeS(WBuf *b) { op(b, 0x59); }

static void opI32Add(WBuf *b) { op(b, 0x6a); }
static void opI32Sub(WBuf *b) { op(b, 0x6b); }
static void opI32Mul(WBuf *b) { op(b, 0x6c); }
static void opI32DivS(WBuf *b) { op(b, 0x6d); }
static void opI32RemS(WBuf *b) { op(b, 0x6f); }
static void opI32And(WBuf *b) { op(b, 0x71); }
static void opI32Or(WBuf *b) { op(b, 0x72); }
static void opI32Shl(WBuf *b) { op(b, 0x74); }
static void opI32ShrU(WBuf *b) { op(b, 0x76); }

static void opI64Eqz(WBuf *b) { op(b, 0x50); }

static void opI64Add(WBuf *b) { op(b, 0x7c); }
static void opI64Sub(WBuf *b) { op(b, 0x7d); }
static void opI64Mul(WBuf *b) { op(b, 0x7e); }
static void opI64DivS(WBuf *b) { op(b, 0x7f); }
static void opI64DivU(WBuf *b) { op(b, 0x80); }
static void opI64RemS(WBuf *b) { op(b, 0x81); }
static void opI64RemU(WBuf *b) { op(b, 0x82); }

static void opF64Eq(WBuf *b) { op(b, 0x61); }
static void opF64Ne(WBuf *b) { op(b, 0x62); }
static void opF64Lt(WBuf *b) { op(b, 0x63); }
static void opF64Gt(WBuf *b) { op(b, 0x64); }
static void opF64Le(WBuf *b) { op(b, 0x65); }
static void opF64Ge(WBuf *b) { op(b, 0x66); }
static void opF64Abs(WBuf *b) { op(b, 0x99); }
static void opF64Neg(WBuf *b) { op(b, 0x9a); }
static void opF64Floor(WBuf *b) { op(b, 0x9c); }
static void opF64Trunc(WBuf *b) { op(b, 0x9d); }
static void opF64Nearest(WBuf *b) { op(b, 0x9e); }
static void opF64Add(WBuf *b) { op(b, 0xa0); }
static void opF64Sub(WBuf *b) { op(b, 0xa1); }
static void opF64Mul(WBuf *b) { op(b, 0xa2); }
static void opF64Div(WBuf *b) { op(b, 0xa3); }

static void opI32WrapI64(WBuf *b) { op(b, 0xa7); }
static void opI32TruncF64S(WBuf *b) { op(b, 0xaa); }
static void opI64ExtendI32U(WBuf *b) { op(b, 0xad); }
static void opI64TruncF64S(WBuf *b) { op(b, 0xb0); }
static void opF64ConvertI64S(WBuf *b) { op(b, 0xb9); }
static void opF64ConvertI32S(WBuf *b) { op(b, 0xb7); }
static void opI64ReinterpretF64(WBuf *b) { op(b, 0xbd); }
static void opF64ReinterpretI64(WBuf *b) { op(b, 0xbf); }
static void opSelect(WBuf *b) { op(b, 0x1b); }
static void opMemorySize(WBuf *b) { wbByte(b, 0x3f); wbByte(b, 0x00); }
static void opMemoryGrow(WBuf *b) { wbByte(b, 0x40); wbByte(b, 0x00); }

/* ==================== Runtime layout ==================== */

typedef struct RtKey {
  const char *name;
  uint32_t addr;
  uint32_t len;
} RtKey;

typedef struct RtLayout {
  uint32_t addrTrue, addrFalse, addrNull, addrUndef, addrNl, addrSpace;
  uint32_t addrLength, addrLBracket, addrRBracket, addrCommaSpace;
  uint32_t addrLBrace, addrRBrace, addrColonSpace;
  RtKey *keys;
  size_t keyCount, keyCap;
  uint32_t addrErrNumber, lenErrNumber;
  uint32_t addrErrBoolean, lenErrBoolean;
  uint32_t addrErrString, lenErrString;
  uint32_t addrConstErr, lenConstErr;
  WBuf buffer; /* data mulai RUNTIME_BASE */
} RtLayout;

static uint32_t rtAppendString(RtLayout *rt, const char *s, uint32_t *lenOut) {
  uint32_t addr = RUNTIME_BASE + (uint32_t)rt->buffer.len;
  uint32_t len = s ? (uint32_t)strlen(s) : 0;
  if (len) wbBytes(&rt->buffer, s, len);
  if (lenOut) *lenOut = len;
  return addr;
}

static void rtInit(RtLayout *rt);
static void rtInternKey(RtLayout *rt, const char *name) {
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

static RtKey *rtFindKey(RtLayout *rt, const char *name) {
  if (!name) return NULL;
  for (size_t i = 0; i < rt->keyCount; i++)
    if (!strcmp(rt->keys[i].name, name)) return &rt->keys[i];
  return NULL;
}

static void rtInit(RtLayout *rt) {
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

/* ==================== Helpers ==================== */

/* Type indices tetap di module. */
#define TY_FD_WRITE 0
#define TY_PROC_EXIT 1
#define TY_ONE_I32_RET 2
#define TY_TWO_I32_RET 3
#define TY_THREE_I32_RET 4
#define TY_TWO_I32_VOID 5
#define TY_THREE_I32_VOID 6
#define TY_ONE_I32_VOID 7
#define TY_VOID_VOID 8
#define TY_VOID_RET_I32 9
#define TY_FOUR_I32_VOID 10
#define TY_SIX_I32_VOID 11
#define TY_FIXED_COUNT 12

/* Helper H_TRUTHY: (v i32) -> i32 */
static void buildTruthy(WBuf *b) {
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
static void buildEq(WBuf *b) {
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
static void emitCellToF64(WBuf *b, uint32_t ptrLocal) {
  opLocalGet(b, ptrLocal); opLoadI32(b, 0);
  opI32Const(b, TAG_NUM); opI32Eq(b);
  opIf(b, 0x7c);
  opLocalGet(b, ptrLocal); opLoadI64(b, 8); opF64ConvertI64S(b);
  opElse(b);
  opLocalGet(b, ptrLocal); opLoadI64(b, 8); opF64ReinterpretI64(b);
  opEnd(b);
}

/* Helper H_CMP: (a,b,op)->i32; op 0=< 1<= 2> 3>=; numeric NUM/DEC f64 */
static void buildCmp(WBuf *b) {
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
static void buildAlloc(WBuf *b) {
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
static void buildText(WBuf *b, RtLayout *rt) {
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
static void emitIsNumericLocal(WBuf *b, uint32_t local) {
  opLocalGet(b, local); opLoadI32(b, 0); opI32Const(b, TAG_NUM); opI32Eq(b);
  opLocalGet(b, local); opLoadI32(b, 0); opI32Const(b, TAG_DEC); opI32Eq(b);
  opI32Or(b);
}

/* Helper H_ADD: (dst,a,b)->() termasuk numeric f64 + concat string. */
static void buildAdd(WBuf *b) {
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

/* Helper H_WRITE: (ptr,len)->() ke stdout */
static void buildWrite(WBuf *b) {
  opI32Const(b, SCRATCH_IOVEC);
  opLocalGet(b, 0);
  opStoreI32(b, 0);
  opI32Const(b, SCRATCH_IOVEC);
  opLocalGet(b, 1);
  opStoreI32(b, 4);
  opI32Const(b, 1);              /* stdout */
  opI32Const(b, SCRATCH_IOVEC);
  opI32Const(b, 1);
  opI32Const(b, SCRATCH_NWRITTEN);
  opCall(b, IMP_FD_WRITE);
  opDrop(b);
}

/* Helper H_DIE: (ptr,len)->() tulis ke stderr lalu proc_exit(1) */
static void buildDie(WBuf *b) {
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
static void buildPutVal(WBuf *b, RtLayout *rt) {
  (void)rt;
  uint32_t dst = 1;
  opI32Const(b, 16); opCall(b, H_ALLOC); opLocalSet(b, dst);
  opLocalGet(b, dst); opLocalGet(b, 0); opI32Const(b, 1);
  opCall(b, H_RENDER);
  opLocalGet(b, dst); opLoadI64(b, 8); opI32WrapI64(b);
  opLocalGet(b, dst); opLoadI32(b, 4);
  opCall(b, H_WRITE);
}

static void emitPrintConstChar(WBuf *b, int32_t c) {
  opI32Const(b, SCRATCH_DISCARD);
  opI32Const(b, c);
  opStore8(b, 0);
  opI32Const(b, SCRATCH_DISCARD);
  opI32Const(b, 1);
  opCall(b, H_WRITE);
}

static void emitPrintCharLocal(WBuf *b, uint32_t chLocal) {
  opI32Const(b, SCRATCH_DISCARD);
  opLocalGet(b, chLocal);
  opStore8(b, 0);
  opI32Const(b, SCRATCH_DISCARD);
  opI32Const(b, 1);
  opCall(b, H_WRITE);
}

static void emitIsSpecChar(WBuf *b, uint32_t specLocal) {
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
static void buildPrintFn(WBuf *b, RtLayout *rt) {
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

static void emitNullCell(WBuf *b, uint32_t cell);

static void buildSubMul(WBuf *b, bool isMul) {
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
static void buildDivMod(WBuf *b, bool isMod) {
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

static void buildNeg(WBuf *b) {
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

static void buildNot(WBuf *b) {
  opLocalGet(b, 0); opI32Const(b, TAG_BOOL); opStoreI32(b, 0);
  opLocalGet(b, 0); opI32Const(b, 0); opStoreI32(b, 4);
  opLocalGet(b, 0);
  opLocalGet(b, 1); opCall(b, H_TRUTHY); opI32Eqz(b);
  opI64ExtendI32U(b);
  opStoreI64(b, 8);
}

static void buildSetBool(WBuf *b) {
  opLocalGet(b, 0); opI32Const(b, TAG_BOOL); opStoreI32(b, 0);
  opLocalGet(b, 0); opI32Const(b, 0); opStoreI32(b, 4);
  opLocalGet(b, 0);
  opLocalGet(b, 1); opI64ExtendI32U(b);
  opStoreI64(b, 8);
}

static void buildCopy(WBuf *b) {
  opLocalGet(b, 0); opLocalGet(b, 1); opLoadI64(b, 0); opStoreI64(b, 0);
  opLocalGet(b, 0); opLocalGet(b, 1); opLoadI64(b, 8); opStoreI64(b, 8);
}

static void buildSetStr(WBuf *b) {
  opLocalGet(b, 0); opI32Const(b, TAG_STR); opStoreI32(b, 0);
  opLocalGet(b, 0); opLocalGet(b, 2); opStoreI32(b, 4);
  opLocalGet(b, 0); opLocalGet(b, 1); opI64ExtendI32U(b); opStoreI64(b, 8);
}

/* Helper H_NUMRES: (dst,a,b)->(); dst payload sudah berisi f64 hasil.
 * number+number integral -> TAG_NUM i64; selain itu TAG_DEC.
 * Kondisi dihitung SEBELUM menulis tag/payload dst, karena dst bisa saja
 * alias dengan operand kiri (mis. `a = a + 2`). */
static void buildNumRes(WBuf *b) {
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
static void dtPutConst(WBuf *b, uint32_t buf, uint32_t pos, int32_t ch) {
  opLocalGet(b, buf); opLocalGet(b, pos); opI32Add(b);
  opI32Const(b, ch); opStore8(b, 0);
  opLocalGet(b, pos); opI32Const(b, 1); opI32Add(b); opLocalSet(b, pos);
}
static void dtPutDbuf(WBuf *b, uint32_t buf, uint32_t pos, uint32_t dbuf,
                      uint32_t idx) {
  opLocalGet(b, buf); opLocalGet(b, pos); opI32Add(b);
  opLocalGet(b, dbuf); opLocalGet(b, idx); opI32Add(b); opLoad8U(b, 0);
  opStore8(b, 0);
  opLocalGet(b, pos); opI32Const(b, 1); opI32Add(b); opLocalSet(b, pos);
}
static void dtPutDigit(WBuf *b, uint32_t buf, uint32_t pos, uint32_t digit) {
  opLocalGet(b, buf); opLocalGet(b, pos); opI32Add(b);
  opLocalGet(b, digit); opI32Const(b, 48); opI32Add(b); opStore8(b, 0);
  opLocalGet(b, pos); opI32Const(b, 1); opI32Add(b); opLocalSet(b, pos);
}

/* Helper H_DECTEXT: (vPtr, outPair)->(); format %g 6 significant digits. */
static void buildDecText(WBuf *b) {
  uint32_t buf = 2, pos = 3, neg = 4, exp = 5, rounded = 6, i = 7,
           frac = 8, tmp = 9, dbuf = 10, eabs = 11, k = 12, digit = 13;
  uint32_t raw = 14, x = 15;
  opLocalGet(b, 0); opLoadI64(b, 8); opLocalSet(b, raw);
  opLocalGet(b, raw); opF64ReinterpretI64(b); opLocalSet(b, x);
  opLocalGet(b, raw); opI64Const(b, 0); opI64LtS(b); opLocalSet(b, neg);
  opLocalGet(b, x); opF64Abs(b); opLocalSet(b, x);

  /* nol */
  opLocalGet(b, x); opF64Const(b, 0.0); opF64Eq(b);
  opIf(b, 0x40);
  opI32Const(b, 16); opCall(b, H_ALLOC); opLocalSet(b, buf);
  opI32Const(b, 0); opLocalSet(b, pos);
  opLocalGet(b, neg); opIf(b, 0x40);
  dtPutConst(b, buf, pos, '-');
  opEnd(b);
  dtPutConst(b, buf, pos, '0');
  opLocalGet(b, 1); opLocalGet(b, buf); opStoreI32(b, 0);
  opLocalGet(b, 1); opLocalGet(b, pos); opStoreI32(b, 4);
  opReturn(b);
  opEnd(b);

  opI32Const(b, 0); opLocalSet(b, exp);
  /* while x >= 10: x /= 10; exp++ */
  opBlock(b, 0x40); opLoop(b, 0x40);
  opLocalGet(b, x); opF64Const(b, 10.0); opF64Lt(b); opBrIf(b, 1);
  opLocalGet(b, x); opF64Const(b, 10.0); opF64Div(b); opLocalSet(b, x);
  opLocalGet(b, exp); opI32Const(b, 1); opI32Add(b); opLocalSet(b, exp);
  opBr(b, 0);
  opEnd(b); opEnd(b);
  /* while x < 1: x *= 10; exp-- */
  opBlock(b, 0x40); opLoop(b, 0x40);
  opLocalGet(b, x); opF64Const(b, 1.0); opF64Ge(b); opBrIf(b, 1);
  opLocalGet(b, x); opF64Const(b, 10.0); opF64Mul(b); opLocalSet(b, x);
  opLocalGet(b, exp); opI32Const(b, 1); opI32Sub(b); opLocalSet(b, exp);
  opBr(b, 0);
  opEnd(b); opEnd(b);

  /* rounded = trunc(floor(x*100000 + 0.5)) */
  opLocalGet(b, x); opF64Const(b, 100000.0); opF64Mul(b);
  opF64Const(b, 0.5); opF64Add(b); opF64Floor(b);
  opI32TruncF64S(b); opLocalSet(b, rounded);
  opLocalGet(b, rounded); opI32Const(b, 1000000); opI32GeS(b);
  opIf(b, 0x40);
  opLocalGet(b, rounded); opI32Const(b, 10); opI32DivS(b); opLocalSet(b, rounded);
  opLocalGet(b, exp); opI32Const(b, 1); opI32Add(b); opLocalSet(b, exp);
  opEnd(b);

  /* ekstrak 6 digit ke dbuf */
  opI32Const(b, 8); opCall(b, H_ALLOC); opLocalSet(b, dbuf);
  opLocalGet(b, rounded); opLocalSet(b, tmp);
  opI32Const(b, 5); opLocalSet(b, i);
  opBlock(b, 0x40); opLoop(b, 0x40);
  opLocalGet(b, i); opI32Const(b, 0); opI32LtS(b); opBrIf(b, 1);
  opLocalGet(b, tmp); opI32Const(b, 10); opI32RemS(b); opLocalSet(b, digit);
  opLocalGet(b, dbuf); opLocalGet(b, i); opI32Add(b);
  opLocalGet(b, digit); opI32Const(b, 48); opI32Add(b); opStore8(b, 0);
  opLocalGet(b, tmp); opI32Const(b, 10); opI32DivS(b); opLocalSet(b, tmp);
  opLocalGet(b, i); opI32Const(b, 1); opI32Sub(b); opLocalSet(b, i);
  opBr(b, 0);
  opEnd(b); opEnd(b);

  opI32Const(b, 64); opCall(b, H_ALLOC); opLocalSet(b, buf);
  opI32Const(b, 0); opLocalSet(b, pos);
  opLocalGet(b, neg); opIf(b, 0x40);
  dtPutConst(b, buf, pos, '-');
  opEnd(b);

  /* frac = flag scientific (exp < -4 || exp >= 6) */
  opI32Const(b, 0); opLocalSet(b, frac);
  opLocalGet(b, exp); opI32Const(b, -4); opI32LtS(b);
  opIf(b, 0x40); opI32Const(b, 1); opLocalSet(b, frac); opEnd(b);
  opLocalGet(b, exp); opI32Const(b, 6); opI32GeS(b);
  opIf(b, 0x40); opI32Const(b, 1); opLocalSet(b, frac); opEnd(b);

  opLocalGet(b, frac); opIf(b, 0x40);
  /* ===== scientific ===== */
  opI32Const(b, 0); opLocalSet(b, i);
  dtPutDbuf(b, buf, pos, dbuf, i);
  opI32Const(b, 5); opLocalSet(b, k);
  opBlock(b, 0x40); opLoop(b, 0x40);
  opLocalGet(b, k); opI32Const(b, 0); opI32LeS(b); opBrIf(b, 1);
  opLocalGet(b, dbuf); opLocalGet(b, k); opI32Add(b); opLoad8U(b, 0);
  opI32Const(b, 48); opI32Ne(b); opBrIf(b, 1);
  opLocalGet(b, k); opI32Const(b, 1); opI32Sub(b); opLocalSet(b, k);
  opBr(b, 0);
  opEnd(b); opEnd(b);
  opLocalGet(b, k); opI32Const(b, 0); opI32GtS(b);
  opIf(b, 0x40);
  dtPutConst(b, buf, pos, '.');
  opI32Const(b, 1); opLocalSet(b, i);
  opBlock(b, 0x40); opLoop(b, 0x40);
  opLocalGet(b, i); opLocalGet(b, k); opI32GtS(b); opBrIf(b, 1);
  dtPutDbuf(b, buf, pos, dbuf, i);
  opLocalGet(b, i); opI32Const(b, 1); opI32Add(b); opLocalSet(b, i);
  opBr(b, 0);
  opEnd(b); opEnd(b);
  opEnd(b);
  dtPutConst(b, buf, pos, 'e');
  opLocalGet(b, exp); opI32Const(b, 0); opI32GeS(b);
  opIf(b, 0x40);
  dtPutConst(b, buf, pos, '+');
  opLocalGet(b, exp); opLocalSet(b, eabs);
  opElse(b);
  dtPutConst(b, buf, pos, '-');
  opI32Const(b, 0); opLocalGet(b, exp); opI32Sub(b); opLocalSet(b, eabs);
  opEnd(b);
  opLocalGet(b, eabs); opI32Const(b, 10); opI32GeS(b);
  opIf(b, 0x40);
  opLocalGet(b, eabs); opI32Const(b, 100); opI32GeS(b);
  opIf(b, 0x40);
  opLocalGet(b, eabs); opI32Const(b, 100); opI32DivS(b); opLocalSet(b, digit);
  dtPutDigit(b, buf, pos, digit);
  opLocalGet(b, eabs); opI32Const(b, 10); opI32DivS(b); opI32Const(b, 10); opI32RemS(b);
  opLocalSet(b, digit); dtPutDigit(b, buf, pos, digit);
  opLocalGet(b, eabs); opI32Const(b, 10); opI32RemS(b); opLocalSet(b, digit);
  dtPutDigit(b, buf, pos, digit);
  opElse(b);
  opLocalGet(b, eabs); opI32Const(b, 10); opI32DivS(b); opLocalSet(b, digit);
  dtPutDigit(b, buf, pos, digit);
  opLocalGet(b, eabs); opI32Const(b, 10); opI32RemS(b); opLocalSet(b, digit);
  dtPutDigit(b, buf, pos, digit);
  opEnd(b);
  opElse(b);
  dtPutConst(b, buf, pos, '0');
  opLocalGet(b, eabs); opLocalSet(b, digit);
  dtPutDigit(b, buf, pos, digit);
  opEnd(b);
  /* ===== fixed ===== */
  opElse(b);
  opLocalGet(b, exp); opI32Const(b, 0); opI32GeS(b);
  opIf(b, 0x40);
  /* exp >= 0: digit integer 0..exp */
  opI32Const(b, 0); opLocalSet(b, k);
  opBlock(b, 0x40); opLoop(b, 0x40);
  opLocalGet(b, k); opLocalGet(b, exp); opI32GtS(b); opBrIf(b, 1);
  dtPutDbuf(b, buf, pos, dbuf, k);
  opLocalGet(b, k); opI32Const(b, 1); opI32Add(b); opLocalSet(b, k);
  opBr(b, 0);
  opEnd(b); opEnd(b);
  /* k = end pecahan (buang nol belakang) */
  opI32Const(b, 5); opLocalSet(b, k);
  opBlock(b, 0x40); opLoop(b, 0x40);
  opLocalGet(b, k); opLocalGet(b, exp); opI32LeS(b); opBrIf(b, 1);
  opLocalGet(b, dbuf); opLocalGet(b, k); opI32Add(b); opLoad8U(b, 0);
  opI32Const(b, 48); opI32Ne(b); opBrIf(b, 1);
  opLocalGet(b, k); opI32Const(b, 1); opI32Sub(b); opLocalSet(b, k);
  opBr(b, 0);
  opEnd(b); opEnd(b);
  opLocalGet(b, k); opLocalGet(b, exp); opI32GtS(b);
  opIf(b, 0x40);
  dtPutConst(b, buf, pos, '.');
  opLocalGet(b, exp); opI32Const(b, 1); opI32Add(b); opLocalSet(b, i);
  opBlock(b, 0x40); opLoop(b, 0x40);
  opLocalGet(b, i); opLocalGet(b, k); opI32GtS(b); opBrIf(b, 1);
  dtPutDbuf(b, buf, pos, dbuf, i);
  opLocalGet(b, i); opI32Const(b, 1); opI32Add(b); opLocalSet(b, i);
  opBr(b, 0);
  opEnd(b); opEnd(b);
  opEnd(b);
  opElse(b);
  /* exp < 0: 0. + nol + digit */
  dtPutConst(b, buf, pos, '0');
  dtPutConst(b, buf, pos, '.');
  opI32Const(b, 0); opLocalGet(b, exp); opI32Sub(b); opI32Const(b, 1); opI32Sub(b);
  opLocalSet(b, eabs);
  opI32Const(b, 0); opLocalSet(b, k);
  opBlock(b, 0x40); opLoop(b, 0x40);
  opLocalGet(b, k); opLocalGet(b, eabs); opI32GeS(b); opBrIf(b, 1);
  dtPutConst(b, buf, pos, '0');
  opLocalGet(b, k); opI32Const(b, 1); opI32Add(b); opLocalSet(b, k);
  opBr(b, 0);
  opEnd(b); opEnd(b);
  opI32Const(b, 5); opLocalSet(b, k);
  opBlock(b, 0x40); opLoop(b, 0x40);
  opLocalGet(b, k); opI32Const(b, 0); opI32LeS(b); opBrIf(b, 1);
  opLocalGet(b, dbuf); opLocalGet(b, k); opI32Add(b); opLoad8U(b, 0);
  opI32Const(b, 48); opI32Ne(b); opBrIf(b, 1);
  opLocalGet(b, k); opI32Const(b, 1); opI32Sub(b); opLocalSet(b, k);
  opBr(b, 0);
  opEnd(b); opEnd(b);
  opI32Const(b, 0); opLocalSet(b, i);
  opBlock(b, 0x40); opLoop(b, 0x40);
  opLocalGet(b, i); opLocalGet(b, k); opI32GtS(b); opBrIf(b, 1);
  dtPutDbuf(b, buf, pos, dbuf, i);
  opLocalGet(b, i); opI32Const(b, 1); opI32Add(b); opLocalSet(b, i);
  opBr(b, 0);
  opEnd(b); opEnd(b);
  opEnd(b); /* exp >= 0 */
  opEnd(b); /* scientific */

  opLocalGet(b, 1); opLocalGet(b, buf); opStoreI32(b, 0);
  opLocalGet(b, 1); opLocalGet(b, pos); opStoreI32(b, 4);
}

static void buildFmtStr(WBuf *b) {
  uint32_t tmpcell = 6, src = 7, slen = 8, outlen = 9, pad = 10, i = 11,
           buf = 12, ch = 13, left = 14;

  opLocalGet(b, 2); opI32Const(b, 'c'); opI32Eq(b);
  opIf(b, 0x40);
  opI32Const(b, 8); opCall(b, H_ALLOC); opLocalSet(b, buf);
  opLocalGet(b, 1); opLoadI32(b, 0); opI32Const(b, TAG_NUM); opI32Eq(b);
  opIf(b, 0x40);
  opLocalGet(b, 1); opLoadI64(b, 8); opI32WrapI64(b); opLocalSet(b, ch);
  opElse(b);
  opLocalGet(b, 1); opLoadI32(b, 0); opI32Const(b, TAG_DEC); opI32Eq(b);
  opIf(b, 0x40);
  opLocalGet(b, 1); opLoadI64(b, 8); opF64ReinterpretI64(b);
  opI32TruncF64S(b); opLocalSet(b, ch);
  opElse(b);
  opLocalGet(b, 1); opLoadI32(b, 0); opI32Const(b, TAG_STR); opI32Eq(b);
  opIf(b, 0x40);
  opLocalGet(b, 1); opLoadI32(b, 4); opI32Eqz(b);
  opIf(b, 0x40);
  opI32Const(b, 0); opLocalSet(b, ch);
  opElse(b);
  opLocalGet(b, 1); opLoadI64(b, 8); opI32WrapI64(b);
  opLoad8U(b, 0); opLocalSet(b, ch);
  opEnd(b);
  opElse(b);
  opI32Const(b, 0); opLocalSet(b, ch);
  opEnd(b);
  opEnd(b);
  opEnd(b);
  opLocalGet(b, buf); opLocalGet(b, ch); opStore8(b, 0);
  opLocalGet(b, buf); opLocalSet(b, src);
  opI32Const(b, 1); opLocalSet(b, slen);
  opElse(b);
  /* %s: render dengan mode print (null -> undefined, string mentah). */
  opI32Const(b, 16); opCall(b, H_ALLOC); opLocalSet(b, tmpcell);
  opLocalGet(b, tmpcell); opLocalGet(b, 1); opI32Const(b, 1);
  opCall(b, H_RENDER);
  opLocalGet(b, tmpcell); opLoadI64(b, 8); opI32WrapI64(b); opLocalSet(b, src);
  opLocalGet(b, tmpcell); opLoadI32(b, 4); opLocalSet(b, slen);
  opEnd(b);

  /* %s mengikuti interpreter/Track A: render apa adanya tanpa width/prec.
   * %c memakai width/padding ala printf (presisi diabaikan). */
  opI32Const(b, 0); opLocalSet(b, pad);
  opLocalGet(b, 2); opI32Const(b, 'c'); opI32Eq(b);
  opLocalGet(b, 4); opLocalGet(b, slen); opI32GtS(b);
  opI32And(b);
  opIf(b, 0x40);
  opLocalGet(b, 4); opLocalGet(b, slen); opI32Sub(b); opLocalSet(b, pad);
  opEnd(b);
  opLocalGet(b, slen); opLocalGet(b, pad); opI32Add(b); opLocalSet(b, outlen);
  opLocalGet(b, outlen); opI32Const(b, 1); opI32Add(b); opCall(b, H_ALLOC);
  opLocalSet(b, buf);

  opLocalGet(b, 3); opI32Const(b, 1); opI32And(b); opLocalSet(b, left);
  /* offset salinan: kiri = 0, kanan = pad */
  opLocalGet(b, left);
  opIf(b, 0x7f);
  opI32Const(b, 0);
  opElse(b);
  opLocalGet(b, pad);
  opEnd(b);
  opLocalSet(b, tmpcell);
  opLocalGet(b, left); opI32Eqz(b);
  opIf(b, 0x40);
  opI32Const(b, 0); opLocalSet(b, i);
  opBlock(b, 0x40); opLoop(b, 0x40);
  opLocalGet(b, i); opLocalGet(b, pad); opI32GeS(b); opBrIf(b, 1);
  opLocalGet(b, buf); opLocalGet(b, i); opI32Add(b); opI32Const(b, ' ');
  opStore8(b, 0);
  opLocalGet(b, i); opI32Const(b, 1); opI32Add(b); opLocalSet(b, i);
  opBr(b, 0);
  opEnd(b); opEnd(b);
  opEnd(b);

  opI32Const(b, 0); opLocalSet(b, i);
  opBlock(b, 0x40); opLoop(b, 0x40);
  opLocalGet(b, i); opLocalGet(b, slen); opI32GeS(b); opBrIf(b, 1);
  opLocalGet(b, buf); opLocalGet(b, tmpcell); opI32Add(b);
  opLocalGet(b, i); opI32Add(b);
  opLocalGet(b, src); opLocalGet(b, i); opI32Add(b); opLoad8U(b, 0);
  opStore8(b, 0);
  opLocalGet(b, i); opI32Const(b, 1); opI32Add(b); opLocalSet(b, i);
  opBr(b, 0);
  opEnd(b); opEnd(b);

  opLocalGet(b, left);
  opIf(b, 0x40);
  opI32Const(b, 0); opLocalSet(b, i);
  opBlock(b, 0x40); opLoop(b, 0x40);
  opLocalGet(b, i); opLocalGet(b, pad); opI32GeS(b); opBrIf(b, 1);
  opLocalGet(b, buf); opLocalGet(b, slen); opI32Add(b);
  opLocalGet(b, i); opI32Add(b); opI32Const(b, ' ');
  opStore8(b, 0);
  opLocalGet(b, i); opI32Const(b, 1); opI32Add(b); opLocalSet(b, i);
  opBr(b, 0);
  opEnd(b); opEnd(b);
  opEnd(b);

  opLocalGet(b, 0); opI32Const(b, TAG_STR); opStoreI32(b, 0);
  opLocalGet(b, 0); opLocalGet(b, outlen); opStoreI32(b, 4);
  opLocalGet(b, 0); opLocalGet(b, buf); opI64ExtendI32U(b); opStoreI64(b, 8);
}

static void buildFmtInt(WBuf *b) {
  uint32_t dbuf = 6, buf = 7, pos = 8, digits = 9, prefix = 10, pad = 11,
           neg = 12, base = 13, upper = 14, i = 15, total = 16, zeroPad = 17,
           left = 18, alt = 19, signch = 20, digit = 21, altOct = 22,
           tmpi = 23;
  uint32_t val = 24, mag = 25, tmp = 26;

  /* base + upper */
  opI32Const(b, 10); opLocalSet(b, base);
  opI32Const(b, 0); opLocalSet(b, upper);
  opLocalGet(b, 2); opI32Const(b, 'x'); opI32Eq(b);
  opLocalGet(b, 2); opI32Const(b, 'X'); opI32Eq(b); opI32Or(b);
  opIf(b, 0x40);
  opI32Const(b, 16); opLocalSet(b, base);
  opLocalGet(b, 2); opI32Const(b, 'X'); opI32Eq(b); opLocalSet(b, upper);
  opEnd(b);
  opLocalGet(b, 2); opI32Const(b, 'o'); opI32Eq(b);
  opIf(b, 0x40);
  opI32Const(b, 8); opLocalSet(b, base);
  opEnd(b);

  /* ambil nilai numerik */
  opLocalGet(b, 1); opLoadI32(b, 0); opI32Const(b, TAG_NUM); opI32Eq(b);
  opIf(b, 0x40);
  opLocalGet(b, 1); opLoadI64(b, 8); opLocalSet(b, val);
  opElse(b);
  opLocalGet(b, 1); opLoadI32(b, 0); opI32Const(b, TAG_DEC); opI32Eq(b);
  opIf(b, 0x40);
  opLocalGet(b, 1); opLoadI64(b, 8); opF64ReinterpretI64(b);
  opI64TruncF64S(b); opLocalSet(b, val);
  opElse(b);
  opLocalGet(b, 1); opLoadI32(b, 0); opI32Const(b, TAG_BOOL); opI32Eq(b);
  opIf(b, 0x40);
  opLocalGet(b, 1); opLoadI64(b, 8); opLocalSet(b, val);
  opElse(b);
  opI64Const(b, 0); opLocalSet(b, val);
  opEnd(b);
  opEnd(b);
  opEnd(b);

  /* signed hanya untuk %d/%i */
  opI32Const(b, 0); opLocalSet(b, neg);
  opLocalGet(b, 2); opI32Const(b, 'd'); opI32Eq(b);
  opLocalGet(b, 2); opI32Const(b, 'i'); opI32Eq(b); opI32Or(b);
  opIf(b, 0x40);
  opLocalGet(b, val); opI64Const(b, 0); opI64LtS(b);
  opIf(b, 0x40);
  opI32Const(b, 1); opLocalSet(b, neg);
  opI64Const(b, 0); opLocalGet(b, val); opI64Sub(b); opLocalSet(b, mag);
  opElse(b);
  opLocalGet(b, val); opLocalSet(b, mag);
  opEnd(b);
  opElse(b);
  opLocalGet(b, val); opLocalSet(b, mag);
  opEnd(b);

  opI32Const(b, 80); opCall(b, H_ALLOC); opLocalSet(b, dbuf);
  opI32Const(b, 64); opLocalSet(b, pos);
  /* precision 0 + nilai 0 -> tanpa digit (perilaku printf) */
  opLocalGet(b, 5); opI32Const(b, 0); opI32Eq(b);
  opLocalGet(b, mag); opI64Eqz(b); opI32And(b);
  opIf(b, 0x40);
  opElse(b);
  opLocalGet(b, mag); opLocalSet(b, tmp);
  opBlock(b, 0x40); opLoop(b, 0x40);
  opLocalGet(b, tmp); opI64Const(b, 10); opI64RemU(b);
  opI32WrapI64(b); opLocalSet(b, digit);
  /* base bisa 8/10/16 */
  opLocalGet(b, base); opI32Const(b, 10); opI32Ne(b);
  opIf(b, 0x40);
  opLocalGet(b, tmp); opI64Const(b, 8); opI64RemU(b);
  opI32WrapI64(b); opLocalSet(b, digit);
  opLocalGet(b, base); opI32Const(b, 16); opI32Eq(b);
  opIf(b, 0x40);
  opLocalGet(b, tmp); opI64Const(b, 16); opI64RemU(b);
  opI32WrapI64(b); opLocalSet(b, digit);
  opEnd(b);
  opEnd(b);
  opLocalGet(b, pos); opI32Const(b, 1); opI32Sub(b); opLocalSet(b, pos);
  opLocalGet(b, dbuf); opLocalGet(b, pos); opI32Add(b);
  opLocalGet(b, digit); opI32Const(b, 10); opI32LtS(b);
  opIf(b, 0x7f);
  opLocalGet(b, digit); opI32Const(b, 48); opI32Add(b);
  opElse(b);
  opLocalGet(b, digit); opI32Const(b, 10); opI32Sub(b);
  opLocalGet(b, upper);
  opIf(b, 0x7f); opI32Const(b, 65); opElse(b); opI32Const(b, 97); opEnd(b);
  opI32Add(b);
  opEnd(b);
  opStore8(b, 0);
  opLocalGet(b, tmp);
  opLocalGet(b, base); opI64ExtendI32U(b);
  opI64DivU(b);
  opLocalSet(b, tmp);
  opLocalGet(b, tmp); opI64Const(b, 0); opI64Ne(b); opBrIf(b, 0);
  opEnd(b); opEnd(b);
  opEnd(b);

  opI32Const(b, 64); opLocalGet(b, pos); opI32Sub(b); opLocalSet(b, digits);
  /* zero padding presisi */
  opBlock(b, 0x40); opLoop(b, 0x40);
  opLocalGet(b, digits); opLocalGet(b, 5); opI32GeS(b); opBrIf(b, 1);
  opLocalGet(b, pos); opI32Const(b, 1); opI32Sub(b); opLocalSet(b, pos);
  opLocalGet(b, dbuf); opLocalGet(b, pos); opI32Add(b); opI32Const(b, '0');
  opStore8(b, 0);
  opLocalGet(b, digits); opI32Const(b, 1); opI32Add(b); opLocalSet(b, digits);
  opBr(b, 0);
  opEnd(b); opEnd(b);

  opI32Const(b, 0); opLocalSet(b, signch);
  opLocalGet(b, neg);
  opIf(b, 0x40);
  opI32Const(b, '-'); opLocalSet(b, signch);
  opElse(b);
  opLocalGet(b, 3); opI32Const(b, 2); opI32And(b);
  opIf(b, 0x40);
  opI32Const(b, '+'); opLocalSet(b, signch);
  opElse(b);
  opLocalGet(b, 3); opI32Const(b, 8); opI32And(b);
  opIf(b, 0x40); opI32Const(b, ' '); opLocalSet(b, signch); opEnd(b);
  opEnd(b);
  opEnd(b);

  opI32Const(b, 0); opLocalSet(b, prefix);
  opLocalGet(b, signch); opI32Const(b, 0); opI32Ne(b);
  opIf(b, 0x40); opI32Const(b, 1); opLocalSet(b, prefix); opEnd(b);
  opLocalGet(b, 3); opI32Const(b, 16); opI32And(b);
  opI32Const(b, 0); opI32Ne(b); opLocalSet(b, alt);
  opLocalGet(b, alt); opLocalGet(b, base); opI32Const(b, 16); opI32Eq(b);
  opI32And(b); opLocalGet(b, mag); opI64Eqz(b); opI32Eqz(b); opI32And(b);
  opIf(b, 0x40);
  opLocalGet(b, prefix); opI32Const(b, 2); opI32Add(b); opLocalSet(b, prefix);
  opEnd(b);
  opI32Const(b, 0); opLocalSet(b, altOct);
  opLocalGet(b, alt); opLocalGet(b, base); opI32Const(b, 8); opI32Eq(b);
  opI32And(b); opLocalGet(b, mag); opI64Eqz(b); opI32Eqz(b); opI32And(b);
  opIf(b, 0x40);
  opI32Const(b, 1); opLocalSet(b, altOct);
  opEnd(b);

  opLocalGet(b, prefix); opLocalGet(b, digits); opI32Add(b);
  opLocalGet(b, altOct); opI32Add(b); opLocalSet(b, total);
  opI32Const(b, 0); opLocalSet(b, pad);
  opLocalGet(b, 4); opLocalGet(b, total); opI32GtS(b);
  opIf(b, 0x40);
  opLocalGet(b, 4); opLocalGet(b, total); opI32Sub(b); opLocalSet(b, pad);
  opEnd(b);
  opI32Const(b, 0); opLocalSet(b, zeroPad);
  opLocalGet(b, 3); opI32Const(b, 4); opI32And(b);
  opI32Const(b, 0); opI32Ne(b);
  opLocalGet(b, 3); opI32Const(b, 1); opI32And(b); opI32Eqz(b); opI32And(b);
  opLocalGet(b, 5); opI32Const(b, 0); opI32LtS(b); opI32And(b);
  opIf(b, 0x40);
  opLocalGet(b, pad); opLocalSet(b, zeroPad);
  opI32Const(b, 0); opLocalSet(b, pad);
  opEnd(b);

  opLocalGet(b, total); opLocalGet(b, pad); opI32Add(b);
  opI32Const(b, 1); opI32Add(b); opCall(b, H_ALLOC); opLocalSet(b, buf);
  opI32Const(b, 0); opLocalSet(b, i);
  opLocalGet(b, 3); opI32Const(b, 1); opI32And(b); opLocalSet(b, left);
  opLocalGet(b, left); opI32Eqz(b);
  opIf(b, 0x40);
  opI32Const(b, 0); opLocalSet(b, tmpi);
  opBlock(b, 0x40); opLoop(b, 0x40);
  opLocalGet(b, tmpi); opLocalGet(b, pad); opI32GeS(b); opBrIf(b, 1);
  opLocalGet(b, buf); opLocalGet(b, i); opI32Add(b); opI32Const(b, ' ');
  opStore8(b, 0);
  opLocalGet(b, i); opI32Const(b, 1); opI32Add(b); opLocalSet(b, i);
  opLocalGet(b, tmpi); opI32Const(b, 1); opI32Add(b); opLocalSet(b, tmpi);
  opBr(b, 0);
  opEnd(b); opEnd(b);
  opEnd(b);

  opLocalGet(b, signch); opI32Const(b, 0); opI32Ne(b);
  opIf(b, 0x40);
  opLocalGet(b, buf); opLocalGet(b, i); opI32Add(b);
  opLocalGet(b, signch); opStore8(b, 0);
  opLocalGet(b, i); opI32Const(b, 1); opI32Add(b); opLocalSet(b, i);
  opEnd(b);
  opLocalGet(b, alt); opLocalGet(b, base); opI32Const(b, 16); opI32Eq(b);
  opI32And(b); opLocalGet(b, mag); opI64Eqz(b); opI32Eqz(b); opI32And(b);
  opIf(b, 0x40);
  opLocalGet(b, buf); opLocalGet(b, i); opI32Add(b); opI32Const(b, '0');
  opStore8(b, 0);
  opLocalGet(b, i); opI32Const(b, 1); opI32Add(b); opLocalSet(b, i);
  opLocalGet(b, buf); opLocalGet(b, i); opI32Add(b);
  opLocalGet(b, upper);
  opIf(b, 0x7f); opI32Const(b, 'X'); opElse(b); opI32Const(b, 'x'); opEnd(b);
  opStore8(b, 0);
  opLocalGet(b, i); opI32Const(b, 1); opI32Add(b); opLocalSet(b, i);
  opEnd(b);
  opLocalGet(b, altOct);
  opIf(b, 0x40);
  opLocalGet(b, buf); opLocalGet(b, i); opI32Add(b); opI32Const(b, '0');
  opStore8(b, 0);
  opLocalGet(b, i); opI32Const(b, 1); opI32Add(b); opLocalSet(b, i);
  opEnd(b);
  opI32Const(b, 0); opLocalSet(b, tmpi);
  opBlock(b, 0x40); opLoop(b, 0x40);
  opLocalGet(b, tmpi); opLocalGet(b, zeroPad); opI32GeS(b); opBrIf(b, 1);
  opLocalGet(b, buf); opLocalGet(b, i); opI32Add(b); opI32Const(b, '0');
  opStore8(b, 0);
  opLocalGet(b, i); opI32Const(b, 1); opI32Add(b); opLocalSet(b, i);
  opLocalGet(b, tmpi); opI32Const(b, 1); opI32Add(b); opLocalSet(b, tmpi);
  opBr(b, 0);
  opEnd(b); opEnd(b);

  opI32Const(b, 0); opLocalSet(b, tmpi);
  opBlock(b, 0x40); opLoop(b, 0x40);
  opLocalGet(b, tmpi); opLocalGet(b, digits); opI32GeS(b); opBrIf(b, 1);
  opLocalGet(b, buf); opLocalGet(b, i); opI32Add(b);
  opLocalGet(b, dbuf); opLocalGet(b, pos); opI32Add(b);
  opLocalGet(b, tmpi); opI32Add(b); opLoad8U(b, 0);
  opStore8(b, 0);
  opLocalGet(b, i); opI32Const(b, 1); opI32Add(b); opLocalSet(b, i);
  opLocalGet(b, tmpi); opI32Const(b, 1); opI32Add(b); opLocalSet(b, tmpi);
  opBr(b, 0);
  opEnd(b); opEnd(b);

  opLocalGet(b, left);
  opIf(b, 0x40);
  opI32Const(b, 0); opLocalSet(b, tmpi);
  opBlock(b, 0x40); opLoop(b, 0x40);
  opLocalGet(b, tmpi); opLocalGet(b, pad); opI32GeS(b); opBrIf(b, 1);
  opLocalGet(b, buf); opLocalGet(b, i); opI32Add(b); opI32Const(b, ' ');
  opStore8(b, 0);
  opLocalGet(b, i); opI32Const(b, 1); opI32Add(b); opLocalSet(b, i);
  opLocalGet(b, tmpi); opI32Const(b, 1); opI32Add(b); opLocalSet(b, tmpi);
  opBr(b, 0);
  opEnd(b); opEnd(b);
  opEnd(b);

  opLocalGet(b, 0); opI32Const(b, TAG_STR); opStoreI32(b, 0);
  opLocalGet(b, 0); opLocalGet(b, i); opStoreI32(b, 4);
  opLocalGet(b, 0); opLocalGet(b, buf); opI64ExtendI32U(b); opStoreI64(b, 8);
}

static void emitStoreChosenChar(WBuf *b, uint32_t bufLocal, uint32_t idxLocal,
                                uint32_t upperLocal, int32_t lower,
                                int32_t upperCh) {
  opLocalGet(b, bufLocal);
  opLocalGet(b, idxLocal);
  opI32Add(b);
  opLocalGet(b, upperLocal);
  opIf(b, 0x7f);
  opI32Const(b, upperCh);
  opElse(b);
  opI32Const(b, lower);
  opEnd(b);
  opStore8(b, 0);
  opLocalGet(b, idxLocal); opI32Const(b, 1); opI32Add(b);
  opLocalSet(b, idxLocal);
}

static void buildFmtFlt(WBuf *b) {
  uint32_t dbuf = 6, out = 7, finalBuf = 8, i = 9, len = 10, intLen = 11,
           dotPos = 12, signch = 13, pad = 14, zeroPad = 15, left = 16,
           exp = 17, prec2 = 18, sci = 19, upper = 21, tmpi = 22,
           digit = 23, carry = 24, total = 25, neg = 26;
  uint32_t x = 27, y = 28, frac = 29, pow = 30;

  /* nilai numerik -> f64 */
  opLocalGet(b, 1); opLoadI32(b, 0); opI32Const(b, TAG_NUM); opI32Eq(b);
  opIf(b, 0x40);
  opLocalGet(b, 1); opLoadI64(b, 8); opF64ConvertI64S(b); opLocalSet(b, x);
  opElse(b);
  opLocalGet(b, 1); opLoadI32(b, 0); opI32Const(b, TAG_DEC); opI32Eq(b);
  opIf(b, 0x40);
  opLocalGet(b, 1); opLoadI64(b, 8); opF64ReinterpretI64(b); opLocalSet(b, x);
  opElse(b);
  opF64Const(b, 0.0); opLocalSet(b, x);
  opEnd(b);
  opEnd(b);

  opI32Const(b, 0); opLocalSet(b, neg);
  opLocalGet(b, x); opF64Const(b, 0.0); opF64Lt(b);
  opIf(b, 0x40);
  opI32Const(b, 1); opLocalSet(b, neg);
  opLocalGet(b, x); opF64Neg(b); opLocalSet(b, x);
  opEnd(b);

  /* spec uppercase */
  opLocalGet(b, 2); opI32Const(b, 'F'); opI32Eq(b);
  opLocalGet(b, 2); opI32Const(b, 'E'); opI32Eq(b); opI32Or(b);
  opLocalGet(b, 2); opI32Const(b, 'G'); opI32Eq(b); opI32Or(b);
  opLocalSet(b, upper);

  /* NaN / Inf: format langsung agar tidak masuk loop ekstraksi digit */
  opLocalGet(b, x); opLocalGet(b, x); opF64Ne(b);
  opLocalGet(b, x); opF64Const(b, INFINITY); opF64Eq(b);
  opI32Or(b);
  opIf(b, 0x40);
  opI32Const(b, 0); opLocalSet(b, signch);
  opLocalGet(b, neg);
  opIf(b, 0x40);
  opI32Const(b, '-'); opLocalSet(b, signch);
  opElse(b);
  opLocalGet(b, 3); opI32Const(b, 2); opI32And(b);
  opIf(b, 0x40);
  opI32Const(b, '+'); opLocalSet(b, signch);
  opElse(b);
  opLocalGet(b, 3); opI32Const(b, 8); opI32And(b);
  opIf(b, 0x40);
  opI32Const(b, ' '); opLocalSet(b, signch);
  opEnd(b);
  opEnd(b);
  opEnd(b);
  opI32Const(b, 3); opLocalSet(b, total);
  opLocalGet(b, signch); opI32Const(b, 0); opI32Ne(b);
  opIf(b, 0x40);
  opLocalGet(b, total); opI32Const(b, 1); opI32Add(b); opLocalSet(b, total);
  opEnd(b);
  opI32Const(b, 0); opLocalSet(b, pad);
  opLocalGet(b, 4); opLocalGet(b, total); opI32GtS(b);
  opIf(b, 0x40);
  opLocalGet(b, 4); opLocalGet(b, total); opI32Sub(b); opLocalSet(b, pad);
  opEnd(b);
  opLocalGet(b, total); opLocalGet(b, pad); opI32Add(b);
  opI32Const(b, 1); opI32Add(b); opCall(b, H_ALLOC);
  opLocalSet(b, finalBuf);
  opI32Const(b, 0); opLocalSet(b, i);
  opLocalGet(b, 3); opI32Const(b, 1); opI32And(b); opLocalSet(b, left);
  opLocalGet(b, left); opI32Eqz(b);
  opIf(b, 0x40);
  opI32Const(b, 0); opLocalSet(b, tmpi);
  opBlock(b, 0x40); opLoop(b, 0x40);
  opLocalGet(b, tmpi); opLocalGet(b, pad); opI32GeS(b); opBrIf(b, 1);
  opLocalGet(b, finalBuf); opLocalGet(b, i); opI32Add(b); opI32Const(b, ' ');
  opStore8(b, 0);
  opLocalGet(b, i); opI32Const(b, 1); opI32Add(b); opLocalSet(b, i);
  opLocalGet(b, tmpi); opI32Const(b, 1); opI32Add(b); opLocalSet(b, tmpi);
  opBr(b, 0);
  opEnd(b); opEnd(b);
  opEnd(b);
  opLocalGet(b, signch); opI32Const(b, 0); opI32Ne(b);
  opIf(b, 0x40);
  opLocalGet(b, finalBuf); opLocalGet(b, i); opI32Add(b);
  opLocalGet(b, signch); opStore8(b, 0);
  opLocalGet(b, i); opI32Const(b, 1); opI32Add(b); opLocalSet(b, i);
  opEnd(b);
  opLocalGet(b, x); opLocalGet(b, x); opF64Ne(b);
  opIf(b, 0x40);
  emitStoreChosenChar(b, finalBuf, i, upper, 'n', 'N');
  emitStoreChosenChar(b, finalBuf, i, upper, 'a', 'A');
  emitStoreChosenChar(b, finalBuf, i, upper, 'n', 'N');
  opElse(b);
  emitStoreChosenChar(b, finalBuf, i, upper, 'i', 'I');
  emitStoreChosenChar(b, finalBuf, i, upper, 'n', 'N');
  emitStoreChosenChar(b, finalBuf, i, upper, 'f', 'F');
  opEnd(b);
  opLocalGet(b, left);
  opIf(b, 0x40);
  opI32Const(b, 0); opLocalSet(b, tmpi);
  opBlock(b, 0x40); opLoop(b, 0x40);
  opLocalGet(b, tmpi); opLocalGet(b, pad); opI32GeS(b); opBrIf(b, 1);
  opLocalGet(b, finalBuf); opLocalGet(b, i); opI32Add(b); opI32Const(b, ' ');
  opStore8(b, 0);
  opLocalGet(b, i); opI32Const(b, 1); opI32Add(b); opLocalSet(b, i);
  opLocalGet(b, tmpi); opI32Const(b, 1); opI32Add(b); opLocalSet(b, tmpi);
  opBr(b, 0);
  opEnd(b); opEnd(b);
  opEnd(b);
  opLocalGet(b, 0); opI32Const(b, TAG_STR); opStoreI32(b, 0);
  opLocalGet(b, 0); opLocalGet(b, i); opStoreI32(b, 4);
  opLocalGet(b, 0); opLocalGet(b, finalBuf); opI64ExtendI32U(b);
  opStoreI64(b, 8);
  opReturn(b);
  opEnd(b);

  /* presisi default 6; g/G: 0 -> 1; batasi 60 digit */
  opLocalGet(b, 5); opI32Const(b, 0); opI32LtS(b);
  opIf(b, 0x40);
  opI32Const(b, 6); opLocalSet(b, prec2);
  opElse(b);
  opLocalGet(b, 5); opLocalSet(b, prec2);
  opEnd(b);
  opLocalGet(b, 2); opI32Const(b, 'g'); opI32Eq(b);
  opLocalGet(b, 2); opI32Const(b, 'G'); opI32Eq(b); opI32Or(b);
  opLocalGet(b, prec2); opI32Eqz(b); opI32And(b);
  opIf(b, 0x40); opI32Const(b, 1); opLocalSet(b, prec2); opEnd(b);
  opLocalGet(b, prec2); opI32Const(b, 60); opI32GtS(b);
  opIf(b, 0x40); opI32Const(b, 60); opLocalSet(b, prec2); opEnd(b);

  /* tentukan scientific/fixed dan presisi digit pecahan */
  opI32Const(b, 0); opLocalSet(b, sci);
  opLocalGet(b, 2); opI32Const(b, 'e'); opI32Eq(b);
  opLocalGet(b, 2); opI32Const(b, 'E'); opI32Eq(b); opI32Or(b);
  opIf(b, 0x40); opI32Const(b, 1); opLocalSet(b, sci); opEnd(b);

  opLocalGet(b, 2); opI32Const(b, 'g'); opI32Eq(b);
  opLocalGet(b, 2); opI32Const(b, 'G'); opI32Eq(b); opI32Or(b);
  opIf(b, 0x40);
  /* exp = floor(log10(x)) */
  opI32Const(b, 0); opLocalSet(b, exp);
  opLocalGet(b, x); opF64Const(b, 0.0); opF64Eq(b);
  opIf(b, 0x40);
  opElse(b);
  opLocalGet(b, x); opLocalSet(b, y);
  opBlock(b, 0x40); opLoop(b, 0x40);
  opLocalGet(b, y); opF64Const(b, 10.0); opF64Lt(b); opBrIf(b, 1);
  opLocalGet(b, y); opF64Const(b, 10.0); opF64Div(b); opLocalSet(b, y);
  opLocalGet(b, exp); opI32Const(b, 1); opI32Add(b); opLocalSet(b, exp);
  opBr(b, 0);
  opEnd(b); opEnd(b);
  opBlock(b, 0x40); opLoop(b, 0x40);
  opLocalGet(b, y); opF64Const(b, 1.0); opF64Ge(b); opBrIf(b, 1);
  opLocalGet(b, y); opF64Const(b, 10.0); opF64Mul(b); opLocalSet(b, y);
  opLocalGet(b, exp); opI32Const(b, 1); opI32Sub(b); opLocalSet(b, exp);
  opBr(b, 0);
  opEnd(b); opEnd(b);
  opEnd(b);
  opLocalGet(b, exp); opI32Const(b, -4); opI32LtS(b);
  opLocalGet(b, exp); opLocalGet(b, prec2); opI32GeS(b); opI32Or(b);
  opIf(b, 0x40); opI32Const(b, 1); opLocalSet(b, sci); opEnd(b);
  opEnd(b);

  /* p = digit setelah titik */
  opLocalGet(b, sci);
  opIf(b, 0x40);
  opLocalGet(b, 2); opI32Const(b, 'g'); opI32Eq(b);
  opLocalGet(b, 2); opI32Const(b, 'G'); opI32Eq(b); opI32Or(b);
  opIf(b, 0x40);
  opLocalGet(b, prec2); opI32Const(b, 1); opI32Sub(b); opLocalSet(b, prec2);
  opEnd(b);
  opElse(b);
  opLocalGet(b, 2); opI32Const(b, 'g'); opI32Eq(b);
  opLocalGet(b, 2); opI32Const(b, 'G'); opI32Eq(b); opI32Or(b);
  opIf(b, 0x40);
  opLocalGet(b, prec2); opI32Const(b, 1); opI32Sub(b);
  opLocalGet(b, exp); opI32Sub(b); opLocalSet(b, prec2);
  opLocalGet(b, prec2); opI32Const(b, 0); opI32LtS(b);
  opIf(b, 0x40); opI32Const(b, 0); opLocalSet(b, prec2); opEnd(b);
  opEnd(b);
  opEnd(b);

  opI32Const(b, 128); opCall(b, H_ALLOC); opLocalSet(b, dbuf);
  opI32Const(b, 640); opCall(b, H_ALLOC); opLocalSet(b, out);
  opI32Const(b, 0); opLocalSet(b, len);
  opI32Const(b, -1); opLocalSet(b, dotPos);

  opLocalGet(b, sci);
  opIf(b, 0x40);
  /* ===== scientific ===== */
  opI32Const(b, 0); opLocalSet(b, exp);
  opLocalGet(b, x); opF64Const(b, 0.0); opF64Eq(b);
  opIf(b, 0x40);
  opF64Const(b, 0.0); opLocalSet(b, y);
  opElse(b);
  opLocalGet(b, x); opLocalSet(b, y);
  opBlock(b, 0x40); opLoop(b, 0x40);
  opLocalGet(b, y); opF64Const(b, 10.0); opF64Lt(b); opBrIf(b, 1);
  opLocalGet(b, y); opF64Const(b, 10.0); opF64Div(b); opLocalSet(b, y);
  opLocalGet(b, exp); opI32Const(b, 1); opI32Add(b); opLocalSet(b, exp);
  opBr(b, 0);
  opEnd(b); opEnd(b);
  opBlock(b, 0x40); opLoop(b, 0x40);
  opLocalGet(b, y); opF64Const(b, 1.0); opF64Ge(b); opBrIf(b, 1);
  opLocalGet(b, y); opF64Const(b, 10.0); opF64Mul(b); opLocalSet(b, y);
  opLocalGet(b, exp); opI32Const(b, 1); opI32Sub(b); opLocalSet(b, exp);
  opBr(b, 0);
  opEnd(b); opEnd(b);
  opEnd(b);

  /* digit = p+1 */
  opI32Const(b, 0); opLocalSet(b, i);
  opBlock(b, 0x40); opLoop(b, 0x40);
  opLocalGet(b, i); opLocalGet(b, prec2); opI32GtS(b); opBrIf(b, 1);
  opLocalGet(b, y); opI32TruncF64S(b); opLocalSet(b, digit);
  opLocalGet(b, digit); opI32Const(b, 9); opI32GtS(b);
  opIf(b, 0x40); opI32Const(b, 9); opLocalSet(b, digit); opEnd(b);
  opLocalGet(b, dbuf); opLocalGet(b, i); opI32Add(b);
  opLocalGet(b, digit); opI32Const(b, 48); opI32Add(b); opStore8(b, 0);
  opLocalGet(b, y); opLocalGet(b, digit); opF64ConvertI32S(b); opF64Sub(b);
  opF64Const(b, 10.0); opF64Mul(b); opLocalSet(b, y);
  opLocalGet(b, i); opI32Const(b, 1); opI32Add(b); opLocalSet(b, i);
  opBr(b, 0);
  opEnd(b); opEnd(b);

  /* pembulatan digit terakhir (round-half-even seperti snprintf) */
  opLocalGet(b, y); opF64Const(b, 5.0); opF64Gt(b);
  opLocalGet(b, y); opF64Const(b, 5.0); opF64Eq(b);
  opLocalGet(b, dbuf); opLocalGet(b, prec2); opI32Add(b); opLoad8U(b, 0);
  opI32Const(b, 1); opI32And(b);
  opI32And(b);
  opI32Or(b);
  opLocalSet(b, carry);
  opLocalGet(b, prec2); opLocalSet(b, i);
  opBlock(b, 0x40); opLoop(b, 0x40);
  opLocalGet(b, carry); opI32Eqz(b); opBrIf(b, 1);
  opLocalGet(b, i); opI32Const(b, 0); opI32LtS(b); opBrIf(b, 1);
  opLocalGet(b, dbuf); opLocalGet(b, i); opI32Add(b); opLoad8U(b, 0);
  opI32Const(b, '9'); opI32Eq(b);
  opIf(b, 0x40);
  opLocalGet(b, dbuf); opLocalGet(b, i); opI32Add(b); opI32Const(b, '0');
  opStore8(b, 0);
  opLocalGet(b, i); opI32Const(b, 1); opI32Sub(b); opLocalSet(b, i);
  opElse(b);
  opLocalGet(b, dbuf); opLocalGet(b, i); opI32Add(b);
  opLocalGet(b, dbuf); opLocalGet(b, i); opI32Add(b); opLoad8U(b, 0);
  opI32Const(b, 1); opI32Add(b); opStore8(b, 0);
  opI32Const(b, 0); opLocalSet(b, carry);
  opEnd(b);
  opBr(b, 0);
  opEnd(b); opEnd(b);
  opLocalGet(b, carry);
  opIf(b, 0x40);
  opLocalGet(b, dbuf); opI32Const(b, '1'); opStore8(b, 0);
  opI32Const(b, 1); opLocalSet(b, i);
  opBlock(b, 0x40); opLoop(b, 0x40);
  opLocalGet(b, i); opLocalGet(b, prec2); opI32GtS(b); opBrIf(b, 1);
  opLocalGet(b, dbuf); opLocalGet(b, i); opI32Add(b); opI32Const(b, '0');
  opStore8(b, 0);
  opLocalGet(b, i); opI32Const(b, 1); opI32Add(b); opLocalSet(b, i);
  opBr(b, 0);
  opEnd(b); opEnd(b);
  opLocalGet(b, exp); opI32Const(b, 1); opI32Add(b); opLocalSet(b, exp);
  opEnd(b);

  /* body: d[.ddd] */
  opLocalGet(b, out); opLocalGet(b, dbuf); opLoad8U(b, 0); opStore8(b, 0);
  opI32Const(b, 1); opLocalSet(b, len);
  opLocalGet(b, prec2); opI32Const(b, 0); opI32GtS(b);
  opIf(b, 0x40);
  opLocalGet(b, out); opI32Const(b, 1); opI32Add(b); opI32Const(b, '.');
  opStore8(b, 0);
  opI32Const(b, 1); opLocalSet(b, dotPos);
  opI32Const(b, 1); opLocalSet(b, i);
  opBlock(b, 0x40); opLoop(b, 0x40);
  opLocalGet(b, i); opLocalGet(b, prec2); opI32GtS(b); opBrIf(b, 1);
  opLocalGet(b, out); opLocalGet(b, i); opI32Add(b); opI32Const(b, 1);
  opI32Add(b);
  opLocalGet(b, dbuf); opLocalGet(b, i); opI32Add(b); opLoad8U(b, 0);
  opStore8(b, 0);
  opLocalGet(b, i); opI32Const(b, 1); opI32Add(b); opLocalSet(b, i);
  opBr(b, 0);
  opEnd(b); opEnd(b);
  opLocalGet(b, prec2); opI32Const(b, 2); opI32Add(b); opLocalSet(b, len);
  opEnd(b);

  /* g/G: buang nol pecahan */
  opLocalGet(b, 2); opI32Const(b, 'g'); opI32Eq(b);
  opLocalGet(b, 2); opI32Const(b, 'G'); opI32Eq(b); opI32Or(b);
  opLocalGet(b, 3); opI32Const(b, 16); opI32And(b); opI32Eqz(b);
  opI32And(b);
  opIf(b, 0x40);
  opBlock(b, 0x40); opLoop(b, 0x40);
  opLocalGet(b, len); opLocalGet(b, dotPos); opI32Const(b, 1); opI32Add(b);
  opI32LeS(b); opBrIf(b, 1);
  opLocalGet(b, out); opLocalGet(b, len); opI32Add(b); opI32Const(b, 1);
  opI32Sub(b); opLoad8U(b, 0); opI32Const(b, '0'); opI32Ne(b); opBrIf(b, 1);
  opLocalGet(b, len); opI32Const(b, 1); opI32Sub(b); opLocalSet(b, len);
  opBr(b, 0);
  opEnd(b); opEnd(b);
  opLocalGet(b, len); opLocalGet(b, dotPos); opI32Const(b, 1); opI32Add(b);
  opI32Eq(b);
  opIf(b, 0x40); opLocalGet(b, dotPos); opLocalSet(b, len); opEnd(b);
  opEnd(b);

  /* eksponen */
  opLocalGet(b, out); opLocalGet(b, len); opI32Add(b);
  opLocalGet(b, upper);
  opIf(b, 0x7f); opI32Const(b, 'E'); opElse(b); opI32Const(b, 'e'); opEnd(b);
  opStore8(b, 0);
  opLocalGet(b, len); opI32Const(b, 1); opI32Add(b); opLocalSet(b, len);
  opLocalGet(b, exp); opI32Const(b, 0); opI32GeS(b);
  opIf(b, 0x40);
  opLocalGet(b, out); opLocalGet(b, len); opI32Add(b); opI32Const(b, '+');
  opStore8(b, 0);
  opLocalGet(b, exp); opLocalSet(b, total);
  opElse(b);
  opLocalGet(b, out); opLocalGet(b, len); opI32Add(b); opI32Const(b, '-');
  opStore8(b, 0);
  opI32Const(b, 0); opLocalGet(b, exp); opI32Sub(b); opLocalSet(b, total);
  opEnd(b);
  opLocalGet(b, len); opI32Const(b, 1); opI32Add(b); opLocalSet(b, len);
  opI32Const(b, 8); opLocalSet(b, tmpi);
  opBlock(b, 0x40); opLoop(b, 0x40);
  opLocalGet(b, total); opI32Eqz(b); opBrIf(b, 1);
  opLocalGet(b, tmpi); opI32Const(b, 1); opI32Sub(b); opLocalSet(b, tmpi);
  opLocalGet(b, dbuf); opLocalGet(b, tmpi); opI32Add(b);
  opLocalGet(b, total); opI32Const(b, 10); opI32RemS(b); opI32Const(b, 48);
  opI32Add(b); opStore8(b, 0);
  opLocalGet(b, total); opI32Const(b, 10); opI32DivS(b); opLocalSet(b, total);
  opBr(b, 0);
  opEnd(b); opEnd(b);
  opBlock(b, 0x40); opLoop(b, 0x40);
  opI32Const(b, 8); opLocalGet(b, tmpi); opI32Sub(b); opI32Const(b, 2);
  opI32GeS(b); opBrIf(b, 1);
  opLocalGet(b, tmpi); opI32Const(b, 1); opI32Sub(b); opLocalSet(b, tmpi);
  opLocalGet(b, dbuf); opLocalGet(b, tmpi); opI32Add(b); opI32Const(b, '0');
  opStore8(b, 0);
  opBr(b, 0);
  opEnd(b); opEnd(b);
  opLocalGet(b, tmpi); opLocalSet(b, i);
  opBlock(b, 0x40); opLoop(b, 0x40);
  opLocalGet(b, i); opI32Const(b, 8); opI32GeS(b); opBrIf(b, 1);
  opLocalGet(b, out); opLocalGet(b, len); opI32Add(b);
  opLocalGet(b, dbuf); opLocalGet(b, i); opI32Add(b); opLoad8U(b, 0);
  opStore8(b, 0);
  opLocalGet(b, len); opI32Const(b, 1); opI32Add(b); opLocalSet(b, len);
  opLocalGet(b, i); opI32Const(b, 1); opI32Add(b); opLocalSet(b, i);
  opBr(b, 0);
  opEnd(b); opEnd(b);
  opElse(b);
  /* ===== fixed ===== */
  opLocalGet(b, x); opF64Trunc(b); opLocalSet(b, y);
  opLocalGet(b, x); opLocalGet(b, y); opF64Sub(b); opLocalSet(b, frac);
  opI32Const(b, 0); opLocalSet(b, intLen);
  opLocalGet(b, y); opF64Const(b, 0.0); opF64Eq(b);
  opIf(b, 0x40);
  opLocalGet(b, out); opI32Const(b, '0'); opStore8(b, 0);
  opI32Const(b, 1); opLocalSet(b, intLen);
  opElse(b);
  opF64Const(b, 1.0); opLocalSet(b, pow);
  opBlock(b, 0x40); opLoop(b, 0x40);
  opLocalGet(b, pow); opF64Const(b, 10.0); opF64Mul(b); opLocalGet(b, y);
  opF64Le(b); opI32Eqz(b); opBrIf(b, 1);
  opLocalGet(b, pow); opF64Const(b, 10.0); opF64Mul(b); opLocalSet(b, pow);
  opBr(b, 0);
  opEnd(b); opEnd(b);
  opBlock(b, 0x40); opLoop(b, 0x40);
  opLocalGet(b, pow); opF64Const(b, 1.0); opF64Lt(b); opBrIf(b, 1);
  opLocalGet(b, y); opLocalGet(b, pow); opF64Div(b); opF64Floor(b);
  opI32TruncF64S(b); opLocalSet(b, digit);
  opLocalGet(b, out); opLocalGet(b, intLen); opI32Add(b);
  opLocalGet(b, digit); opI32Const(b, 48); opI32Add(b); opStore8(b, 0);
  opLocalGet(b, intLen); opI32Const(b, 1); opI32Add(b); opLocalSet(b, intLen);
  opLocalGet(b, y); opLocalGet(b, digit); opF64ConvertI32S(b);
  opLocalGet(b, pow); opF64Mul(b); opF64Sub(b); opLocalSet(b, y);
  opLocalGet(b, pow); opF64Const(b, 10.0); opF64Div(b); opLocalSet(b, pow);
  opBr(b, 0);
  opEnd(b); opEnd(b);
  opEnd(b);

  opLocalGet(b, intLen); opLocalSet(b, len);
  opLocalGet(b, intLen); opLocalSet(b, dotPos);
  opLocalGet(b, prec2); opI32Const(b, 0); opI32GtS(b);
  opLocalGet(b, 3); opI32Const(b, 16); opI32And(b); opI32Const(b, 0); opI32Ne(b);
  opI32Or(b);
  opIf(b, 0x40);
  opLocalGet(b, out); opLocalGet(b, len); opI32Add(b); opI32Const(b, '.');
  opStore8(b, 0);
  opLocalGet(b, len); opI32Const(b, 1); opI32Add(b); opLocalSet(b, len);
  opEnd(b);

  opI32Const(b, 0); opLocalSet(b, i);
  opBlock(b, 0x40); opLoop(b, 0x40);
  opLocalGet(b, i); opLocalGet(b, prec2); opI32GeS(b); opBrIf(b, 1);
  opLocalGet(b, frac); opF64Const(b, 10.0); opF64Mul(b); opLocalSet(b, frac);
  opLocalGet(b, frac); opI32TruncF64S(b); opLocalSet(b, digit);
  opLocalGet(b, digit); opI32Const(b, 9); opI32GtS(b);
  opIf(b, 0x40); opI32Const(b, 9); opLocalSet(b, digit); opEnd(b);
  opLocalGet(b, out); opLocalGet(b, len); opI32Add(b);
  opLocalGet(b, digit); opI32Const(b, 48); opI32Add(b); opStore8(b, 0);
  opLocalGet(b, len); opI32Const(b, 1); opI32Add(b); opLocalSet(b, len);
  opLocalGet(b, frac); opLocalGet(b, digit); opF64ConvertI32S(b); opF64Sub(b);
  opLocalSet(b, frac);
  opLocalGet(b, i); opI32Const(b, 1); opI32Add(b); opLocalSet(b, i);
  opBr(b, 0);
  opEnd(b); opEnd(b);

  /* pembulatan + carry ke integer (round-half-even) */
  opLocalGet(b, len); opI32Const(b, 1); opI32Sub(b); opLocalSet(b, i);
  opLocalGet(b, i); opLocalGet(b, dotPos); opI32Eq(b);
  opIf(b, 0x40);
  opLocalGet(b, i); opI32Const(b, 1); opI32Sub(b); opLocalSet(b, i);
  opEnd(b);
  opLocalGet(b, frac); opF64Const(b, 0.5); opF64Gt(b);
  opLocalGet(b, frac); opF64Const(b, 0.5); opF64Eq(b);
  opLocalGet(b, out); opLocalGet(b, i); opI32Add(b); opLoad8U(b, 0);
  opI32Const(b, 1); opI32And(b);
  opI32And(b);
  opI32Or(b);
  opLocalSet(b, carry);
  opLocalGet(b, len); opI32Const(b, 1); opI32Sub(b); opLocalSet(b, i);
  opBlock(b, 0x40); opLoop(b, 0x40);
  opLocalGet(b, carry); opI32Eqz(b); opBrIf(b, 1);
  opLocalGet(b, i); opI32Const(b, 0); opI32LtS(b); opBrIf(b, 1);
  opLocalGet(b, i); opLocalGet(b, dotPos); opI32Eq(b);
  opIf(b, 0x40);
  opLocalGet(b, i); opI32Const(b, 1); opI32Sub(b); opLocalSet(b, i);
  opBr(b, 1);
  opEnd(b);
  opLocalGet(b, out); opLocalGet(b, i); opI32Add(b); opLoad8U(b, 0);
  opI32Const(b, '9'); opI32Eq(b);
  opIf(b, 0x40);
  opLocalGet(b, out); opLocalGet(b, i); opI32Add(b); opI32Const(b, '0');
  opStore8(b, 0);
  opLocalGet(b, i); opI32Const(b, 1); opI32Sub(b); opLocalSet(b, i);
  opElse(b);
  opLocalGet(b, out); opLocalGet(b, i); opI32Add(b);
  opLocalGet(b, out); opLocalGet(b, i); opI32Add(b); opLoad8U(b, 0);
  opI32Const(b, 1); opI32Add(b); opStore8(b, 0);
  opI32Const(b, 0); opLocalSet(b, carry);
  opEnd(b);
  opBr(b, 0);
  opEnd(b); opEnd(b);
  opLocalGet(b, carry);
  opIf(b, 0x40);
  opLocalGet(b, len); opLocalSet(b, tmpi);
  opBlock(b, 0x40); opLoop(b, 0x40);
  opLocalGet(b, tmpi); opI32Const(b, 0); opI32LeS(b); opBrIf(b, 1);
  opLocalGet(b, out); opLocalGet(b, tmpi); opI32Add(b);
  opLocalGet(b, out); opLocalGet(b, tmpi); opI32Add(b); opI32Const(b, 1);
  opI32Sub(b); opLoad8U(b, 0); opStore8(b, 0);
  opLocalGet(b, tmpi); opI32Const(b, 1); opI32Sub(b); opLocalSet(b, tmpi);
  opBr(b, 0);
  opEnd(b); opEnd(b);
  opLocalGet(b, out); opI32Const(b, '1'); opStore8(b, 0);
  opLocalGet(b, len); opI32Const(b, 1); opI32Add(b); opLocalSet(b, len);
  opLocalGet(b, intLen); opI32Const(b, 1); opI32Add(b); opLocalSet(b, intLen);
  opLocalGet(b, dotPos); opI32Const(b, 1); opI32Add(b); opLocalSet(b, dotPos);
  opEnd(b);

  /* g/G: buang nol pecahan */
  opLocalGet(b, 2); opI32Const(b, 'g'); opI32Eq(b);
  opLocalGet(b, 2); opI32Const(b, 'G'); opI32Eq(b); opI32Or(b);
  opLocalGet(b, 3); opI32Const(b, 16); opI32And(b); opI32Eqz(b);
  opI32And(b);
  opIf(b, 0x40);
  opBlock(b, 0x40); opLoop(b, 0x40);
  opLocalGet(b, len); opLocalGet(b, dotPos); opI32Const(b, 1); opI32Add(b);
  opI32LeS(b); opBrIf(b, 1);
  opLocalGet(b, out); opLocalGet(b, len); opI32Add(b); opI32Const(b, 1);
  opI32Sub(b); opLoad8U(b, 0); opI32Const(b, '0'); opI32Ne(b); opBrIf(b, 1);
  opLocalGet(b, len); opI32Const(b, 1); opI32Sub(b); opLocalSet(b, len);
  opBr(b, 0);
  opEnd(b); opEnd(b);
  opLocalGet(b, len); opLocalGet(b, dotPos); opI32Const(b, 1); opI32Add(b);
  opI32Eq(b);
  opIf(b, 0x40); opLocalGet(b, dotPos); opLocalSet(b, len); opEnd(b);
  opEnd(b);
  opEnd(b);

  /* sign + padding */
  opI32Const(b, 0); opLocalSet(b, signch);
  opLocalGet(b, neg);
  opIf(b, 0x40); opI32Const(b, '-'); opLocalSet(b, signch);
  opElse(b);
  opLocalGet(b, 3); opI32Const(b, 2); opI32And(b);
  opIf(b, 0x40); opI32Const(b, '+'); opLocalSet(b, signch);
  opElse(b);
  opLocalGet(b, 3); opI32Const(b, 8); opI32And(b);
  opIf(b, 0x40); opI32Const(b, ' '); opLocalSet(b, signch); opEnd(b);
  opEnd(b);
  opEnd(b);

  opLocalGet(b, len); opLocalGet(b, signch); opI32Const(b, 0); opI32Ne(b);
  opI32Add(b); opLocalSet(b, total);
  opI32Const(b, 0); opLocalSet(b, pad);
  opLocalGet(b, 4); opLocalGet(b, total); opI32GtS(b);
  opIf(b, 0x40);
  opLocalGet(b, 4); opLocalGet(b, total); opI32Sub(b); opLocalSet(b, pad);
  opEnd(b);
  opI32Const(b, 0); opLocalSet(b, zeroPad);
  opLocalGet(b, 3); opI32Const(b, 4); opI32And(b);
  opI32Const(b, 0); opI32Ne(b);
  opLocalGet(b, 3); opI32Const(b, 1); opI32And(b); opI32Eqz(b); opI32And(b);
  opIf(b, 0x40);
  opLocalGet(b, pad); opLocalSet(b, zeroPad);
  opI32Const(b, 0); opLocalSet(b, pad);
  opEnd(b);

  opLocalGet(b, total); opLocalGet(b, pad); opI32Add(b);
  opI32Const(b, 1); opI32Add(b); opCall(b, H_ALLOC); opLocalSet(b, finalBuf);
  opI32Const(b, 0); opLocalSet(b, i);
  opLocalGet(b, 3); opI32Const(b, 1); opI32And(b); opLocalSet(b, left);
  opLocalGet(b, left); opI32Eqz(b);
  opIf(b, 0x40);
  opI32Const(b, 0); opLocalSet(b, tmpi);
  opBlock(b, 0x40); opLoop(b, 0x40);
  opLocalGet(b, tmpi); opLocalGet(b, pad); opI32GeS(b); opBrIf(b, 1);
  opLocalGet(b, finalBuf); opLocalGet(b, i); opI32Add(b); opI32Const(b, ' ');
  opStore8(b, 0);
  opLocalGet(b, i); opI32Const(b, 1); opI32Add(b); opLocalSet(b, i);
  opLocalGet(b, tmpi); opI32Const(b, 1); opI32Add(b); opLocalSet(b, tmpi);
  opBr(b, 0);
  opEnd(b); opEnd(b);
  opEnd(b);
  opLocalGet(b, signch); opI32Const(b, 0); opI32Ne(b);
  opIf(b, 0x40);
  opLocalGet(b, finalBuf); opLocalGet(b, i); opI32Add(b);
  opLocalGet(b, signch); opStore8(b, 0);
  opLocalGet(b, i); opI32Const(b, 1); opI32Add(b); opLocalSet(b, i);
  opEnd(b);
  opI32Const(b, 0); opLocalSet(b, tmpi);
  opBlock(b, 0x40); opLoop(b, 0x40);
  opLocalGet(b, tmpi); opLocalGet(b, zeroPad); opI32GeS(b); opBrIf(b, 1);
  opLocalGet(b, finalBuf); opLocalGet(b, i); opI32Add(b); opI32Const(b, '0');
  opStore8(b, 0);
  opLocalGet(b, i); opI32Const(b, 1); opI32Add(b); opLocalSet(b, i);
  opLocalGet(b, tmpi); opI32Const(b, 1); opI32Add(b); opLocalSet(b, tmpi);
  opBr(b, 0);
  opEnd(b); opEnd(b);
  opI32Const(b, 0); opLocalSet(b, tmpi);
  opBlock(b, 0x40); opLoop(b, 0x40);
  opLocalGet(b, tmpi); opLocalGet(b, len); opI32GeS(b); opBrIf(b, 1);
  opLocalGet(b, finalBuf); opLocalGet(b, i); opI32Add(b);
  opLocalGet(b, out); opLocalGet(b, tmpi); opI32Add(b); opLoad8U(b, 0);
  opStore8(b, 0);
  opLocalGet(b, i); opI32Const(b, 1); opI32Add(b); opLocalSet(b, i);
  opLocalGet(b, tmpi); opI32Const(b, 1); opI32Add(b); opLocalSet(b, tmpi);
  opBr(b, 0);
  opEnd(b); opEnd(b);
  opLocalGet(b, left);
  opIf(b, 0x40);
  opI32Const(b, 0); opLocalSet(b, tmpi);
  opBlock(b, 0x40); opLoop(b, 0x40);
  opLocalGet(b, tmpi); opLocalGet(b, pad); opI32GeS(b); opBrIf(b, 1);
  opLocalGet(b, finalBuf); opLocalGet(b, i); opI32Add(b); opI32Const(b, ' ');
  opStore8(b, 0);
  opLocalGet(b, i); opI32Const(b, 1); opI32Add(b); opLocalSet(b, i);
  opLocalGet(b, tmpi); opI32Const(b, 1); opI32Add(b); opLocalSet(b, tmpi);
  opBr(b, 0);
  opEnd(b); opEnd(b);
  opEnd(b);

  opLocalGet(b, 0); opI32Const(b, TAG_STR); opStoreI32(b, 0);
  opLocalGet(b, 0); opLocalGet(b, i); opStoreI32(b, 4);
  opLocalGet(b, 0); opLocalGet(b, finalBuf); opI64ExtendI32U(b);
  opStoreI64(b, 8);
}

static void emitNullCell(WBuf *b, uint32_t cell) {
  opLocalGet(b, cell); opI32Const(b, TAG_NULL); opStoreI32(b, 0);
  opLocalGet(b, cell); opI32Const(b, 0); opStoreI32(b, 4);
  opLocalGet(b, cell); opI64Const(b, 0); opStoreI64(b, 8);
}

/* H_MEMEQ: (ptrA, ptrB, len)->i32 */
static void buildMemEq(WBuf *b) {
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
static void buildObjFind(WBuf *b) {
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
static void buildObjGet(WBuf *b) {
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
static void buildObjSet(WBuf *b) {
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
static void buildArrNew(WBuf *b) {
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
static void buildObjNew(WBuf *b) {
  uint32_t o = 1;
  opI32Const(b, 16); opCall(b, H_ALLOC); opLocalSet(b, o);
  opLocalGet(b, o); opI32Const(b, 0); opStoreI32(b, 0);
  opLocalGet(b, o); opI32Const(b, 0); opStoreI32(b, 4);
  opLocalGet(b, 0); opI32Const(b, TAG_OBJ); opStoreI32(b, 0);
  opLocalGet(b, 0); opI32Const(b, 0); opStoreI32(b, 4);
  opLocalGet(b, 0); opLocalGet(b, o); opI64ExtendI32U(b); opStoreI64(b, 8);
}

/* H_INDEX_GET: (dst, base, idx)->() */
static void buildIndexGet(WBuf *b) {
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
static void buildIndexSet(WBuf *b) {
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
static void buildMemberGet(WBuf *b, RtLayout *rt) {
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
static void buildMemberSet(WBuf *b) {
  opLocalGet(b, 0); opLoadI32(b, 0); opI32Const(b, TAG_OBJ); opI32Eq(b);
  opIf(b, 0x40);
  opLocalGet(b, 0); opLoadI64(b, 8); opI32WrapI64(b);
  opLocalGet(b, 1); opLocalGet(b, 2); opLocalGet(b, 3);
  opCall(b, H_OBJ_SET);
  opEnd(b);
}

/* H_RENDER: (dst, vptr, printMode)->() */
static void buildRender(WBuf *b, RtLayout *rt) {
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

/* ==================== Konstanta & frame map ==================== */

typedef struct Const {
  IRValue *v;
  uint32_t cell;
  uint32_t ptr;
  uint32_t len;
  char *bytes;
} Const;

typedef struct ConstList {
  Const *items;
  size_t count;
  size_t cap;
} ConstList;

static void constAdd(ConstList *cl, IRValue *v) {
  if (!v || v->kind != IR_VALUE_CONSTANT) return;
  for (size_t i = 0; i < cl->count; i++)
    if (cl->items[i].v == v) return;
  if (cl->count == cl->cap) {
    size_t next = cl->cap ? cl->cap * 2 : 16;
    Const *grown = realloc(cl->items, next * sizeof(*grown));
    if (!grown) return;
    cl->items = grown;
    cl->cap = next;
  }
  Const *c = &cl->items[cl->count++];
  memset(c, 0, sizeof(*c));
  c->v = v;
  if (v->data.constant.kind == IR_CONST_STRING) {
    RuntimeValue sv = valueStringLiteral(v->data.constant.as.string);
    const char *s = sv.as.string ? sv.as.string : "";
    c->len = (uint32_t)strlen(s);
    c->bytes = malloc(c->len + 1);
    if (c->bytes) {
      memcpy(c->bytes, s, c->len);
      c->bytes[c->len] = '\0';
    }
  }
}

static void collectConstsValue(ConstList *cl, IRValue *v) {
  if (v && v->kind == IR_VALUE_CONSTANT) constAdd(cl, v);
}

typedef struct Var {
  IRValue *v;
  uint32_t off;
  bool isParam;
} Var;

typedef struct PresVar {
  const char *name;
  bool isParam;
} PresVar;

typedef struct FrameMap {
  Var *vars;
  size_t count;
  size_t cap;
  PresVar *pres;
  size_t presCount;
  size_t presCap;
  uint32_t maxCallArgs;
  uint32_t lockBase;
  uint32_t presBase;
  bool isEntry;
} FrameMap;

static void fmInit(FrameMap *m) { memset(m, 0, sizeof(*m)); }

static void fmFree(FrameMap *m) {
  free(m->vars);
  free(m->pres);
  memset(m, 0, sizeof(*m));
}

static int fmAddPres(FrameMap *m, const char *name, bool isParam) {
  if (!name) return -1;
  for (size_t i = 0; i < m->presCount; i++) {
    if (!strcmp(m->pres[i].name, name)) {
      if (isParam) m->pres[i].isParam = true;
      return (int)i;
    }
  }
  if (m->presCount == m->presCap) {
    size_t next = m->presCap ? m->presCap * 2 : 8;
    PresVar *grown = realloc(m->pres, next * sizeof(*grown));
    if (!grown) return -1;
    m->pres = grown;
    m->presCap = next;
  }
  int idx = (int)m->presCount++;
  m->pres[idx].name = name;
  m->pres[idx].isParam = isParam;
  return idx;
}

static int fmPresIdx(FrameMap *m, const char *name) {
  if (!name) return -1;
  for (size_t i = 0; i < m->presCount; i++)
    if (!strcmp(m->pres[i].name, name)) return (int)i;
  return -1;
}

static int fmIndexByName(FrameMap *m, const char *name) {
  if (!name) return -1;
  for (size_t i = 0; i < m->count; i++) {
    IRValue *v = m->vars[i].v;
    if (v && v->data.name && !strcmp(v->data.name, name)) return (int)i;
  }
  return -1;
}

static uint32_t fmAdd(FrameMap *m, IRValue *v, bool isParam, bool *ok) {
  for (size_t i = 0; i < m->count; i++)
    if (m->vars[i].v == v) return m->vars[i].off;
  if (m->count == m->cap) {
    size_t next = m->cap ? m->cap * 2 : 16;
    Var *grown = realloc(m->vars, next * sizeof(*grown));
    if (!grown) {
      if (ok) *ok = false;
      return 0;
    }
    m->vars = grown;
    m->cap = next;
  }
  Var *slot = &m->vars[m->count];
  slot->v = v;
  slot->off = (uint32_t)(m->count * 16);
  slot->isParam = isParam;
  m->count++;
  if (v && v->data.name && v->kind != IR_VALUE_TEMP &&
      v->kind != IR_VALUE_CONSTANT && v->kind != IR_VALUE_FUNCTION)
    fmAddPres(m, v->data.name, isParam);
  return slot->off;
}

static uint32_t fmOff(FrameMap *m, IRValue *v) {
  for (size_t i = 0; i < m->count; i++)
    if (m->vars[i].v == v) return m->vars[i].off;
  return UINT32_MAX;
}

static uint32_t fmLockOff(FrameMap *m, IRValue *v) {
  for (size_t i = 0; i < m->count; i++)
    if (m->vars[i].v == v) return m->lockBase + (uint32_t)(i * 4);
  return UINT32_MAX;
}

static void collectFrameValue(FrameMap *m, IRValue *v, bool *ok) {
  if (!v) return;
  if (v->kind == IR_VALUE_CONSTANT || v->kind == IR_VALUE_FUNCTION ||
      v->kind == IR_VALUE_NONE)
    return;
  fmAdd(m, v, v->kind == IR_VALUE_PARAM, ok);
}

static void collectFrameFunc(FrameMap *m, IRFunction *fn, bool *ok) {
  for (size_t p = 0; p < fn->param_count; p++)
    fmAdd(m, fn->params[p], true, ok);
  for (IRBlock *b = fn->first_block; b; b = b->next) {
    for (IRInstruction *i = b->first; i; i = i->next) {
      collectFrameValue(m, i->result, ok);
      switch (i->op) {
      case IR_CONST: case IR_LOAD: case IR_NEG: case IR_NOT:
        collectFrameValue(m, i->data.unary.value, ok);
        break;
      case IR_ADD: case IR_SUB: case IR_MUL: case IR_DIV: case IR_MOD:
      case IR_EQ: case IR_NE: case IR_LT: case IR_LE: case IR_GT: case IR_GE:
      case IR_AND: case IR_OR:
        collectFrameValue(m, i->data.binary.left, ok);
        collectFrameValue(m, i->data.binary.right, ok);
        break;
      case IR_STORE:
        if (i->data.store.target &&
            i->data.store.target->kind != IR_VALUE_FUNCTION)
          collectFrameValue(m, i->data.store.target, ok);
        collectFrameValue(m, i->data.store.value, ok);
        break;
      case IR_CALL:
        if (i->data.call.callee && i->data.call.callee->kind != IR_VALUE_FUNCTION &&
            i->data.call.callee->kind != IR_VALUE_GLOBAL &&
            i->data.call.callee->kind != IR_VALUE_LOCAL &&
            i->data.call.callee->kind != IR_VALUE_PARAM)
          collectFrameValue(m, i->data.call.callee, ok);
        if (i->data.call.count > m->maxCallArgs)
          m->maxCallArgs = (uint32_t)i->data.call.count;
        for (size_t k = 0; k < i->data.call.count; k++)
          collectFrameValue(m, i->data.call.args[k], ok);
        break;
      case IR_RETURN:
        collectFrameValue(m, i->data.return_value.value, ok);
        break;
      case IR_BRANCH:
        collectFrameValue(m, i->data.branch.condition, ok);
        break;
      case IR_CHECK:
        collectFrameValue(m, i->data.check.value, ok);
        break;
      case IR_MEMBER_GET:
        collectFrameValue(m, i->data.member_get.object, ok);
        break;
      case IR_MEMBER_SET:
        collectFrameValue(m, i->data.member_set.object, ok);
        collectFrameValue(m, i->data.member_set.value, ok);
        break;
      case IR_INDEX_GET:
        collectFrameValue(m, i->data.index_get.array, ok);
        collectFrameValue(m, i->data.index_get.index, ok);
        break;
      case IR_INDEX_SET:
        collectFrameValue(m, i->data.index_set.array, ok);
        collectFrameValue(m, i->data.index_set.index, ok);
        collectFrameValue(m, i->data.index_set.value, ok);
        break;
      case IR_ALLOC:
        collectFrameValue(m, i->data.alloc.count, ok);
        break;
      case IR_PROBE_ABSENT:
        if (i->data.probe.target && i->data.probe.target->data.name &&
            fmAddPres(m, i->data.probe.target->data.name, false) < 0)
          *ok = false;
        break;
      case IR_UNBIND:
        collectFrameValue(m, i->data.unbind.target, ok);
        if (i->data.unbind.target && i->data.unbind.target->data.name &&
            fmAddPres(m, i->data.unbind.target->data.name, false) < 0)
          *ok = false;
        collectFrameValue(m, i->data.unbind.condition, ok);
        break;
      case IR_CAST:
        collectFrameValue(m, i->data.cast.value, ok);
        break;
      default:
        break;
      }
    }
  }
}

static void collectConstsFunc(ConstList *cl, IRFunction *fn) {
  for (IRBlock *b = fn->first_block; b; b = b->next) {
    for (IRInstruction *i = b->first; i; i = i->next) {
      collectConstsValue(cl, i->result);
      switch (i->op) {
      case IR_CONST: case IR_LOAD: case IR_NEG: case IR_NOT:
        collectConstsValue(cl, i->data.unary.value);
        break;
      case IR_ADD: case IR_SUB: case IR_MUL: case IR_DIV: case IR_MOD:
      case IR_EQ: case IR_NE: case IR_LT: case IR_LE: case IR_GT: case IR_GE:
      case IR_AND: case IR_OR:
        collectConstsValue(cl, i->data.binary.left);
        collectConstsValue(cl, i->data.binary.right);
        break;
      case IR_STORE:
        collectConstsValue(cl, i->data.store.target);
        collectConstsValue(cl, i->data.store.value);
        break;
      case IR_CALL:
        if (i->data.call.callee && i->data.call.callee->kind != IR_VALUE_FUNCTION &&
            i->data.call.callee->kind != IR_VALUE_GLOBAL &&
            i->data.call.callee->kind != IR_VALUE_LOCAL &&
            i->data.call.callee->kind != IR_VALUE_PARAM)
          collectConstsValue(cl, i->data.call.callee);
        for (size_t k = 0; k < i->data.call.count; k++)
          collectConstsValue(cl, i->data.call.args[k]);
        break;
      case IR_RETURN:
        collectConstsValue(cl, i->data.return_value.value);
        break;
      case IR_BRANCH:
        collectConstsValue(cl, i->data.branch.condition);
        break;
      case IR_CHECK:
        collectConstsValue(cl, i->data.check.value);
        break;
      case IR_MEMBER_GET:
        collectConstsValue(cl, i->data.member_get.object);
        break;
      case IR_MEMBER_SET:
        collectConstsValue(cl, i->data.member_set.object);
        collectConstsValue(cl, i->data.member_set.value);
        break;
      case IR_INDEX_GET:
        collectConstsValue(cl, i->data.index_get.array);
        collectConstsValue(cl, i->data.index_get.index);
        break;
      case IR_INDEX_SET:
        collectConstsValue(cl, i->data.index_set.array);
        collectConstsValue(cl, i->data.index_set.index);
        collectConstsValue(cl, i->data.index_set.value);
        break;
      case IR_ALLOC:
        collectConstsValue(cl, i->data.alloc.count);
        break;
      case IR_PROBE_ABSENT:
        collectConstsValue(cl, i->data.probe.target);
        break;
      case IR_UNBIND:
        collectConstsValue(cl, i->data.unbind.target);
        collectConstsValue(cl, i->data.unbind.condition);
        break;
      case IR_CAST:
        collectConstsValue(cl, i->data.cast.value);
        break;
      default:
        break;
      }
    }
  }
}

static Const *constFind(ConstList *cl, IRValue *v) {
  for (size_t i = 0; i < cl->count; i++)
    if (cl->items[i].v == v) return &cl->items[i];
  return NULL;
}

/* ==================== Codegen ==================== */

typedef struct NameList {
  const char **items;
  size_t count;
  size_t cap;
} NameList;

static void nlAdd(NameList *l, const char *name) {
  if (!l || !name || !name[0]) return;
  for (size_t i = 0; i < l->count; i++)
    if (!strcmp(l->items[i], name)) return;
  if (l->count == l->cap) {
    size_t next = l->cap ? l->cap * 2 : 16;
    const char **grown = realloc(l->items, next * sizeof(*grown));
    if (!grown) return;
    l->items = grown;
    l->cap = next;
  }
  l->items[l->count++] = name;
}

static bool nlHas(const NameList *l, const char *name) {
  if (!l || !name) return false;
  for (size_t i = 0; i < l->count; i++)
    if (!strcmp(l->items[i], name)) return true;
  return false;
}

static void addNamedValue(NameList *l, IRValue *v) {
  if (!v || !v->data.name) return;
  if (v->kind != IR_VALUE_LOCAL && v->kind != IR_VALUE_GLOBAL) return;
  nlAdd(l, v->data.name);
}

static void scanInstructionNames(IRInstruction *i, NameList *names,
                                 NameList *loopNames) {
  if (!i) return;
  addNamedValue(names, i->result);
  switch (i->op) {
  case IR_CONST: case IR_LOAD: case IR_NEG: case IR_NOT:
    addNamedValue(names, i->data.unary.value);
    break;
  case IR_ADD: case IR_SUB: case IR_MUL: case IR_DIV: case IR_MOD:
  case IR_EQ: case IR_NE: case IR_LT: case IR_LE: case IR_GT: case IR_GE:
  case IR_AND: case IR_OR:
    addNamedValue(names, i->data.binary.left);
    addNamedValue(names, i->data.binary.right);
    break;
  case IR_STORE:
    addNamedValue(names, i->data.store.target);
    addNamedValue(names, i->data.store.value);
    break;
  case IR_CALL:
    addNamedValue(names, i->data.call.callee);
    for (size_t k = 0; k < i->data.call.count; k++)
      addNamedValue(names, i->data.call.args[k]);
    break;
  case IR_RETURN:
    addNamedValue(names, i->data.return_value.value);
    break;
  case IR_BRANCH:
    addNamedValue(names, i->data.branch.condition);
    break;
  case IR_CHECK:
    addNamedValue(names, i->data.check.value);
    break;
  case IR_MEMBER_GET:
    addNamedValue(names, i->data.member_get.object);
    break;
  case IR_MEMBER_SET:
    addNamedValue(names, i->data.member_set.object);
    addNamedValue(names, i->data.member_set.value);
    break;
  case IR_INDEX_GET:
    addNamedValue(names, i->data.index_get.array);
    addNamedValue(names, i->data.index_get.index);
    break;
  case IR_INDEX_SET:
    addNamedValue(names, i->data.index_set.array);
    addNamedValue(names, i->data.index_set.index);
    addNamedValue(names, i->data.index_set.value);
    break;
  case IR_ALLOC:
    addNamedValue(names, i->data.alloc.count);
    break;
  case IR_REALLOC:
    addNamedValue(names, i->data.realloc.pointer);
    addNamedValue(names, i->data.realloc.size);
    break;
  case IR_FREE:
    addNamedValue(names, i->data.free.pointer);
    break;
  case IR_STRSLOT_GET:
    addNamedValue(names, i->data.strslot_get.pointer);
    break;
  case IR_STRSLOT_SET:
    addNamedValue(names, i->data.strslot_set.pointer);
    addNamedValue(names, i->data.strslot_set.value);
    break;
  case IR_CAST:
    addNamedValue(names, i->data.cast.value);
    break;
  case IR_PROBE_ABSENT:
    addNamedValue(names, i->data.probe.target);
    if (loopNames && i->data.probe.target && i->data.probe.target->data.name)
      nlAdd(loopNames, i->data.probe.target->data.name);
    break;
  case IR_UNBIND:
    addNamedValue(names, i->data.unbind.target);
    if (loopNames && i->data.unbind.target && i->data.unbind.target->data.name)
      nlAdd(loopNames, i->data.unbind.target->data.name);
    addNamedValue(names, i->data.unbind.condition);
    break;
  case IR_MARK_PUB:
    addNamedValue(names, i->data.mark_pub.target);
    break;
  default:
    break;
  }
}

typedef struct GlobalVar {
  const char *name;
  uint32_t off;
} GlobalVar;

typedef struct Cg {
  IRModule *ir;
  WBuf out;       /* module output */
  WBuf code;      /* kumpulan body fungsi */
  uint32_t funcCount;
  ConstList consts;
  RtLayout rt;
  uint32_t staticBase;
  GlobalVar *globals;
  size_t globalCount;
  size_t globalCap;
} Cg;

static int globalOffsetOf(Cg *cg, const char *name) {
  if (!cg || !name) return -1;
  for (size_t i = 0; i < cg->globalCount; i++)
    if (!strcmp(cg->globals[i].name, name))
      return (int)cg->globals[i].off;
  return -1;
}

static void globalAdd(Cg *cg, const char *name) {
  if (!cg || !name || globalOffsetOf(cg, name) >= 0) return;
  if (cg->globalCount == cg->globalCap) {
    size_t next = cg->globalCap ? cg->globalCap * 2 : 8;
    GlobalVar *grown = realloc(cg->globals, next * sizeof(*grown));
    if (!grown) return;
    cg->globals = grown;
    cg->globalCap = next;
  }
  GlobalVar *g = &cg->globals[cg->globalCount++];
  g->name = name;
  g->off = 0;
}

/* Top-level variable yang direferensikan fungsi lain menjadi sel global
 * modul; variabel loop (probe/unbind) tidak dijadikan global. */
static void collectGlobals(Cg *cg) {
  IRFunction *entry = NULL;
  for (IRFunction *f = cg->ir->first_function; f; f = f->next)
    if (f->name && !strcmp(f->name, "__program")) { entry = f; break; }
  if (!entry) return;

  NameList top = {0}, used = {0}, loops = {0};
  for (IRFunction *f = cg->ir->first_function; f; f = f->next) {
    bool isEntry = (f == entry);
    for (IRBlock *b = f->first_block; b; b = b->next)
      for (IRInstruction *i = b->first; i; i = i->next)
        scanInstructionNames(i, isEntry ? &top : &used,
                             isEntry ? &loops : NULL);
  }
  for (size_t i = 0; i < top.count; i++)
    if (nlHas(&used, top.items[i]) && !nlHas(&loops, top.items[i]))
      globalAdd(cg, top.items[i]);
  free(top.items);
  free(used.items);
  free(loops.items);
}

typedef struct CgErr {
  char *msg;
  size_t cap;
} CgErr;

static void cgErrSet(CgErr *e, const char *fmt, ...) {
  if (!e || !e->msg || e->cap == 0 || e->msg[0]) return;
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(e->msg, e->cap, fmt, ap);
  va_end(ap);
}

static const char *irOpName2(IROpcode op) {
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

static bool findFn(Cg *cg, const char *name, uint32_t *idxOut) {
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
static bool emitValPtrMode(Cg *cg, WBuf *b, FrameMap *fm,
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
  bool namedVar = (v->kind == IR_VALUE_LOCAL || v->kind == IR_VALUE_GLOBAL);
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

static bool emitValPtr(Cg *cg, WBuf *b, FrameMap *fm, uint32_t baseLocal,
                       IRValue *v, CgErr *err, const char *fnName) {
  return emitValPtrMode(cg, b, fm, baseLocal, v, err, fnName, false);
}

static bool emitDstPtr(Cg *cg, WBuf *b, FrameMap *fm, uint32_t baseLocal,
                       IRValue *v, CgErr *err, const char *fnName) {
  return emitValPtrMode(cg, b, fm, baseLocal, v, err, fnName, true);
}

/* Tulis null ke sel (ptr di stack? tidak; ptrExpr diemisi lewat callback).
 * Implementasi: emitPtr(dst) -> i32.const TAG_NULL -> store tag. */
static void emitSetNullAt(WBuf *b, Cg *cg, FrameMap *fm, uint32_t baseLocal,
                          IRValue *dst, CgErr *err, const char *fnName) {
  if (!dst) return;
  emitDstPtr(cg, b, fm, baseLocal, dst, err, fnName);
  opI32Const(b, TAG_NULL);
  opStoreI32(b, 0);
}

/* Cek lock const untuk target bernama; jika terkunci -> die. */
static void emitCheckLock(Cg *cg, WBuf *b, FrameMap *fm, uint32_t baseLocal,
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

static void emitSetLock(WBuf *b, FrameMap *fm, uint32_t baseLocal,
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
static void emitPresenceSet(WBuf *b, FrameMap *fm, uint32_t baseLocal,
                            const char *name, int present) {
  int pi = fmPresIdx(fm, name);
  if (pi < 0) return;
  uint32_t po = fm->presBase + (uint32_t)pi * 4;
  opLocalGet(b, baseLocal);
  if (po) { opI32Const(b, (int32_t)po); opI32Add(b); }
  opI32Const(b, present);
  opStoreI32(b, 0);
}

static void emitPresenceMark(WBuf *b, FrameMap *fm, uint32_t baseLocal,
                             IRValue *v) {
  if (!v || !v->data.name) return;
  if (v->kind == IR_VALUE_TEMP || v->kind == IR_VALUE_CONSTANT ||
      v->kind == IR_VALUE_FUNCTION)
    return;
  emitPresenceSet(b, fm, baseLocal, v->data.name, 1);
}

/* Salin sel src -> dst memakai load/store i64 dengan base ekspresi
 * yang dievaluasi ulang. */
static void emitCopyCell(WBuf *b, Cg *cg, FrameMap *fm, uint32_t baseLocal,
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

static uint32_t frameSizeOf(FrameMap *fm) {
  uint32_t cells = (uint32_t)(fm->count * 16);
  uint32_t locks = (uint32_t)(fm->count * 4);
  uint32_t pres = (uint32_t)(fm->presCount * 4);
  uint32_t scratch = fm->maxCallArgs * 4;
  uint32_t scratchOff = (cells + locks + pres + 7u) & ~7u;
  uint32_t total = scratchOff + scratch + 8; /* +8 cadangan alignment */
  return (total + 15u) & ~15u;
}

static int blockIdxOf(IRBlock **blocks, size_t n, IRBlock *target) {
  for (size_t i = 0; i < n; i++)
    if (blocks[i] == target) return (int)i;
  return -1;
}

static void emitFunction(Cg *cg, IRFunction *fn, uint32_t fnIdx, bool isEntry,
                         CgErr *err) {
  (void)fnIdx;
  const char *fnName = fn->name ? fn->name : "?";
  FrameMap fm;
  fmInit(&fm);
  bool ok = true;
  collectFrameFunc(&fm, fn, &ok);
  fm.isEntry = isEntry;
  if (!ok) {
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
      fmFree(&fm);
      return;
    }
    blocks = grown;
    blocks[nb++] = bl;
  }
  if (nb == 0) {
    cgErrSet(err, "wasm backend: fungsi '%s' tanpa blok", fnName);
    free(blocks);
    fmFree(&fm);
    return;
  }

  uint32_t nParams = (uint32_t)fn->param_count;
  uint32_t retLocal = 0;
  uint32_t baseLocal = 1 + nParams;
  uint32_t pcLocal = baseLocal + 1;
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

  /* salin param dari argptr ke sel param */
  for (uint32_t p = 0; p < nParams; p++) {
    IRValue *pv = fn->params[p];
    uint32_t off = pv ? fmOff(&fm, pv) : UINT32_MAX;
    if (off == UINT32_MAX) continue;
    uint32_t argLocal = 1 + p;
    for (int word = 0; word < 2; word++) {
      uint32_t wo = (uint32_t)(word * 8);
      opLocalGet(&b, baseLocal);
      if (off) { opI32Const(&b, (int32_t)off); opI32Add(&b); }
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
        if (!strcmp(cname, "print") || !strcmp(cname, "println")) {
          if (argc > fm.maxCallArgs) {
            cgErrSet(err,
                     "wasm backend: call '%s' dengan %zu argumen melebihi "
                     "batas frame di fungsi '%s'",
                     cname, argc, fnName);
            break;
          }
          for (size_t a = 0; a < argc; a++) {
            opLocalGet(&b, baseLocal);
            opI32Const(&b, (int32_t)(scratchOff + a * 4));
            opI32Add(&b);
            emitValPtr(cg, &b, &fm, baseLocal, i->data.call.args[a], err,
                       fnName);
            opStoreI32(&b, 0);
          }
          opI32Const(&b, (int32_t)argc);
          opLocalGet(&b, baseLocal);
          opI32Const(&b, (int32_t)scratchOff);
          opI32Add(&b);
          opI32Const(&b, !strcmp(cname, "println") ? 1 : 0);
          opCall(&b, H_PRINT);
          if (i->result) {
            emitSetNullAt(&b, cg, &fm, baseLocal, i->result, err, fnName);
            emitPresenceMark(&b, &fm, baseLocal, i->result);
          }
        } else {
          uint32_t userIdx = 0;
          if (!findFn(cg, cname, &userIdx)) {
            cgErrSet(err,
                     "wasm backend: call '%s' di fungsi '%s' belum didukung",
                     cname, fnName);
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
      case IR_REALLOC: case IR_FREE:
      case IR_INTERP: case IR_STRSLOT_GET: case IR_STRSLOT_SET:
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

  /* Encode body: locals 2 i32 (base, pc), params sudah ada. */
  WBuf fnBody;
  wbInit(&fnBody);
  wbU32(&fnBody, 1);
  wbU32(&fnBody, 2);
  wbByte(&fnBody, 0x7f);
  wbBytes(&fnBody, b.data, b.len);
  opEnd(&fnBody);

  wbU32(&cg->code, (uint32_t)fnBody.len);
  wbBytes(&cg->code, fnBody.data, fnBody.len);
  wbFree(&fnBody);
  wbFree(&b);
  free(blocks);
  fmFree(&fm);
  (void)isEntry;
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
  wbU32(&code, HELPER_COUNT + fnCount + 5);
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
    wbU32(&s, 2);
    wbStr(&s, "wasi_snapshot_preview1"); wbStr(&s, "fd_write");
    wbByte(&s, 0x00); wbU32(&s, TY_FD_WRITE);
    wbStr(&s, "wasi_snapshot_preview1"); wbStr(&s, "proc_exit");
    wbByte(&s, 0x00); wbU32(&s, TY_PROC_EXIT);
    wbSection(out, 2, &s);
  }

  /* function section */
  {
    WBuf s; wbInit(&s);
    wbU32(&s, HELPER_COUNT + fnCount + 5);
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
    wbSection(out, 3, &s);
  }

  /* memory section */
  {
    WBuf s; wbInit(&s);
    wbU32(&s, 1); wbByte(&s, 0x00); wbU32(&s, INITIAL_PAGES);
    wbSection(out, 5, &s);
  }

  /* global section: g_sp, g_heap */
  {
    WBuf s; wbInit(&s);
    wbU32(&s, 2);
    wbByte(&s, 0x7f); wbByte(&s, 0x01);
    opI32Const(&s, STACK_BASE); opEnd(&s);
    wbByte(&s, 0x7f); wbByte(&s, 0x01);
    opI32Const(&s, HEAP_BASE); opEnd(&s);
    wbSection(out, 6, &s);
  }

  /* export section */
  {
    uint32_t startIdx = USER_BASE + fnCount;
    uint32_t rupaStartIdx = startIdx + 1;
    uint32_t allocIdx = startIdx + 2;
    uint32_t freeIdx = startIdx + 3;
    uint32_t gcIdx = startIdx + 4;
    WBuf s; wbInit(&s);
    wbU32(&s, 6);
    wbStr(&s, "memory"); wbByte(&s, 0x02); wbU32(&s, 0);
    wbStr(&s, "_start"); wbByte(&s, 0x00); wbU32(&s, startIdx);
    wbStr(&s, "rupa_start"); wbByte(&s, 0x00); wbU32(&s, rupaStartIdx);
    wbStr(&s, "rupa_alloc"); wbByte(&s, 0x00); wbU32(&s, allocIdx);
    wbStr(&s, "rupa_free"); wbByte(&s, 0x00); wbU32(&s, freeIdx);
    wbStr(&s, "rupa_gc"); wbByte(&s, 0x00); wbU32(&s, gcIdx);
    wbSection(out, 7, &s);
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
