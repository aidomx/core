#include <rupa.h>

/* Operator pembanding paling atas pada node kondisi loop (`<`, `<=`, `>`, `>=`),
 * atau NULL bila kondisinya bukan perbandingan (mis. `for x`). */
static const char *loopCondOp(Request *r, int cond) {
  if (!r->node || cond < 0 || cond >= r->node->length)
    return NULL;
  AstNode *n = &r->node->ast[cond];
  if (n->type != NODE_BINARY || !n->binary.op)
    return NULL;
  return n->binary.op;
}

/* Arah loop tidak bisa diganggu gugat: `for` selalu maju (hanya `<`/`<=`),
 * `rev` selalu mundur (hanya `>`/`>=`). Kondisi dengan arah berlawanan
 * dilaporkan sebagai SyntaxError, bukan diam-diam dibalik. */
static bool loopDirectionOk(const char *kind, const char *op) {
  if (!op)
    return true;
  if (!strcmp(kind, "for"))
    return strcmp(op, ">") && strcmp(op, ">=");
  if (!strcmp(kind, "rev"))
    return strcmp(op, "<") && strcmp(op, "<=");
  return true;
}

static int loopDirectionError(Request *r, Token *t, int a, const char *kind,
                             const char *op) {
  char message[256];
  if (!strcmp(kind, "for"))
    snprintf(message, sizeof(message),
             "'for' counts up: use '<' or '<=' instead of '%s' (use 'rev' to count down)",
             op);
  else
    snprintf(message, sizeof(message),
             "'rev' counts down: use '>' or '>=' instead of '%s' (use 'for' to count up)",
             op);
  if (r->error)
    addSourceError(r->error, "SyntaxError", message, t->data[a].line, t->data[a].row,
                   ERR_SYNTAX);
  return GRAMMAR_ERROR;
}

/* `for 3` / `rev 3` — singkatan loop counter `i`:
 *   for 3  -> for i = 0; i < 3
 *   rev 3  -> rev i = 3; i > 0
 * Node dibangun di sini agar semua backend memakai loop init yang sama. */
static int buildCountLoop(Request *r, const char *kind, long long count, int body) {
  int name = createId(r->node, "i");
  int zero = createNumber(r->node, 0);
  int bound = createNumber(r->node, count);
  if (name < 0 || zero < 0 || bound < 0) return GRAMMAR_NO_MATCH;

  DataToken op = {.value = !strcmp(kind, "for") ? "<" : ">",
                  .type = !strcmp(kind, "for") ? LESS_THAN : GREATER_THAN};
  int init = createAssignment(r->node, name, -1, !strcmp(kind, "for") ? zero : bound);
  int cond = createBinary(r->node, &op, name, !strcmp(kind, "for") ? bound : zero);
  if (init < 0 || cond < 0) return GRAMMAR_NO_MATCH;
  return createLoopInit(r->node, kind, init, cond, -1, body);
}

