#include <rupa.h>

#include "execute_internal.h"
#include "rewrite_internal.h"

/* ============================================================
 * rewrite_class.c — lowering class/struct ke IR murni
 *
 * Class/struct tidak lagi di-trampoline lewat IR_INTERP. Metadata
 * (field, method, parent, @created) dikumpulkan pre-scan; method
 * menjadi IRFunction dengan parameter tersembunyi `this` di indeks 0.
 * Instance = object IR (IR_ALLOC + IR_MEMBER_SET); memanggil method
 * = IR_CALL ke fungsi method dengan receiver sebagai argumen pertama.
 * Struct = metadata field + object default (tanpa layout memori C;
 * sizeof/new T(n) tetap fallback IR_INTERP).
 * ============================================================ */

static char *classDup(const char *s) {
  return s ? gcstrdup(s) : NULL;
}

static bool classSame(const char *a, const char *b) {
  return a && b && strcmp(a, b) == 0;
}

ClassInfo *classLookup(IRBuilder *b, const char *name) {
  if (!b || !name) return NULL;
  for (int i = 0; i < b->classCount; i++)
    if (b->classes[i] && classSame(b->classes[i]->name, name)) return b->classes[i];
  return NULL;
}

static ClassInfo *classAdd(IRBuilder *b, const char *name, bool isClass, int declId) {
  ClassInfo *ci = classLookup(b, name);
  if (ci) return ci;
  if (b->classCount >= b->classCap) {
    int next = b->classCap ? b->classCap * 2 : 8;
    ClassInfo **grown = gcrealloc(b->classes, sizeof(*grown) * (size_t)next);
    if (!grown) return NULL;
    b->classes = grown;
    b->classCap = next;
  }
  ci = gccalloc(1, sizeof(*ci));
  if (!ci) return NULL;
  ci->name = classDup(name);
  ci->isClass = isClass;
  ci->declId = declId;
  b->classes[b->classCount++] = ci;
  return ci;
}

static void classAddField(ClassInfo *ci, const char *name, const char *type) {
  if (!ci || !name) return;
  for (int i = 0; i < ci->fieldCount; i++)
    if (classSame(ci->fields[i].name, name)) {
      if (type && !ci->fields[i].type) ci->fields[i].type = classDup(type);
      return;
    }
  ClassField *grown = gcrealloc(ci->fields, sizeof(*grown) * (size_t)(ci->fieldCount + 1));
  if (!grown) return;
  ci->fields = grown;
  ci->fields[ci->fieldCount].name = classDup(name);
  ci->fields[ci->fieldCount].type = classDup(type);
  ci->fieldCount++;
}

static const char *classParamName(Node *node, int paramId) {
  if (!node || paramId < 0 || paramId >= node->length) return NULL;
  AstNode *p = &node->ast[paramId];
  if (p->type == NODE_IDENTIFIER) return p->identifier.name;
  if (p->type == NODE_LITERAL_ID) return p->string.value;
  if (p->type == NODE_ANNOTATION && p->annotation.name >= 0 &&
      p->annotation.name < node->length) {
    AstNode *n = &node->ast[p->annotation.name];
    if (n->type == NODE_IDENTIFIER) return n->identifier.name;
    if (n->type == NODE_LITERAL_ID) return n->string.value;
  }
  return NULL;
}

static ClassMethod *classAddMethod(IRBuilder *b, ClassInfo *ci, const char *name, int declId,
                                   const AstNode *fa) {
  if (!ci || !name || !fa) return NULL;
  for (int i = 0; i < ci->methodCount; i++)
    if (classSame(ci->methods[i].name, name)) return &ci->methods[i];
  ClassMethod *grown =
      gcrealloc(ci->methods, sizeof(*grown) * (size_t)(ci->methodCount + 1));
  if (!grown) return NULL;
  ci->methods = grown;
  ClassMethod *m = &ci->methods[ci->methodCount];
  memset(m, 0, sizeof(*m));
  m->name = classDup(name);
  m->declId = declId;
  m->userParams = fa->function.paramLength;
  {
    char buf[256];
    const char *prefix = b && b->namePrefix ? b->namePrefix : "";
    snprintf(buf, sizeof(buf), "%s__class_%s_%s", prefix, ci->name, name);
    m->irName = classDup(buf);
  }
  ci->methodCount++;
  return m;
}

