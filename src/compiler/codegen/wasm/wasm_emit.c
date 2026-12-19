/* wasm_emit.c — WBuf + encoder instruction dasar Track B. */
#include "wasm_backend_internal.h"

void wbInit(WBuf *b) { memset(b, 0, sizeof(*b)); }

void wbFree(WBuf *b) {
  free(b->data);
  memset(b, 0, sizeof(*b));
}

bool wbReserve(WBuf *b, size_t extra) {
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

void wbByte(WBuf *b, unsigned char c) {
  if (!wbReserve(b, 1)) return;
  b->data[b->len++] = c;
}

void wbBytes(WBuf *b, const void *data, size_t len) {
  if (!len || !wbReserve(b, len)) return;
  memcpy(b->data + b->len, data, len);
  b->len += len;
}

void wbU32(WBuf *b, uint32_t v) {
  do {
    unsigned char byte = (unsigned char)(v & 0x7f);
    v >>= 7;
    if (v) byte |= 0x80;
    wbByte(b, byte);
  } while (v);
}

void wbI32(WBuf *b, int32_t v) {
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

void wbI64(WBuf *b, int64_t v) {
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

void wbStr(WBuf *b, const char *s) {
  size_t n = s ? strlen(s) : 0;
  wbU32(b, (uint32_t)n);
  if (n) wbBytes(b, s, n);
}

/* ==================== Instruction builder ==================== */

void op(WBuf *b, unsigned char code) { wbByte(b, code); }

void opBlock(WBuf *b, unsigned char resultType) {
  wbByte(b, 0x02);
  wbByte(b, resultType); /* 0x40 void, 0x7f i32, 0x7e i64 */
}

void opLoop(WBuf *b, unsigned char resultType) {
  wbByte(b, 0x03);
  wbByte(b, resultType);
}

void opIf(WBuf *b, unsigned char resultType) {
  wbByte(b, 0x04);
  wbByte(b, resultType);
}

void opElse(WBuf *b) { wbByte(b, 0x05); }
void opEnd(WBuf *b) { wbByte(b, 0x0b); }
void opReturn(WBuf *b) { wbByte(b, 0x0f); }
void opDrop(WBuf *b) { wbByte(b, 0x1a); }
void opUnreachable(WBuf *b) { wbByte(b, 0x00); }

void opBr(WBuf *b, uint32_t depth) {
  wbByte(b, 0x0c);
  wbU32(b, depth);
}

void opBrIf(WBuf *b, uint32_t depth) {
  wbByte(b, 0x0d);
  wbU32(b, depth);
}

void opCall(WBuf *b, uint32_t idx) {
  wbByte(b, 0x10);
  wbU32(b, idx);
}

/* call_indirect typeidx tableidx(0): pemanggilan closure lewat tabel funcref. */
void opCallIndirect(WBuf *b, uint32_t typeIdx) {
  wbByte(b, 0x11);
  wbU32(b, typeIdx);
  wbByte(b, 0x00);
}

void opLocalGet(WBuf *b, uint32_t idx) {
  wbByte(b, 0x20);
  wbU32(b, idx);
}

void opLocalSet(WBuf *b, uint32_t idx) {
  wbByte(b, 0x21);
  wbU32(b, idx);
}

void opLocalTee(WBuf *b, uint32_t idx) {
  wbByte(b, 0x22);
  wbU32(b, idx);
}

void opGlobalGet(WBuf *b, uint32_t idx) {
  wbByte(b, 0x23);
  wbU32(b, idx);
}

void opGlobalSet(WBuf *b, uint32_t idx) {
  wbByte(b, 0x24);
  wbU32(b, idx);
}

void opI32Const(WBuf *b, int32_t v) {
  wbByte(b, 0x41);
  wbI32(b, v);
}

void opI64Const(WBuf *b, int64_t v) {
  wbByte(b, 0x42);
  wbI64(b, v);
}

void opF64Const(WBuf *b, double v) {
  uint64_t bits = 0;
  memcpy(&bits, &v, sizeof(bits));
  wbByte(b, 0x44);
  for (int i = 0; i < 8; i++)
    wbByte(b, (unsigned char)((bits >> (8 * i)) & 0xff));
}

void opMem(WBuf *b, unsigned char code, unsigned alignLog2, uint32_t off) {
  wbByte(b, code);
  wbU32(b, alignLog2);
  wbU32(b, off);
}

void opLoadI32(WBuf *b, uint32_t off) { opMem(b, 0x28, 2, off); }
void opLoadI64(WBuf *b, uint32_t off) { opMem(b, 0x29, 3, off); }
void opLoad8U(WBuf *b, uint32_t off) { opMem(b, 0x2d, 0, off); }
void opStoreI32(WBuf *b, uint32_t off) { opMem(b, 0x36, 2, off); }
void opStoreI64(WBuf *b, uint32_t off) { opMem(b, 0x37, 3, off); }
void opStore8(WBuf *b, uint32_t off) { opMem(b, 0x3a, 0, off); }

void opI32Eqz(WBuf *b) { op(b, 0x45); }
void opI32Eq(WBuf *b) { op(b, 0x46); }
void opI32Ne(WBuf *b) { op(b, 0x47); }
void opI32LtS(WBuf *b) { op(b, 0x48); }
void opI32LtU(WBuf *b) { op(b, 0x49); }
void opI32GtS(WBuf *b) { op(b, 0x4a); }
void opI32GtU(WBuf *b) { op(b, 0x4b); }
void opI32LeS(WBuf *b) { op(b, 0x4c); }
void opI32LeU(WBuf *b) { op(b, 0x4d); }
void opI32GeS(WBuf *b) { op(b, 0x4e); }
void opI32GeU(WBuf *b) { op(b, 0x4f); }

void opI64Eq(WBuf *b) { op(b, 0x51); }
void opI64Ne(WBuf *b) { op(b, 0x52); }
void opI64LtS(WBuf *b) { op(b, 0x53); }
void opI64GtS(WBuf *b) { op(b, 0x55); }
void opI64LeS(WBuf *b) { op(b, 0x57); }
void opI64GeS(WBuf *b) { op(b, 0x59); }

void opI32Add(WBuf *b) { op(b, 0x6a); }
void opI32Sub(WBuf *b) { op(b, 0x6b); }
void opI32Mul(WBuf *b) { op(b, 0x6c); }
void opI32DivS(WBuf *b) { op(b, 0x6d); }
void opI32RemS(WBuf *b) { op(b, 0x6f); }
void opI32And(WBuf *b) { op(b, 0x71); }
void opI32Or(WBuf *b) { op(b, 0x72); }
void opI32Shl(WBuf *b) { op(b, 0x74); }
void opI32ShrU(WBuf *b) { op(b, 0x76); }

void opI64Eqz(WBuf *b) { op(b, 0x50); }

void opI64Add(WBuf *b) { op(b, 0x7c); }
void opI64Sub(WBuf *b) { op(b, 0x7d); }
void opI64Mul(WBuf *b) { op(b, 0x7e); }
void opI64DivS(WBuf *b) { op(b, 0x7f); }
void opI64Or(WBuf *b) { op(b, 0x84); }
void opI64Shl(WBuf *b) { op(b, 0x86); }
void opI64ShrU(WBuf *b) { op(b, 0x88); }
void opI64DivU(WBuf *b) { op(b, 0x80); }
void opI64RemS(WBuf *b) { op(b, 0x81); }
void opI64RemU(WBuf *b) { op(b, 0x82); }

void opF64Eq(WBuf *b) { op(b, 0x61); }
void opF64Ne(WBuf *b) { op(b, 0x62); }
void opF64Lt(WBuf *b) { op(b, 0x63); }
void opF64Gt(WBuf *b) { op(b, 0x64); }
void opF64Le(WBuf *b) { op(b, 0x65); }
void opF64Ge(WBuf *b) { op(b, 0x66); }
void opF64Abs(WBuf *b) { op(b, 0x99); }
void opF64Neg(WBuf *b) { op(b, 0x9a); }
void opF64Floor(WBuf *b) { op(b, 0x9c); }
void opF64Trunc(WBuf *b) { op(b, 0x9d); }
void opF64Nearest(WBuf *b) { op(b, 0x9e); }
void opF64Add(WBuf *b) { op(b, 0xa0); }
void opF64Sub(WBuf *b) { op(b, 0xa1); }
void opF64Mul(WBuf *b) { op(b, 0xa2); }
void opF64Div(WBuf *b) { op(b, 0xa3); }

void opI32WrapI64(WBuf *b) { op(b, 0xa7); }
void opI32TruncF64S(WBuf *b) { op(b, 0xaa); }
void opI64ExtendI32U(WBuf *b) { op(b, 0xad); }
void opI64TruncF64S(WBuf *b) { op(b, 0xb0); }
void opF64ConvertI64S(WBuf *b) { op(b, 0xb9); }
void opF64ConvertI32S(WBuf *b) { op(b, 0xb7); }
void opI64ReinterpretF64(WBuf *b) { op(b, 0xbd); }
void opF64ReinterpretI64(WBuf *b) { op(b, 0xbf); }
void opSelect(WBuf *b) { op(b, 0x1b); }
void opMemorySize(WBuf *b) { wbByte(b, 0x3f); wbByte(b, 0x00); }
void opMemoryGrow(WBuf *b) { wbByte(b, 0x40); wbByte(b, 0x00); }
