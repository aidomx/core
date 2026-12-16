#include <rupa.h>
#include "format_space.h"

#include <ctype.h>
#include <string.h>

/* ============================================================
 * format_space.c — normalisasi spasi antar-token dalam satu baris
 *
 * Formatter Rupa bekerja di atas source (lihat format_normalize.c):
 * pass indentasi hanya mengurus leading whitespace, sehingga `x=1`,
 * `for j=i; j < 20:` atau `f(a,b)` lolos tanpa dirapikan. Unit ini
 * menormalkan spasi DI DALAM baris dengan aturan kanonik:
 *
 *   - satu spasi di sekitar operator biner (`=`, `?=`, `->`, `==`, ...)
 *   - satu spasi setelah `,`, `;`, dan `:`
 *   - tanpa spasi di dalam `(...)`, `[...]`, dan di sekitar `.`
 *   - operator unary (`-1`, `!x`, `&x`) menempel ke operand-nya
 *
 * Yang TIDAK disentuh: indentasi awal baris, isi string/char, teks
 * komentar, dan spasi di sekitar `{`/`}` serta sebelum `:` (gaya object
 * literal dan `for x < 3:` dipertahankan apa adanya).
 * ============================================================ */

#define FMT_SPACE_TOK_MAX 512

typedef enum { FMT_TOK_WORD, FMT_TOK_STRING, FMT_TOK_OP, FMT_TOK_PUNCT } FmtTokKind;

typedef enum {
  FMT_OP_NONE = 0,
  FMT_OP_BINARY, /* butuh spasi di kedua sisi */
  FMT_OP_UNARY,  /* menempel ke operand di kanannya */
  FMT_OP_POSTFIX,/* menempel ke operand di kirinya (i++, j--) */
  FMT_OP_STICKY, /* bukan operator ekspresi — biarkan menempel (mis. '/') */
} FmtOpClass;

typedef struct {
  FmtTokKind kind;
  int start;
  int len;
  int gap; /* jumlah whitespace sebelum token di sumber */
  FmtOpClass op;
} FmtTok;

/* ==================== Util ==================== */

static bool fmtAppend(char **out, size_t *cap, size_t *w, const char *s, size_t n) {
  if (n == 0) return true;

  if (*w + n + 1 > *cap) {
    size_t next = *cap ? *cap : 64;
    while (*w + n + 1 > next)
      next *= 2;

    char *tmp = realloc(*out, next);
    if (!tmp) return false;

    *out = tmp;
    *cap = next;
  }

  memcpy(*out + *w, s, n);
  *w += n;
  return true;
}

static bool fmtTokIs(const char *src, const FmtTok *t, const char *lit) {
  size_t l = strlen(lit);
  return (size_t)t->len == l && memcmp(src + t->start, lit, l) == 0;
}

static bool fmtIsWordChar(unsigned char c) {
  return isalnum(c) || c == '_' || c == '$' || c >= 0x80;
}

static bool fmtIsKeyword(const char *src, const FmtTok *t) {
  static const char *const keywords[] = {
      "if",     "else",   "for",    "while",  "in",     "return", "const",  "new",
      "case",   "default","break",  "continue","import", "export", "from",   "as",
      "async",  "await",  "fn",     "struct", "class",  "enum",   "extends", "not",
      "and",    "or",     "typeof",
  };

  for (size_t i = 0; i < sizeof(keywords) / sizeof(keywords[0]); i++) {
    if (fmtTokIs(src, t, keywords[i])) return true;
  }
  return false;
}

/* Token dianggap menutup operand (`x`, `"s"`, `)`, `]`, `}`, `i++`). */
static bool fmtEndsOperand(const char *src, const FmtTok *t) {
  switch (t->kind) {
  case FMT_TOK_WORD:
    return !fmtIsKeyword(src, t);
  case FMT_TOK_STRING:
    return true;
  case FMT_TOK_PUNCT:
    return fmtTokIs(src, t, ")") || fmtTokIs(src, t, "]") || fmtTokIs(src, t, "}");
  case FMT_TOK_OP:
    return t->op == FMT_OP_POSTFIX;
  }
  return false;
}

/* Token dianggap memulai operand/ekspresi (`x`, `"s"`, `(`, `[`, `-x`, `!x`). */
static bool fmtStartsExpr(const char *src, const FmtTok *t) {
  switch (t->kind) {
  case FMT_TOK_WORD:
  case FMT_TOK_STRING:
    return true;
  case FMT_TOK_PUNCT:
    return fmtTokIs(src, t, "(") || fmtTokIs(src, t, "[") || fmtTokIs(src, t, "{") ||
           fmtTokIs(src, t, "@");
  case FMT_TOK_OP:
    return fmtTokIs(src, t, "-") || fmtTokIs(src, t, "+") || fmtTokIs(src, t, "!") ||
           fmtTokIs(src, t, "~") || fmtTokIs(src, t, "*") || fmtTokIs(src, t, "&");
  }
  return false;
}