static void classScanName(IRBuilder *b, Node *node, const AstNode *a, int id) {
  const char *name = nodeName(node, a->asClass.name);
  if (!name) return;
  ClassInfo *ci = classAdd(b, name, true, id);
  if (!ci) return;
  if (a->asClass.parent >= 0) {
    const char *pn = nodeName(node, a->asClass.parent);
    if (pn) ci->parent = classDup(pn);
  }
  /* Kontrak `: StructType` — field struct ikut menjadi field instance
   * agar `this.set(args[0])` / akses field punya slot yang dikenal. */
  if (a->asClass.type >= 0) {
    char typeBuf[256];
    const char *tn = formatAstTypeName(node, a->asClass.type, typeBuf, sizeof(typeBuf))
                         ? typeBuf
                         : nodeName(node, a->asClass.type);
    if (tn && !strcmp(tn, "void")) ci->voidClass = true;
    ClassInfo *sc = tn ? classLookup(b, tn) : NULL;
    if (sc && !sc->isClass) {
      for (int i = 0; i < sc->fieldCount; i++)
        classAddField(ci, sc->fields[i].name, sc->fields[i].type);
    }
  }
  int bodyId = a->asClass.body;
  if (bodyId < 0 || bodyId >= node->length || node->ast[bodyId].type != NODE_BLOCK) return;
  AstNode *body = &node->ast[bodyId];
  for (int i = 0; i < body->block.length; i++) {
    int sid = body->block.statements[i];
    if (sid < 0 || sid >= node->length) continue;
    AstNode *s = &node->ast[sid];
    if (s->type == NODE_FUNCTION_DECL) {
      const char *mname = nodeName(node, s->function.name);
      /* Nama method sudah dicek; paramName butuh node, jadi hitung di sini. */
      ClassMethod *m = classAddMethod(b, ci, mname ? mname : "anonymous", sid, s);
      if (!m) continue;
      for (int pi = 0; pi < s->function.paramLength; pi++) {
        const char *pn = classParamName(node, s->function.params[pi]);
        if (pn && !strcmp(pn, "input")) {
          m->hasInput = true;
          ci->unsupported = true;
        }
      }
    } else if (s->type == NODE_MARKER && s->asClass.body >= 0 &&
               s->asClass.body < node->length) {
      int innerId = s->asClass.body;
      AstNode *inner = &node->ast[innerId];
      const char *mark = nodeName(node, s->asClass.name);
      if (inner->type == NODE_FUNCTION_DECL) {
        const char *mname = nodeName(node, inner->function.name);
        ClassMethod *m = classAddMethod(b, ci, mname ? mname : "anonymous", innerId, inner);
        if (m) {
          for (int pi = 0; pi < inner->function.paramLength; pi++) {
            const char *pn = classParamName(node, inner->function.params[pi]);
            if (pn && !strcmp(pn, "input")) {
              m->hasInput = true;
              ci->unsupported = true;
            }
          }
          if (mark && !strcmp(mark, "created") && mname) ci->created = classDup(mname);
          if (mark && !strcmp(mark, "input")) ci->unsupported = true;
        }
      } else if (mark && !strcmp(mark, "input")) {
        ci->unsupported = true;
      }
    } else if (s->type == NODE_ANNOTATION && s->annotation.value < 0) {
      const char *fname = nodeName(node, s->annotation.name);
      char tbuf[256];
      const char *ftype = NULL;
      if (formatAstTypeName(node, s->annotation.type, tbuf, sizeof(tbuf))) ftype = tbuf;
      classAddField(ci, fname, ftype);
    }
  }
  /* construct dengan lebih dari satu parameter user tidak didukung. */
  for (int i = 0; i < ci->methodCount; i++)
    if (!strcmp(ci->methods[i].name, "construct") && ci->methods[i].userParams > 1)
      ci->unsupported = true;
}

static void classScanStruct(IRBuilder *b, Node *node, const AstNode *a, int id) {
  const char *name = nodeName(node, a->asStruct.name);
  if (!name) return;
  ClassInfo *ci = classAdd(b, name, false, id);
  if (!ci) return;
  int bodyId = a->asStruct.body;
  if (bodyId < 0 || bodyId >= node->length || node->ast[bodyId].type != NODE_BLOCK) return;
  AstNode *body = &node->ast[bodyId];
  for (int i = 0; i < body->block.length; i++) {
    int sid = body->block.statements[i];
    if (sid < 0 || sid >= node->length) continue;
    AstNode *s = &node->ast[sid];
    if (s->type == NODE_ANNOTATION && s->annotation.value < 0) {
      const char *fname = nodeName(node, s->annotation.name);
      char tbuf[256];
      const char *ftype = NULL;
      if (formatAstTypeName(node, s->annotation.type, tbuf, sizeof(tbuf))) ftype = tbuf;
      classAddField(ci, fname, ftype);
    }
  }
}

