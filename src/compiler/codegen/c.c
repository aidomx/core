#include "rupa.h"

#include <errno.h>
#include <stdarg.h>

/* readlink (/proc/self/exe) untuk resolve root project saat compile -o
 * dari direktori mana pun — preseden serve.c (guard platform). */
#if defined(__unix__) || defined(__APPLE__) || defined(__linux__)
#include <unistd.h>
#define CODEGEN_HAS_READLINK 1
#else
#define CODEGEN_HAS_READLINK 0
#endif

/* Native C backend for the current IR.  The generated program uses the
 * existing Rupa runtime, but the hot control/data flow is emitted as C
 * instead of going through executeIR(). */

typedef struct {
  const IRValue **items;
  size_t count;
  size_t cap;
} ValueList;

typedef struct {
  const IRFunction **items;
  size_t count;
  size_t cap;
} FunctionList;

typedef struct {
  FILE *fp;
  ValueList temps;
  FunctionList functions;
  Node *ast;
  const char *sourcePath;
  bool usesInterp;
  bool unsupported;
  char reason[256];
} CGen;

static void fail(CGen *g, const char *fmt, ...) {
  if (g->unsupported) return;
  g->unsupported = true;
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(g->reason, sizeof(g->reason), fmt, ap);
  va_end(ap);
}

static int pushValue(ValueList *list, const IRValue *v) {
  if (!v || v->kind != IR_VALUE_TEMP) return 1;
  for (size_t i = 0; i < list->count; i++)
    if (list->items[i] == v) return 1;
  if (list->count == list->cap) {
    size_t cap = list->cap ? list->cap * 2 : 32;
    const IRValue **next = realloc(list->items, cap * sizeof(*next));
    if (!next) return 0;
    list->items = next;
    list->cap = cap;
  }
  list->items[list->count++] = v;
  return 1;
}

static int pushFunction(FunctionList *list, const IRFunction *fn) {
  if (!fn) return 1;
  if (list->count == list->cap) {
    size_t cap = list->cap ? list->cap * 2 : 16;
    const IRFunction **next = realloc(list->items, cap * sizeof(*next));
    if (!next) return 0;
    list->items = next;
    list->cap = cap;
  }
  list->items[list->count++] = fn;
  return 1;
}

static void collectValue(CGen *g, IRValue *v) {
  if (!v) return;
  if (!pushValue(&g->temps, v)) fail(g, "out of memory while collecting IR values");
}

static void collectInstruction(CGen *g, IRInstruction *i) {
  if (!i) return;
  collectValue(g, i->result);
  switch (i->op) {
  case IR_CONST: collectValue(g, i->data.unary.value); break;
  case IR_LOAD: collectValue(g, i->data.unary.value); break;
  case IR_STORE: collectValue(g, i->data.store.target); collectValue(g, i->data.store.value); break;
  case IR_ADD: case IR_SUB: case IR_MUL: case IR_DIV: case IR_MOD:
  case IR_EQ: case IR_NE: case IR_LT: case IR_LE: case IR_GT: case IR_GE:
  case IR_AND: case IR_OR:
    collectValue(g, i->data.binary.left); collectValue(g, i->data.binary.right); break;
  case IR_NEG: case IR_NOT: collectValue(g, i->data.unary.value); break;
  case IR_MEMBER_GET:
    collectValue(g, i->data.member_get.object); break;
  case IR_MEMBER_SET:
    collectValue(g, i->data.member_set.object); collectValue(g, i->data.member_set.value); break;
  case IR_INDEX_GET:
    collectValue(g, i->data.index_get.array); collectValue(g, i->data.index_get.index); break;
  case IR_INDEX_SET:
    collectValue(g, i->data.index_set.array); collectValue(g, i->data.index_set.index); collectValue(g, i->data.index_set.value); break;
  case IR_CALL:
    collectValue(g, i->data.call.callee);
    for (size_t n = 0; n < i->data.call.count; n++) collectValue(g, i->data.call.args[n]);
    break;
  case IR_RETURN: collectValue(g, i->data.return_value.value); break;
  case IR_BRANCH: collectValue(g, i->data.branch.condition); break;
  case IR_ALLOC: collectValue(g, i->data.alloc.count); break;
  case IR_REALLOC: collectValue(g, i->data.realloc.pointer); collectValue(g, i->data.realloc.size); break;
  case IR_FREE: collectValue(g, i->data.free.pointer); break;
  case IR_STRSLOT_GET: collectValue(g, i->data.strslot_get.pointer); break;
  case IR_STRSLOT_SET: collectValue(g, i->data.strslot_set.pointer); collectValue(g, i->data.strslot_set.value); break;
  case IR_CAST: collectValue(g, i->data.cast.value); break;
  case IR_CHECK: collectValue(g, i->data.check.value); break;
  case IR_PROBE_ABSENT: collectValue(g, i->data.probe.target); break;
  case IR_UNBIND:
    collectValue(g, i->data.unbind.target); collectValue(g, i->data.unbind.condition); break;
  case IR_MARK_PUB: collectValue(g, i->data.mark_pub.target); break;
  case IR_INTERP: g->usesInterp = true; break;
  default: break;
  }
}

static void collectModule(CGen *g, IRModule *ir) {
  for (IRFunction *fn = ir->first_function; fn; fn = fn->next) {
    if (!pushFunction(&g->functions, fn)) {
      fail(g, "out of memory while collecting IR functions");
      return;
    }
    for (size_t p = 0; p < fn->param_count; p++) collectValue(g, fn->params[p]);
    for (IRBlock *b = fn->first_block; b; b = b->next)
      for (IRInstruction *i = b->first; i; i = i->next) collectInstruction(g, i);
  }
}

static void cstr(FILE *fp, const char *s) {
  fputc('"', fp);
  if (s) {
    for (; *s; s++) {
      unsigned char c = (unsigned char)*s;
      switch (c) {
      case '\\': fputs("\\\\", fp); break;
      case '"': fputs("\\\"", fp); break;
      case '\n': fputs("\\n", fp); break;
      case '\r': fputs("\\r", fp); break;
      case '\t': fputs("\\t", fp); break;
      default:
        if (c < 32 || c >= 127) fprintf(fp, "\\%03o", c);
        else fputc(c, fp);
      }
    }
  }
  fputc('"', fp);
}

static void ident(FILE *fp, const char *name) {
  if (!name || !*name) { fputs("_", fp); return; }
  if (!(isalpha((unsigned char)name[0]) || name[0] == '_')) fputc('_', fp);
  for (const unsigned char *p = (const unsigned char *)name; *p; p++)
    fputc(isalnum(*p) || *p == '_' ? *p : '_', fp);
}

/* ==================== Embedded AST ==================== */
/* IR_INTERP mengevaluasi node AST lewat interpretNode(). Binary hasil
 * compile tidak lagi punya Node sumber, jadi AST ikut di-emit sebagai
 * builder C yang mengalokasikan Node/AstNode via GC saat startup.
 * Semua field union yang dipakai interpreter disalin; token sengaja
 * NULL (tidak dibaca runtime, line/row sudah tersimpan di node). */

static void emitAstString(FILE *fp, int id, const char *member, const char *value) {
  if (!value) {
    fprintf(fp, "  n->ast[%d].%s = NULL;\n", id, member);
    return;
  }
  fprintf(fp, "  n->ast[%d].%s = gcstrdup(", id, member);
  cstr(fp, value);
  fputs(");\n", fp);
}

static void emitAstInts(FILE *fp, int id, const char *member, const int *items,
                        int length) {
  if (!items || length <= 0) {
    fprintf(fp, "  n->ast[%d].%s = NULL;\n", id, member);
    return;
  }
  fprintf(fp, "  { int *p = gccalloc(%d, sizeof(int));", length);
  for (int i = 0; i < length; i++) fprintf(fp, " p[%d] = %d;", i, items[i]);
  fprintf(fp, " n->ast[%d].%s = p; }\n", id, member);
}

static void emitAstBools(FILE *fp, int id, const char *member, const bool *items,
                         int length) {
  if (!items || length <= 0) {
    fprintf(fp, "  n->ast[%d].%s = NULL;\n", id, member);
    return;
  }
  fprintf(fp, "  { bool *p = gccalloc(%d, sizeof(bool));", length);
  for (int i = 0; i < length; i++)
    fprintf(fp, " p[%d] = %s;", i, items[i] ? "true" : "false");
  fprintf(fp, " n->ast[%d].%s = p; }\n", id, member);
}

static void emitAstDeclList(FILE *fp, int id, const char *member,
                            AstDeclaration *list) {
  int count = 0;
  for (AstDeclaration *d = list; d; d = d->next) count++;
  if (count == 0) {
    fprintf(fp, "  n->ast[%d].%s = NULL;\n", id, member);
    return;
  }
  fprintf(fp, "  { AstDeclaration *p = gccalloc(%d, sizeof(AstDeclaration));",
          count);
  int i = 0;
  for (AstDeclaration *d = list; d; d = d->next, i++) {
    fprintf(fp, " p[%d].nodeId = %d;", i, d->nodeId);
    if (d->next) fprintf(fp, " p[%d].next = &p[%d];", i, i + 1);
    else fprintf(fp, " p[%d].next = NULL;", i);
  }
  fprintf(fp, " n->ast[%d].%s = p; }\n", id, member);
}