static bool fmtIsAlwaysBinary(const char *src, const FmtTok *t) {
  static const char *const ops[] = {
      "=",  "?=", "->", "=>", "==", "!=", "<=", ">=", "&&", "||",
      "+=", "-=", "*=", "/=", "%=", "|=", "&=", "^=", "<<", ">>", "?",
  };

  for (size_t i = 0; i < sizeof(ops) / sizeof(ops[0]); i++) {
    if (fmtTokIs(src, t, ops[i])) return true;
  }
  return false;
}

/* Operator multi-karakter; urutan penting (terpanjang lebih dulu). */
static int fmtMultiOpLen(const char *s, int remain) {
  static const char *const ops[] = {
      "?=", "->", "=>", "==", "!=", "<=", ">=", "&&", "||", "++", "--",
      "+=", "-=", "*=", "/=", "%=", "|=", "&=", "^=", "<<", ">>",
  };

  for (size_t i = 0; i < sizeof(ops) / sizeof(ops[0]); i++) {
    int l = (int)strlen(ops[i]);
    if (l <= remain && memcmp(s, ops[i], (size_t)l) == 0) return l;
  }
  return 0;
}

static bool fmtIsPunctChar(char c) {
  return c == '(' || c == ')' || c == '[' || c == ']' || c == '{' || c == '}' || c == ',' ||
         c == ';' || c == ':' || c == '.' || c == '@';
}

static bool fmtIsOpChar(char c) {
  return c == '=' || c == '?' || c == '+' || c == '-' || c == '*' || c == '/' || c == '%' ||
         c == '<' || c == '>' || c == '!' || c == '&' || c == '|' || c == '^' || c == '~';
}

/* ==================== Tokenizer satu baris ==================== */

/*
 * Mengisi `toks` dari [start, end). Bila menemukan komentar atau baris
 * terlalu panjang, sisa baris dilaporkan lewat `*tailAt` dan pemanggil
 * menyalinnya apa adanya.
 */
static int fmtTokenize(const char *src, int start, int end, FmtTok *toks, int max, int *tailAt) {
  int n = 0;
  int i = start;
  int gap = 0;

  *tailAt = -1;

  while (i < end) {
    unsigned char c = (unsigned char)src[i];

    if (c == ' ' || c == '\t' || c == '\r') {
      gap++;
      i++;
      continue;
    }

    /* Komentar: sisa baris disalin verbatim. */
    if (c == '#' || (c == '/' && i + 1 < end && (src[i + 1] == '/' || src[i + 1] == '*'))) {
      *tailAt = i;
      break;
    }

    if (n >= max) {
      *tailAt = i;
      break;
    }

    FmtTok *t = &toks[n];
    t->start = i;
    t->gap = gap;
    t->op = FMT_OP_NONE;
    gap = 0;

    if (c == '"' || c == '\'') {
      char quote = (char)c;
      int j = i + 1;

      while (j < end) {
        if (src[j] == '\\' && j + 1 < end) {
          j += 2;
          continue;
        }
        if (src[j] == quote) {
          j++;
          break;
        }
        j++;
      }

      t->kind = FMT_TOK_STRING;
      t->len = j - i;
      i = j;
      n++;
      continue;
    }

    if (fmtIsWordChar(c)) {
      bool number = isdigit(c) != 0;
      int j = i;

      while (j < end) {
        unsigned char cj = (unsigned char)src[j];

        if (fmtIsWordChar(cj)) {
          j++;
          continue;
        }

        /* `1.5` satu token; `arr[0].x` tetap dipisah `.`-nya. */
        if (number && cj == '.' && j + 1 < end && isdigit((unsigned char)src[j + 1])) {
          j++;
          continue;
        }

        /* `1e-9` satu token. */
        if (number && (cj == '+' || cj == '-') && j > i &&
            (src[j - 1] == 'e' || src[j - 1] == 'E') && j + 1 < end &&
            isdigit((unsigned char)src[j + 1])) {
          j++;
          continue;
        }

        break;
      }

      t->kind = FMT_TOK_WORD;
      t->len = j - i;
      i = j;
      n++;
      continue;
    }

    int opLen = fmtMultiOpLen(src + i, end - i);

    if (opLen > 0) {
      t->kind = FMT_TOK_OP;
      t->len = opLen;
      i += opLen;
      n++;
      continue;
    }

    if (fmtIsPunctChar((char)c)) {
      t->kind = FMT_TOK_PUNCT;
      t->len = 1;
    } else if (fmtIsOpChar((char)c)) {
      t->kind = FMT_TOK_OP;
      t->len = 1;
    } else {
      /* Karakter lain (mis. backslash di path): biarkan apa adanya. */
      *tailAt = i;
      break;
    }

    i++;
    n++;
  }

  return n;
}