/* Telusuri body method untuk mengumpulkan field yang disentuh lewat
 * `this.field` / `this.set({field: ...})` — objek IR perlu field itu
 * sudah ada sejak alokasi (IR executor tidak menambah key baru lewat
 * parameter fungsi). */
static void classScanThisFields(IRBuilder *b, Node *node, int id, ClassInfo *ci, int depth) {
  if (!b || !node || !ci || id < 0 || id >= node->length || depth > 12) return;
  AstNode *a = &node->ast[id];
  switch (a->type) {
  case NODE_BLOCK:
    for (int i = 0; i < a->block.length; i++)
      classScanThisFields(b, node, a->block.statements[i], ci, depth + 1);
    break;
  case NODE_IF:
    classScanThisFields(b, node, a->asIf.thenBlock, ci, depth + 1);
    if (a->asIf.elseBlock >= 0) classScanThisFields(b, node, a->asIf.elseBlock, ci, depth + 1);
    break;
  case NODE_RETURN:
    if (a->asReturn.expression >= 0)
      classScanThisFields(b, node, a->asReturn.expression, ci, depth + 1);
    break;
  case NODE_CALL:
    if (a->call.callee >= 0 && a->call.callee < node->length) {
      AstNode *ce = &node->ast[a->call.callee];
      if (ce->type == NODE_MEMBER) {
        const char *key = nodeName(node, ce->member.member);
        AstNode *oa = (ce->member.object >= 0 && ce->member.object < node->length)
                          ? &node->ast[ce->member.object]
                          : NULL;
        bool isThis = oa && oa->type == NODE_IDENTIFIER && oa->identifier.name &&
                      !strcmp(oa->identifier.name, "this");
        if (isThis && key && !strcmp(key, "set") && a->call.length >= 1) {
          int argId = a->call.args[0];
          if (argId >= 0 && argId < node->length && node->ast[argId].type == NODE_OBJECT) {
            AstNode *obj = &node->ast[argId];
            for (int i = 0; i < obj->object.length; i++) {
              const char *k = nodeName(node, obj->object.entries[i].key);
              classAddField(ci, k, NULL);
            }
          }
        }
      }
    }
    break;
  case NODE_MEMBER:
    if (a->member.object >= 0 && a->member.object < node->length) {
      AstNode *oa = &node->ast[a->member.object];
      if (oa->type == NODE_IDENTIFIER && oa->identifier.name &&
          !strcmp(oa->identifier.name, "this")) {
        const char *k = nodeName(node, a->member.member);
        classAddField(ci, k, NULL);
      }
    }
    break;
  default:
    break;
  }
}

