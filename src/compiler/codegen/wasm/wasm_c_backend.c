#include "rupa.h"

#include <errno.h>
#include <stdarg.h>

/* Backend WASM Track A (bootstrap): IR -> C standalone -> clang
 * --target=wasm32-wasi -> .wasm.
 *
 * Subset yang didukung:
 *   - nilai null / number / decimal / boolean / string, array/object
 *     dasar (alloc/member/index/length/equality struktural/render),
 *     variabel (store/load + const guard), operand
 *     temp/local/global/param;
 *   - aritmetika + - * / % (modulo decimal/mixed memakai fmod),
 *     unary -, perbandingan == != < <= > >=, logika ! && || (lewat
 *     IR_AND/IR_OR atau branch), concat string;
 *   - kontrol alur jump/branch/return dan fungsi (param + return);
 *   - IR_PROBE_ABSENT / IR_UNBIND untuk binding implisit loop for/rev;
 *   - print/println multi-arg + format printf-style
 *     (%s/%d/%i/%u/%x/%X/%o/%f/%F/%e/%E/%g/%G/%c/%% dengan flag,
 *     width, presisi);
 *   - IR_CHECK untuk tipe number (menerima decimal)/decimal/boolean/
 *     string;
 *   - IR_MARK_PUB (no-op metadata), IR_CAST (salin nilai), dan
 *     variabel top-level modul lintas fungsi (static Val gv_N; baca di
 *     fungsi fallback ke global sampai binding lokal present, assignment
 *     di fungsi tetap lokal seperti interpreter).
 * Opcode lain (realloc/free/strslot/interp, alloc selain array/object,
 * dsb.) ditolak dengan error jelas supaya tidak menghasilkan kode salah.
 * C runtime kecil di bawah tidak memakai librupa. */

typedef struct CBuf {
  char *data;
  size_t len;
  size_t cap;
  bool oom;
} CBuf;

static void cbInit(CBuf *b) {
  memset(b, 0, sizeof(*b));
}

static void cbFree(CBuf *b) {
  free(b->data);
  memset(b, 0, sizeof(*b));
}

static bool cbReserve(CBuf *b, size_t extra) {
  if (b->oom) return false;
  if (b->len + extra + 1 <= b->cap) return true;
  size_t next = b->cap ? b->cap * 2 : 1024;
  while (next < b->len + extra + 1) next *= 2;
  char *grown = realloc(b->data, next);
  if (!grown) {
    b->oom = true;
    return false;
  }
  b->data = grown;
  b->cap = next;
  return true;
}

static void cbAppend(CBuf *b, const char *s) {
  size_t n = s ? strlen(s) : 0;
  if (!n || !cbReserve(b, n)) return;
  memcpy(b->data + b->len, s, n);
  b->len += n;
  b->data[b->len] = '\0';
}

static void cbAppendf(CBuf *b, const char *fmt, ...) {
  char stack[256];
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(stack, sizeof(stack), fmt, ap);
  va_end(ap);
  if (n < 0) return;
  if ((size_t)n < sizeof(stack)) {
    cbAppend(b, stack);
    return;
  }
  char *heap = malloc((size_t)n + 1);
  if (!heap) {
    b->oom = true;
    return;
  }
  va_start(ap, fmt);
  vsnprintf(heap, (size_t)n + 1, fmt, ap);
  va_end(ap);
  cbAppend(b, heap);
  free(heap);
}

/* ==================== Error ==================== */

typedef struct CErr {
  char *msg;
  size_t cap;
} CErr;

static void cErrSet(CErr *e, const char *fmt, ...) {
  if (!e || !e->msg || e->cap == 0 || e->msg[0]) return;
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(e->msg, e->cap, fmt, ap);
  va_end(ap);
}

/* ==================== Runtime C ==================== */