/* Rantai childrens AstModEntry (a.create → a -> create). */
static void emitAstModChain(FILE *fp, const char *var, AstModEntry *list) {
  int count = 0;
  for (AstModEntry *e = list; e; e = e->childrens) count++;
  if (count == 0) {
    fprintf(fp, " %s = NULL;", var);
    return;
  }
  fprintf(fp, " { AstModEntry *c = gccalloc(%d, sizeof(AstModEntry));", count);
  int i = 0;
  for (AstModEntry *e = list; e; e = e->childrens, i++) {
    fprintf(fp, " c[%d].type = %d;", i, (int)e->type);
    if (e->name) {
      fprintf(fp, " c[%d].name = gcstrdup(", i);
      cstr(fp, e->name);
      fputs(");", fp);
    } else fprintf(fp, " c[%d].name = NULL;", i);
    if (e->key) {
      fprintf(fp, " c[%d].key = gcstrdup(", i);
      cstr(fp, e->key);
      fputs(");", fp);
    } else fprintf(fp, " c[%d].key = NULL;", i);
    if (e->value) {
      fprintf(fp, " c[%d].value = gcstrdup(", i);
      cstr(fp, e->value);
      fputs(");", fp);
    } else fprintf(fp, " c[%d].value = NULL;", i);
    if (e->childrens) fprintf(fp, " c[%d].childrens = &c[%d];", i, i + 1);
    else fprintf(fp, " c[%d].childrens = NULL;", i);
  }
  fprintf(fp, " %s = c; }", var);
}

static void emitAstModEntries(FILE *fp, int id, const char *member,
                              AstModEntry *entries, int count) {
  if (!entries || count <= 0) {
    fprintf(fp, "  n->ast[%d].%s = NULL;\n", id, member);
    return;
  }
  fprintf(fp, "  { AstModEntry *p = gccalloc(%d, sizeof(AstModEntry));", count);
  for (int i = 0; i < count; i++) {
    AstModEntry *e = &entries[i];
    fprintf(fp, " p[%d].type = %d;", i, (int)e->type);
    if (e->name) {
      fprintf(fp, " p[%d].name = gcstrdup(", i);
      cstr(fp, e->name);
      fputs(");", fp);
    } else fprintf(fp, " p[%d].name = NULL;", i);
    if (e->key) {
      fprintf(fp, " p[%d].key = gcstrdup(", i);
      cstr(fp, e->key);
      fputs(");", fp);
    } else fprintf(fp, " p[%d].key = NULL;", i);
    if (e->value) {
      fprintf(fp, " p[%d].value = gcstrdup(", i);
      cstr(fp, e->value);
      fputs(");", fp);
    } else fprintf(fp, " p[%d].value = NULL;", i);
    char var[64];
    snprintf(var, sizeof(var), "p[%d].childrens", i);
    emitAstModChain(fp, var, e->childrens);
  }
  fprintf(fp, " n->ast[%d].%s = p; }\n", id, member);
}

static void emitAstObjectEntries(FILE *fp, int id, const char *member,
                                 struct AstObjectEntry *entries, int length) {
  if (!entries || length <= 0) {
    fprintf(fp, "  n->ast[%d].%s = NULL;\n", id, member);
    return;
  }
  fprintf(fp, "  { struct AstObjectEntry *p = gccalloc(%d, sizeof(struct AstObjectEntry));",
          length);
  for (int i = 0; i < length; i++)
    fprintf(fp, " p[%d].key = %d; p[%d].value = %d;", i, entries[i].key, i,
            entries[i].value);
  fprintf(fp, " n->ast[%d].%s = p; }\n", id, member);
}

static void emitAstDestructureEntries(FILE *fp, int id, const char *member,
                                      struct AstDestructureEntry *entries, int length) {
  if (!entries || length <= 0) {
    fprintf(fp, "  n->ast[%d].%s = NULL;\n", id, member);
    return;
  }
  fprintf(fp, "  { struct AstDestructureEntry *p = gccalloc(%d, sizeof(struct AstDestructureEntry));",
          length);
  for (int i = 0; i < length; i++) {
    if (entries[i].key) {
      fprintf(fp, " p[%d].key = gcstrdup(", i);
      cstr(fp, entries[i].key);
      fputs(");", fp);
    } else fprintf(fp, " p[%d].key = NULL;", i);
    if (entries[i].name) {
      fprintf(fp, " p[%d].name = gcstrdup(", i);
      cstr(fp, entries[i].name);
      fputs(");", fp);
    } else fprintf(fp, " p[%d].name = NULL;", i);
    fprintf(fp, " p[%d].index = %d; p[%d].rest = %s;", i, entries[i].index, i,
            entries[i].rest ? "true" : "false");
  }
  fprintf(fp, " n->ast[%d].%s = p; }\n", id, member);
}

static void emitAstCaseEntries(FILE *fp, int id, const char *member,
                               struct AstCaseEntry *entries, int length) {
  if (!entries || length <= 0) {
    fprintf(fp, "  n->ast[%d].%s = NULL;\n", id, member);
    return;
  }
  fprintf(fp, "  { struct AstCaseEntry *p = gccalloc(%d, sizeof(struct AstCaseEntry));",
          length);
  for (int i = 0; i < length; i++)
    fprintf(fp,
            " p[%d].pattern = %d; p[%d].body = %d; p[%d].wildcard = %s;", i,
            entries[i].pattern, i, entries[i].body, i,
            entries[i].wildcard ? "true" : "false");
  fprintf(fp, " n->ast[%d].%s = p; }\n", id, member);
}