void buildClassScan(IRBuilder *b, Node *node, int programRoot) {
  if (!b || !node || programRoot < 0 || programRoot >= node->length) return;
  AstNode *prog = &node->ast[programRoot];
  if (prog->type != NODE_PROGRAM) return;
  /* Pass 1: daftarkan nama struct dulu, lalu class (agar field struct
   * kontrak `: T` sudah terbaca saat class dipindai). */
  for (AstDeclaration *d = prog->program.declarations; d; d = d->next) {
    int id = d->nodeId;
    if (id < 0 || id >= node->length) continue;
    AstNode *a = &node->ast[id];
    if (a->type == NODE_STRUCT_DECL) {
      const char *name = nodeName(node, a->asStruct.name);
      if (name) classAdd(b, name, false, id);
    }
  }
  for (AstDeclaration *d = prog->program.declarations; d; d = d->next) {
    int id = d->nodeId;
    if (id < 0 || id >= node->length) continue;
    AstNode *a = &node->ast[id];
    if (a->type == NODE_STRUCT_DECL) classScanStruct(b, node, a, id);
  }
  for (AstDeclaration *d = prog->program.declarations; d; d = d->next) {
    int id = d->nodeId;
    if (id < 0 || id >= node->length) continue;
    AstNode *a = &node->ast[id];
    if (a->type == NODE_CLASS_DECL) classScanName(b, node, a, id);
  }
  /* Pass 2 khusus class: kumpulkan field `this.*` di body method. */
  for (AstDeclaration *d = prog->program.declarations; d; d = d->next) {
    int id = d->nodeId;
    if (id < 0 || id >= node->length) continue;
    AstNode *a = &node->ast[id];
    if (a->type != NODE_CLASS_DECL) continue;
    const char *name = nodeName(node, a->asClass.name);
    ClassInfo *ci = name ? classLookup(b, name) : NULL;
    if (!ci) continue;
    for (int i = 0; i < ci->methodCount; i++) {
      int mid = ci->methods[i].declId;
      if (mid >= 0 && mid < node->length &&
          node->ast[mid].type == NODE_FUNCTION_DECL)
        classScanThisFields(b, node, node->ast[mid].function.body, ci, 0);
    }
  }
  /* Daftarkan layout struct/class ke analyzer agar sizeof(Type) dapat
   * dihitung sebagai konstanta saat rewrite (tanpa IR_INTERP) dan hasilnya
   * sama dengan interpreter. Field tanpa tipe (hasil inference class)
   * dianggap "unknown" (ukuran pointer). */
  for (int i = 0; i < b->classCount; i++) {
    ClassInfo *ci = b->classes[i];
    if (!ci || ci->isClass) continue;
    struct StructField *fields = ci->fieldCount > 0
                                     ? gccalloc((size_t)ci->fieldCount, sizeof(*fields))
                                     : NULL;
    for (int f = 0; f < ci->fieldCount; f++) {
      fields[f].name = ci->fields[f].name;
      fields[f].type = ci->fields[f].type ? ci->fields[f].type : "unknown";
    }
    analyzerDeclareStruct(ci->name, fields, ci->fieldCount);
    if (fields) gcfree(fields);
  }
  for (int i = 0; i < b->classCount; i++) {
    ClassInfo *ci = b->classes[i];
    if (!ci || !ci->isClass) continue;
    struct StructField *fields = ci->fieldCount > 0
                                     ? gccalloc((size_t)ci->fieldCount, sizeof(*fields))
                                     : NULL;
    for (int f = 0; f < ci->fieldCount; f++) {
      fields[f].name = ci->fields[f].name;
      fields[f].type = ci->fields[f].type ? ci->fields[f].type : "unknown";
    }
    if (ci->parent)
      analyzerDeclareClassExt(ci->name, fields, ci->fieldCount, ci->parent);
    else
      analyzerDeclareClass(ci->name, fields, ci->fieldCount);
    if (fields) gcfree(fields);
  }
}

/* Nama tipe untuk IR_CHECK. Struct/class terdaftar menjadi check object
 * (tag): `Point` -> "object". Bentuk array `T[]` TIDAK dipetakan: handle
 * mc/mcc TIDAK bisa mengadopsi elemen "object" (tidak ada ukuran
 * elemen), jadi `Point[]` harus tetap memberi memoryHandleTypeCheck nama
 * struct aslinya. */
const char *irTypeCheckName(IRBuilder *b, const char *typeName) {
  if (!b || !typeName) return typeName;
  size_t len = strlen(typeName);
  if (len >= 2 && typeName[len - 2] == '[' && typeName[len - 1] == ']') return typeName;
  if (classLookup(b, typeName)) return "object";
  return typeName;
}

static ClassMethod *classFindMethod(IRBuilder *b, const char *clsName, const char *mname,
                                    ClassInfo **ownerOut) {
  if (!b || !clsName || !mname) return NULL;
  const char *cur = clsName;
  for (int depth = 0; cur && depth < 32; depth++) {
    ClassInfo *ci = classLookup(b, cur);
    if (!ci) break;
    for (int i = ci->methodCount - 1; i >= 0; i--)
      if (classSame(ci->methods[i].name, mname)) {
        if (ownerOut) *ownerOut = ci;
        return &ci->methods[i];
      }
    cur = ci->parent;
  }
  return NULL;
}

static IRValue *classThisValue(IRBuilder *b) {
  IRValue *thisSlot = scopeFind(b, "this");
  if (!thisSlot) thisSlot = newLocal(b, "this");
  return thisSlot;
}