int grammarParseLoop(Request *r, int a, int b, int limit, int *pos) {
  Token *t = r->tokens;
  const char *k = t->data[a].value;

  if (strcmp(k, "for") && strcmp(k, "rev") && strcmp(k, "while"))
    return GRAMMAR_NO_MATCH;

  /* for-of berpasangan: `for k, v of chars` / `rev k, v of chars`.
   * `of` bukan keyword, jadi token-nya IDENTIFIER bernilai "of".
   * Binding kedua (setelah `,`) datang sebagai LITERAL_ID karena lexer
   * memperlakukannya sebagai posisi value; terima keduanya. */
  if ((!strcmp(k, "for") || !strcmp(k, "rev")) && a + 5 < b &&
      (t->data[a + 1].type == IDENTIFIER ||
       t->data[a + 1].type == LITERAL_ID) &&
      t->data[a + 2].type == COMMA &&
      (t->data[a + 3].type == IDENTIFIER ||
       t->data[a + 3].type == LITERAL_ID) &&
      t->data[a + 4].type == IDENTIFIER && t->data[a + 4].value &&
      !strcmp(t->data[a + 4].value, "of")) {
    int sep = b;
    for (int i = a + 5; i < b; i++)
      if (t->data[i].type == COLON || t->data[i].type == LBRACE) {
        sep = i;
        break;
      }
    if (sep > a + 5) {
      int iterable = grammarParseExpr(r, a + 5, sep);
      if (iterable >= 0 && iterable != GRAMMAR_NO_MATCH) {
        int bs = (sep < b && t->data[sep].type == COLON) ? sep + 1 : sep;
        int next = b;
        int body = grammarParseKeywordBody(r, bs, limit, &next);
        *pos = next;
        return createLoopInPair(r->node, t->data[a + 1].value, t->data[a + 3].value,
                                iterable, !strcmp(k, "rev"), body);
      }
    }
    return GRAMMAR_NO_MATCH;
  }

  /* for-in: `for c in chars: ...` / `for c in chars { ... }`.
   * `in` bukan keyword, jadi token-nya IDENTIFIER bernilai "in".
   * Binding = identifier pertama, iterable = ekspresi setelah `in`
   * (dipisah `:` atau `{` seperti loop lain). */
  if (!strcmp(k, "for") && a + 2 < b &&
      t->data[a + 1].type == IDENTIFIER &&
      t->data[a + 2].type == IDENTIFIER && t->data[a + 2].value &&
      !strcmp(t->data[a + 2].value, "in")) {
    int sep = b;
    for (int i = a + 3; i < b; i++)
      if (t->data[i].type == COLON || t->data[i].type == LBRACE) {
        sep = i;
        break;
      }
    if (sep > a + 3) {
      int iterable = grammarParseExpr(r, a + 3, sep);
      if (iterable >= 0 && iterable != GRAMMAR_NO_MATCH) {
        int bs = (sep < b && t->data[sep].type == COLON) ? sep + 1 : sep;
        int next = b;
        int body = grammarParseKeywordBody(r, bs, limit, &next);
        *pos = next;
        return createLoopIn(r->node, t->data[a + 1].value, iterable, body);
      }
    }
    return GRAMMAR_NO_MATCH;
  }

  /* Shorthand jumlah: `for 3 { ... }` / `rev 3 { ... }`. Hanya literal
   * angka; ekspresi lain tetap lewat bentuk header biasa. */
  if ((!strcmp(k, "for") || !strcmp(k, "rev")) && a + 1 < b &&
      t->data[a + 1].type == NUMBER) {
    int sep = -1;
    for (int i = a + 2; i < b; i++) {
      if (grammarIsWhitespace(t, i)) continue;
      if (t->data[i].type == COLON || t->data[i].type == LBRACE) sep = i;
      break;
    }
    if (sep > 0) {
      int bs = (t->data[sep].type == COLON) ? sep + 1 : sep;
      int next = b;
      int body = grammarParseKeywordBody(r, bs, limit, &next);
      *pos = next;
      long long count = t->data[a + 1].value ? strtoll(t->data[a + 1].value, NULL, 10) : 0;
      return buildCountLoop(r, k, count, body);
    }
  }

  /* Infinite loop: `for _: ...` / `for _ { ... }` dan pasangannya
   * `rev _: ...` / `rev _ { ... }`. Wildcard `_` bukan variable; loop
   * berjalan tanpa kondisi sampai `break`/`return` (atau batas runtime).
   * untuk `for` dan `rev`. */
  if ((!strcmp(k, "for") || !strcmp(k, "rev")) && a + 1 < b &&
      t->data[a + 1].value && !strcmp(t->data[a + 1].value, "_")) {
    int sep = -1;
    for (int i = a + 2; i < b; i++) {
      if (grammarIsWhitespace(t, i)) continue;
      if (t->data[i].type == COLON || t->data[i].type == LBRACE)
        sep = i;
      break;
    }
    if (sep > 0) {
      int bs = (t->data[sep].type == COLON) ? sep + 1 : sep;
      int next = b;
      int body = grammarParseKeywordBody(r, bs, limit, &next);
      *pos = next;
      return createLoop(r->node, k, -1, body);
    }
  }

  /* old_loop/mixed (design/next_loop.txt): `for i=0; i < 10: ...` /
   * `rev i=10; i > 0 { ... }` — header berisi `init; cond` dipisah
   * SEMICOLON. Increment/decrement diurus sistem (for maju, rev
   * mundur) — tidak ada bagian ketiga. */
  int semi = -1;
  for (int i = a + 1; i < b; i++) {
    if (t->data[i].type == SEMICOLON) {
      semi = i;
      break;
    }
  }

  if (semi > a + 1 && semi < b) {
    int sep = b;
    for (int i = semi + 1; i < b; i++)
      if (t->data[i].type == COLON || t->data[i].type == LBRACE) {
        sep = i;
        break;
      }
    if (sep > semi + 1) {
      /* Init diparse sebagai statement assignment sungguhan
       * (NODE_ASSIGN — sama dengan `i = 0` statement biasa), bukan
       * expression: `=` di Rupa bukan expression, jadi grammarParseExpr
       * akan menghasilkan Binary("=") yang tidak menulis variable. */
      /* Segmen ketiga opsional: `; i += 2` — step tiap iterasi,
       * GANTI increment/decrement bawaan (+1/-1). `;` penutup gaya C
       * (`i += 2; {`) diabaikan. */
      int semi2 = -1;
      for (int i = semi + 1; i < sep; i++)
        if (t->data[i].type == SEMICOLON) {
          semi2 = i;
          break;
        }
      int condEnd = semi2 > 0 ? semi2 : sep;
      int step = -1;
      if (semi2 > 0) {
        int s0 = semi2 + 1, s1 = sep;
        while (s1 > s0 &&
               (t->data[s1 - 1].type == SEMICOLON || grammarIsWhitespace(t, s1 - 1)))
          s1--;
        if (s1 > s0) {
          int stmp = s0;
          step = grammarParseAssignment(r, s0, s1, &stmp);
          /* Step compound (`i += 2`, `i -= 1`, ...) bukan assignment polos:
           * coba grammarParseUpdate sebelum menyerah. Tanpa ini, seluruh
           * header `for` gagal dan error yang keluar `unexpected token 'for'`. */
          if (step == GRAMMAR_NO_MATCH) {
            int utmp = s0;
            step = grammarParseUpdate(r, s0, s1, &utmp);
          }
          if (step < 0 || step == GRAMMAR_NO_MATCH)
            return GRAMMAR_NO_MATCH;
        }
      }
      int ptmp = semi;
      int init = grammarParseAssignment(r, a + 1, semi, &ptmp);
      int cond = grammarParseExpr(r, semi + 1, condEnd);
      if (init < 0 || init == GRAMMAR_NO_MATCH || cond < 0)
        return GRAMMAR_NO_MATCH;
      if (!loopDirectionOk(k, loopCondOp(r, cond)))
        return loopDirectionError(r, t, a, k, loopCondOp(r, cond));
      int bs = (sep < b && t->data[sep].type == COLON) ? sep + 1 : sep;
      int next = b;
      int body = grammarParseKeywordBody(r, bs, limit, &next);
      *pos = next;
      return createLoopInit(r->node, k, init, cond, step, body);
    }
    /* `init;` tanpa cond → biarkan jalur umum (semicolon bukan bagian
     * header loop yang sah di sini). */
  }

  int sep = b;
  for (int i = a + 1; i < b; i++)
    if (t->data[i].type == COLON || t->data[i].type == LBRACE) {
      sep = i;
      break;
    }
  int c = grammarParseExpr(r, a + 1, sep);
  if (c >= 0 && !loopDirectionOk(k, loopCondOp(r, c)))
    return loopDirectionError(r, t, a, k, loopCondOp(r, c));
  int bs = (sep < b && t->data[sep].type == COLON) ? sep + 1 : sep;
  int next = b;
  int body = grammarParseKeywordBody(r, bs, limit, &next);
  *pos = next;
  return createLoop(r->node, k, c, body);
}
