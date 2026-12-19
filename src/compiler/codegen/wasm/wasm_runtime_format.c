/* wasm_runtime_format.c — helper decimal + format string printf-style. */
#include "wasm_backend_internal.h"

void dtPutConst(WBuf *b, uint32_t buf, uint32_t pos, int32_t ch) {
  opLocalGet(b, buf); opLocalGet(b, pos); opI32Add(b);
  opI32Const(b, ch); opStore8(b, 0);
  opLocalGet(b, pos); opI32Const(b, 1); opI32Add(b); opLocalSet(b, pos);
}
void dtPutDbuf(WBuf *b, uint32_t buf, uint32_t pos, uint32_t dbuf,
                      uint32_t idx) {
  opLocalGet(b, buf); opLocalGet(b, pos); opI32Add(b);
  opLocalGet(b, dbuf); opLocalGet(b, idx); opI32Add(b); opLoad8U(b, 0);
  opStore8(b, 0);
  opLocalGet(b, pos); opI32Const(b, 1); opI32Add(b); opLocalSet(b, pos);
}
void dtPutDigit(WBuf *b, uint32_t buf, uint32_t pos, uint32_t digit) {
  opLocalGet(b, buf); opLocalGet(b, pos); opI32Add(b);
  opLocalGet(b, digit); opI32Const(b, 48); opI32Add(b); opStore8(b, 0);
  opLocalGet(b, pos); opI32Const(b, 1); opI32Add(b); opLocalSet(b, pos);
}

/* Helper H_DECTEXT: (vPtr, outPair)->(); format %g 6 significant digits. */
void buildDecText(WBuf *b) {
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

void buildFmtStr(WBuf *b) {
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

void buildFmtInt(WBuf *b) {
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

void emitStoreChosenChar(WBuf *b, uint32_t bufLocal, uint32_t idxLocal,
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

void buildFmtFlt(WBuf *b) {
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