static void classEmitMethodCall(IRBuilder *b, ClassMethod *m, IRValue *recv, IRValue **args,
                                int argc, IRValue **out) {
  IRValue **all = gccalloc((size_t)(argc + 1), sizeof(*all));
  if (!all) return;
  all[0] = recv;
  for (int i = 0; i < argc; i++) all[i + 1] = args ? args[i] : irNull(nullType());
  IRValue *res = irTemp(nullType());
  irEmit(b->block, irCall(res, irFunctionValue(nullType(), m->irName), all, (size_t)(argc + 1)));
  if (out) *out = res;
}

static IRValue *classEmitArgsArray(IRBuilder *b, IRValue **vals, int count) {
  IRType *arrT = irTypeCreate(IR_TYPE_ARRAY, "array", 0);
  IRValue *arr = irTemp(arrT);
  irEmit(b->block, irAlloc(arr, arrT, irNumber(count, numberType()), 0, 0));
  for (int i = 0; i < count; i++)
    irEmit(b->block, irIndexSet(arr, irNumber(i, numberType()),
                                vals ? vals[i] : irNull(nullType())));
  return arr;
}

static IRValue *classEmitDefault(IRBuilder *b, const char *typeName, int depth) {
  if (!typeName || depth > 4) return irNull(nullType());
  if (!strcmp(typeName, "number")) return irNumber(0, numberType());
  if (!strcmp(typeName, "decimal"))
    return irDecimal(0.0, irTypeCreate(IR_TYPE_DECIMAL, "decimal", sizeof(double)));
  if (!strcmp(typeName, "boolean")) return irBoolean(0, boolType());
  if (!strcmp(typeName, "string"))
    return irString("", irTypeCreate(IR_TYPE_STRING, "string", 0));
  size_t len = strlen(typeName);
  if (len > 2 && typeName[len - 2] == '[' && typeName[len - 1] == ']') {
    IRType *arrT = irTypeCreate(IR_TYPE_ARRAY, "array", 0);
    IRValue *arr = irTemp(arrT);
    irEmit(b->block, irAlloc(arr, arrT, irNumber(0, numberType()), 0, 0));
    return arr;
  }
  ClassInfo *ci = classLookup(b, typeName);
  if (ci && !ci->isClass) {
    IRType *ot = irTypeCreate(IR_TYPE_OBJECT, "object", 0);
    IRValue *obj = irTemp(ot);
    irEmit(b->block, irAlloc(obj, ot, NULL, 1, 0));
    for (int i = 0; i < ci->fieldCount; i++) {
      IRValue *dv = classEmitDefault(b, ci->fields[i].type, depth + 1);
      irEmit(b->block, irMemberSet(obj, ci->fields[i].name, dv));
    }
    return obj;
  }
  return irNull(nullType());
}

/* Object instance class: field seluruh rantai parent di-set null. */
static IRValue *classEmitNewObject(IRBuilder *b, ClassInfo *ci) {
  IRType *ot = irTypeCreate(IR_TYPE_OBJECT, "object", 0);
  IRValue *obj = irTemp(ot);
  irEmit(b->block, irAlloc(obj, ot, NULL, 1, 0));
  const char *cur = ci ? ci->name : NULL;
  for (int depth = 0; cur && depth < 32; depth++) {
    ClassInfo *c = classLookup(b, cur);
    if (!c) break;
    for (int i = 0; i < c->fieldCount; i++)
      irEmit(b->block, irMemberSet(obj, c->fields[i].name, irNull(nullType())));
    cur = c->parent;
  }
  return obj;
}

static bool classCtorCall(IRBuilder *b, ClassInfo *ci, IRValue *recv, IRValue **args, int argc,
                          IRValue **out) {
  ClassInfo *owner = NULL;
  ClassMethod *ctor = classFindMethod(b, ci ? ci->name : NULL, "construct", &owner);
  if (!ctor) return true; /* tanpa construct: sah */
  if (ctor->hasInput) return false;
  if (ctor->userParams == 0) {
    IRValue *res = NULL;
    classEmitMethodCall(b, ctor, recv, NULL, 0, out ? out : &res);
    return true;
  }
  if (ctor->userParams == 1) {
    IRValue *arr = classEmitArgsArray(b, args, argc);
    IRValue *av[1] = {arr};
    IRValue *res = NULL;
    classEmitMethodCall(b, ctor, recv, av, 1, out ? out : &res);
    return true;
  }
  return false;
}