static const char *kRuntimePrelude =
"#include <stdio.h>\n"
"#include <stdlib.h>\n"
"#include <string.h>\n"
"#include <math.h>\n"
"#include <limits.h>\n"
"\n"
"struct Val { int tag; long long num; const char *str; void *ptr; double dec; };\n"
"typedef struct Val Val;\n"
"typedef struct { int len, cap; Val *items; } Arr;\n"
"typedef struct ObjEntry { char *key; Val val; struct ObjEntry *next; } ObjEntry;\n"
"typedef struct { ObjEntry *head, *tail; } Obj;\n"
"enum { T_NULL = 0, T_NUM = 1, T_BOOL = 2, T_STR = 3, T_ARR = 4, T_OBJ = 5, T_DEC = 6, T_FN = 7 };\n"
"static Val v_null(void) { Val v = {T_NULL, 0, \"\", NULL, 0.0}; return v; }\n"
"static Val v_num(long long n) { Val v = {T_NUM, n, \"\", NULL, 0.0}; return v; }\n"
"static Val v_bool(int b) { Val v = {T_BOOL, b ? 1 : 0, \"\", NULL, 0.0}; return v; }\n"
"static Val v_str(const char *s) { Val v = {T_STR, 0, s ? s : \"\", NULL, 0.0}; return v; }\n"
"static Val v_arr(Arr *a) { Val v = {T_ARR, 0, \"\", a, 0.0}; return v; }\n"
"static Val v_obj(Obj *o) { Val v = {T_OBJ, 0, \"\", o, 0.0}; return v; }\n"
"static Val v_dec(double d) { Val v = {T_DEC, 0, \"\", NULL, d}; return v; }\n"
"static Val v_fn(long long id, void *env) { Val v = {T_FN, id, \"\", env, 0.0}; return v; }\n"
"static int rt_isnum(Val v) { return v.tag == T_NUM || v.tag == T_DEC; }\n"
"static double rt_numof(Val v) { return v.tag == T_DEC ? v.dec : (double)v.num; }\n"
"static Val rt_numres(Val a, Val b, double d) {\n"
"  if (a.tag == T_NUM && b.tag == T_NUM && isfinite(d) && floor(d) == d &&\n"
"      d >= -(double)LLONG_MAX && d <= (double)LLONG_MAX)\n"
"    return v_num((long long)d);\n"
"  return v_dec(d);\n"
"}\n"
"static void rt_fail(const char *code, const char *msg) {\n"
"  fprintf(stderr, \"%s: %s\\n\", code, msg);\n"
"  exit(1);\n"
"}\n"
"static Val *rt_env_alloc(int n) {\n"
"  Val *env = (Val *)calloc((size_t)(n > 0 ? n : 1), sizeof(Val));\n"
"  if (!env) rt_fail(\"MemoryError\", \"out of memory\");\n"
"  return env;\n"
"}\n"
"static int rt_truthy(Val v) {\n"
"  switch (v.tag) {\n"
"  case T_NULL: return 0;\n"
"  case T_NUM: return v.num != 0;\n"
"  case T_DEC: return v.dec != 0.0;\n"
"  case T_BOOL: return v.num != 0;\n"
"  case T_STR: return v.str && v.str[0];\n"
"  default: return 1;\n"
"  }\n"
"}\n"
"static char *rt_dup(const char *s) {\n"
"  size_t n = strlen(s);\n"
"  char *out = malloc(n + 1);\n"
"  if (!out) rt_fail(\"MemoryError\", \"out of memory\");\n"
"  memcpy(out, s, n + 1);\n"
"  return out;\n"
"}\n"
"typedef struct { char *p; size_t len, cap; } RStr;\n"
"static void rs_addn(RStr *s, const char *t, size_t n) {\n"
"  if (s->len + n + 1 > s->cap) {\n"
"    size_t cap = s->cap ? s->cap : 32;\n"
"    while (cap < s->len + n + 1) cap *= 2;\n"
"    char *p = realloc(s->p, cap);\n"
"    if (!p) rt_fail(\"MemoryError\", \"out of memory\");\n"
"    s->p = p; s->cap = cap;\n"
"  }\n"
"  memcpy(s->p + s->len, t, n);\n"
"  s->len += n; s->p[s->len] = '\\0';\n"
"}\n"
"static void rs_add(RStr *s, const char *t) { rs_addn(s, t, strlen(t)); }\n"
"static int rt_obj_hidden(const char *k) {\n"
"  return !k || !k[0] || !strncmp(k, \"__\", 2) ||\n"
"         !strcmp(k, \"_private\") || !strcmp(k, \"_imports\") ||\n"
"         !strcmp(k, \"_class\") || !strcmp(k, \"_created\");\n"
"}\n"
"static void rt_text_buf(RStr *s, Val v, int pm) {\n"
"  char buf[32];\n"
"  switch (v.tag) {\n"
"  case T_NULL: rs_add(s, pm ? \"undefined\" : \"null\"); break;\n"
"  case T_NUM: snprintf(buf, sizeof(buf), \"%lld\", v.num); rs_add(s, buf); break;\n"
"  case T_DEC: snprintf(buf, sizeof(buf), \"%g\", v.dec); rs_add(s, buf); break;\n"
"  case T_BOOL: rs_add(s, v.num ? \"true\" : \"false\"); break;\n"
"  case T_STR: rs_add(s, v.str ? v.str : \"\"); break;\n"
"  case T_FN: rs_add(s, \"<function>\"); break;\n"
"  case T_ARR: {\n"
"    Arr *a = (Arr *)v.ptr;\n"
"    rs_add(s, \"[\");\n"
"    for (int i = 0; a && i < a->len; i++) {\n"
"      if (i) rs_add(s, \", \");\n"
"      rt_text_buf(s, a->items[i], pm);\n"
"    }\n"
"    rs_add(s, \"]\");\n"
"    break;\n"
"  }\n"
"  case T_OBJ: {\n"
"    Obj *o = (Obj *)v.ptr;\n"
"    int first = 1;\n"
"    rs_add(s, \"{\");\n"
"    for (ObjEntry *e = o ? o->head : NULL; e; e = e->next) {\n"
"      if (rt_obj_hidden(e->key)) continue;\n"
"      if (!first) rs_add(s, \", \");\n"
"      first = 0;\n"
"      rs_add(s, e->key); rs_add(s, \": \");\n"
"      rt_text_buf(s, e->val, pm);\n"
"    }\n"
"    rs_add(s, \"}\");\n"
"    break;\n"
"  }\n"
"  default: rs_add(s, pm ? \"undefined\" : \"\"); break;\n"
"  }\n"
"}\n"
"static char *rt_text(Val v) {\n"
"  RStr s = {NULL, 0, 0};\n"
"  rt_text_buf(&s, v, 0);\n"
"  if (!s.p) return rt_dup(\"\");\n"
"  return s.p;\n"
"}\n"
"static Val rt_add(Val a, Val b) {\n"
"  if (rt_isnum(a) && rt_isnum(b)) return rt_numres(a, b, rt_numof(a) + rt_numof(b));\n"
"  char *as = rt_text(a), *bs = rt_text(b);\n"
"  size_t n = strlen(as) + strlen(bs) + 1;\n"
"  char *out = malloc(n);\n"
"  if (!out) rt_fail(\"MemoryError\", \"out of memory\");\n"
"  snprintf(out, n, \"%s%s\", as, bs);\n"
"  free(as); free(bs);\n"
"  Val v = {T_STR, 0, out, NULL, 0.0};\n"
"  return v;\n"
"}\n"
"static Val rt_sub(Val a, Val b) {\n"
"  if (rt_isnum(a) && rt_isnum(b)) return rt_numres(a, b, rt_numof(a) - rt_numof(b));\n"
"  return v_null();\n"
"}\n"
"static Val rt_mul(Val a, Val b) {\n"
"  if (rt_isnum(a) && rt_isnum(b)) return rt_numres(a, b, rt_numof(a) * rt_numof(b));\n"
"  return v_null();\n"
"}\n"
"static Val rt_div(Val a, Val b) {\n"
"  if (rt_isnum(a) && rt_isnum(b)) {\n"
"    double d = rt_numof(b);\n"
"    if (d != 0.0) return rt_numres(a, b, rt_numof(a) / d);\n"
"  }\n"
"  return v_null();\n"
"}\n"
"static Val rt_mod(Val a, Val b) {\n"
"  if (rt_isnum(a) && rt_isnum(b)) {\n"
"    double d = rt_numof(b);\n"
"    if (d != 0.0) return rt_numres(a, b, fmod(rt_numof(a), d));\n"
"  }\n"
"  return v_null();\n"
"}\n"
"static Val rt_neg(Val a) {\n"
"  if (a.tag == T_NUM) return v_num(-a.num);\n"
"  if (a.tag == T_DEC) return v_dec(-a.dec);\n"
"  return a;\n"
"}\n"
"static int rt_eq(Val a, Val b) {\n"
"  if (a.tag != b.tag) return 0;\n"
"  switch (a.tag) {\n"
"  case T_NULL: return 1;\n"
"  case T_NUM: case T_BOOL: case T_FN: return a.num == b.num;\n"
"  case T_DEC: return a.dec == b.dec;\n"
"  case T_STR: return strcmp(a.str ? a.str : \"\", b.str ? b.str : \"\") == 0;\n"
"  case T_ARR: {\n"
"    Arr *x = (Arr *)a.ptr, *y = (Arr *)b.ptr;\n"
"    int nx = x ? x->len : 0, ny = y ? y->len : 0;\n"
"    if (nx != ny) return 0;\n"
"    for (int i = 0; i < nx; i++)\n"
"      if (!rt_eq(x->items[i], y->items[i])) return 0;\n"
"    return 1;\n"
"  }\n"
"  case T_OBJ: {\n"
"    Obj *x = (Obj *)a.ptr, *y = (Obj *)b.ptr;\n"
"    int nx = 0, ny = 0;\n"
"    for (ObjEntry *e = x ? x->head : NULL; e; e = e->next) nx++;\n"
"    for (ObjEntry *e = y ? y->head : NULL; e; e = e->next) ny++;\n"
"    if (nx != ny) return 0;\n"
"    for (ObjEntry *e = x ? x->head : NULL; e; e = e->next) {\n"
"      Val rv; int found = 0;\n"
"      for (ObjEntry *f = y ? y->head : NULL; f; f = f->next)\n"
"        if (f->key && e->key && !strcmp(f->key, e->key)) { rv = f->val; found = 1; break; }\n"
"      if (!found || !rt_eq(e->val, rv)) return 0;\n"
"    }\n"
"    return 1;\n"
"  }\n"
"  default: return 0;\n"
"  }\n"
"}\n"
"static int rt_cmp(Val a, Val b, int op) {\n"
"  if (!rt_isnum(a) || !rt_isnum(b)) return 0;\n"
"  double x = rt_numof(a), y = rt_numof(b);\n"
"  switch (op) {\n"
"  case 0: return x < y;\n"
"  case 1: return x <= y;\n"
"  case 2: return x > y;\n"
"  default: return x >= y;\n"
"  }\n"
"}\n"
"static Val rt_check(Val v, int tag, const char *name) {\n"
"  if (v.tag != tag && !(tag == T_NUM && v.tag == T_DEC)) {\n"
"    char msg[128];\n"
"    snprintf(msg, sizeof(msg), \"expected type '%s'\", name);\n"
"    rt_fail(\"TypeError\", msg);\n"
"  }\n"
"  return v;\n"
"}\n"
"static void rt_store(Val *dst, int *locked, int *present, int isConst, Val v, const char *name) {\n"
"  if (*locked) {\n"
"    char msg[160];\n"
"    snprintf(msg, sizeof(msg), \"cannot reassign const variable '%s'\", name);\n"
"    rt_fail(\"ConstError\", msg);\n"
"  }\n"
"  *dst = v;\n"
"  if (present) *present = 1;\n"
"  if (isConst) *locked = 1;\n"
"}\n"
"static void rt_unbind(Val *dst, int *locked, int *present, int cond) {\n"
"  if (!cond) return;\n"
"  *dst = v_null();\n"
"  *locked = 0;\n"
"  if (present) *present = 0;\n"
"}\n"
"static int rt_is_spec(char c) {\n"
"  return c=='s'||c=='d'||c=='i'||c=='u'||c=='x'||c=='X'||c=='o'||\n"
"         c=='f'||c=='F'||c=='e'||c=='E'||c=='g'||c=='G'||c=='c'||c=='%';\n"
"}\n"
"static int rt_count_specs(const char *s) {\n"
"  int n = 0;\n"
"  for (const char *p = s; *p; p++) {\n"
"    if (*p != '%') continue;\n"
"    const char *q = p + 1;\n"
"    while (*q=='-'||*q=='+'||*q=='0'||*q==' '||*q=='#'||(*q>='0'&&*q<='9')||*q=='.') q++;\n"
"    if (!*q) break;\n"
"    if (rt_is_spec(*q) && *q != '%') n++;\n"
"    p = q;\n"
"  }\n"
"  return n;\n"
"}\n"
"static void rt_put(FILE *out, Val v) {\n"
"  RStr s = {NULL, 0, 0};\n"
"  rt_text_buf(&s, v, 1);\n"
"  if (s.p && s.len) fwrite(s.p, 1, s.len, out);\n"
"  free(s.p);\n"
"}\n"
"static Val rt_print(int argc, Val *args, int newline, FILE *out) {\n"
"  int i = 0;\n"
"  const char *fmt = NULL;\n"
"  int specs = 0;\n"
"  if (argc > 1 && args[0].tag == T_STR && args[0].str) {\n"
"    specs = rt_count_specs(args[0].str);\n"
"    if (specs > 0) fmt = args[0].str;\n"
"  }\n"
"  if (fmt) {\n"
"    int next = 1;\n"
"    const char *p = fmt;\n"
"    while (*p) {\n"
"      if (*p != '%') { fputc(*p++, out); continue; }\n"
"      const char *q = p + 1;\n"
"      while (*q=='-'||*q=='+'||*q=='0'||*q==' '||*q=='#'||(*q>='0'&&*q<='9')||*q=='.') q++;\n"
"      if (!*q || !rt_is_spec(*q)) { fputc(*p++, out); continue; }\n"
"      char spec = *q;\n"
"      int consumed = (int)(q - p) + 1;\n"
"      if (spec == '%') { fputc('%', out); p += consumed; continue; }\n"
"      Val arg = next < argc ? args[next] : v_null();\n"
"      if (spec == 's') { rt_put(out, arg); next++; p += consumed; continue; }\n"
"      size_t plen = (size_t)(q - p);\n"
"      char conv[64];\n"
"      if (plen + 4 >= sizeof(conv)) { p += consumed; next++; continue; }\n"
"      memcpy(conv, p, plen);\n"
"      size_t k = plen;\n"
"      int integral = spec=='d'||spec=='i'||spec=='u'||spec=='x'||spec=='X'||spec=='o';\n"
"      if (integral) { conv[k++]='l'; conv[k++]='l'; }\n"
"      conv[k++] = spec; conv[k] = '\\0';\n"
"      if (spec=='d'||spec=='i') {\n"
"        long long n = arg.tag==T_NUM ? arg.num : arg.tag==T_DEC ? (long long)arg.dec : arg.tag==T_BOOL ? arg.num : 0;\n"
"        fprintf(out, conv, n);\n"
"      } else if (spec=='u'||spec=='x'||spec=='X'||spec=='o') {\n"
"        unsigned long long n = arg.tag==T_NUM ? (unsigned long long)arg.num : arg.tag==T_DEC ? (unsigned long long)(long long)arg.dec : 0;\n"
"        fprintf(out, conv, n);\n"
"      } else if (spec=='f'||spec=='F'||spec=='e'||spec=='E'||spec=='g'||spec=='G') {\n"
"        double d = arg.tag==T_DEC ? arg.dec : arg.tag==T_NUM ? (double)arg.num : 0.0;\n"
"        fprintf(out, conv, d);\n"
"      } else if (spec=='c') {\n"
"        char c = arg.tag==T_NUM ? (char)arg.num : arg.tag==T_DEC ? (char)(long long)arg.dec : (arg.tag==T_STR && arg.str && arg.str[0] ? arg.str[0] : 0);\n"
"        fprintf(out, conv, c);\n"
"      }\n"
"      next++; p += consumed;\n"
"    }\n"
"    for (; next < argc; next++) { fputc(' ', out); rt_put(out, args[next]); }\n"
"  } else {\n"
"    for (i = 0; i < argc; i++) { if (i) fputc(' ', out); rt_put(out, args[i]); }\n"
"  }\n"
"  if (newline) fputc('\\n', out);\n"
"  return v_null();\n"
"}\n"
"static Val rt_array_new(Val count) {\n"
"  int n = count.tag == T_NUM && count.num > 0 ? (int)count.num : 0;\n"
"  Arr *a = (Arr *)calloc(1, sizeof(Arr));\n"
"  if (!a) rt_fail(\"MemoryError\", \"out of memory\");\n"
"  a->len = n; a->cap = n;\n"
"  if (n > 0) {\n"
"    a->items = (Val *)calloc((size_t)n, sizeof(Val));\n"
"    if (!a->items) rt_fail(\"MemoryError\", \"out of memory\");\n"
"  }\n"
"  return v_arr(a);\n"
"}\n"
"static Val rt_object_new(void) {\n"
"  Obj *o = (Obj *)calloc(1, sizeof(Obj));\n"
"  if (!o) rt_fail(\"MemoryError\", \"out of memory\");\n"
"  return v_obj(o);\n"
"}\n"
"static ObjEntry *rt_obj_find(Val base, const char *key) {\n"
"  if (base.tag != T_OBJ || !key) return NULL;\n"
"  Obj *o = (Obj *)base.ptr;\n"
"  if (!o) return NULL;\n"
"  for (ObjEntry *e = o->head; e; e = e->next)\n"
"    if (e->key && !strcmp(e->key, key)) return e;\n"
"  return NULL;\n"
"}\n"
"static Val rt_member_get(Val base, const char *key) {\n"
"  if (!key) return v_null();\n"
"  if (base.tag == T_ARR && !strcmp(key, \"length\")) {\n"
"    Arr *a = (Arr *)base.ptr;\n"
"    return v_num(a ? a->len : 0);\n"
"  }\n"
"  ObjEntry *e = rt_obj_find(base, key);\n"
"  return e ? e->val : v_null();\n"
"}\n"
"static Val rt_member_set(Val base, const char *key, Val val) {\n"
"  if (base.tag != T_OBJ || !key) return base;\n"
"  Obj *o = (Obj *)base.ptr;\n"
"  if (!o) return base;\n"
"  ObjEntry *e = rt_obj_find(base, key);\n"
"  if (e) { e->val = val; return base; }\n"
"  e = (ObjEntry *)calloc(1, sizeof(ObjEntry));\n"
"  if (!e) rt_fail(\"MemoryError\", \"out of memory\");\n"
"  e->key = rt_dup(key);\n"
"  e->val = val;\n"
"  if (o->tail) o->tail->next = e; else o->head = e;\n"
"  o->tail = e;\n"
"  return base;\n"
"}\n"
"static Val rt_index_get(Val base, Val idx) {\n"
"  if (base.tag == T_ARR && idx.tag == T_NUM) {\n"
"    Arr *a = (Arr *)base.ptr;\n"
"    int n = (int)idx.num;\n"
"    if (a && n >= 0 && n < a->len) return a->items[n];\n"
"    return v_null();\n"
"  }\n"
"  if (base.tag == T_OBJ && idx.tag == T_STR && idx.str)\n"
"    return rt_member_get(base, idx.str);\n"
"  return v_null();\n"
"}\n"
"static Val rt_index_set(Val base, Val idx, Val val) {\n"
"  if (base.tag == T_ARR && idx.tag == T_NUM) {\n"
"    Arr *a = (Arr *)base.ptr;\n"
"    int n = (int)idx.num;\n"
"    if (!a || n < 0) return base;\n"
"    if (n < a->len) { a->items[n] = val; return base; }\n"
"    if (n == a->len) {\n"
"      if (a->len == a->cap) {\n"
"        int cap = a->cap ? a->cap * 2 : 4;\n"
"        Val *items = (Val *)realloc(a->items, sizeof(Val) * (size_t)cap);\n"
"        if (!items) rt_fail(\"MemoryError\", \"out of memory\");\n"
"        a->items = items; a->cap = cap;\n"
"      }\n"
"      a->items[n] = val; a->len = n + 1;\n"
"    }\n"
"    return base;\n"
"  }\n"
"  if (base.tag == T_OBJ && idx.tag == T_STR && idx.str)\n"
"    return rt_member_set(base, idx.str, val);\n"
"  return base;\n"
"}\n"
"static Val rt_len(Val v) {\n"
"  if (v.tag == T_STR) return v_num((long long)(v.str ? strlen(v.str) : 0));\n"
"  if (v.tag == T_ARR) { Arr *a = (Arr *)v.ptr; return v_num(a ? a->len : 0); }\n"
"  if (v.tag == T_OBJ) {\n"
"    int n = 0; Obj *o = (Obj *)v.ptr;\n"
"    for (ObjEntry *e = o ? o->head : NULL; e; e = e->next) n++;\n"
"    return v_num(n);\n"
"  }\n"
"  return v_null();\n"
"}\n"
"static Val rt_isnull(Val v) { return v_bool(v.tag == T_NULL); }\n"
"static Val rt_tonumber(Val v) {\n"
"  switch (v.tag) {\n"
"  case T_NUM: case T_DEC: return v;\n"
"  case T_BOOL: return v_num(v.num != 0 ? 1 : 0);\n"
"  case T_STR: {\n"
"    const char *s = v.str ? v.str : \"\";\n"
"    char *end = NULL;\n"
"    long long iv = strtoll(s, &end, 10);\n"
"    if (end && end != s && *end == '\\0') return v_num(iv);\n"
"    double dv = strtod(s, &end);\n"
"    if (end && end != s && *end == '\\0') return v_dec(dv);\n"
"    return v_null();\n"
"  }\n"
"  default: return v_num(0);\n"
"  }\n"
"}\n"
"static Val rt_tostring(Val v) {\n"
"  if (v.tag == T_STR) return v;\n"
"  char buf[64];\n"
"  switch (v.tag) {\n"
"  case T_NULL: return v_str(\"null\");\n"
"  case T_NUM: snprintf(buf, sizeof(buf), \"%lld\", v.num); return v_str(rt_dup(buf));\n"
"  case T_DEC: snprintf(buf, sizeof(buf), \"%g\", v.dec); return v_str(rt_dup(buf));\n"
"  case T_BOOL: return v_str(v.num ? \"true\" : \"false\");\n"
"  default: return v_str(\"[object]\");\n"
"  }\n"
"}\n";