/* ==================== Klasifikasi operator ==================== */

static void fmtClassifyOps(const char *src, FmtTok *toks, int n) {
  for (int i = 0; i < n; i++) {
    FmtTok *t = &toks[i];

    if (t->kind != FMT_TOK_OP) continue;

    /* Wildcard import/export: `import * as x from ./X`,
     * `import * from ./X`, `export * from ./X`. `*` di sini adalah
     * pemisah deklarasi, bukan operator unary, jadi butuh spasi di kedua
     * sisi (`*as`/`*from` adalah hasil salah klasifikasi). */
    if (fmtTokIs(src, t, "*") && i > 0 &&
        (fmtTokIs(src, &toks[i - 1], "import") || fmtTokIs(src, &toks[i - 1], "export"))) {
      t->op = FMT_OP_BINARY;
      continue;
    }

    bool prevOperand = i > 0 && fmtEndsOperand(src, &toks[i - 1]);
    bool nextExpr = i + 1 < n && fmtStartsExpr(src, &toks[i + 1]);

    if (fmtTokIs(src, t, "++") || fmtTokIs(src, t, "--")) {
      t->op = prevOperand ? FMT_OP_POSTFIX : FMT_OP_UNARY;
      continue;
    }

    if (fmtIsAlwaysBinary(src, t)) {
      t->op = FMT_OP_BINARY;
      continue;
    }

    if (prevOperand && nextExpr) {
      t->op = FMT_OP_BINARY;
      continue;
    }

    if (fmtTokIs(src, t, "!") || fmtTokIs(src, t, "~")) {
      t->op = FMT_OP_UNARY;
      continue;
    }

    /* `-1`, `&x`, `*p`, `+n` di awal ekspresi = unary. */
    if (!prevOperand &&
        (fmtTokIs(src, t, "-") || fmtTokIs(src, t, "+") || fmtTokIs(src, t, "*") ||
         fmtTokIs(src, t, "&"))) {
      t->op = FMT_OP_UNARY;
      continue;
    }

    t->op = FMT_OP_STICKY;
  }
}

/* ==================== Aturan spasi ==================== */

static int fmtSpaceBetween(const char *src, const FmtTok *prev, const FmtTok *cur,
                           bool ternaryColon) {
  if (!prev) return 0;

  if (cur->kind == FMT_TOK_PUNCT) {
    /* `.` menempel ke operand kiri (member access), tapi path seperti
     * `../modules` tetap butuh spasi setelah `from`. */
    if (fmtTokIs(src, cur, ".")) return fmtEndsOperand(src, prev) ? 0 : (cur->gap > 0 ? 1 : 0);
    if (fmtTokIs(src, cur, ")") || fmtTokIs(src, cur, "]") || fmtTokIs(src, cur, ",") ||
        fmtTokIs(src, cur, ";"))
      return 0;
    /* `:` — spasi sebelumnya milik user (gaya object literal, header
     * `for ...:`, dan ternary `? a : b`), kecuali ternary tanpa spasi. */
    if (fmtTokIs(src, cur, ":")) return (ternaryColon || cur->gap > 0) ? 1 : 0;
    /* `{`/`}` — jangan paksa gaya; pertahankan ada/tidaknya spasi,
     * kecuali setelah operator biner (`o ={` → `o = {`). */
    if (fmtTokIs(src, cur, "{") || fmtTokIs(src, cur, "}")) {
      if (prev->kind == FMT_TOK_OP && prev->op == FMT_OP_BINARY) return 1;
      return cur->gap > 0 ? 1 : 0;
    }
  }

  if (prev->kind == FMT_TOK_PUNCT) {
    if (fmtTokIs(src, prev, ".")) return 0;
    if (fmtTokIs(src, prev, "(") || fmtTokIs(src, prev, "[") || fmtTokIs(src, prev, "@")) return 0;
    if (fmtTokIs(src, prev, ",") || fmtTokIs(src, prev, ";")) return 1;
    if (fmtTokIs(src, prev, ":")) return 1;
    if (fmtTokIs(src, prev, "{") || fmtTokIs(src, prev, "}")) {
      if (cur->kind == FMT_TOK_OP && cur->op == FMT_OP_BINARY) return 1;
      return cur->gap > 0 ? 1 : 0;
    }
  }

  if (prev->kind == FMT_TOK_OP) {
    if (prev->op == FMT_OP_UNARY || prev->op == FMT_OP_STICKY) return 0;
    if (prev->op == FMT_OP_BINARY) return 1;
  }

  if (cur->kind == FMT_TOK_OP) {
    if (cur->op == FMT_OP_POSTFIX) return 0;
    if (cur->op == FMT_OP_UNARY) return 1;
    if (cur->op == FMT_OP_BINARY) return 1;
  }

  if ((fmtTokIs(src, cur, "(") || fmtTokIs(src, cur, "[")) && fmtEndsOperand(src, prev)) return 0;

  return 1;
}