static void classRunCreated(IRBuilder *b, ClassInfo *ci, IRValue *recv, IRValue **args,
                            int argc) {
  const char *created = NULL;
  const char *cur = ci ? ci->name : NULL;
  for (int depth = 0; cur && depth < 32 && !created; depth++) {
    ClassInfo *c = classLookup(b, cur);
    if (!c) break;
    if (c->created) created = c->created;
    cur = c->parent;
  }
  if (!created) return;
  ClassInfo *owner = NULL;
  ClassMethod *m = classFindMethod(b, ci->name, created, &owner);
  if (!m || m->hasInput) return;
  if (m->userParams == 0) {
    IRValue *res = NULL;
    classEmitMethodCall(b, m, recv, NULL, 0, &res);
  } else if (m->userParams == 1) {
    IRValue *arr = classEmitArgsArray(b, args, argc);
    IRValue *av[1] = {arr};
    IRValue *res = NULL;
    classEmitMethodCall(b, m, recv, av, 1, &res);
  }
}

/* Bangun IRFunction method: param 0 = `this` tersembunyi, lalu param user. */
static void classBuildMethod(IRBuilder *b, Node *node, ClassInfo *ci, ClassMethod *m) {
  if (!b || !node || !ci || !m || m->declId < 0 || m->declId >= node->length) return;
  AstNode *fa = &node->ast[m->declId];
  if (fa->type != NODE_FUNCTION_DECL) return;

  IRFunction *savedFn = b->function;
  IRBlock *savedBlock = b->block;
  ScopeMap *savedScopes = b->scopes;
  ClassInfo *savedClass = b->currentClass;

  IRType *retT = NULL;
  if (fa->function.returnType >= 0) {
    const char *rt = annotationTypeName(b, fa->function.returnType);
    if (rt && !strcmp(rt, "void")) retT = irTypeCreate(IR_TYPE_VOID, "void", 0);
    else if (rt && !strcmp(rt, "object")) retT = irTypeCreate(IR_TYPE_OBJECT, "object", 0);
    else if (rt) retT = irTypeCreate(IR_TYPE_VOID, rt, 0);
  } else if (ci->voidClass && m->name && !strcmp(m->name, "construct")) {
    /* Class `Name: void` — construct() implisit void (method lain bebas). */
    retT = irTypeCreate(IR_TYPE_VOID, "void", 0);
  }

  IRFunction *fn = irFunctionCreate(b->module, m->irName, retT);
  b->function = fn;
  b->block = irBlockCreate(fn, "entry");
  b->scopes = NULL;
  b->currentClass = ci;

  /* Param tersembunyi this. */
  IRValue *thisParam = irParam(nullType(), "this");
  scopeBind(b, "this", thisParam);
  {
    IRValue **grown = gcrealloc(fn->params, sizeof(IRValue *) * 1);
    bool *cflags = gcrealloc(fn->param_const, sizeof(bool) * 1);
    if (grown && cflags) {
      grown[0] = thisParam;
      cflags[0] = false;
      fn->params = grown;
      fn->param_const = cflags;
      fn->param_count = 1;
    }
  }

  for (int i = 0; i < fa->function.paramLength; i++) {
    int pid = fa->function.params[i];
    const char *pname = annotationParamName(node, pid);
    if (!pname) continue;
    IRValue *p = irParam(nullType(), pname);
    scopeBind(b, pname, p);
    size_t slot = fn->param_count;
    IRValue **grown = gcrealloc(fn->params, sizeof(IRValue *) * (slot + 1));
    bool *cflags = gcrealloc(fn->param_const, sizeof(bool) * (slot + 1));
    if (grown && cflags) {
      grown[slot] = p;
      cflags[slot] = fa->function.paramConst && fa->function.paramConst[i];
      fn->params = grown;
      fn->param_const = cflags;
      fn->param_count = slot + 1;
    }
    /* Cek entry + catat tipe parameter (class/struct untuk resolusi method). */
    irCheckTypedParam(b, node, pid, pname, p);
  }

  buildStatementValue(b, fa->function.body);
  if (b->block->last && b->block->last->op != IR_RETURN)
    irEmit(b->block, irReturn(irNull(NULL)));

  b->function = savedFn;
  b->block = savedBlock;
  b->scopes = savedScopes;
  b->currentClass = savedClass;
}

