#include <rupa.h>

static int line_of(State *s) {
  return s->input->line;
}

int processString(State *state, int start, int end, int *next, bool *waiting) {
  const char *s = state->input->content;
  char quote = s[start];
  bool escaped = false;
  int p = start + 1;

  while (p < end) {
    char c = s[p++];
    if (escaped) {
      escaped = false;
      continue;
    }
    if (c == '\\') {
      escaped = true;
      continue;
    }
    if (c == quote) {
      char *value = substring(s, start, p);
      if (!value) return -1;
      addToken(state->tokens, createDataToken(value, NULL, STRING, line_of(state), start));
      gcfree(value);
      *next = p;
      *waiting = false;
      return 0;
    }
  }

  *waiting = true;
  return -1;
}

/* Literal HTML mentah — hanya dipanggil di file ber-pragma @unsafe:html.
 *
 * `start` menunjuk '<' dari tag pembuka. Nilai token = teks HTML apa
 * adanya (tanpa kutip), jadi parser memperlakukannya sebagai string tanpa
 * interpolasi `{...}`. Tag berpasangan dihitung berlapis untuk nama yang
 * sama (<div><div></div></div>). Bila bentuknya bukan tag yang utuh —
 * mis. `a < b` atau `x<b` — fungsi gagal dan lexer memakai operator '<'.
 */
int processHtmlLiteral(State *state, int start, int end, int *next) {
  const char *s = state->input->content;
  int p = start + 1;
  if (p >= end || s[start] != '<') return 0;

  /* <!doctype ...> dan <!-- ... --> sepanjang sampai '>' pertama. */
  if (s[p] == '!') {
    int q = p + 1;
    while (q < end && s[q] != '>') {
      if (s[q] == '\n') return 0;
      q++;
    }
    if (q >= end) return 0;
    char *value = substring(s, start, q + 1);
    if (!value) return 0;
    addToken(state->tokens, createDataToken(value, NULL, HTML, line_of(state), start));
    gcfree(value);
    *next = q + 1;
    return 1;
  }

  if (!isalpha((unsigned char)s[p])) return 0;

  int nameStart = p;
  while (p < end && (isalnum((unsigned char)s[p]) || s[p] == '-'))
    p++;
  int nameLen = p - nameStart;
  if (nameLen <= 0 || nameLen > 32) return 0;
  char name[33];
  memcpy(name, s + nameStart, (size_t)nameLen);
  name[nameLen] = '\0';

  /* Cari '>' penutup tag pembuka; kutip atribut boleh memuat '>'. */
  int q = p;
  char quote = 0;
  while (q < end) {
    char ch = s[q];
    if (quote) {
      if (ch == quote) quote = 0;
    } else if (ch == '"' || ch == '\'') {
      quote = ch;
    } else if (ch == '>') {
      break;
    } else if (ch == '<') {
      return 0;
    }
    q++;
  }
  if (q >= end) return 0;

  /* Tag self-closing / void: cukup sampai '>'. */
  int lastNonSpace = q - 1;
  while (lastNonSpace > nameStart && (s[lastNonSpace] == ' ' || s[lastNonSpace] == '\t'))
    lastNonSpace--;
  if (s[lastNonSpace] == '/') {
    char *value = substring(s, start, q + 1);
    if (!value) return 0;
    addToken(state->tokens, createDataToken(value, NULL, HTML, line_of(state), start));
    gcfree(value);
    *next = q + 1;
    return 1;
  }

  /* Tag berpasangan: hitung tag bernama sama sampai penutup seimbang. */
  char closer[40];
  int closerLen = snprintf(closer, sizeof(closer), "</%s", name);
  if (closerLen <= 0 || closerLen >= (int)sizeof(closer)) return 0;

  int depth = 1;
  int r = q + 1;
  while (r < end) {
    if (s[r] != '<') {
      r++;
      continue;
    }
    if (r + 1 < end && s[r + 1] == '/') {
      if ((int)(end - r) >= closerLen && !strncmp(s + r, closer, (size_t)closerLen)) {
        depth--;
        if (depth == 0) {
          int e = r + closerLen;
          while (e < end && s[e] != '>')
            e++;
          if (e >= end) return 0;
          char *value = substring(s, start, e + 1);
          if (!value) return 0;
          addToken(state->tokens, createDataToken(value, NULL, HTML, line_of(state), start));
          gcfree(value);
          *next = e + 1;
          return 1;
        }
      }
    } else if (r + 1 + nameLen <= end && !strncmp(s + r + 1, name, (size_t)nameLen)) {
      char after = s[r + 1 + nameLen];
      if (!(isalnum((unsigned char)after) || after == '-')) depth++;
    }
    r++;
  }
  return 0;
}

int processNumber(State *state, int start, int end, int *next, bool *waiting) {
  const char *s = state->input->content;
  int p = start;
  bool dot = false;
  bool digitAfterDot = false;

  /* Hex literal 0x... (mis. 0xff, 0xDEADBEEF): digit hex saja —
   * huruf lain setelah 0x tetap ditolak (bukan identifier). */
  if (p + 2 < end && s[p] == '0' && (s[p + 1] == 'x' || s[p + 1] == 'X') &&
      isxdigit((unsigned char)s[p + 2])) {
    p += 2;
    while (p < end && isxdigit((unsigned char)s[p]))
      p++;
    /* Hex diikuti huruf/underscore = invalid (bukan identifier). */
    if (p < end && (isalpha((unsigned char)s[p]) || s[p] == '_')) return -1;

    char *value = substring(s, start, p);
    if (!value) return -1;
    addToken(state->tokens,
             createDataToken(value, NULL, NUMBER, line_of(state), start));
    gcfree(value);
    *next = p;
    *waiting = false;
    return 0;
  }

  while (p < end && isdigit((unsigned char)s[p]))
    p++;

  if (p < end && s[p] == '.') {
    dot = true;
    p++;
    while (p < end && isdigit((unsigned char)s[p])) {
      digitAfterDot = true;
      p++;
    }
    if (!digitAfterDot) {
      if (p >= end) {
        *waiting = true;
        return -1;
      }
      return -1;
    }
  }

  if (p < end && (isalpha((unsigned char)s[p]) || s[p] == '_')) return -1;

  char *value = substring(s, start, p);
  if (!value) return -1;
  TokenType type = dot ? DECIMAL : NUMBER;
  addToken(state->tokens, createDataToken(value, NULL, type, line_of(state), start));
  gcfree(value);
  *next = p;
  *waiting = false;
  return 0;
}
