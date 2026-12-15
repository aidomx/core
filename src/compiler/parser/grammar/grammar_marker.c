#include <rupa.h>

/* Method marker grammar (design/new_class.txt poin 4/5): `@created` —
 * lexer mengemit AT + LITERAL_ID; unit ini menyusun NODE_MARKER yang
 * membungkus statement sesudahnya (method decl) sebagai value.
 *
 *   @created
 *   create(m: MonsterType) { ... }
 *
 * Marker dengan target memakai `:` — dipakai binding event view:
 *
 *   @onclick:abc
 *   handleClick(e: Event) { ... }
 *
 * Target boleh berupa:
 *
 *   @onclick:abc            → marker id `@abc` (bentuk lama)
 *   @onclick:abc.class      → id `@abc` + class `.class`
 *   @onclick:.abc           → selector class
 *   @onclick: ".abc"        → selector CSS apa adanya
 *   @onclick: "#abc"
 *   @onclick: "button.primary"
 *
 * Target berkutip ditandai dengan sentinel `=` di depan target pada nama
 * marker (`onclick:=.abc`). Consumer (event registry) membuang sentinel
 * itu dan menyimpan flag `css`, sehingga target berkutip diperlakukan
 * sebagai selector CSS murni, sedangkan target tanpa kutip tetap kompatibel
 * dengan marker id lama.
 *
 * Marker TIDAK berdiri sendiri sebagai statement eksekusi: consumer
 * (classBuildInstance dsb.) membaca NODE_MARKER di body class dan
 * mengaitkan marker ke method yang di-wrap. */

static bool markerNameToken(TokenType type) {
  return type == IDENTIFIER || type == LITERAL_ID || type == KEYWORD;
}

static bool markerAppend(char **buf, size_t *length, size_t *capacity,
                         const char *text) {
  if (!buf || !length || !capacity || !text) return false;
  size_t add = strlen(text);
  if (*length + add + 1 > *capacity) {
    size_t next = *capacity ? *capacity * 2 : 64;
    while (next < *length + add + 1) next *= 2;
    char *grown = realloc(*buf, next);
    if (!grown) return false;
    *buf = grown;
    *capacity = next;
  }
  memcpy(*buf + *length, text, add);
  *length += add;
  (*buf)[*length] = '\0';
  return true;
}

int grammarParseMarker(Request *r, int a, int b, int limit, int *pos) {
  (void)b;
  Token *t = r->tokens;

  if (t->data[a].type != AT)
    return GRAMMAR_NO_MATCH;
  if (a + 1 >= limit || t->data[a + 1].type != LITERAL_ID)
    return GRAMMAR_NO_MATCH;

  int name = parseAtom(r, &t->data[a + 1]);
  int after = a + 2;

  /* `:target` opsional. `@onclick:abc` → marker "onclick:abc". */
  int colon = after;
  while (colon < limit && grammarIsWhitespace(t, colon))
    colon++;
  if (colon < limit && t->data[colon].type == COLON) {
    int target = colon + 1;
    while (target < limit && grammarIsWhitespace(t, target))
      target++;

    if (target < limit) {
      char *suffix = NULL;
      size_t suffixLen = 0;
      size_t suffixCap = 0;
      bool quoted = false;
      int next = target;

      if (t->data[target].type == STRING) {
        quoted = true;
        /* Token STRING masih menyimpan kutip + escape; nilai runtime-nya
         * (selector CSS) diambil lewat decoder literal yang sama. */
        RuntimeValue literal = valueStringLiteral(t->data[target].value);
        if (!markerAppend(&suffix, &suffixLen, &suffixCap,
                          literal.as.string ? literal.as.string : "")) {
          free(suffix);
          return -1;
        }
        next = target + 1;
      } else {
        /* Bentuk tanpa kutip: `abc`, `abc.class`, `.abc`, `.a.b`. */
        int k = target;
        bool expectName = false;
        if (t->data[k].type == DOT) {
          if (!markerAppend(&suffix, &suffixLen, &suffixCap, ".")) {
            free(suffix);
            return -1;
          }
          k++;
          expectName = true;
        }
        while (k < limit) {
          if (!markerNameToken(t->data[k].type)) break;
          if (!markerAppend(&suffix, &suffixLen, &suffixCap,
                            t->data[k].value ? t->data[k].value : "")) {
            free(suffix);
            return -1;
          }
          k++;
          int dot = k;
          if (dot < limit && t->data[dot].type == DOT && dot + 1 < limit &&
              markerNameToken(t->data[dot + 1].type)) {
            if (!markerAppend(&suffix, &suffixLen, &suffixCap, ".")) {
              free(suffix);
              return -1;
            }
            k = dot + 1;
            continue;
          }
          break;
        }
        if (expectName && suffixLen == 1) {
          /* Hanya "." — bukan target; biarkan grammar lain menanganinya. */
          suffixLen = 0;
          if (suffix) suffix[0] = '\0';
          k = target;
        }
        next = k;
      }

      if (suffixLen > 0) {
        const char *base = t->data[a + 1].value;
        size_t size = strlen(base) + strlen(suffix) + 3;
        char *combined = malloc(size);
        if (!combined) {
          free(suffix);
          return -1;
        }
        snprintf(combined, size, "%s:%s%s", base, quoted ? "=" : "", suffix);
        name = createString(r->node, combined, NODE_LITERAL_ID);
        free(combined);
        after = next;
      }
      free(suffix);
    }
  }

  /* Statement yang di-mark: baris berikutnya (method decl). */
  int p = after;
  while (p < limit && grammarIsWhitespace(t, p))
    p++;
  int value = -1;
  if (p < limit) {
    int mpos = p;
    int m = grammarParseStatement(r, &mpos, limit);
    if (m != GRAMMAR_NO_MATCH && m >= 0) {
      value = m;
      p = mpos; /* maju MELEWATI statement yang di-mark. */
    } else {
      p = after;
    }
  }

  *pos = p;
  return createMarker(r->node, name, value);
}