bool buildClassDecl(IRBuilder *b, Node *node, const AstNode *a, int id) {
  (void)id;
  const char *name = nodeName(node, a->asClass.name);
  if (!name) return false;
  ClassInfo *ci = classLookup(b, name);
  if (!ci) return false;
  if (ci->unsupported) return false;
  if (!ci->methodsBuilt) {
    for (int i = 0; i < ci->methodCount; i++)
      classBuildMethod(b, node, ci, &ci->methods[i]);
    ci->methodsBuilt = true;
  }
  /* Precheck construct sebelum emit apa pun agar fallback tidak parsial. */
  if (strcmp(name, "main") != 0) {
    ClassInfo *cowner = NULL;
    ClassMethod *ctor = classFindMethod(b, ci->name, "construct", &cowner);
    if (ctor && (ctor->hasInput || ctor->userParams > 1)) return false;
  }

  IRValue *inst = classEmitNewObject(b, ci);
  IRValue *slot = scopeFind(b, name);
  if (!slot) slot = newLocal(b, name);
  irEmit(b->block, irStore(slot, inst));

  if (!strcmp(name, "main")) {
    /* Class main: construct() adalah entry point, dipanggil di akhir
     * program (sejajar runUserMain di interpreter). */
    if (b->mainClass) gcfree(b->mainClass);
    b->mainClass = classDup(name);
    return true;
  }

  IRValue *res = NULL;
  if (!classCtorCall(b, ci, inst, NULL, 0, &res)) return false;
  return true;
}

bool buildMainClassEntry(IRBuilder *b) {
  if (!b || !b->mainClass) return true;
  ClassInfo *ci = classLookup(b, b->mainClass);
  if (!ci || !ci->isClass) return true;
  IRValue *slot = scopeFind(b, b->mainClass);
  if (!slot) slot = newLocal(b, b->mainClass);
  IRValue *res = NULL;
  return classCtorCall(b, ci, slot, NULL, 0, &res);
}

bool buildNewValue(IRBuilder *b, Node *node, int callId, const AstNode *a, IRValue **out) {
  (void)callId;
  if (!b || !node || !a || a->type != NODE_CALL || a->call.length < 1) return false;
  AstNode *typeAst = &node->ast[a->call.args[0]];
  const char *typeName = NULL;
  if (typeAst->type == NODE_IDENTIFIER) typeName = typeAst->identifier.name;
  else if (typeAst->type == NODE_LITERAL_ID) typeName = typeAst->string.value;
  if (!typeName) return false;
  ClassInfo *ci = classLookup(b, typeName);
  if (!ci) return false;
  int argc = (int)a->call.length - 1;
  if (!ci->isClass) {
    /* Struct: hanya new T() tanpa argumen (tanpa layout memori C). */
    if (argc > 0 || ci->unsupported) return false;
    *out = classEmitDefault(b, typeName, 0);
    return true;
  }
  if (ci->unsupported) return false;
  if (!ci->methodsBuilt) {
    for (int i = 0; i < ci->methodCount; i++)
      classBuildMethod(b, node, ci, &ci->methods[i]);
    ci->methodsBuilt = true;
  }
  /* Precheck construct sebelum evaluasi argumen/emit apa pun. */
  ClassInfo *owner = NULL;
  ClassMethod *ctor = classFindMethod(b, ci->name, "construct", &owner);
  if (ctor && (ctor->hasInput || ctor->userParams > 1)) return false;
  IRValue **args = NULL;
  if (argc > 0) {
    args = gccalloc((size_t)argc, sizeof(*args));
    if (!args) return false;
    for (int i = 0; i < argc; i++) {
      IRValue *v = buildNode(b, a->call.args[i + 1]);
      args[i] = v ? v : irNull(nullType());
    }
  }
  IRValue *inst = classEmitNewObject(b, ci);
  if (!classCtorCall(b, ci, inst, args, argc, NULL)) return false;
  classRunCreated(b, ci, inst, args, argc);
  if (out) *out = inst;
  return true;
}