/* ==================== Emisi ==================== */

static bool fmtEmitTokens(const char *src, int start, int end, char **out, size_t *cap,
                          size_t *w, bool *inBlock) {
  FmtTok toks[FMT_SPACE_TOK_MAX];
  int tailAt = -1;
  int n = fmtTokenize(src, start, end, toks, FMT_SPACE_TOK_MAX, &tailAt);

  fmtClassifyOps(src, toks, n);

  bool ternarySeen = false;

  for (int i = 0; i < n; i++) {
    FmtTok *t = &toks[i];
    FmtTok *prev = i > 0 ? &toks[i - 1] : NULL;

    bool ternaryColon = fmtTokIs(src, t, ":") && ternarySeen;

    if (fmtSpaceBetween(src, prev, t, ternaryColon)) {
      if (!fmtAppend(out, cap, w, " ", 1)) return false;
    }

    if (!fmtAppend(out, cap, w, src + t->start, (size_t)t->len)) return false;

    if (t->kind == FMT_TOK_OP && fmtTokIs(src, t, "?")) ternarySeen = true;
  }

  if (tailAt >= 0) {
    if (n > 0 && !fmtAppend(out, cap, w, " ", 1)) return false;
    if (!fmtAppend(out, cap, w, src + tailAt, (size_t)(end - tailAt))) return false;

    if (src[tailAt] == '/' && tailAt + 1 < end && src[tailAt + 1] == '*') {
      bool closed = false;

      for (int i = tailAt + 2; i + 1 < end; i++) {
        if (src[i] == '*' && src[i + 1] == '/') {
          closed = true;
          break;
        }
      }

      if (!closed) *inBlock = true;
    }
  }

  return true;
}

/* Proses satu baris [start, end) tanpa newline. */
static bool fmtProcessLine(const char *src, int start, int end, bool *inBlock, char **out,
                           size_t *cap, size_t *w) {
  int p = start;

  while (p < end && (src[p] == ' ' || src[p] == '\t' || src[p] == '\r'))
    p++;

  if (!fmtAppend(out, cap, w, src + start, (size_t)(p - start))) return false;

  if (p >= end) return true; /* baris kosong / hanya whitespace */

  /*
   * Baris yang masih di dalam blok komentar: salin sampai penutup blok
   * lalu normalkan sisa baris setelahnya.
   */
  if (*inBlock) {
    int close = -1;

    for (int i = p; i + 1 < end; i++) {
      if (src[i] == '*' && src[i + 1] == '/') {
        close = i + 2;
        break;
      }
    }

    if (close < 0) return fmtAppend(out, cap, w, src + p, (size_t)(end - p));

    if (!fmtAppend(out, cap, w, src + p, (size_t)(close - p))) return false;

    *inBlock = false;

    int q = close;

    while (q < end && (src[q] == ' ' || src[q] == '\t'))
      q++;

    if (!fmtAppend(out, cap, w, src + close, (size_t)(q - close))) return false;

    if (q >= end) return true;

    return fmtEmitTokens(src, q, end, out, cap, w, inBlock);
  }

  return fmtEmitTokens(src, p, end, out, cap, w, inBlock);
}

/* ==================== Entry point ==================== */

char *fmtNormalizeSpaces(const char *src, size_t len, size_t *outLen) {
  if (!outLen) return NULL;

  *outLen = 0;

  if (!src || len == 0) {
    char *empty = malloc(1);
    if (!empty) return NULL;
    empty[0] = '\0';
    return empty;
  }

  size_t cap = len + 64;
  size_t w = 0;
  char *out = malloc(cap);

  if (!out) return NULL;

  bool inBlock = false;
  size_t pos = 0;

  while (pos < len) {
    size_t end = pos;

    while (end < len && src[end] != '\n')
      end++;

    if (!fmtProcessLine(src, (int)pos, (int)end, &inBlock, &out, &cap, &w)) {
      free(out);
      return NULL;
    }

    if (end < len && !fmtAppend(&out, &cap, &w, "\n", 1)) {
      free(out);
      return NULL;
    }

    pos = end + 1;
  }

  out[w] = '\0';
  *outLen = w;

  return out;
}