static void emitAstNode(FILE *fp, int id, AstNode *a) {
  fprintf(fp, "  n->ast[%d].type = %d;\n", id, (int)a->type);
  fprintf(fp, "  n->ast[%d].line = %d;\n", id, a->line);
  fprintf(fp, "  n->ast[%d].row = %d;\n", id, a->row);

  switch (a->type) {
  case NODE_ASSIGN:
    fprintf(fp, "  n->ast[%d].assign.target = %d;\n", id, a->assign.target);
    fprintf(fp, "  n->ast[%d].assign.type = %d;\n", id, a->assign.type);
    fprintf(fp, "  n->ast[%d].assign.value = %d;\n", id, a->assign.value);
    fprintf(fp, "  n->ast[%d].assign.isConst = %s;\n", id,
            a->assign.isConst ? "true" : "false");
    fprintf(fp, "  n->ast[%d].assign.isPub = %s;\n", id,
            a->assign.isPub ? "true" : "false");
    break;
  case NODE_BOOLEAN:
    fprintf(fp, "  n->ast[%d].boolean.value = %s;\n", id,
            a->boolean.value ? "true" : "false");
    break;
  case NODE_BINARY:
    fprintf(fp, "  n->ast[%d].binary.type = %d;\n", id, (int)a->binary.type);
    emitAstString(fp, id, "binary.op", a->binary.op);
    fprintf(fp, "  n->ast[%d].binary.left = %d;\n", id, a->binary.left);
    fprintf(fp, "  n->ast[%d].binary.right = %d;\n", id, a->binary.right);
    break;
  case NODE_DECIMAL:
    emitAstString(fp, id, "decimal.lexeme", a->decimal.lexeme);
    fprintf(fp, "  n->ast[%d].decimal.value = %.17g;\n", id, a->decimal.value);
    break;
  case NODE_IDENTIFIER:
    emitAstString(fp, id, "identifier.name", a->identifier.name);
    break;
  case NODE_LITERAL_ID:
  case NODE_STRING:
  case NODE_NULLABLE:
    fprintf(fp, "  n->ast[%d].string.type = %d;\n", id, (int)a->string.type);
    emitAstString(fp, id, "string.value", a->string.value);
    break;
  case NODE_NUMBER:
    fprintf(fp, "  n->ast[%d].number.value = %lldLL;\n", id,
            (long long)a->number.value);
    break;
  case NODE_PROGRAM:
    emitAstDeclList(fp, id, "program.declarations", a->program.declarations);
    break;
  case NODE_RETURN:
    fprintf(fp, "  n->ast[%d].asReturn.expression = %d;\n", id,
            a->asReturn.expression);
    fprintf(fp, "  n->ast[%d].asReturn.explicitReturn = %s;\n", id,
            a->asReturn.explicitReturn ? "true" : "false");
    break;
  case NODE_YIELD:
    fprintf(fp, "  n->ast[%d].asYield.expression = %d;\n", id,
            a->asYield.expression);
    break;
  case NODE_SUBSCRIPT:
    fprintf(fp, "  n->ast[%d].subscript.posId = %d;\n", id,
            a->subscript.posId);
    fprintf(fp, "  n->ast[%d].subscript.index = %d;\n", id,
            a->subscript.index);
    break;
  case NODE_ARRAY:
    emitAstInts(fp, id, "array.elements", a->array.elements, a->array.length);
    fprintf(fp, "  n->ast[%d].array.length = %d;\n", id, a->array.length);
    break;
  case NODE_ARRAY_TYPE:
    fprintf(fp, "  n->ast[%d].arrayType.elementType = %d;\n", id,
            a->arrayType.elementType);
    break;
  case NODE_CALL:
    fprintf(fp, "  n->ast[%d].call.callee = %d;\n", id, a->call.callee);
    emitAstInts(fp, id, "call.args", a->call.args, a->call.length);
    fprintf(fp, "  n->ast[%d].call.length = %d;\n", id, a->call.length);
    break;
  case NODE_PRINT:
    emitAstInts(fp, id, "print.args", a->print.args, a->print.length);
    fprintf(fp, "  n->ast[%d].print.length = %d;\n", id, a->print.length);
    break;
  case NODE_BLOCK:
    emitAstInts(fp, id, "block.statements", a->block.statements,
                a->block.length);
    fprintf(fp, "  n->ast[%d].block.length = %d;\n", id, a->block.length);
    break;
  case NODE_IF:
  case NODE_ELSEIF:
    fprintf(fp, "  n->ast[%d].asIf.condition = %d;\n", id, a->asIf.condition);
    fprintf(fp, "  n->ast[%d].asIf.thenBlock = %d;\n", id, a->asIf.thenBlock);
    fprintf(fp, "  n->ast[%d].asIf.elseBlock = %d;\n", id, a->asIf.elseBlock);
    fprintf(fp, "  n->ast[%d].asIf.isBlock = %s;\n", id,
            a->asIf.isBlock ? "true" : "false");
    break;
  case NODE_LOOP:
    emitAstString(fp, id, "loop.kind", a->loop.kind);
    fprintf(fp, "  n->ast[%d].loop.condition = %d;\n", id, a->loop.condition);
    fprintf(fp, "  n->ast[%d].loop.body = %d;\n", id, a->loop.body);
    fprintf(fp, "  n->ast[%d].loop.init = %d;\n", id, a->loop.init);
    fprintf(fp, "  n->ast[%d].loop.step = %d;\n", id, a->loop.step);
    emitAstString(fp, id, "loop.iterName", a->loop.iterName);
    emitAstString(fp, id, "loop.iterIndexName", a->loop.iterIndexName);
    break;
  case NODE_FUNCTION_DECL:
  case NODE_FUNCTION:
    fprintf(fp, "  n->ast[%d].function.name = %d;\n", id, a->function.name);
    emitAstInts(fp, id, "function.params", a->function.params,
                a->function.paramLength);
    emitAstBools(fp, id, "function.paramConst", a->function.paramConst,
                 a->function.paramLength);
    fprintf(fp, "  n->ast[%d].function.paramLength = %d;\n", id,
            a->function.paramLength);
    fprintf(fp, "  n->ast[%d].function.body = %d;\n", id, a->function.body);
    fprintf(fp, "  n->ast[%d].function.returnType = %d;\n", id,
            a->function.returnType);
    fprintf(fp, "  n->ast[%d].function.isPub = %s;\n", id,
            a->function.isPub ? "true" : "false");
    fprintf(fp, "  n->ast[%d].function.hasYield = %s;\n", id,
            a->function.hasYield ? "true" : "false");
    break;
  case NODE_STRUCT_DECL:
    fprintf(fp, "  n->ast[%d].asStruct.name = %d;\n", id, a->asStruct.name);
    fprintf(fp, "  n->ast[%d].asStruct.body = %d;\n", id, a->asStruct.body);
    break;
  case NODE_ENUM_DECL:
    fprintf(fp, "  n->ast[%d].asEnum.name = %d;\n", id, a->asEnum.name);
    fprintf(fp, "  n->ast[%d].asEnum.body = %d;\n", id, a->asEnum.body);
    break;
  case NODE_CLASS_DECL:
  case NODE_MARKER:
    fprintf(fp, "  n->ast[%d].asClass.name = %d;\n", id, a->asClass.name);
    fprintf(fp, "  n->ast[%d].asClass.type = %d;\n", id, a->asClass.type);
    fprintf(fp, "  n->ast[%d].asClass.body = %d;\n", id, a->asClass.body);
    fprintf(fp, "  n->ast[%d].asClass.parent = %d;\n", id, a->asClass.parent);
    fprintf(fp, "  n->ast[%d].asClass.isPub = %s;\n", id, a->asClass.isPub ? "true" : "false");
    fprintf(fp, "  n->ast[%d].asClass.hasKeyword = %s;\n", id,
            a->asClass.hasKeyword ? "true" : "false");
    break;
  case NODE_ANNOTATION:
    fprintf(fp, "  n->ast[%d].annotation.name = %d;\n", id,
            a->annotation.name);
    fprintf(fp, "  n->ast[%d].annotation.type = %d;\n", id,
            a->annotation.type);
    fprintf(fp, "  n->ast[%d].annotation.value = %d;\n", id,
            a->annotation.value);
    break;
  case NODE_EXTENDS:
    fprintf(fp, "  n->ast[%d].module.value = %d;\n", id, a->module.value);
    fprintf(fp, "  n->ast[%d].module.name = %d;\n", id, a->module.name);
    break;
  case NODE_OBJECT:
    emitAstObjectEntries(fp, id, "object.entries", a->object.entries,
                         a->object.length);
    fprintf(fp, "  n->ast[%d].object.length = %d;\n", id, a->object.length);
    break;
  case NODE_ASYNC:
    fprintf(fp, "  n->ast[%d].async.request = %d;\n", id, a->async.request);
    fprintf(fp, "  n->ast[%d].async.handler = %d;\n", id, a->async.handler);
    fprintf(fp, "  n->ast[%d].async.timeout = %d;\n", id, a->async.timeout);
    fprintf(fp, "  n->ast[%d].async.loaderId = %d;\n", id, a->async.loaderId);
    fprintf(fp, "  n->ast[%d].async.timeoutId = %d;\n", id,
            a->async.timeoutId);
    break;
  case NODE_AWAIT:
    fprintf(fp, "  n->ast[%d].await.expression = %d;\n", id,
            a->await.expression);
    break;
  case NODE_MEMBER:
    fprintf(fp, "  n->ast[%d].member.object = %d;\n", id, a->member.object);
    fprintf(fp, "  n->ast[%d].member.member = %d;\n", id, a->member.member);
    break;
  case NODE_DESTRUCTURE:
    fprintf(fp, "  n->ast[%d].asDestructure.isObject = %s;\n", id,
            a->asDestructure.isObject ? "true" : "false");
    fprintf(fp, "  n->ast[%d].asDestructure.isConst = %s;\n", id,
            a->asDestructure.isConst ? "true" : "false");
    fprintf(fp, "  n->ast[%d].asDestructure.isPub = %s;\n", id,
            a->asDestructure.isPub ? "true" : "false");
    fprintf(fp, "  n->ast[%d].asDestructure.value = %d;\n", id,
            a->asDestructure.value);
    emitAstDestructureEntries(fp, id, "asDestructure.entries",
                              a->asDestructure.entries, a->asDestructure.length);
    fprintf(fp, "  n->ast[%d].asDestructure.length = %d;\n", id,
            a->asDestructure.length);
    break;
  case NODE_TRY:
    fprintf(fp, "  n->ast[%d].asTry.body = %d;\n", id, a->asTry.body);
    fprintf(fp, "  n->ast[%d].asTry.handler = %d;\n", id, a->asTry.handler);
    emitAstString(fp, id, "asTry.errorVar", a->asTry.errorVar);
    break;
  case NODE_CASE:
    fprintf(fp, "  n->ast[%d].asCase.subject = %d;\n", id, a->asCase.subject);
    emitAstCaseEntries(fp, id, "asCase.entries", a->asCase.entries,
                       a->asCase.length);
    fprintf(fp, "  n->ast[%d].asCase.length = %d;\n", id, a->asCase.length);
    break;
  case NODE_MEMBER_ASSIGN:
    fprintf(fp, "  n->ast[%d].memberAssign.target = %d;\n", id,
            a->memberAssign.target);
    fprintf(fp, "  n->ast[%d].memberAssign.value = %d;\n", id,
            a->memberAssign.value);
    break;
  case NODE_STRING_INTERP:
    emitAstInts(fp, id, "stringInterp.parts", a->stringInterp.parts,
                a->stringInterp.length);
    fprintf(fp, "  n->ast[%d].stringInterp.length = %d;\n", id,
            a->stringInterp.length);
    break;
  case NODE_COMMENT:
  case NODE_INLINE_COMMENT:
  case NODE_BLOCK_COMMENT:
    fprintf(fp, "  n->ast[%d].asComment.type = %d;\n", id,
            a->asComment.type);
    emitAstString(fp, id, "asComment.value", a->asComment.value);
    break;
  case NODE_MOD:
    fprintf(fp, "  n->ast[%d].mod.type = %d;\n", id, (int)a->mod.type);
    emitAstModEntries(fp, id, "mod.entries", a->mod.entries,
                      a->mod.entryCount);
    fprintf(fp, "  n->ast[%d].mod.entryCount = %d;\n", id, a->mod.entryCount);
    emitAstString(fp, id, "mod.source", a->mod.source);
    emitAstString(fp, id, "mod.sourceAlias", a->mod.sourceAlias);
    emitAstModEntries(fp, id, "mod.policies", a->mod.policies,
                      a->mod.policyCount);
    fprintf(fp, "  n->ast[%d].mod.policyCount = %d;\n", id,
            a->mod.policyCount);
    fprintf(fp, "  n->ast[%d].mod.body = %d;\n", id, a->mod.body);
    fprintf(fp, "  n->ast[%d].mod.bare = %s;\n", id,
            a->mod.bare ? "true" : "false");
    break;
  case NODE_CONDITIONAL_ASSIGN:
    fprintf(fp, "  n->ast[%d].conditionalAssign.target = %d;\n", id,
            a->conditionalAssign.target);
    fprintf(fp, "  n->ast[%d].conditionalAssign.value = %d;\n", id,
            a->conditionalAssign.value);
    break;
  case NODE_THEN:
    fprintf(fp, "  n->ast[%d].then.condition = %d;\n", id, a->then.condition);
    fprintf(fp, "  n->ast[%d].then.result = %d;\n", id, a->then.result);
    break;
  case NODE_FALLBACK:
    fprintf(fp, "  n->ast[%d].fallback.primary = %d;\n", id,
            a->fallback.primary);
    fprintf(fp, "  n->ast[%d].fallback.fallback = %d;\n", id,
            a->fallback.fallback);
    break;
  case NODE_UPDATE:
    fprintf(fp, "  n->ast[%d].update.target = %d;\n", id, a->update.target);
    emitAstString(fp, id, "update.op", a->update.op);
    fprintf(fp, "  n->ast[%d].update.prefix = %s;\n", id,
            a->update.prefix ? "true" : "false");
    fprintf(fp, "  n->ast[%d].update.value = %d;\n", id, a->update.value);
    break;
  default:
    break;
  }
}