/* ==================== Module globals ==================== */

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

typedef struct GlobalNames {
  NameList names;
} GlobalNames;

/* Top-level variable yang direferensikan fungsi lain menjadi sel global
 * modul; variabel loop (probe/unbind) tidak dijadikan global. */
static GlobalNames collectGlobalNames(IRModule *ir) {
  GlobalNames gl;
  memset(&gl, 0, sizeof(gl));
  IRFunction *entry = NULL;
  for (IRFunction *f = ir->first_function; f; f = f->next)
    if (f->name && !strcmp(f->name, "__program")) { entry = f; break; }
  if (!entry) return gl;

  NameList top = {0}, used = {0}, loops = {0};
  for (IRFunction *f = ir->first_function; f; f = f->next) {
    bool isEntry = (f == entry);
    for (IRBlock *b = f->first_block; b; b = b->next)
      for (IRInstruction *i = b->first; i; i = i->next)
        scanInstructionNames(i, isEntry ? &top : &used,
                             isEntry ? &loops : NULL);
  }
  for (size_t i = 0; i < top.count; i++)
    if (nlHas(&used, top.items[i]) && !nlHas(&loops, top.items[i]))
      nlAdd(&gl.names, top.items[i]);
  free(top.items);
  free(used.items);
  free(loops.items);
  return gl;
}

static int globalNameIndex(const GlobalNames *gl, const char *name) {
  if (!gl || !name) return -1;
  for (size_t i = 0; i < gl->names.count; i++)
    if (!strcmp(gl->names.items[i], name)) return (int)i;
  return -1;
}

/* ==================== Value map per function ==================== */

typedef struct Var {
  IRValue *v;
  char name[32];
  bool isParam;
  bool isGlobal;
  bool fallbackGlobal;
  int globalIdx;
  int envIdx;
  bool envOwn; /* true: __own_env (lingkungan fungsi), false: __env (closure) */
} Var;

typedef struct PresVar {
  const char *name;
  bool isParam;
} PresVar;

typedef struct FuncMap {
  Var *vars;
  size_t count;
  size_t cap;
  PresVar *pres;
  size_t presCount;
  size_t presCap;
} FuncMap;

static void fmInit(FuncMap *m) {
  memset(m, 0, sizeof(*m));
}

static void fmFree(FuncMap *m) {
  free(m->vars);
  free(m->pres);
  memset(m, 0, sizeof(*m));
}