static bool memberCallGeneric(IRBuilder *b, Node *node, const AstNode *a, int objId,
                              const char *key, IRValue **out) {
  if (!strcmp(key, "get") && a->call.length == 1) {
    int argId = a->call.args[0];
    if (argId < 0 || argId >= node->length || node->ast[argId].type != NODE_STRING)
      return false;
    const char *field = nodeName(node, argId);
    if (!field) return false;
    IRValue *recv = buildNode(b, objId);
    IRValue *res = irTemp(nullType());
    irEmit(b->block, irMemberGet(res, recv, field));
    if (out) *out = res;
    return true;
  }
  if (!strcmp(key, "set")) {
    if (a->call.length == 0) {
      *out = buildNode(b, objId);
      return true;
    }
    int argId = a->call.args[0];
    if (argId < 0 || argId >= node->length) return false;
    AstNode *arg = &node->ast[argId];
    if (arg->type == NODE_NULLABLE) {
      *out = buildNode(b, objId);
      return true;
    }
    if (arg->type != NODE_OBJECT) {
      /* `this.set(expr)` dinamis: salin field yang dikenal class dari
       * objek sumber (cukup untuk pola `this.set(args[0])`). */
      if (!b->currentClass) return false;
      IRValue *recv = buildNode(b, objId);
      IRValue *src = buildNode(b, argId);
      const char *cur = b->currentClass->name;
      for (int depth = 0; cur && depth < 32; depth++) {
        ClassInfo *c = classLookup(b, cur);
        if (!c) break;
        for (int i = 0; i < c->fieldCount; i++) {
          IRValue *fv = irTemp(nullType());
          irEmit(b->block, irMemberGet(fv, src, c->fields[i].name));
          irEmit(b->block, irMemberSet(recv, c->fields[i].name, fv));
        }
        cur = c->parent;
      }
      if (out) *out = recv;
      return true;
    }
    IRValue *recv = buildNode(b, objId);
    for (int i = 0; i < arg->object.length; i++) {
      const char *k = nodeName(node, arg->object.entries[i].key);
      int entryValue = arg->object.entries[i].value;
      IRValue *val;
      if (arg->object.entries[i].key == entryValue) {
        val = scopeFind(b, k);
        if (!val) val = newLocal(b, k);
      } else {
        val = buildNode(b, entryValue);
      }
      if (k && val) irEmit(b->block, irMemberSet(recv, k, val));
    }
    if (out) *out = recv;
    return true;
  }
  return false;
}

bool buildMemberCall(IRBuilder *b, Node *node, int id, const AstNode *a, IRValue **out) {
  (void)id;
  if (!b || !node || !a || a->type != NODE_CALL) return false;
  if (a->call.callee < 0 || a->call.callee >= node->length) return false;
  AstNode *callee = &node->ast[a->call.callee];
  if (callee->type != NODE_MEMBER) return false;
  int objId = callee->member.object;
  const char *key = nodeName(node, callee->member.member);
  if (!key || objId < 0 || objId >= node->length) return false;
  AstNode *oa = &node->ast[objId];

  const char *clsName = NULL;
  bool superCall = false;
  const char *objName = NULL;
  if (oa->type == NODE_IDENTIFIER) objName = oa->identifier.name;
  else if (oa->type == NODE_LITERAL_ID) objName = oa->string.value;

  if (objName && !strcmp(objName, "super")) {
    if (!b->currentClass || !b->currentClass->parent) return false;
    clsName = b->currentClass->parent;
    superCall = true;
  } else if (objName && !strcmp(objName, "this")) {
    if (b->currentClass) clsName = b->currentClass->name;
  } else if (objName) {
    const char *typed = scopeTypeOf(b, objName);
    if (typed && classLookup(b, typed)) clsName = typed;
    else if (classLookup(b, objName)) clsName = objName;
  }

  if (clsName) {
    ClassMethod *m = classFindMethod(b, clsName, key, NULL);
    if (m) {
      if (m->hasInput) return false;
      int argc = (int)a->call.length;
      IRValue *recv;
      if (superCall) recv = classThisValue(b);
      else recv = buildNode(b, objId);
      if (argc > m->userParams) return false;
      IRValue **args = NULL;
      if (argc > 0) {
        args = gccalloc((size_t)argc, sizeof(*args));
        if (!args) return false;
        for (int i = 0; i < argc; i++) {
          IRValue *v = buildNode(b, a->call.args[i]);
          args[i] = v ? v : irNull(nullType());
        }
      }
      classEmitMethodCall(b, m, recv, args, argc, out);
      return true;
    }
  }
  return memberCallGeneric(b, node, a, objId, key, out);
}