static void emitAstBuilder(CGen *g) {
  FILE *fp = g->fp;
  Node *ast = g->ast;
  fputs("static Node *g_rupa_ast = NULL;\n", fp);
  if (!ast || ast->length <= 0) return;
  fputs("static Node *rupa_build_ast(void) {\n", fp);
  fputs("  Node *n = gccalloc(1, sizeof(Node));\n", fp);
  fputs("  if (!n) return NULL;\n", fp);
  fprintf(fp, "  n->capacity = %d;\n", ast->length);
  fprintf(fp, "  n->length = %d;\n", ast->length);
  fprintf(fp, "  n->ast = gccalloc(%d, sizeof(AstNode));\n", ast->length);
  fputs("  if (!n->ast) return NULL;\n", fp);
  for (int i = 0; i < ast->length; i++) emitAstNode(fp, i, &ast->ast[i]);
  fputs("  return n;\n}\n\n", fp);
}

static const char *opString(IROpcode op) {
  switch (op) {
  case IR_ADD: return "+"; case IR_SUB: return "-"; case IR_MUL: return "*";
  case IR_DIV: return "/"; case IR_MOD: return "%";
  default: return NULL;
  }
}

static const char *tempName(const IRValue *v) {
  static char buf[64];
  snprintf(buf, sizeof(buf), "v%u", v ? v->id : 0);
  return buf;
}

static const IRFunction *findGeneratedFunction(const CGen *g, const IRValue *v) {
  if (!v || !v->data.name) return NULL;
  for (size_t i = 0; i < g->functions.count; i++)
    if (g->functions.items[i]->name && !strcmp(g->functions.items[i]->name, v->data.name))
      return g->functions.items[i];
  return NULL;
}

/* Slot akses variabel per-site. g_slotArr = indeks array slot fungsi yang
 * sedang di-emit (-1 = di luar fungsi, pakai jalur nama lama). */
static int g_slotArr = -1;
static unsigned g_slotNext = 0;
static int g_slotFnCounter = 0;
static bool slotAvailable(void) { return g_slotArr >= 0; }
static unsigned allocSlot(void) { return g_slotNext++; }
static void printSlotRef(FILE *fp, unsigned idx) {
  fprintf(fp, "&rupa_slots_%d[%u]", g_slotArr, idx);
}

static void emitValue(CGen *g, RuntimeValue *dummy, const IRValue *v, const char *env) {
  (void)dummy;
  FILE *fp = g->fp;
  if (!v) { fputs("valueNull()", fp); return; }
  switch (v->kind) {
  case IR_VALUE_TEMP: fprintf(fp, "%s", tempName(v)); break;
  case IR_VALUE_CONSTANT:
    switch (v->data.constant.kind) {
    case IR_CONST_NUMBER: fprintf(fp, "valueNumber(%lldLL)", (long long)v->data.constant.as.number); break;
    case IR_CONST_DECIMAL: fprintf(fp, "valueDecimal(%.17g)", v->data.constant.as.decimal); break;
    case IR_CONST_BOOLEAN: fprintf(fp, "valueBoolean(%s)", v->data.constant.as.boolean ? "true" : "false"); break;
    case IR_CONST_STRING: fputs("valueStringLiteral(", fp); cstr(fp, v->data.constant.as.string); fputc(')', fp); break;
    case IR_CONST_NULL: default: fputs("valueNull()", fp); break;
    }
    break;
  case IR_VALUE_FUNCTION:
  case IR_VALUE_PARAM:
  case IR_VALUE_LOCAL:
  case IR_VALUE_GLOBAL:
    if (slotAvailable()) {
      fprintf(fp, "rupa_getc(%s, ", env); cstr(fp, v->data.name);
      fputs(", ", fp); printSlotRef(fp, allocSlot()); fputs(")", fp);
    } else {
      fprintf(fp, "rupa_get(%s, ", env); cstr(fp, v->data.name); fputs(")", fp);
    }
    break;
  default: fputs("valueNull()", fp); break;
  }
}

static void emitTempAssignPrefix(CGen *g, IRValue *result) {
  if (result && result->kind == IR_VALUE_TEMP) fprintf(g->fp, "  %s = ", tempName(result));
}

static void emitCallArgs(CGen *g, IRValue **args, size_t count, const char *env) {
  FILE *fp = g->fp;
  fprintf(fp, "(RuntimeValue[]){");
  for (size_t i = 0; i < count; i++) {
    if (i) fputs(", ", fp);
    emitValue(g, NULL, args[i], env);
  }
  fputs("}", fp);
}