static int fmAddPres(FuncMap *m, const char *name, bool isParam) {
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

static int fmPresIdx(FuncMap *m, const char *name) {
  if (!name) return -1;
  for (size_t i = 0; i < m->presCount; i++)
    if (!strcmp(m->pres[i].name, name)) return (int)i;
  return -1;
}

static const char *fmName(FuncMap *m, IRValue *v, bool isParam) {
  if (!v) return "v_null()";
  for (size_t i = 0; i < m->count; i++)
    if (m->vars[i].v == v) return m->vars[i].name;
  if (m->count == m->cap) {
    size_t next = m->cap ? m->cap * 2 : 16;
    Var *grown = realloc(m->vars, next * sizeof(*grown));
    if (!grown) return NULL;
    m->vars = grown;
    m->cap = next;
  }
  Var *slot = &m->vars[m->count];
  slot->v = v;
  slot->isParam = isParam;
  slot->isGlobal = false;
  slot->fallbackGlobal = false;
  slot->globalIdx = -1;
  slot->envIdx = -1;
  slot->envOwn = false;
  snprintf(slot->name, sizeof(slot->name), "v%zu", m->count);
  m->count++;
  return slot->name;
}

static Var *varOf(FuncMap *m, IRValue *v) {
  for (size_t i = 0; i < m->count; i++)
    if (m->vars[i].v == v) return &m->vars[i];
  return NULL;
}

static void markFunctionGlobals(FuncMap *m, bool isEntry,
                               const GlobalNames *gl) {
  if (!m || !gl) return;
  for (size_t i = 0; i < m->count; i++) {
    Var *var = &m->vars[i];
    IRValue *v = var->v;
    if (!v || !v->data.name) continue;
    if (v->kind != IR_VALUE_LOCAL && v->kind != IR_VALUE_GLOBAL) continue;
    int gi = globalNameIndex(gl, v->data.name);
    if (gi < 0) continue;
    var->globalIdx = gi;
    if (isEntry)
      var->isGlobal = true;
    else if (!var->isParam)
      var->fallbackGlobal = true;
  }
}

static IRFunction *findFunctionByName(IRModule *ir, const char *name);

/* Capture lokal closure (bukan sel global modul) mendapat slot environment. */
static int fnCaptureEnvIndex(const IRFunction *fn, const GlobalNames *gl,
                             const char *name) {
  if (!fn || !name || !gl) return -1;
  int idx = 0;
  for (size_t i = 0; i < fn->capture_count; i++) {
    const char *cn = fn->captures[i];
    if (!cn || globalNameIndex(gl, cn) >= 0) continue;
    if (!strcmp(cn, name)) return idx;
    idx++;
  }
  return -1;
}

static size_t fnCaptureEnvCount(const IRFunction *fn, const GlobalNames *gl) {
  if (!fn || !gl) return 0;
  size_t n = 0;
  for (size_t i = 0; i < fn->capture_count; i++) {
    const char *cn = fn->captures[i];
    if (cn && globalNameIndex(gl, cn) < 0) n++;
  }
  return n;
}

typedef struct CapSet {
  const char **names;
  size_t count;
  size_t cap;
} CapSet;

static void capSetFree(CapSet *cs) {
  if (!cs) return;
  free(cs->names);
  cs->names = NULL;
  cs->count = cs->cap = 0;
}

static void capSetAdd(CapSet *cs, const char *name) {
  if (!cs || !name) return;
  for (size_t i = 0; i < cs->count; i++)
    if (!strcmp(cs->names[i], name)) return;
  if (cs->count == cs->cap) {
    size_t next = cs->cap ? cs->cap * 2 : 4;
    const char **grown = realloc(cs->names, next * sizeof(*grown));
    if (!grown) return;
    cs->names = grown;
    cs->cap = next;
  }
  cs->names[cs->count++] = name;
}

static int capSetIndex(const CapSet *cs, const char *name) {
  if (!cs || !name) return -1;
  for (size_t i = 0; i < cs->count; i++)
    if (!strcmp(cs->names[i], name)) return (int)i;
  return -1;
}

/* Daftar capture lokal dari closure yang dibuat fn (layout environment). */
static CapSet functionCaptureEnvNames(IRModule *ir, IRFunction *fn,
                                      const GlobalNames *gl) {
  CapSet cs;
  memset(&cs, 0, sizeof(cs));
  if (!ir || !fn || !gl) return cs;
  for (IRBlock *b = fn->first_block; b; b = b->next) {
    for (IRInstruction *i = b->first; i; i = i->next) {
      if (i->op != IR_INTERP) continue;
      char cname[32];
      snprintf(cname, sizeof(cname), "__closure_%d", (int)i->data.call.count);
      IRFunction *tf = findFunctionByName(ir, cname);
      if (!tf) continue;
      for (size_t k = 0; k < tf->capture_count; k++) {
        const char *cn = tf->captures[k];
        if (!cn || globalNameIndex(gl, cn) >= 0) continue;
        capSetAdd(&cs, cn);
      }
    }
  }
  return cs;
}

/* Indeks environment closure mengikuti layout fungsi induk (shared). */
static int closureCaptureEnvIndex(IRModule *ir, IRFunction *closureFn,
                                  const GlobalNames *gl, const char *name) {
  if (!ir || !closureFn || !gl || !name) return -1;
  if (closureFn->name && !strncmp(closureFn->name, "__closure_", 10)) {
    int id = atoi(closureFn->name + 10);
    for (IRFunction *p = ir->first_function; p; p = p->next) {
      bool parent = false;
      for (IRBlock *b = p->first_block; b && !parent; b = b->next)
        for (IRInstruction *i = b->first; i; i = i->next)
          if (i->op == IR_INTERP && (int)i->data.call.count == id) {
            parent = true;
            break;
          }
      if (!parent) continue;
      CapSet cs = functionCaptureEnvNames(ir, p, gl);
      int idx = capSetIndex(&cs, name);
      capSetFree(&cs);
      if (idx >= 0) return idx;
    }
  }
  return fnCaptureEnvIndex(closureFn, gl, name);
}

static void markFunctionCaptures(FuncMap *m, IRFunction *fn,
                                 const GlobalNames *gl, IRModule *ir) {
  if (!m || !fn || !gl) return;
  CapSet own = ir ? functionCaptureEnvNames(ir, fn, gl) : (CapSet){0};
  bool closureFn = fn->capture_count > 0;
  for (size_t i = 0; i < m->count; i++) {
    Var *var = &m->vars[i];
    IRValue *v = var->v;
    if (!v || !v->data.name) continue;
    if (v->kind != IR_VALUE_LOCAL && v->kind != IR_VALUE_GLOBAL &&
        v->kind != IR_VALUE_PARAM)
      continue;
    if (closureFn) {
      for (size_t k = 0; k < fn->capture_count; k++) {
        if (!fn->captures[k] || strcmp(fn->captures[k], v->data.name) != 0)
          continue;
        /* Capture top-level: baca lewat fallbackGlobal, tulis lokal.
         * Capture lokal: baca dari environment, tulis lokal (presence). */
        if (globalNameIndex(gl, v->data.name) < 0) {
          var->envIdx = closureCaptureEnvIndex(ir, fn, gl, v->data.name);
          var->envOwn = false;
        }
        break;
      }
    }
    if (var->envIdx < 0) {
      int li = capSetIndex(&own, v->data.name);
      if (li >= 0) {
        var->envIdx = li;
        var->envOwn = true;
      }
    }
  }
  capSetFree(&own);
}

static IRFunction *findFunctionByName(IRModule *ir, const char *name) {
  if (!ir || !name) return NULL;
  for (IRFunction *f = ir->first_function; f; f = f->next)
    if (f->name && !strcmp(f->name, name)) return f;
  return NULL;
}

static void collectOperand(FuncMap *m, IRValue *v, CErr *err) {
  if (!v) return;
  if (v->kind == IR_VALUE_CONSTANT || v->kind == IR_VALUE_FUNCTION ||
      v->kind == IR_VALUE_NONE)
    return;
  if (!fmName(m, v, v->kind == IR_VALUE_PARAM))
    cErrSet(err, "wasm-c backend: kehabisan memori saat memetakan nilai");
  if (v->kind != IR_VALUE_TEMP && v->data.name &&
      fmAddPres(m, v->data.name, v->kind == IR_VALUE_PARAM) < 0)
    cErrSet(err, "wasm-c backend: kehabisan memori saat memetakan presence");
}

static void collectFunctionValues(FuncMap *m, IRFunction *fn, CErr *err) {
  for (size_t p = 0; p < fn->param_count; p++) {
    IRValue *pv = fn->params[p];
    if (pv && (!fmName(m, pv, true) ||
               (pv->data.name && fmAddPres(m, pv->data.name, true) < 0)))
      cErrSet(err, "wasm-c backend: kehabisan memori");
  }
  for (IRBlock *b = fn->first_block; b; b = b->next) {
    for (IRInstruction *i = b->first; i; i = i->next) {
      if (!i) continue;
      collectOperand(m, i->result, err);
      switch (i->op) {
      case IR_CONST:
      case IR_LOAD:
      case IR_NEG:
      case IR_NOT:
        collectOperand(m, i->data.unary.value, err);
        break;
      case IR_ADD: case IR_SUB: case IR_MUL: case IR_DIV: case IR_MOD:
      case IR_EQ: case IR_NE: case IR_LT: case IR_LE: case IR_GT: case IR_GE:
      case IR_AND: case IR_OR:
        collectOperand(m, i->data.binary.left, err);
        collectOperand(m, i->data.binary.right, err);
        break;
      case IR_STORE:
        if (i->data.store.target && i->data.store.target->kind != IR_VALUE_FUNCTION)
          collectOperand(m, i->data.store.target, err);
        collectOperand(m, i->data.store.value, err);
        break;
      case IR_CALL:
        if (i->data.call.callee && i->data.call.callee->kind != IR_VALUE_FUNCTION &&
            i->data.call.callee->kind != IR_VALUE_GLOBAL &&
            i->data.call.callee->kind != IR_VALUE_LOCAL)
          collectOperand(m, i->data.call.callee, err);
        for (size_t k = 0; k < i->data.call.count; k++)
          collectOperand(m, i->data.call.args[k], err);
        break;
      case IR_RETURN:
        collectOperand(m, i->data.return_value.value, err);
        break;
      case IR_BRANCH:
        collectOperand(m, i->data.branch.condition, err);
        break;
      case IR_CHECK:
        collectOperand(m, i->data.check.value, err);
        break;
      case IR_MEMBER_GET:
        collectOperand(m, i->data.member_get.object, err);
        break;
      case IR_MEMBER_SET:
        collectOperand(m, i->data.member_set.object, err);
        collectOperand(m, i->data.member_set.value, err);
        break;
      case IR_INDEX_GET:
        collectOperand(m, i->data.index_get.array, err);
        collectOperand(m, i->data.index_get.index, err);
        break;
      case IR_INDEX_SET:
        collectOperand(m, i->data.index_set.array, err);
        collectOperand(m, i->data.index_set.index, err);
        collectOperand(m, i->data.index_set.value, err);
        break;
      case IR_ALLOC:
        collectOperand(m, i->data.alloc.count, err);
        break;
      case IR_PROBE_ABSENT: {
        IRValue *pt = i->data.probe.target;
        if (pt && pt->data.name && fmAddPres(m, pt->data.name, false) < 0)
          cErrSet(err, "wasm-c backend: kehabisan memori");
        break;
      }
      case IR_UNBIND: {
        IRValue *ut = i->data.unbind.target;
        if (ut) {
          collectOperand(m, ut, err);
          if (ut->data.name && fmAddPres(m, ut->data.name, false) < 0)
            cErrSet(err, "wasm-c backend: kehabisan memori");
        }
        collectOperand(m, i->data.unbind.condition, err);
        break;
      }
      case IR_CAST:
        collectOperand(m, i->data.cast.value, err);
        break;
      default:
        break;
      }
    }
  }
}

/* ==================== Emit helpers ==================== */

static const char *opName(IROpcode op) {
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

static void emitCString(CBuf *out, const char *s) {
  cbAppend(out, "\"");
  if (s) {
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
      switch (*p) {
      case '\\': cbAppend(out, "\\\\"); break;
      case '"': cbAppend(out, "\\\""); break;
      case '\n': cbAppend(out, "\\n"); break;
      case '\r': cbAppend(out, "\\r"); break;
      case '\t': cbAppend(out, "\\t"); break;
      default:
        if (*p < 32 || *p >= 127) cbAppendf(out, "\\%03o", (unsigned)*p);
        else cbAppendf(out, "%c", (char)*p);
        break;
      }
    }
  }
  cbAppend(out, "\"");
}

static const char *varName(FuncMap *m, IRValue *v) {
  for (size_t i = 0; i < m->count; i++)
    if (m->vars[i].v == v) return m->vars[i].name;
  return NULL;
}

static const char *varNameByName(FuncMap *m, const char *name) {
  if (!name) return NULL;
  for (size_t i = 0; i < m->count; i++) {
    IRValue *v = m->vars[i].v;
    if (v && v->data.name && !strcmp(v->data.name, name))
      return m->vars[i].name;
  }
  return NULL;
}

static bool isNamedValue(IRValue *v) {
  return v && v->kind != IR_VALUE_TEMP && v->kind != IR_VALUE_CONSTANT &&
         v->kind != IR_VALUE_FUNCTION;
}

static void emitValueExpr(CBuf *out, FuncMap *m, IRValue *v, CErr *err,
                          const char *fnName) {
  if (!v) {
    cbAppend(out, "v_null()");
    return;
  }
  switch (v->kind) {
  case IR_VALUE_CONSTANT:
    switch (v->data.constant.kind) {
    case IR_CONST_NUMBER:
      cbAppendf(out, "v_num(%lldLL)", (long long)v->data.constant.as.number);
      return;
    case IR_CONST_BOOLEAN:
      cbAppendf(out, "v_bool(%d)",
                v->data.constant.as.boolean ? 1 : 0);
      return;
    case IR_CONST_NULL:
      cbAppend(out, "v_null()");
      return;
    case IR_CONST_STRING: {
      RuntimeValue sv = valueStringLiteral(v->data.constant.as.string);
      cbAppend(out, "v_str(");
      emitCString(out, sv.as.string ? sv.as.string : "");
      cbAppend(out, ")");
      return;
    }
    case IR_CONST_DECIMAL:
      cbAppendf(out, "v_dec(%a)", v->data.constant.as.decimal);
      return;
    default:
      cbAppend(out, "v_null()");
      return;
    }
  case IR_VALUE_FUNCTION:
  case IR_VALUE_NONE:
    cErrSet(err,
            "wasm-c backend: nilai fungsi 'fn:%s' belum didukung sebagai "
            "operand di fungsi '%s'",
            v->data.name ? v->data.name : "?", fnName);
    cbAppend(out, "v_null()");
    return;
  default: {
    Var *var = varOf(m, v);
    if (var) {
      if (var->envIdx >= 0) {
        if (var->envOwn) {
          cbAppendf(out, "__own_env[%d]", var->envIdx);
        } else {
          int pidx = fmPresIdx(m, v->data.name);
          if (pidx >= 0)
            cbAppendf(out, "(pres_%d ? %s : __env[%d])", pidx, var->name,
                      var->envIdx);
          else
            cbAppendf(out, "__env[%d]", var->envIdx);
        }
      } else if (var->isGlobal) {
        cbAppendf(out, "gv_%d", var->globalIdx);
      } else if (var->fallbackGlobal) {
        int pidx = fmPresIdx(m, v->data.name);
        if (pidx >= 0)
          cbAppendf(out, "(pres_%d ? %s : gv_%d)", pidx, var->name,
                    var->globalIdx);
        else
          cbAppend(out, var->name);
      } else {
        cbAppend(out, var->name);
      }
    } else {
      cErrSet(err, "wasm-c backend: nilai '%s' tidak dikenal di fungsi '%s'",
              v->data.name ? v->data.name : "?", fnName);
      cbAppend(out, "v_null()");
    }
    return;
  }
  }
}

static void emitAssign(CBuf *out, FuncMap *m, IRValue *target, IRValue *value,
                       bool isConst, const char *valueExpr, CErr *err,
                       const char *fnName) {
  (void)value;
  if (!target) return;
  if (target->kind == IR_VALUE_CONSTANT) {
    cErrSet(err, "wasm-c backend: tidak bisa store ke konstanta di fungsi '%s'",
            fnName);
    return;
  }
  Var *tv = varOf(m, target);
  const char *name = tv ? tv->name : varName(m, target);
  if (!name) {
    cErrSet(err, "wasm-c backend: target store tidak dikenal di fungsi '%s'",
            fnName);
    return;
  }
  if (tv && tv->envIdx >= 0 && tv->envOwn) {
    cbAppendf(out, "  __own_env[%d] = %s;\n", tv->envIdx, valueExpr);
    return;
  }
  if (isNamedValue(target)) {
    const char *label = target->data.name ? target->data.name : name;
    int pidx = fmPresIdx(m, target->data.name);
    cbAppend(out, "  rt_store(&");
    if (tv && tv->isGlobal)
      cbAppendf(out, "gv_%d", tv->globalIdx);
    else
      cbAppend(out, name);
    cbAppend(out, ", &lock_");
    cbAppend(out, name + 1);
    cbAppend(out, ", ");
    if (pidx >= 0) cbAppendf(out, "&pres_%d", pidx);
    else cbAppend(out, "NULL");
    cbAppend(out, ", ");
    cbAppend(out, isConst ? "1" : "0");
    cbAppend(out, ", ");
    cbAppend(out, valueExpr);
    cbAppend(out, ", ");
    emitCString(out, label);
    cbAppend(out, ");\n");
  } else {
    cbAppendf(out, "  %s = %s;\n", name, valueExpr);
  }
}

static bool typeCheckTag(const char *typeName, int *tagOut) {
  if (!strcmp(typeName, "number")) { *tagOut = 1; return true; }
  if (!strcmp(typeName, "boolean")) { *tagOut = 2; return true; }
  if (!strcmp(typeName, "string")) { *tagOut = 3; return true; }
  if (!strcmp(typeName, "decimal")) { *tagOut = 6; return true; }
  if (!strcmp(typeName, "object")) { *tagOut = 5; return true; }
  return false;
}

static IRBlock *blockAt(IRFunction *fn, IRBlock *target) {
  (void)fn;
  return target;
}

typedef struct Blocks {
  IRBlock **items;
  size_t count;
} Blocks;

static int blockIndex(Blocks *bs, IRBlock *b) {
  for (size_t i = 0; i < bs->count; i++)
    if (bs->items[i] == b) return (int)i;
  return -1;
}

static bool findFunctionIndex(IRModule *ir, const char *name, int *idxOut) {
  int idx = 0;
  for (IRFunction *f = ir->first_function; f; f = f->next, idx++) {
    if (f->name && name && !strcmp(f->name, name)) {
      *idxOut = idx;
      return true;
    }
  }
  return false;
}

static bool fnAssignsNameC(IRFunction *fn, const char *name) {
  if (!fn || !name) return false;
  for (IRBlock *bl = fn->first_block; bl; bl = bl->next)
    for (IRInstruction *in = bl->first; in; in = in->next) {
      if (in->op != IR_STORE) continue;
      IRValue *t = in->data.store.target;
      if (t && t->data.name && !strcmp(t->data.name, name)) return true;
    }
  return false;
}

static void emitFunction(CBuf *out, IRModule *ir, IRFunction *fn, int fnIdx,
                         bool isEntry, const GlobalNames *globals,
                         CErr *err) {
  FuncMap map;
  fmInit(&map);
  collectFunctionValues(&map, fn, err);
  markFunctionGlobals(&map, isEntry, globals);
  markFunctionCaptures(&map, fn, globals, ir);
  size_t envCount = fnCaptureEnvCount(fn, globals);
  CapSet ownCaps = functionCaptureEnvNames(ir, fn, globals);
  if (err->msg && err->msg[0]) {
    fmFree(&map);
    return;
  }

  /* Kumpulkan daftar blok berurutan. */
  Blocks blocks = {0};
  for (IRBlock *b = fn->first_block; b; b = b->next) {
    blocks.items = realloc(blocks.items, (blocks.count + 1) * sizeof(*blocks.items));
    if (!blocks.items) {
      cErrSet(err, "wasm-c backend: kehabisan memori");
      break;
    }
    blocks.items[blocks.count++] = b;
  }

  const char *fname = fn->name ? fn->name : "anonymous";
  if (isEntry) {
    cbAppend(out, "int main(void) {\n");
  } else {
    cbAppendf(out, "static Val fn_%d(", fnIdx);
    size_t emitted = 0;
    if (envCount > 0) {
      cbAppend(out, "Val *__env");
      emitted = 1;
    }
    for (size_t p = 0; p < fn->param_count; p++) {
      IRValue *pv = fn->params[p];
      const char *pn = pv ? varName(&map, pv) : NULL;
      if (!pn) continue;
      if (emitted) cbAppend(out, ", ");
      cbAppendf(out, "Val %s", pn);
      emitted++;
    }
    if (!emitted) cbAppend(out, "void");
    cbAppend(out, ") {\n");
  }

  /* Environment bersama untuk variabel lokal yang di-capture closure. */
  if (ownCaps.count > 0)
    cbAppendf(out, "  Val *__own_env = rt_env_alloc(%zu);\n", ownCaps.count);
  /* Param yang di-capture harus masuk ke environment bersama. */
  for (size_t i = 0; i < map.count; i++) {
    Var *v = &map.vars[i];
    if (v->isParam && v->envIdx >= 0 && v->envOwn)
      cbAppendf(out, "  __own_env[%d] = %s;\n", v->envIdx, v->name);
  }

  /* Deklarasi lokal + lock. Variabel top-level global dipakai langsung
   * lewat gv_N, tetapi lock/presence-nya tetap per fungsi. */
  for (size_t i = 0; i < map.count; i++) {
    Var *v = &map.vars[i];
    if (v->isParam || v->isGlobal) continue;
    cbAppendf(out, "  Val %s = v_null();\n", v->name);
  }
  for (size_t i = 0; i < map.count; i++) {
    Var *v = &map.vars[i];
    cbAppendf(out, "  int lock_%s = 0;\n", v->name + 1);
  }
  for (size_t i = 0; i < map.presCount; i++) {
    cbAppendf(out, "  int pres_%zu = %d;\n", i,
              map.pres[i].isParam ? 1 : 0);
  }

  for (size_t bi = 0; bi < blocks.count; bi++) {
    IRBlock *b = blocks.items[bi];
    cbAppendf(out, "L_%d_%d: ;\n", fnIdx, (int)bi);
    for (IRInstruction *i = b->first; i; i = i->next) {
      if (err->msg && err->msg[0]) break;
      switch (i->op) {
      case IR_NOP:
        break;
      case IR_CONST:
      case IR_LOAD: {
        CBuf val;
        cbInit(&val);
        emitValueExpr(&val, &map, i->data.unary.value, err, fname);
        emitAssign(out, &map, i->result, i->data.unary.value, false,
                   val.data ? val.data : "v_null()", err, fname);
        cbFree(&val);
        break;
      }
      case IR_STORE: {
        IRValue *t = i->data.store.target;
        if (t && t->kind == IR_VALUE_FUNCTION) break;
        CBuf val;
        cbInit(&val);
        emitValueExpr(&val, &map, i->data.store.value, err, fname);
        emitAssign(out, &map, t, i->data.store.value, i->data.store.isConst,
                   val.data ? val.data : "v_null()", err, fname);
        cbFree(&val);
        break;
      }
      case IR_ADD:
      case IR_SUB:
      case IR_MUL:
      case IR_DIV:
      case IR_MOD:
      case IR_EQ:
      case IR_NE:
      case IR_LT:
      case IR_LE:
      case IR_GT:
      case IR_GE:
      case IR_AND:
      case IR_OR: {
        CBuf l, r, expr;
        cbInit(&l); cbInit(&r); cbInit(&expr);
        emitValueExpr(&l, &map, i->data.binary.left, err, fname);
        emitValueExpr(&r, &map, i->data.binary.right, err, fname);
        const char *le = l.data ? l.data : "v_null()";
        const char *re = r.data ? r.data : "v_null()";
        switch (i->op) {
        case IR_ADD:
          cbAppendf(&expr, "rt_add(%s, %s)", le, re);
          break;
        case IR_SUB:
          cbAppendf(&expr, "rt_sub(%s, %s)", le, re);
          break;
        case IR_MUL:
          cbAppendf(&expr, "rt_mul(%s, %s)", le, re);
          break;
        case IR_DIV:
          cbAppendf(&expr, "rt_div(%s, %s)", le, re);
          break;
        case IR_MOD:
          cbAppendf(&expr, "rt_mod(%s, %s)", le, re);
          break;
        case IR_EQ:
          cbAppendf(&expr, "v_bool(rt_eq(%s, %s))", le, re);
          break;
        case IR_NE:
          cbAppendf(&expr, "v_bool(!rt_eq(%s, %s))", le, re);
          break;
        case IR_LT:
          cbAppendf(&expr, "v_bool(rt_cmp(%s, %s, 0))", le, re);
          break;
        case IR_LE:
          cbAppendf(&expr, "v_bool(rt_cmp(%s, %s, 1))", le, re);
          break;
        case IR_GT:
          cbAppendf(&expr, "v_bool(rt_cmp(%s, %s, 2))", le, re);
          break;
        case IR_GE:
          cbAppendf(&expr, "v_bool(rt_cmp(%s, %s, 3))", le, re);
          break;
        case IR_AND:
          cbAppendf(&expr, "v_bool(rt_truthy(%s) && rt_truthy(%s))", le, re);
          break;
        default:
          cbAppendf(&expr, "v_bool(rt_truthy(%s) || rt_truthy(%s))", le, re);
          break;
        }
        emitAssign(out, &map, i->result, NULL, false,
                   expr.data ? expr.data : "v_null()", err, fname);
        cbFree(&l); cbFree(&r); cbFree(&expr);
        break;
      }
      case IR_MEMBER_GET: {
        CBuf obj, expr;
        cbInit(&obj); cbInit(&expr);
        emitValueExpr(&obj, &map, i->data.member_get.object, err, fname);
        cbAppend(&expr, "rt_member_get(");
        cbAppend(&expr, obj.data ? obj.data : "v_null()");
        cbAppend(&expr, ", ");
        emitCString(&expr, i->data.member_get.member ? i->data.member_get.member : "");
        cbAppend(&expr, ")");
        emitAssign(out, &map, i->result, NULL, false,
                   expr.data ? expr.data : "v_null()", err, fname);
        cbFree(&obj); cbFree(&expr);
        break;
      }
      case IR_MEMBER_SET: {
        CBuf obj, val, stmt;
        cbInit(&obj); cbInit(&val); cbInit(&stmt);
        emitValueExpr(&obj, &map, i->data.member_set.object, err, fname);
        emitValueExpr(&val, &map, i->data.member_set.value, err, fname);
        cbAppend(&stmt, "rt_member_set(");
        cbAppend(&stmt, obj.data ? obj.data : "v_null()");
        cbAppend(&stmt, ", ");
        emitCString(&stmt, i->data.member_set.member ? i->data.member_set.member : "");
        cbAppend(&stmt, ", ");
        cbAppend(&stmt, val.data ? val.data : "v_null()");
        cbAppend(&stmt, ");");
        cbAppendf(out, "  %s\n", stmt.data ? stmt.data : "");
        cbFree(&obj); cbFree(&val); cbFree(&stmt);
        break;
      }
      case IR_INDEX_GET: {
        CBuf arr, idx, expr;
        cbInit(&arr); cbInit(&idx); cbInit(&expr);
        emitValueExpr(&arr, &map, i->data.index_get.array, err, fname);
        emitValueExpr(&idx, &map, i->data.index_get.index, err, fname);
        cbAppendf(&expr, "rt_index_get(%s, %s)",
                  arr.data ? arr.data : "v_null()",
                  idx.data ? idx.data : "v_null()");
        emitAssign(out, &map, i->result, NULL, false,
                   expr.data ? expr.data : "v_null()", err, fname);
        cbFree(&arr); cbFree(&idx); cbFree(&expr);
        break;
      }
      case IR_INDEX_SET: {
        CBuf arr, idx, val;
        cbInit(&arr); cbInit(&idx); cbInit(&val);
        emitValueExpr(&arr, &map, i->data.index_set.array, err, fname);
        emitValueExpr(&idx, &map, i->data.index_set.index, err, fname);
        emitValueExpr(&val, &map, i->data.index_set.value, err, fname);
        cbAppendf(out, "  rt_index_set(%s, %s, %s);\n",
                  arr.data ? arr.data : "v_null()",
                  idx.data ? idx.data : "v_null()",
                  val.data ? val.data : "v_null()");
        cbFree(&arr); cbFree(&idx); cbFree(&val);
        break;
      }
      case IR_ALLOC: {
        IRTypeKind kind = i->data.alloc.type ? i->data.alloc.type->kind : IR_TYPE_NULL;
        if (kind == IR_TYPE_ARRAY) {
          CBuf cnt, expr;
          cbInit(&cnt); cbInit(&expr);
          emitValueExpr(&cnt, &map, i->data.alloc.count, err, fname);
          cbAppendf(&expr, "rt_array_new(%s)",
                    cnt.data ? cnt.data : "v_null()");
          emitAssign(out, &map, i->result, NULL, false,
                     expr.data ? expr.data : "v_null()", err, fname);
          cbFree(&cnt); cbFree(&expr);
        } else if (kind == IR_TYPE_OBJECT) {
          emitAssign(out, &map, i->result, NULL, false, "rt_object_new()", err, fname);
        } else {
          cErrSet(err,
                  "wasm-c backend: alloc tipe non-array/object di fungsi '%s' belum didukung",
                  fname);
        }
        break;
      }
      case IR_INTERP: {
        /* Closure (tanpa/dengan capture): node arrow/anon yang di-lower
         * menjadi fungsi `__closure_<id>` menjadi nilai T_FN. Capture
         * lokal disalin ke environment; variabel top-level tetap lewat
         * sel global modul. Selain closure ditolak. */
        char cname[32];
        snprintf(cname, sizeof(cname), "__closure_%d", (int)i->data.call.count);
        int cidx = -1;
        if (!findFunctionIndex(ir, cname, &cidx)) {
          cErrSet(err,
                  "wasm-c backend: opcode 'interp' di fungsi '%s' belum didukung "
                  "(di luar subset IR murni: sizeof/try/async/destructure/stdlib)",
                  fname);
          break;
        }
        IRFunction *tf = findFunctionByName(ir, cname);
        size_t en = fnCaptureEnvCount(tf, globals);
        CBuf expr;
        cbInit(&expr);
        if (en > 0)
          cbAppendf(&expr, "v_fn(%d, __own_env)", cidx);
        else
          cbAppendf(&expr, "v_fn(%d, NULL)", cidx);
        emitAssign(out, &map, i->result, NULL, false,
                   expr.data ? expr.data : "v_null()", err, fname);
        cbFree(&expr);
        break;
      }
      case IR_STRSLOT_GET: {
        /* String slot di Track A = nilai Val langsung (tanpa handle GC). */
        CBuf val;
        cbInit(&val);
        emitValueExpr(&val, &map, i->data.strslot_get.pointer, err, fname);
        emitAssign(out, &map, i->result, NULL, false,
                   val.data ? val.data : "v_null()", err, fname);
        cbFree(&val);
        break;
      }
      case IR_STRSLOT_SET: {
        /* Nilai string langsung tersimpan di sel variabel. */
        CBuf val;
        cbInit(&val);
        emitValueExpr(&val, &map, i->data.strslot_set.value, err, fname);
        emitAssign(out, &map, i->data.strslot_set.pointer, NULL, false,
                   val.data ? val.data : "v_null()", err, fname);
        cbFree(&val);
        break;
      }
      case IR_REALLOC:
      case IR_FREE:
        cErrSet(err,
                "wasm-c backend: opcode '%s' di fungsi '%s' belum didukung",
                opName(i->op), fname);
        break;
      case IR_PROBE_ABSENT: {
        IRValue *pt = i->data.probe.target;
        int pidx = pt ? fmPresIdx(&map, pt->data.name) : -1;
        CBuf expr;
        cbInit(&expr);
        if (pidx >= 0) cbAppendf(&expr, "v_bool(pres_%d == 0)", pidx);
        else cbAppend(&expr, "v_bool(1)");
        emitAssign(out, &map, i->result, NULL, false,
                   expr.data ? expr.data : "v_bool(1)", err, fname);
        cbFree(&expr);
        break;
      }
      case IR_UNBIND: {
        IRValue *ut = i->data.unbind.target;
        if (!ut) break;
        Var *uv = varOf(&map, ut);
        const char *un = uv ? uv->name : varName(&map, ut);
        if (!un && ut->data.name) un = varNameByName(&map, ut->data.name);
        if (!un) {
          cErrSet(err,
                  "wasm-c backend: target unbind tak dikenal di fungsi '%s'",
                  fname);
          break;
        }
        CBuf cond;
        cbInit(&cond);
        if (i->data.unbind.condition)
          emitValueExpr(&cond, &map, i->data.unbind.condition, err, fname);
        else
          cbAppend(&cond, "v_bool(1)");
        int pidx = fmPresIdx(&map, ut->data.name);
        cbAppendf(out, "  rt_unbind(&");
        if (uv && uv->isGlobal)
          cbAppendf(out, "gv_%d", uv->globalIdx);
        else
          cbAppend(out, un);
        cbAppendf(out, ", &lock_%s, ", un + 1);
        if (pidx >= 0) cbAppendf(out, "&pres_%d", pidx);
        else cbAppend(out, "NULL");
        cbAppendf(out, ", rt_truthy(%s));\n",
                  cond.data ? cond.data : "v_bool(1)");
        cbFree(&cond);
        break;
      }
      case IR_CAST: {
        CBuf val;
        cbInit(&val);
        emitValueExpr(&val, &map, i->data.cast.value, err, fname);
        emitAssign(out, &map, i->result, NULL, false,
                   val.data ? val.data : "v_null()", err, fname);
        cbFree(&val);
        break;
      }
      case IR_MARK_PUB:
        /* Metadata export surface; standalone WASM tidak mengekspor
         * binding per nama. */
        break;
      case IR_NEG: {
        CBuf l, expr;
        cbInit(&l); cbInit(&expr);
        emitValueExpr(&l, &map, i->data.unary.value, err, fname);
        const char *le = l.data ? l.data : "v_null()";
        cbAppendf(&expr, "rt_neg(%s)", le);
        emitAssign(out, &map, i->result, NULL, false,
                   expr.data ? expr.data : "v_null()", err, fname);
        cbFree(&l); cbFree(&expr);
        break;
      }
      case IR_NOT: {
        CBuf l;
        cbInit(&l);
        emitValueExpr(&l, &map, i->data.unary.value, err, fname);
        const char *le = l.data ? l.data : "v_null()";
        CBuf expr;
        cbInit(&expr);
        cbAppendf(&expr, "v_bool(!rt_truthy(%s))", le);
        emitAssign(out, &map, i->result, NULL, false,
                   expr.data ? expr.data : "v_null()", err, fname);
        cbFree(&l); cbFree(&expr);
        break;
      }
      case IR_CHECK: {
        const char *tn = i->data.check.type ? i->data.check.type : "";
        int tag = 0;
        if (!typeCheckTag(tn, &tag)) {
          cErrSet(err,
                  "wasm-c backend: check tipe '%s' di fungsi '%s' belum "
                  "didukung",
                  tn, fname);
          break;
        }
        CBuf val;
        cbInit(&val);
        emitValueExpr(&val, &map, i->data.check.value, err, fname);
        const char *ve = val.data ? val.data : "v_null()";
        CBuf expr;
        cbInit(&expr);
        cbAppendf(&expr, "rt_check(%s, %d, ", ve, tag);
        emitCString(&expr, tn);
        cbAppend(&expr, ")");
        cbAppendf(out, "  (void)%s;\n",
                  expr.data ? expr.data : "v_null()");
        cbFree(&val); cbFree(&expr);
        break;
      }
      case IR_CALL: {
        const char *cname = NULL;
        IRValue *callee = i->data.call.callee;
        if (callee && (callee->kind == IR_VALUE_FUNCTION ||
                       callee->kind == IR_VALUE_GLOBAL ||
                       callee->kind == IR_VALUE_LOCAL ||
                       callee->kind == IR_VALUE_PARAM))
          cname = callee->data.name;
        if (!cname) {
          cErrSet(err,
                  "wasm-c backend: call ke callee non-nama di fungsi '%s' "
                  "belum didukung",
                  fname);
          break;
        }
        CBuf argExprs[32];
        size_t argc = i->data.call.count;
        if (argc > 32) {
          cErrSet(err,
                  "wasm-c backend: call '%s' dengan %zu argumen belum didukung",
                  cname, argc);
          break;
        }
        for (size_t a = 0; a < argc; a++) {
          cbInit(&argExprs[a]);
          emitValueExpr(&argExprs[a], &map, i->data.call.args[a], err, fname);
        }
        if (err->msg && err->msg[0]) {
          for (size_t a = 0; a < argc; a++) cbFree(&argExprs[a]);
          break;
        }
        if (!strcmp(cname, "print") || !strcmp(cname, "println")) {
          size_t firstArg = 0;
          const char *fdExpr = "stdout";
          if (argc >= 1) {
            IRValue *a0 = i->data.call.args[0];
            if (a0 && a0->data.name &&
                (a0->kind == IR_VALUE_LOCAL ||
                 a0->kind == IR_VALUE_GLOBAL ||
                 a0->kind == IR_VALUE_PARAM) &&
                (!strcmp(a0->data.name, "stdout") ||
                 !strcmp(a0->data.name, "stderr")) &&
                !fnAssignsNameC(fn, a0->data.name)) {
              firstArg = 1;
              fdExpr = !strcmp(a0->data.name, "stderr") ? "stderr" : "stdout";
            }
          }
          size_t msgc = argc - firstArg;
          CBuf call;
          cbInit(&call);
          cbAppendf(&call, "rt_print(%zu, ", msgc);
          if (msgc == 0) {
            cbAppend(&call, "NULL");
          } else {
            cbAppend(&call, "(Val[]){");
            for (size_t a = 0; a < msgc; a++) {
              if (a) cbAppend(&call, ", ");
              CBuf *e = &argExprs[firstArg + a];
              cbAppend(&call, e->data ? e->data : "v_null()");
            }
            cbAppend(&call, "}");
          }
          cbAppendf(&call, ", %d, %s)",
                    !strcmp(cname, "println") ? 1 : 0, fdExpr);
          if (i->result) {
            emitAssign(out, &map, i->result, NULL, false,
                       call.data ? call.data : "v_null()", err, fname);
          } else {
            cbAppendf(out, "  %s;\n", call.data ? call.data : "v_null()");
          }
          cbFree(&call);
        } else if ((!strcmp(cname, "len") || !strcmp(cname, "isNull") ||
                    !strcmp(cname, "toNumber") || !strcmp(cname, "toString")) &&
                   argc >= 1) {
          CBuf call;
          cbInit(&call);
          if (!strcmp(cname, "len")) cbAppend(&call, "rt_len(");
          else if (!strcmp(cname, "isNull")) cbAppend(&call, "rt_isnull(");
          else if (!strcmp(cname, "toNumber")) cbAppend(&call, "rt_tonumber(");
          else cbAppend(&call, "rt_tostring(");
          cbAppendf(&call, "%s)",
                    argExprs[0].data ? argExprs[0].data : "v_null()");
          if (i->result) {
            emitAssign(out, &map, i->result, NULL, false,
                       call.data ? call.data : "v_null()", err, fname);
          } else {
            cbAppendf(out, "  %s;\n", call.data ? call.data : "v_null()");
          }
          cbFree(&call);
        } else {
          int idx = -1;
          if (!findFunctionIndex(ir, cname, &idx)) {
            if (callee->kind == IR_VALUE_FUNCTION) {
              cErrSet(err,
                      "wasm-c backend: call '%s' di fungsi '%s' belum didukung",
                      cname, fname);
            } else {
              /* Closure lewat variabel/nilai: dispatch dinamis T_FN. */
              CBuf cexpr, call;
              cbInit(&cexpr); cbInit(&call);
              emitValueExpr(&cexpr, &map, callee, err, fname);
              cbAppendf(&call, "rt_call_fn(%s, %zu, ",
                        cexpr.data ? cexpr.data : "v_null()", argc);
              if (argc == 0) {
                cbAppend(&call, "NULL");
              } else {
                cbAppend(&call, "(Val[]){");
                for (size_t a = 0; a < argc; a++) {
                  if (a) cbAppend(&call, ", ");
                  cbAppend(&call, argExprs[a].data ? argExprs[a].data : "v_null()");
                }
                cbAppend(&call, "}");
              }
              cbAppend(&call, ")");
              if (i->result) {
                emitAssign(out, &map, i->result, NULL, false,
                           call.data ? call.data : "v_null()", err, fname);
              } else {
                cbAppendf(out, "  %s;\n", call.data ? call.data : "v_null()");
              }
              cbFree(&cexpr); cbFree(&call);
            }
          } else {
            IRFunction *target = NULL;
            int n = 0;
            for (IRFunction *f = ir->first_function; f; f = f->next, n++)
              if (n == idx) { target = f; break; }
            if (target && argc != target->param_count) {
              cErrSet(err,
                      "wasm-c backend: call '%s' butuh %zu argumen, diberi %zu "
                      "(fungsi '%s')",
                      cname, target->param_count, argc, fname);
            } else {
              CBuf call;
              cbInit(&call);
              cbAppendf(&call, "fn_%d(", idx);
              for (size_t a = 0; a < argc; a++) {
                if (a) cbAppend(&call, ", ");
                cbAppend(&call, argExprs[a].data ? argExprs[a].data : "v_null()");
              }
              cbAppend(&call, ")");
              if (i->result) {
                emitAssign(out, &map, i->result, NULL, false,
                           call.data ? call.data : "v_null()", err, fname);
              } else {
                cbAppendf(out, "  %s;\n", call.data ? call.data : "v_null()");
              }
              cbFree(&call);
            }
          }
        }
        for (size_t a = 0; a < argc; a++) cbFree(&argExprs[a]);
        break;
      }
      case IR_JUMP: {
        IRBlock *t = i->data.jump.target;
        int ti = t ? blockIndex(&blocks, t) : -1;
        if (ti < 0) {
          cErrSet(err,
                  "wasm-c backend: jump ke blok tak dikenal di fungsi '%s'",
                  fname);
          break;
        }
        cbAppendf(out, "  goto L_%d_%d;\n", fnIdx, ti);
        break;
      }
      case IR_BRANCH: {
        IRBlock *tb = i->data.branch.then_block;
        IRBlock *eb = i->data.branch.else_block;
        int ti = tb ? blockIndex(&blocks, tb) : -1;
        int ei = eb ? blockIndex(&blocks, eb) : -1;
        if (ti < 0 || (!eb && ei < 0)) {
          cErrSet(err,
                  "wasm-c backend: branch ke blok tak dikenal di fungsi '%s'",
                  fname);
          break;
        }
        CBuf cond;
        cbInit(&cond);
        emitValueExpr(&cond, &map, i->data.branch.condition, err, fname);
        if (eb) {
          cbAppendf(out, "  if (rt_truthy(%s)) goto L_%d_%d; else goto L_%d_%d;\n",
                    cond.data ? cond.data : "v_null()", fnIdx, ti, fnIdx, ei);
        } else {
          cbAppendf(out, "  if (rt_truthy(%s)) goto L_%d_%d;\n",
                    cond.data ? cond.data : "v_null()", fnIdx, ti);
        }
        cbFree(&cond);
        break;
      }
      case IR_RETURN: {
        if (isEntry) {
          cbAppend(out, "  return 0;\n");
        } else {
          CBuf val;
          cbInit(&val);
          emitValueExpr(&val, &map, i->data.return_value.value, err, fname);
          cbAppendf(out, "  return %s;\n",
                    val.data ? val.data : "v_null()");
          cbFree(&val);
        }
        break;
      }
      default:
        cErrSet(err,
                "wasm-c backend: opcode '%s' di fungsi '%s' belum didukung",
                opName(i->op), fname);
        break;
      }
    }
    if (err->msg && err->msg[0]) break;
  }

  (void)blockAt;
  if (isEntry)
    cbAppend(out, "  return 0;\n}\n\n");
  else
    cbAppend(out, "  return v_null();\n}\n\n");

  capSetFree(&ownCaps);
  free(blocks.items);
  fmFree(&map);
}

/* ==================== Compiler driver ==================== */

static void shellQuote(char *out, size_t cap, const char *s) {
  size_t w = 0;
  if (!cap) return;
  out[w++] = '\'';
  if (s) {
    for (; *s && w + 5 < cap; s++) {
      if (*s == '\'') {
        out[w++] = '\'';
        out[w++] = '\\';
        out[w++] = '\'';
        out[w++] = '\'';
      } else {
        out[w++] = *s;
      }
    }
  }
  if (w + 1 < cap) out[w++] = '\'';
  out[w] = '\0';
}

static bool fileExists(const char *path) {
  FILE *fp = fopen(path, "rb");
  if (!fp) return false;
  fclose(fp);
  return true;
}

int compileIRWasmC(IRModule *ir, Node *ast, const char *sourcePath,
                   const char *output) {
  (void)ast;
  if (!ir || !output || !*output) {
    fprintf(stderr, "rupa: wasm-c: IR dan output wajib diisi\n");
    return 1;
  }

  CErr err = {0};
  char errBuf[512] = {0};
  err.msg = errBuf;
  err.cap = sizeof(errBuf);

  /* Cari __program dan jumlah fungsi. */
  int entryIdx = -1, count = 0;
  for (IRFunction *f = ir->first_function; f; f = f->next, count++) {
    if (f->name && !strcmp(f->name, "__program")) entryIdx = count;
  }
  if (entryIdx < 0) {
    fprintf(stderr, "wasm-c backend: fungsi '__program' tidak ditemukan\n");
    return 1;
  }

  GlobalNames globals = collectGlobalNames(ir);

  CBuf out;
  cbInit(&out);
  cbAppend(&out, "/* generated by rupa wasm-c backend */\n");
  cbAppend(&out, kRuntimePrelude);

  for (size_t i = 0; i < globals.names.count; i++)
    cbAppendf(&out, "static Val gv_%zu = {0, 0, 0, 0, 0.0};\n", i);
  if (globals.names.count) cbAppend(&out, "\n");

  /* Forward declaration semua fungsi non-entry. */
  {
    int idx = 0;
    for (IRFunction *f = ir->first_function; f; f = f->next, idx++) {
      if (idx == entryIdx) continue;
      cbAppendf(&out, "static Val fn_%d(", idx);
      FuncMap pm;
      fmInit(&pm);
      size_t emitted = 0;
      if (fnCaptureEnvCount(f, &globals) > 0) {
        cbAppend(&out, "Val *__env");
        emitted = 1;
      }
      for (size_t p = 0; p < f->param_count; p++) {
        IRValue *pv = f->params[p];
        if (!pv) continue;
        const char *pn = fmName(&pm, pv, true);
        if (!pn) continue;
        if (emitted) cbAppend(&out, ", ");
        cbAppendf(&out, "Val %s", pn);
        emitted++;
      }
      if (!emitted) cbAppend(&out, "void");
      cbAppend(&out, ");\n");
      fmFree(&pm);
    }
    cbAppend(&out, "\n");
  }

  /* Closure wrappers + dispatcher untuk IR_INTERP / call tak langsung. */
  {
    int idx = 0;
    for (IRFunction *f = ir->first_function; f; f = f->next, idx++) {
      if (idx == entryIdx) continue;
      cbAppendf(&out, "static Val cl_%d(int argc, Val *argv, void *env) {\n", idx);
      cbAppendf(&out,
                "  if (argc != %zu) rt_fail(\"TypeError\", \"closure arity mismatch\");\n",
                f->param_count);
      cbAppendf(&out, "  return fn_%d(", idx);
      size_t cargs = 0;
      if (fnCaptureEnvCount(f, &globals) > 0) {
        cbAppend(&out, "(Val *)env");
        cargs = 1;
      }
      for (size_t p = 0; p < f->param_count; p++) {
        if (cargs++ > 0) cbAppend(&out, ", ");
        cbAppendf(&out, "argv[%zu]", p);
      }
      cbAppend(&out, ");\n}\n");
    }
    cbAppend(&out, "static Val rt_call_fn(Val f, int argc, Val *argv) {\n");
    cbAppend(&out,
              "  if (f.tag != T_FN) rt_fail(\"TypeError\", \"value is not callable\");\n");
    cbAppend(&out, "  switch ((int)f.num) {\n");
    idx = 0;
    for (IRFunction *f = ir->first_function; f; f = f->next, idx++) {
      if (idx == entryIdx) continue;
      cbAppendf(&out, "  case %d: return cl_%d(argc, argv, f.ptr);\n", idx, idx);
    }
    cbAppend(&out, "  default: rt_fail(\"TypeError\", \"unknown closure\");\n");
    cbAppend(&out, "  }\n  return v_null();\n}\n\n");
  }

  /* Body fungsi: entry dulu? Urutan bebas karena ada forward decl. */
  {
    int idx = 0;
    for (IRFunction *f = ir->first_function; f; f = f->next, idx++) {
      emitFunction(&out, ir, f, idx, idx == entryIdx, &globals, &err);
      if (err.msg[0]) break;
    }
  }
  free(globals.names.items);

  if (out.oom && !err.msg[0])
    snprintf(err.msg, err.cap, "wasm-c backend: kehabisan memori");
  if (err.msg[0] || out.oom) {
    if (sourcePath && *sourcePath)
      fprintf(stderr, "%s: %s\n", sourcePath, err.msg);
    else
      fprintf(stderr, "%s\n", err.msg);
    cbFree(&out);
    return 1;
  }

  char tmp[2048];
  snprintf(tmp, sizeof(tmp), "%s.rupa.wasm.c", output);
  FILE *fp = fopen(tmp, "wb");
  if (!fp) {
    fprintf(stderr, "rupa: wasm-c: tidak bisa menulis %s: %s\n", tmp,
            strerror(errno));
    cbFree(&out);
    return 1;
  }
  size_t wrote = out.len ? fwrite(out.data, 1, out.len, fp) : 0;
  bool wroteOk = (wrote == out.len) && (fclose(fp) == 0);
  cbFree(&out);
  if (!wroteOk) {
    remove(tmp);
    fprintf(stderr, "rupa: wasm-c: gagal menulis %s\n", tmp);
    return 1;
  }

  const char *cc = getenv("RUPA_WASM_CC");
  if (!cc || !*cc) cc = "clang";

  /* sysroot: env WASI_SYSROOT menang; default Debian (/usr/lib/wasm32-wasi)
   * memakai /usr; toolchain wasi-sdk memakai sysroot bawaannya. */
  const char *sysroot = getenv("WASI_SYSROOT");
  char sysrootFlag[512] = "";
  if (sysroot && *sysroot) {
    char q[256];
    shellQuote(q, sizeof(q), sysroot);
    snprintf(sysrootFlag, sizeof(sysrootFlag), "--sysroot=%s", q);
  } else if (fileExists("/usr/lib/wasm32-wasi/crt1.o")) {
    snprintf(sysrootFlag, sizeof(sysrootFlag), "--sysroot=/usr");
  }

  char qOut[1024], qSrc[1024];
  shellQuote(qOut, sizeof(qOut), output);
  shellQuote(qSrc, sizeof(qSrc), tmp);

  char cmd[4096];
  int n = snprintf(cmd, sizeof(cmd),
                   "%s --target=wasm32-wasi %s -O2 -o %s %s", cc,
                   sysrootFlag, qOut, qSrc);
  bool ok = n > 0 && (size_t)n < sizeof(cmd) && system(cmd) == 0;
  remove(tmp);
  if (!ok) {
    fprintf(stderr, "rupa: wasm-c: gagal compile %s ke %s (cek clang + "
                    "wasm32-wasi sysroot)\n",
            sourcePath ? sourcePath : "?", output);
    return 1;
  }
  return 0;
}
