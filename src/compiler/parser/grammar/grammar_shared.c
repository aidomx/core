#include <rupa.h>

bool grammarIsWhitespace(Token *t, int i) {
  return i >= 0 && i < t->length &&
         (t->data[i].type == NEWLINE || t->data[i].type == TAB);
}

int grammarLineEnd(Token *t, int i) {
  if (!t || i >= t->length)
    return i;
  int line = t->data[i].line;
  while (i < t->length && !isToken(t, i, ENDOF) && t->data[i].type != NEWLINE) {
    if (t->data[i].line != line) {
      /* Line continuation: baris baru tetap bagian statement bila token
       * terakhir baris sebelumnya adalah operator infix (`x = 1 +`).
       * NEWLINE-nya sudah dilewati lexer, jadi satu-satunya penanda
       * batas baru adalah nomor baris token. */
      if (i == 0 || !tokenTypeContinuesLine(t->data[i - 1].type))
        break;
      line = t->data[i].line;
    }
    i++;
  }
  return i;
}

/* Perpanjang batas statement `b` (hasil grammarLineEnd) sampai semua
 * kurung/kurawal/siku yang dibuka di [a,b) tertutup.
 *
 * Lexer sudah menyerap NEWLINE di dalam `()`, `[]`, dan object literal,
 * tetapi grammarLineEnd tetap memotong saat nomor baris berubah karena
 * token tidak menyimpan NEWLINE. Akibatnya `g({\n a: 1\n})` berhenti di
 * `a`: sisa object dibaca sebagai statement liar (SyntaxError). Helper ini
 * mengembalikan posisi setelah penutup terluar, atau `limit` bila tidak
 * seimbang (biar parser melaporkan errornya). */
int grammarCloseLineSpan(Token *t, int a, int b, int limit) {
  if (!t || a < 0 || b < a)
    return b;
  if (b > limit)
    b = limit;

  int depth = 0;
  for (int i = a; i < b; i++) {
    TokenType q = t->data[i].type;
    if (q == LPAREN || q == LBRACE || q == LBLOCK)
      depth++;
    else if ((q == RPAREN || q == RBRACE || q == RBLOCK) && depth > 0)
      depth--;
  }
  if (depth == 0)
    return b;

  while (b < limit) {
    TokenType q = t->data[b].type;
    if (q == LPAREN || q == LBRACE || q == LBLOCK) {
      depth++;
    } else if (q == RPAREN || q == RBRACE || q == RBLOCK) {
      depth--;
      if (depth == 0)
        return b + 1;
    }
    b++;
  }
  return b;
}

int grammarMatchClose(Token *t, int open, int end, TokenType l, TokenType r) {
  int d = 0;
  for (int i = open; i < end; i++) {
    if (t->data[i].type == l)
      d++;
    else if (t->data[i].type == r && --d == 0)
      return i;
  }
  return -1;
}

void grammarPushId(int **v, int *n, int x) {
  *v = gcrealloc(*v, sizeof(int) * (*n + 1));
  (*v)[(*n)++] = x;
}