static void emitInstruction(CGen *g, IRInstruction *i, const char *env, const char *err) {
  FILE *fp = g->fp;
  if (!i) return;
  switch (i->op) {
  case IR_NOP: break;
  case IR_CONST:
    emitTempAssignPrefix(g, i->result);
    emitValue(g, NULL, i->data.unary.value, env);
    if (i->result && i->result->kind == IR_VALUE_TEMP) fputs(";\n", fp);
    break;
  case IR_LOAD:
    emitTempAssignPrefix(g, i->result);
    emitValue(g, NULL, i->data.unary.value, env);
    if (i->result && i->result->kind == IR_VALUE_TEMP) fputs(";\n", fp);
    break;
  case IR_STORE:
    if (i->data.store.target && i->data.store.target->kind == IR_VALUE_FUNCTION) {
      /* Deklarasi fungsi: bind closure AST ke env — sejajar IR machine.
       * Dibutuhkan agar trampoline IR_INTERP (class/mod/import) bisa
       * memanggil fungsi yang dideklarasikan di file yang di-compile. */
      fputs("  rupa_bind_function(", fp);
      fputs(env, fp);
      fputs(", ", fp);
      cstr(fp, i->data.store.target->data.name);
      fputs(", g_rupa_ast);\n", fp);
    } else if (i->data.store.target && i->data.store.target->kind == IR_VALUE_TEMP) {
      fprintf(fp, "  %s = ", tempName(i->data.store.target));
      emitValue(g, NULL, i->data.store.value, env);
      fputs(";\n", fp);
    } else if (i->data.store.target && i->data.store.target->data.name) {
      /* Store nama biasa lewat helper const-aware: deklarasi const
       * mengunci slot, store berikutnya ke slot terkunci = ConstError
       * (lokasi dari node assignment asal store). Setelah binding lokal
       * terbentuk, rupa_storec menulis langsung ke RuntimeBinding (tanpa
       * semSet/lookup); rupa_store penuh hanya untuk tulis pertama,
       * binding global/outer, binding dead, atau slot const. */
      int line = 0, row = 0;
      if (g->ast && i->data.store.nodeId >= 0 &&
          i->data.store.nodeId < g->ast->length) {
        line = g->ast->ast[i->data.store.nodeId].line;
        row = g->ast->ast[i->data.store.nodeId].row;
      }
      const char *isC = i->data.store.isConst ? "true" : "false";
      if (slotAvailable()) {
        fprintf(fp, "  if (!rupa_storec(%s, ", env);
        cstr(fp, i->data.store.target->data.name);
        fputs(", ", fp);
        emitValue(g, NULL, i->data.store.value, env);
        fprintf(fp, ", %s, %s, %d, %d, ", isC, err, line, row);
        printSlotRef(fp, allocSlot());
        fputs(")) return valueNull();\n", fp);
      } else {
        fprintf(fp, "  if (!rupa_store(%s, ", env);
        cstr(fp, i->data.store.target->data.name);
        fputs(", ", fp);
        emitValue(g, NULL, i->data.store.value, env);
        fprintf(fp, ", %s, %s, %d, %d)) return valueNull();\n", isC, err, line, row);
      }
    }
    break;
  case IR_ADD: case IR_SUB: case IR_MUL: case IR_DIV: case IR_MOD:
  case IR_EQ: case IR_NE: case IR_LT: case IR_LE: case IR_GT: case IR_GE: {
    /* optimize.c mem-fuse `op t <- ...; store x <- t` menjadi satu
     * instruksi dengan result = x. Temp tetap ditulis langsung; target
     * bernama ditulis lewat rupa_store agar cek const + ConstError
     * berperilaku sama dengan IR_STORE asli. */
    bool named = i->result && i->result->kind != IR_VALUE_TEMP;
    unsigned fusedSlot = slotAvailable() ? allocSlot() : 0;
    if (named) {
      fprintf(fp, slotAvailable() ? "  if (!rupa_storec(%s, " : "  if (!rupa_store(%s, ", env);
      cstr(fp, i->result->data.name);
      fputs(", ", fp);
    } else {
      emitTempAssignPrefix(g, i->result);
    }
    bool arith = i->op == IR_ADD || i->op == IR_SUB || i->op == IR_MUL ||
                 i->op == IR_DIV || i->op == IR_MOD;
    if (arith) {
      const char *op = opString(i->op);
      if (!op) { fail(g, "unsupported arithmetic opcode"); return; }
      if (i->op == IR_ADD) fputs("rupa_add(", fp);
      else if (i->op == IR_SUB) fputs("rupa_sub(", fp);
      else if (i->op == IR_MUL) fputs("rupa_mul(", fp);
      else { fputs("rupa_binary(", fp); cstr(fp, op); fputs(", ", fp); }
    } else {
      fputs(i->op == IR_EQ ? "rupa_eq(" : i->op == IR_NE ? "rupa_ne(" :
            i->op == IR_LT ? "rupa_lt(" : i->op == IR_LE ? "rupa_le(" :
            i->op == IR_GT ? "rupa_gt(" : "rupa_ge(", fp);
    }
    emitValue(g, NULL, i->data.binary.left, env); fputs(", ", fp);
    emitValue(g, NULL, i->data.binary.right, env);
    if (arith) fputs(", ", fp), fputs(err, fp);
    fputs(")", fp);
    if (named) {
      int line = 0, row = 0;
      if (g->ast && i->storeNodeId >= 0 && i->storeNodeId < g->ast->length) {
        line = g->ast->ast[i->storeNodeId].line;
        row = g->ast->ast[i->storeNodeId].row;
      }
      if (slotAvailable()) {
        fprintf(fp, ", false, %s, %d, %d, &rupa_slots_%d[%u])) return valueNull();\n",
                err, line, row, g_slotArr, fusedSlot);
      } else {
        fprintf(fp, ", false, %s, %d, %d)) return valueNull();\n", err, line, row);
      }
    } else if (i->result && i->result->kind == IR_VALUE_TEMP) {
      fputs(";\n", fp);
    }
    break;
  }
  case IR_AND: case IR_OR:
    emitTempAssignPrefix(g, i->result);
    fprintf(fp, "valueBoolean(valueTruthy(");
    emitValue(g, NULL, i->data.binary.left, env);
    fputs(i->op == IR_AND ? ") && valueTruthy(" : ") || valueTruthy(", fp);
    emitValue(g, NULL, i->data.binary.right, env);
    fputs("))", fp);
    if (i->result && i->result->kind == IR_VALUE_TEMP) fputs(";\n", fp);
    break;
  case IR_NEG:
    emitTempAssignPrefix(g, i->result);
    fprintf(fp, "rupa_neg("); emitValue(g, NULL, i->data.unary.value, env); fputs(")", fp);
    if (i->result && i->result->kind == IR_VALUE_TEMP) fputs(";\n", fp);
    break;
  case IR_NOT:
    emitTempAssignPrefix(g, i->result);
    fprintf(fp, "valueBoolean(!valueTruthy("); emitValue(g, NULL, i->data.unary.value, env); fputs("))", fp);
    if (i->result && i->result->kind == IR_VALUE_TEMP) fputs(";\n", fp);
    break;
  case IR_MEMBER_GET:
    emitTempAssignPrefix(g, i->result);
    fputs("rupa_member_get(", fp); emitValue(g, NULL, i->data.member_get.object, env); fputs(", ", fp);
    cstr(fp, i->data.member_get.member); fputs(", ", fp); fputs(err, fp); fputs(")", fp);
    if (i->result && i->result->kind == IR_VALUE_TEMP) fputs(";\n", fp);
    break;
  case IR_MEMBER_SET:
    if (i->data.member_set.object && i->data.member_set.object->kind == IR_VALUE_TEMP) {
      fprintf(fp, "  %s = rupa_member_set(", tempName(i->data.member_set.object));
      emitValue(g, NULL, i->data.member_set.object, env); fputs(", ", fp);
      cstr(fp, i->data.member_set.member); fputs(", ", fp);
      emitValue(g, NULL, i->data.member_set.value, env); fprintf(fp, ", %s);\n", err);
    } else if (i->data.member_set.object && i->data.member_set.object->data.name) {
      fprintf(fp, "  rupa_set(%s, ", env); cstr(fp, i->data.member_set.object->data.name); fputs(", rupa_member_set(", fp);
      emitValue(g, NULL, i->data.member_set.object, env); fputs(", ", fp);
      cstr(fp, i->data.member_set.member); fputs(", ", fp);
      emitValue(g, NULL, i->data.member_set.value, env); fprintf(fp, ", %s), false);\n", err);
    }
    break;
  case IR_INDEX_GET:
    emitTempAssignPrefix(g, i->result);
    fputs("rupa_index_get(", fp); emitValue(g, NULL, i->data.index_get.array, env); fputs(", ", fp);
    emitValue(g, NULL, i->data.index_get.index, env); fprintf(fp, ", %s)", err);
    if (i->result && i->result->kind == IR_VALUE_TEMP) fputs(";\n", fp);
    break;
  case IR_INDEX_SET:
    if (i->data.index_set.array && i->data.index_set.array->kind == IR_VALUE_TEMP) {
      fprintf(fp, "  %s = rupa_index_set(", tempName(i->data.index_set.array));
      emitValue(g, NULL, i->data.index_set.array, env); fputs(", ", fp);
      emitValue(g, NULL, i->data.index_set.index, env); fputs(", ", fp);
      emitValue(g, NULL, i->data.index_set.value, env); fprintf(fp, ", %s);\n", err);
    } else if (i->data.index_set.array && i->data.index_set.array->data.name) {
      fprintf(fp, "  rupa_set(%s, ", env); cstr(fp, i->data.index_set.array->data.name); fputs(", rupa_index_set(", fp);
      emitValue(g, NULL, i->data.index_set.array, env); fputs(", ", fp);
      emitValue(g, NULL, i->data.index_set.index, env); fputs(", ", fp);
      emitValue(g, NULL, i->data.index_set.value, env); fprintf(fp, ", %s), false);\n", err);
    }
    break;
  case IR_CALL: {
    const IRValue *callee = i->data.call.callee;
    if (findGeneratedFunction(g, callee)) {
      fprintf(fp, "  ");
      if (i->result && i->result->kind == IR_VALUE_TEMP) fprintf(fp, "%s = ", tempName(i->result));
      fprintf(fp, "rupa_fn_"); ident(fp, callee->data.name);
      fprintf(fp, "(%s, %s, %zu, ", env, err, i->data.call.count);
      emitCallArgs(g, i->data.call.args, i->data.call.count, env);
      fputs(");\n", fp);
    } else {
      if (i->result && i->result->kind == IR_VALUE_TEMP) fprintf(fp, "  %s = ", tempName(i->result));
      else fputs("  ", fp);
      if (callee && callee->data.name) {
        fprintf(fp, "rupa_call_named("); cstr(fp, callee->data.name); fprintf(fp, ", %s, %s, %zu, ", env, err, i->data.call.count);
      } else {
        fprintf(fp, "rupa_call("); emitValue(g, NULL, callee, env); fprintf(fp, ", %s, %s, %zu, ", env, err, i->data.call.count);
      }
      emitCallArgs(g, i->data.call.args, i->data.call.count, env); fputs(");\n", fp);
    }
    break;
  }
  case IR_RETURN:
    fputs("  return ", fp); emitValue(g, NULL, i->data.return_value.value, env); fputs(";\n", fp); break;
  case IR_JUMP:
    fprintf(fp, "  goto block_%u;\n", i->data.jump.target ? i->data.jump.target->id : 0); break;
  case IR_BRANCH:
    fputs("  if (valueTruthy(", fp); emitValue(g, NULL, i->data.branch.condition, env);
    fprintf(fp, ")) goto block_%u; else goto block_%u;\n",
            i->data.branch.then_block ? i->data.branch.then_block->id : 0,
            i->data.branch.else_block ? i->data.branch.else_block->id : 0);
    break;
  case IR_ALLOC:
    emitTempAssignPrefix(g, i->result);
    if (i->data.alloc.type && i->data.alloc.type->kind == IR_TYPE_ARRAY) {
      fputs("rupa_alloc_array(", fp); emitValue(g, NULL, i->data.alloc.count, env); fputs(")", fp);
    } else if (i->data.alloc.type && i->data.alloc.type->kind == IR_TYPE_OBJECT) {
      fputs("valueObject(NULL)", fp);
    } else if (i->data.alloc.type && i->data.alloc.type->kind == IR_TYPE_POINTER) {
      fputs("rupa_alloc_ptr(", fp); emitValue(g, NULL, i->data.alloc.count, env);
      fprintf(fp, ", %d, ", i->data.alloc.elemSize); cstr(fp, i->data.alloc.type->name); fputs(")", fp);
    } else {
      fail(g, "unsupported IR_ALLOC type"); return;
    }
    if (i->result && i->result->kind == IR_VALUE_TEMP) fputs(";\n", fp);
    break;
  case IR_REALLOC:
    emitTempAssignPrefix(g, i->result);
    fputs("rupa_realloc(", fp); emitValue(g, NULL, i->data.realloc.pointer, env); fputs(", ", fp);
    emitValue(g, NULL, i->data.realloc.size, env); fputs(")", fp);
    if (i->result && i->result->kind == IR_VALUE_TEMP) fputs(";\n", fp);
    break;
  case IR_FREE:
    fputs("  rupa_free(", fp); emitValue(g, NULL, i->data.free.pointer, env); fputs(");\n", fp); break;
  case IR_CHECK:
    fputs("  rupa_check(", fp); emitValue(g, NULL, i->data.check.value, env); fputs(", ", fp);
    cstr(fp, i->data.check.type); fputs(", ", fp); cstr(fp, i->data.check.funcName); fprintf(fp, ", %s);\n", err); break;
  case IR_PROBE_ABSENT:
    /* Binding loop implisit (design loop): result <- "nama belum ada?". */
    emitTempAssignPrefix(g, i->result);
    fputs("rupa_absent(env, ", fp);
    cstr(fp, i->data.probe.target ? i->data.probe.target->data.name : "");
    fputs(")", fp);
    if (i->result && i->result->kind == IR_VALUE_TEMP) fputs(";\n", fp);
    break;
  case IR_UNBIND: {
    /* Lepas binding loop implisit bila syarat (probe awal) truthy. */
    IRValue *ut = i->data.unbind.target;
    if (ut && ut->data.name) {
      fputs("  rupa_unbind(env, ", fp);
      cstr(fp, ut->data.name);
      fputs(", ", fp);
      if (i->data.unbind.condition) emitValue(g, NULL, i->data.unbind.condition, env);
      else fputs("valueBoolean(true)", fp);
      fputs(");\n", fp);
    }
    break;
  }
  case IR_MARK_PUB: {
    /* `pub x = 10` / `pub f() {}` — binding publik (design fn). */
    IRValue *mt = i->data.mark_pub.target;
    if (mt && mt->data.name) {
      fputs("  semMarkPub(env, ", fp);
      cstr(fp, mt->data.name);
      fputs(");\n", fp);
    }
    break;
  }
  case IR_STRSLOT_GET: case IR_STRSLOT_SET:
    fail(g, "string-slot IR is not yet supported by the C backend"); break;
  case IR_CAST:
    fail(g, "IR_CAST is not yet supported by the C backend"); break;
  case IR_INTERP: {
    /* Trampoline: evaluasi node AST lewat interpreter runtime. Payload
     * call.count = node id (lihat irInterp di ir/ir.c). */
    if (!g->ast) {
      fail(g, "IR_INTERP requires the source AST (compileIR called without AST)");
      return;
    }
    fputs("  { InterpreterResult r = interpretNode(g_rupa_ast, ", fp);
    fprintf(fp, "%d, %s, %s);\n", (int)i->data.call.count, env, err);
    if (i->result && i->result->kind == IR_VALUE_TEMP)
      fprintf(fp, "    %s = r.value;\n", tempName(i->result));
    fputs("    if (r.flow == FLOW_ERROR) return valueNull();\n  }\n", fp);
    break;
  }
  default:
    fail(g, "unsupported IR opcode %d", (int)i->op); break;
  }
}

static void emitHelpers(CGen *g) {
  FILE *fp = g->fp;
  fputs("#include <rupa.h>\n\n", fp);
  fputs("static RuntimeValue rupa_get(RuntimeEnv *env, const char *name) { RuntimeValue v=valueNull(); semGet(env,name,&v); return v; }\n", fp);
  fputs("static void rupa_set(RuntimeEnv *env,const char *name,RuntimeValue v,bool c){ if(c) semSetConst(env,name,v); else semSet(env,name,v); }\n", fp);
  fputs("static bool rupa_store(RuntimeEnv *env,const char *name,RuntimeValue v,bool c,Error *e,int line,int row){ if(c){semSetConst(env,name,v);return true;} if(semIsConst(env,name)){ if(e){ static char msg[256]; snprintf(msg,sizeof(msg),\"cannot reassign const variable '%s'\",name?name:\"?\"); ErrorInfo info; memset(&info,0,sizeof(info)); info.code=\"ConstError\"; info.message=msg; info.line=line; info.row=row; info.type=ERR_TYPE_MISMATCH; addError(e,info);} return false;} semSet(env,name,v);return true; }\n", fp);
  fputs("static RuntimeValue rupa_binary(const char *op,RuntimeValue a,RuntimeValue b,Error *e){ bool ok=false; RuntimeValue v=valueBinaryApply(op,a,b,&ok); if(!ok&&e) addRuntimeError(e,ERR_TYPE_MISMATCH,op,\"invalid operands\"); return v; }\n", fp);
  fputs("static RuntimeValue rupa_neg(RuntimeValue v){ if(v.type==VALUE_NUMBER)return valueNumber(-v.as.number); if(v.type==VALUE_DECIMAL)return valueDecimal(-v.as.decimal); return valueNull(); }\n", fp);
  fputs("static RuntimeValue valueCompare(const char *op,RuntimeValue a,RuntimeValue b){ bool r=false; if(!strcmp(op,\"==\"))r=valueEquals(a,b); else if(!strcmp(op,\"!=\"))r=!valueEquals(a,b); else if((a.type==VALUE_NUMBER||a.type==VALUE_DECIMAL)&&(b.type==VALUE_NUMBER||b.type==VALUE_DECIMAL)){double x=a.type==VALUE_DECIMAL?a.as.decimal:(double)a.as.number,y=b.type==VALUE_DECIMAL?b.as.decimal:(double)b.as.number; if(!strcmp(op,\"<\"))r=x<y; else if(!strcmp(op,\"<=\"))r=x<=y; else if(!strcmp(op,\">\"))r=x>y; else if(!strcmp(op,\">=\"))r=x>=y;} return valueBoolean(r); }\n", fp);
  fputs("static const char *rupa_param_name(Node *node,int id){ if(!node||id<0||id>=node->length)return NULL; AstNode *a=&node->ast[id]; if(a->type==NODE_IDENTIFIER)return a->identifier.name; if(a->type==NODE_LITERAL_ID)return a->string.value; if(a->type==NODE_ANNOTATION){int name=a->annotation.name; if(name>=0&&name<node->length&&node->ast[name].type==NODE_IDENTIFIER)return node->ast[name].identifier.name;} return NULL; }\n", fp);
  fputs("typedef struct { RuntimeEnv *env; unsigned long version; RuntimeBinding *b; bool local; } RupaSlot;\n", fp);
  fputs("static RuntimeValue rupa_getc(RuntimeEnv *env, const char *name, RupaSlot *s) { if (s->env == env && s->version == env->version && s->b && !s->b->dead) return s->b->value; RuntimeBinding *b = semFind(env, name); if (!b) return valueNull(); s->env = env; s->version = env->version; s->b = b; s->local = (semFindLocal(env, name) == b); return b->value; }\n", fp);
  fputs("static bool rupa_storec(RuntimeEnv *env, const char *name, RuntimeValue v, bool c, Error *e, int line, int row, RupaSlot *s) { if (!c && s->env == env && s->version == env->version && s->local && s->b && !s->b->dead && !s->b->isConst) { s->b->value = v; return true; } if (!rupa_store(env, name, v, c, e, line, row)) return false; if (!c) { RuntimeBinding *b = semFindLocal(env, name); s->env = env; s->version = env->version; s->b = b; s->local = (b != NULL); } return true; }\n", fp);
  fputs("static RuntimeValue rupa_cmp_num(RuntimeValue a, RuntimeValue b, int op, const char *name) { if (a.type == VALUE_NUMBER && b.type == VALUE_NUMBER) { double x = (double)a.as.number, y = (double)b.as.number; bool r = op == 0 ? x == y : op == 1 ? x != y : op == 2 ? x < y : op == 3 ? x <= y : op == 4 ? x > y : x >= y; return valueBoolean(r); } return valueCompare(name, a, b); }\n", fp);
  fputs("static RuntimeValue rupa_eq(RuntimeValue a, RuntimeValue b) { return rupa_cmp_num(a, b, 0, \"==\"); }\n", fp);
  fputs("static RuntimeValue rupa_ne(RuntimeValue a, RuntimeValue b) { return rupa_cmp_num(a, b, 1, \"!=\"); }\n", fp);
  fputs("static RuntimeValue rupa_lt(RuntimeValue a, RuntimeValue b) { return rupa_cmp_num(a, b, 2, \"<\"); }\n", fp);
  fputs("static RuntimeValue rupa_le(RuntimeValue a, RuntimeValue b) { return rupa_cmp_num(a, b, 3, \"<=\"); }\n", fp);
  fputs("static RuntimeValue rupa_gt(RuntimeValue a, RuntimeValue b) { return rupa_cmp_num(a, b, 4, \">\"); }\n", fp);
  fputs("static RuntimeValue rupa_ge(RuntimeValue a, RuntimeValue b) { return rupa_cmp_num(a, b, 5, \">=\"); }\n", fp);
  fputs("/* Jalur cepat integer: wrap-around 64-bit exact, sama dengan jalur IR (rupa file.rp). Non-number = jalur umum. */\n", fp);
  fputs("static RuntimeValue rupa_add(RuntimeValue a, RuntimeValue b, Error *e) { if (a.type == VALUE_NUMBER && b.type == VALUE_NUMBER) return valueNumber((long long)((unsigned long long)a.as.number + (unsigned long long)b.as.number)); return rupa_binary(\"+\", a, b, e); }\n", fp);
  fputs("static RuntimeValue rupa_sub(RuntimeValue a, RuntimeValue b, Error *e) { if (a.type == VALUE_NUMBER && b.type == VALUE_NUMBER) return valueNumber((long long)((unsigned long long)a.as.number - (unsigned long long)b.as.number)); return rupa_binary(\"-\", a, b, e); }\n", fp);
  fputs("static RuntimeValue rupa_mul(RuntimeValue a, RuntimeValue b, Error *e) { if (a.type == VALUE_NUMBER && b.type == VALUE_NUMBER) return valueNumber((long long)((unsigned long long)a.as.number * (unsigned long long)b.as.number)); return rupa_binary(\"*\", a, b, e); }\n", fp);
  fputs("static RuntimeValue rupa_call_value(RuntimeValue fn,RuntimeEnv *env,Error *e,size_t n,RuntimeValue *a){\n", fp);
  fputs("  if(fn.type==VALUE_NATIVE_FUNCTION&&fn.as.nativeFunc){ struct RuntimeNativeFunction *f=fn.as.nativeFunc; int argc=(int)n+(f->hasReceiver?1:0); RuntimeValue *argv=calloc(argc?argc:1,sizeof(*argv)); int off=0; if(f->hasReceiver){argv[0]=f->receiver?*f->receiver:valueNull();off=1;} for(size_t i=0;i<n;i++)argv[i+off]=a[i]; InterpreterResult r=f->func(argc,argv,env,e); free(argv); return r.value; }\n", fp);
  fputs("  if(fn.type==VALUE_FUNCTION&&fn.as.function){ RuntimeFunction *f=fn.as.function; RuntimeEnv *local=semCreateEnv(f->closure); if(!local)return valueNull(); int argc=(int)n; if(argc>f->paramLength)argc=f->paramLength; for(int i=0;i<argc;i++){const char *pn=rupa_param_name(f->node,f->params[i]); if(pn){ if(f->paramConst&&f->paramConst[i]) semSetConst(local,pn,a[i]); else semSet(local,pn,a[i]); }} InterpreterResult r=interpretNode(f->node,f->body,local,e); const char *fname=NULL; if(f->name>=0&&f->name<f->node->length){AstNode *nn=&f->node->ast[f->name]; if(nn->type==NODE_IDENTIFIER)fname=nn->identifier.name; else if(nn->type==NODE_LITERAL_ID)fname=nn->string.value;} if(r.flow==FLOW_RETURN&&f->returnType>=0){char typeName[256]; if(formatAstTypeName(f->node,f->returnType,typeName,sizeof(typeName))){ if(!strcmp(typeName,\"void\")){ if(r.value.type!=VALUE_NULL&&e)addRuntimeError(e,ERR_TYPE_MISMATCH,fname?fname:\"?\",\"function is void and cannot return a value\"); } else if(r.value.type!=VALUE_NULL){ analyzerCheckReturnType(fname,typeName,r.value,e); } } } if(f->hasYield&&r.flow==FLOW_NORMAL){ RuntimeValue ya=valueNull(); if(!(semGet(local,\"__yield_values__\",&ya)&&ya.type==VALUE_ARRAY)) ya=valueArray(NULL,0); return ya; } return r.value; }\n", fp);
  fputs("  if(e)addRuntimeError(e,ERR_INVALID_CALL,\"function\",\"value is not callable\"); return valueNull();\n}\n", fp);
  fputs("static RuntimeValue rupa_call(RuntimeValue callee,RuntimeEnv *env,Error *e,size_t n,RuntimeValue *a){ return rupa_call_value(callee,env,e,n,a); }\n", fp);
  fputs("static RuntimeValue rupa_call_named(const char *name,RuntimeEnv *env,Error *e,size_t n,RuntimeValue *a){ RuntimeValue fn=valueNull(); if(name)semGet(env,name,&fn); if(fn.type==VALUE_NATIVE_FUNCTION||fn.type==VALUE_FUNCTION)return rupa_call_value(fn,env,e,n,a); if(name&&!strcmp(name,\"print\")){bool streamed=false;printRenderArgs(a,(int)n,env,e,stdout,false,&streamed);return valueNull();} if(e)addRuntimeError(e,ERR_INVALID_CALL,\"function\",name?name:\"value is not callable\"); return valueNull(); }\n", fp);
  fputs("static void rupa_bind_function(RuntimeEnv *env,const char *name,Node *ast){ if(!env||!name||!ast)return; for(int ni=0;ni<ast->length;ni++){ AstNode *an=&ast->ast[ni]; if(an->type!=NODE_FUNCTION_DECL)continue; const char *dn=NULL; if(an->function.name>=0&&an->function.name<ast->length){AstNode *nn=&ast->ast[an->function.name]; if(nn->type==NODE_IDENTIFIER)dn=nn->identifier.name; else if(nn->type==NODE_LITERAL_ID)dn=nn->string.value;} if(!dn||strcmp(dn,name))continue; RuntimeFunction *rf=gccalloc(1,sizeof(*rf)); if(!rf)return; rf->node=ast; rf->name=an->function.name; rf->params=an->function.params; rf->paramConst=an->function.paramConst; rf->paramLength=an->function.paramLength; rf->body=an->function.body; rf->returnType=an->function.returnType; rf->hasYield=an->function.hasYield; rf->closure=env; semSet(env,name,valueFunction(rf)); return; } }\n", fp);
  fputs("static RuntimeValue rupa_member_get(RuntimeValue o,const char *k,Error *e){ RuntimeValue v=valueNull(); if(o.type==VALUE_OBJECT){ if(!valueObjectGet(o,k,&v)&&fsIsFileHandle(o)){ NativeFn mf=fsFileMethodFn(k); if(mf){ v=valueNativeFunction(k,mf,2); v.as.nativeFunc->hasReceiver=true; v.as.nativeFunc->receiver=gcmall(sizeof(RuntimeValue)); if(v.as.nativeFunc->receiver)*v.as.nativeFunc->receiver=o; } } } else if(o.type==VALUE_PTR){ bool fatal=false; if(memoryMemberGet(o.as.ptr,k,&v,e,&fatal))return v; if(fatal)return valueNull(); if(e)addRuntimeError(e,ERR_TYPE_MISMATCH,\"object\",\"member access on non-object\"); } else if(o.type==VALUE_ARRAY&&!strcmp(k,\"length\"))v=valueNumber(o.as.array.length); else if(o.type==VALUE_STRING&&!strcmp(k,\"length\"))v=valueNumber(o.as.string?(long long)strlen(o.as.string):0); else if(e)addRuntimeError(e,ERR_TYPE_MISMATCH,\"object\",\"member access on non-object\"); return v; }\n", fp);
  fputs("static RuntimeValue rupa_member_set(RuntimeValue o,const char *k,RuntimeValue v,Error *e){ if(o.type==VALUE_OBJECT){valueObjectSet(&o,k,v);return o;} if(o.type==VALUE_PTR){ bool fatal=false; if(memoryMemberSet(o.as.ptr,k,v,e,&fatal))return o; if(fatal)return o; } if(e)addRuntimeError(e,ERR_TYPE_MISMATCH,\"object\",\"member assignment on non-object\"); return o; }\n", fp);
  fputs("static RuntimeValue rupa_index_get(RuntimeValue a,RuntimeValue i,Error *e){ if(a.type==VALUE_ARRAY&&i.type==VALUE_NUMBER&&i.as.number>=0&&i.as.number<a.as.array.length)return a.as.array.items[i.as.number]; if(a.type==VALUE_OBJECT&&i.type==VALUE_STRING&&i.as.string){RuntimeValue v=valueNull(); valueObjectGet(a,i.as.string,&v); return v;} if(a.type==VALUE_PTR){bool fatal=false; RuntimeValue v=memoryPtrGet(a,i,e,&fatal);return v;} return valueNull(); }\n", fp);
  fputs("static RuntimeValue rupa_index_set(RuntimeValue a,RuntimeValue i,RuntimeValue v,Error *e){ if(a.type==VALUE_ARRAY&&i.type==VALUE_NUMBER&&i.as.number>=0){long long n=i.as.number;if(n<a.as.array.length)a.as.array.items[n]=v;else if(n==a.as.array.length){RuntimeValue *x=gcrealloc(a.as.array.items,sizeof(RuntimeValue)*(size_t)(n+1));if(x){x[n]=v;}}}else if(a.type==VALUE_OBJECT&&i.type==VALUE_STRING&&i.as.string){valueObjectSet(&a,i.as.string,v);}else if(a.type==VALUE_PTR){bool fatal=false;memoryPtrSet(a,i,v,e,&fatal);} return a; }\n", fp);
  fputs("static RuntimeValue rupa_alloc_array(RuntimeValue n){int len=n.type==VALUE_NUMBER&&n.as.number>0?(int)n.as.number:0;RuntimeValue v=valueNull();v.type=VALUE_ARRAY;v.as.array.length=len;v.as.array.items=len?gccalloc((size_t)len,sizeof(RuntimeValue)):NULL;return v;}\n", fp);
  fputs("static RuntimeValue rupa_alloc_ptr(RuntimeValue n,int elemSize,const char *type){long long count=n.type==VALUE_NUMBER&&n.as.number>0?n.as.number:1;if(elemSize<=0)elemSize=1;void *p=gccalloc((size_t)count,(size_t)elemSize);if(type&&*type)gcregsettype(p,type);return valuePtr(p);}\n", fp);
  fputs("static RuntimeValue rupa_realloc(RuntimeValue p,RuntimeValue n){if(p.type!=VALUE_PTR||n.type!=VALUE_NUMBER)return valueNull();return valuePtr(gcrealloc(p.as.ptr,(size_t)n.as.number));}\n", fp);
  fputs("static void rupa_free(RuntimeValue p){if(p.type==VALUE_PTR)gcfree(p.as.ptr);}\n", fp);
  fputs("static void rupa_check(RuntimeValue v,const char *type,const char *fn,Error *e){if(fn){analyzerCheckReturnType(fn,type,v,e);}else if(v.type==VALUE_PTR){memoryHandleTypeCheck(v,type,e);}else analyzerCheckType(type,v,e);}\n", fp);
  fputs("static RuntimeValue rupa_absent(RuntimeEnv *env,const char *name){RuntimeValue v=valueNull();return valueBoolean(!semGet(env,name,&v));}\n", fp);
  fputs("static void rupa_unbind(RuntimeEnv *env,const char *name,RuntimeValue cond){if(valueTruthy(cond))semUnsetLocal(env,name);}\n\n", fp);
}

static void emitPrototypes(CGen *g) {
  FILE *fp=g->fp;
  for(size_t i=0;i<g->functions.count;i++){
    fputs("static RuntimeValue rupa_fn_",fp); ident(fp,g->functions.items[i]->name); fputs("(RuntimeEnv *parent, Error *error, size_t argc, RuntimeValue *argv);\n",fp);
  }
  fputc('\n',fp);
}

static void emitFunction(CGen *g, const IRFunction *fn) {
  FILE *outer = g->fp;
  char *body = NULL;
  size_t blen = 0;
  FILE *fp = open_memstream(&body, &blen);
  if (!fp) { fail(g, "codegen: open_memstream gagal"); return; }
  g->fp = fp;
  g_slotArr = g_slotFnCounter++;
  g_slotNext = 0;
  fprintf(fp, "static RuntimeValue rupa_fn_"); ident(fp, fn->name);
  fputs("(RuntimeEnv *parent, Error *error, size_t argc, RuntimeValue *argv) {\n", fp);
  fputs("  RuntimeEnv *env = semCreateEnv(parent);\n  if (!env) return valueNull();\n", fp);
  for (size_t p = 0; p < fn->param_count; p++) {
    IRValue *v = fn->params[p];
    if (v && v->data.name) {
      const char *setter = (fn->param_const && fn->param_const[p]) ? "semSetConst" : "semSet";
      fprintf(fp, "  if (argc > %zu) %s(env, ", p, setter); cstr(fp, v->data.name);
      fprintf(fp, ", argv[%zu]);\n", p);
    }
  }
  for (size_t i = 0; i < g->temps.count; i++)
    fprintf(fp, "  RuntimeValue %s = valueNull();\n", tempName(g->temps.items[i]));
  for (IRBlock *b = fn->first_block; b && !g->unsupported; b = b->next) {
    fprintf(fp, "block_%u:\n", b->id);
    for (IRInstruction *i = b->first; i && !g->unsupported; i = i->next)
      emitInstruction(g, i, "env", "error");
  }
  fputs("  return valueNull();\n}\n\n", fp);
  fclose(fp);
  g->fp = outer;
  if (g_slotNext > 0)
    fprintf(outer, "static RupaSlot rupa_slots_%d[%u];\n", g_slotArr, g_slotNext);
  if (body) fwrite(body, 1, blen, outer);
  free(body);
  g_slotArr = -1;
}

static int generateC(IRModule *ir, Node *ast, const char *sourcePath,
                     const char *path) {
  CGen g={0};
  g.ast=ast;
  g.sourcePath=sourcePath;
  g.fp=fopen(path,"w");
  if(!g.fp){fprintf(stderr,"rupa: cannot write %s: %s\n",path,strerror(errno));return 1;}
  collectModule(&g,ir);
  if(g.usesInterp&&!g.ast)
    fail(&g,"IR_INTERP requires the source AST (compileIR called without AST)");
  if(!g.unsupported) emitHelpers(&g);
  if(!g.unsupported) emitAstBuilder(&g);
  if(!g.unsupported) emitPrototypes(&g);
  for(size_t i=0;i<g.functions.count&&!g.unsupported;i++) emitFunction(&g,g.functions.items[i]);
  if(!g.unsupported){
    fputs("int main(int argc, char **argv) {\n  gcinit(100);\n  stdlibLoaderInit();\n",g.fp);
    if(g.ast) fputs("  g_rupa_ast = rupa_build_ast();\n",g.fp);
    if(g.sourcePath&&*g.sourcePath){
      fputs("  setSourceFilePath(",g.fp); cstr(g.fp,g.sourcePath); fputs(");\n",g.fp);
    }
    fputs("  RuntimeEnv *env=semCreateEnv(NULL);\n  if(!env){gcclean();return 1;}\n  stdlibInit(env);\n  builtinsInit(env);\n  runnerSetProgramArgs((const char *const *)argv + 1, argc > 1 ? argc - 1 : 0);\n  runnerBindArgs(env);\n  extern struct EventLoop *g_event_loop;\n  g_event_loop=eventLoopCreate();\n  Error *error=createError(16);\n  RuntimeValue none=valueNull();\n  (void)none;\n  for(int i=0;g_rupa_ast&&i<g_rupa_ast->length;i++) if(g_rupa_ast->ast[i].type==NODE_STRUCT_DECL) interpretNode(g_rupa_ast,i,env,error);\n",g.fp);
    /* Entry program = IRFunction "__program" (NODE_PROGRAM). User main
     * dipanggil dari dalamnya (auto-main) dengan argumen program — simbol
     * C user main (rupa_fn_main) tidak bertabrakan dengan entry. */
    bool hasEntry=false;
    for(size_t i=0;i<g.functions.count;i++) if(!strcmp(g.functions.items[i]->name,"__program")){hasEntry=true;break;}
    if(hasEntry) fputs("  rupa_fn___program(env,error,0,NULL);\n",g.fp);
    fputs("  for(int i=0;i<1000&&eventLoopHasPending(g_event_loop);i++) eventLoopRun(g_rupa_ast,g_event_loop,env,error);\n  eventLoopDestroy(g_event_loop); g_event_loop=NULL;\n  int status=(error&&error->size)?1:0; if(error&&error->size) printErrors(error); gcclean(); return status;\n}\n",g.fp);
  }
  fclose(g.fp); free(g.temps.items); free(g.functions.items);
  if(g.unsupported){unlink(path);fprintf(stderr,"rupa: compile: %s\n",g.reason);return 1;}
  return 0;
}

static void shellQuote(char *out, size_t cap, const char *s) {
  size_t w = 0;
  if (!cap) return;
  out[w++] = '\'';
  if (s) {
    for (; *s && w + 5 < cap; s++) {
      if (*s == '\'') { out[w++] = '\''; out[w++] = '\\'; out[w++] = '\''; out[w++] = '\''; }
      else out[w++] = *s;
    }
  }
  if (w + 1 < cap) out[w++] = '\'';
  out[w] = '\0';
}

/* Root project rupa — die-resolve SEKALI dari lokasi binary.
 * Compile `-o` harus jalan dari direktori mana pun: header publik
 * (include/rupa.h), intl.h (via -I.), dan librupa.a semuanya relatif
 * ke root project, bukan cwd user. Menunjuk ke binary lama/replika
 * tanpa tree project = error jelas, bukan header setengah jalan
 * (implicit declaration semUnsetLocal dsb). */
static const char *codegenRoot(void) {
  static char root[4096];
  static bool resolved = false;
  if (resolved) return root[0] ? root : NULL;
  resolved = true;

#if CODEGEN_HAS_READLINK
  char exe[4096];
  ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
  if (n <= 0) return NULL;
  exe[n] = '\0';

  /* Binary ada di <root>/bin/<name> — naik satu level. */
  char *slash = strrchr(exe, '/');
  if (!slash) return NULL;
  *slash = '\0';
  slash = strrchr(exe, '/');
  if (!slash) return NULL;
  size_t len = (size_t)(slash - exe);
  if (len == 0 || len >= sizeof(root)) return NULL;
  memcpy(root, exe, len);
  root[len] = '\0';

  /* Sanity: tree project wajib punya include/rupa.h + lib/librupa.a. */
  char probe[4200];
  snprintf(probe, sizeof(probe), "%s/include/rupa.h", root);
  struct stat st;
  if (stat(probe, &st) != 0) {
    root[0] = '\0';
    return NULL;
  }
  return root;
#else
  (void)root;
  return NULL; /* platform tanpa /proc: set RUPA_LIB + header manual */
#endif
}

static int runCC(const char *sourceC, const char *output, const char *ccFlags) {
  const char *root = codegenRoot();
  if (!root) {
    fprintf(stderr,
            "rupa: compile: project root tidak ditemukan (binary harus "
            "berada di <root>/bin/ dengan include/rupa.h + lib/librupa.a)\n");
    return 1;
  }

  /* Runtime terbelah dua saling siklik: core (librupa) memanggil stdlib/
   * builtins di bade dan sebaliknya — keduanya di-link dalam SATU group
   * agar arsip saling mereferensikan simbol tetap terselesaikan. */
  char inc[4200], incDot[4200], lib[4200], libB[4200], libM[4200];
  snprintf(inc, sizeof(inc), "-I%s/include", root);
  snprintf(incDot, sizeof(incDot), "-I%s", root);
  snprintf(lib, sizeof(lib), "%s/lib/librupa.a", root);
  snprintf(libB, sizeof(libB), "%s/lib/libbade.a", root);
  snprintf(libM, sizeof(libM), "%s/lib/libmultimedia.a", root);

  /* RUPA_LIB menimpa default librupa.a (path absolut atau relatif cwd). */
  const char *libEnv = getenv("RUPA_LIB");
  if (libEnv && *libEnv) snprintf(lib, sizeof(lib), "%s", libEnv);

  const char *cc = getenv("CC");
  if (!cc || !*cc) cc = "cc";
  const char *flags = (ccFlags && *ccFlags) ? ccFlags : "-O2";
  char qSource[1200], qLib[4400], qLibB[4400], qLibM[4400], qOutput[1200], cmd[8192];
  shellQuote(qSource, sizeof(qSource), sourceC);
  shellQuote(qLib, sizeof(qLib), lib);
  shellQuote(qLibB, sizeof(qLibB), libB);
  shellQuote(qLibM, sizeof(qLibM), libM);
  shellQuote(qOutput, sizeof(qOutput), output);
  int n = snprintf(cmd, sizeof(cmd),
                   "%s -std=gnu11 %s %s %s %s -Wl,--start-group %s %s %s -Wl,--end-group "
                   "-lm -lpthread -lssl -lcrypto -lsqlite3 -lstdc++ -o %s",
                   cc, flags, inc, incDot, qSource, qLib, qLibB, qLibM, qOutput);
  /* baris command yang terpotong jadi command salah — gagalkan build */
  if (n < 0 || n >= (int)sizeof(cmd)) return 1;
  return system(cmd) == 0 ? 0 : 1;
}

int compileIR(IRModule *ir, Node *ast, const char *sourcePath,
              const char *output) {
  return compileIRWithFlags(ir, ast, sourcePath, output, NULL);
}

int compileIRWithFlags(IRModule *ir, Node *ast, const char *sourcePath,
                       const char *output, const char *ccFlags) {
  if (!ir || !output || !*output) {
    fprintf(stderr, "rupa: compile: IR and output are required\n");
    return 1;
  }

  char tmp[2048];
  snprintf(tmp, sizeof(tmp), "%s.rupa.gen.c", output);

  int rc = generateC(ir, ast, sourcePath, tmp);
  if (rc == 0) rc = runCC(tmp, output, ccFlags);

  remove(tmp);
  return rc;
}
