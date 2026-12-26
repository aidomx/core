#include <rupa.h>

#include "execute_internal.h"
#include "rewrite_internal.h"

/* ============================================================
 * rewrite_stmt.c — statement (AST -> IR)
 *
 * buildProgram menurunkan NODE_PROGRAM menjadi IRFunction "__program";
 * fungsi deklarasi menjadi IRFunction tersendiri. Assign menangani
 * kontrak type (analyzer check + scope type), new T(), dan
 * write-through string slot. buildStatementValue adalah dispatcher
 * statement -> builder; node runtime penuh (struct/enum/class/mod/
 * async) di-trampoline ke interpreter via IR_INTERP.
 * ============================================================ */

/* Array/object disalin by value (array: items+length inline). Bila mutasi
 * dilakukan pada hasil member/subscript temporer, tulis nilai baru kembali
 * ke pemilik lvalue-nya. Identifier/literal sudah ditulis langsung oleh
 * instruksi IR (slot/global). */
static void buildStoreBack(IRBuilder *b, int targetId, IRValue *val) {
  if (!b || !val || !b->astRef || targetId < 0 || targetId >= b->astRef->length) return;
  AstNode *t = &b->astRef->ast[targetId];
  if (t->type == NODE_MEMBER) {
    IRValue *parent = buildNode(b, t->member.object);
    const char *key = nodeName(b->astRef, t->member.member);
    if (parent && key) irEmit(b->block, irMemberSet(parent, key, val));
  } else if (t->type == NODE_SUBSCRIPT) {
    IRValue *container = buildNode(b, t->subscript.posId);
    IRValue *idx = buildNode(b, t->subscript.index);
    if (container && idx) irEmit(b->block, irIndexSet(container, idx, val));
  }
}

/* ==================== Program & fungsi ==================== */

/* Statement top-level berupa call `main()` tanpa argumen? Dipakai
 * untuk guard auto-run: main yang sudah dipanggil eksplisit tidak
 * boleh dipanggil dua kali (main1.rp: `1` lalu `null1`). */
static bool topLevelIsMainCall(Node *node, int id) {
  if (id < 0 || id >= node->length) return false;
  AstNode *a = &node->ast[id];
  if (a->type != NODE_CALL || a->call.length != 0) return false;
  int calleeId = a->call.callee;
  if (calleeId < 0 || calleeId >= node->length) return false;
  AstNode *c = &node->ast[calleeId];
  const char *name = NULL;
  if (c->type == NODE_IDENTIFIER)
    name = c->identifier.name;
  else if (c->type == NODE_LITERAL_ID)
    name = c->string.value;
  return name && !strcmp(name, "main");
}

void buildProgram(IRBuilder *b, Node *node, int root) {
  /* Nama entry internal, BUKAN "main": user main (main(argc,args))
   * adalah IRFunction tersendiri — nama sama akan bertabrakan di backend C. */
  IRFunction *fn = irFunctionCreate(b->module, "__program", NULL);
  b->function = fn;
  b->block = irBlockCreate(fn, "entry");

  /* Pre-scan class/struct top-level agar `new`/method call bisa
   * di-resolve walau deklarasinya muncul belakangan. */
  buildClassScan(b, node, root);

  bool hasMainDecl = false;
  bool mainCalled = false;
  int mainParams = 0;
  for (AstDeclaration *d = node->ast[root].program.declarations; d; d = d->next) {
    AstNode *a = &node->ast[d->nodeId];
    if (a->type == NODE_FUNCTION_DECL && a->function.name >= 0 && a->function.name < node->length &&
        node->ast[a->function.name].type == NODE_IDENTIFIER &&
        !strcmp(node->ast[a->function.name].identifier.name, "main")) {
      hasMainDecl = true;
      mainParams = a->function.paramLength;
    }
    if (topLevelIsMainCall(node, d->nodeId)) mainCalled = true;
    buildStatementValue(b, d->nodeId);
  }

  /* `main()` otomatis (design class, entry point): deklarasi main yang
   * tidak dipanggil eksplisit di-call implicit di akhir blok program —
   * satu frame eksekusi, identik dengan call manual (free variable +
   * IR_CHECK + stdlib semua terjangkau).
   *   main()             → tanpa argumen
   *   main(argc, args)   → RUPA_ARGC / RUPA_ARGS (argv program)
   * Bentuk parameter lain bukan entry point otomatis. */
  if (hasMainDecl && !mainCalled) {
    if (mainParams == 2) {
      /* args harus hidup di GC arena: irCall menyimpan pointer array. */
      IRValue **args = gccalloc(2, sizeof(*args));
      if (args) {
        args[0] = irGlobal(nullType(), "RUPA_ARGC");
        args[1] = irGlobal(nullType(), "RUPA_ARGS");
        irEmit(b->block, irCall(NULL, irGlobal(nullType(), "main"), args, 2));
      }
    } else if (mainParams == 0) {
      irEmit(b->block, irCall(NULL, irGlobal(nullType(), "main"), NULL, 0));
    }
  }

  /* Class main: construct() jadi entry point setelah semua statement. */
  buildMainClassEntry(b);

  irEmit(b->block, irReturn(irNull(NULL)));
}

void buildFunctionDecl(IRBuilder *b, Node *node, const AstNode *a) {
  buildFunctionDeclNamed(b, node, a, nodeName(node, a->function.name));
}

void buildFunctionDeclNamed(IRBuilder *b, Node *node, const AstNode *a, const char *name) {

  IRFunction *savedFn = b->function;
  IRBlock *savedBlock = b->block;
  ScopeMap *savedScope = b->scopes;

  /* Return-type annotation (`foo(): string { }`): catat nama tipe di
   * IRFunction — di-enforce saat eksekusi (IR_CHECK di buildReturn;
   * void oleh IR_RETURN di execute.c). Kind placeholder, nama yang
   * dipakai validator. */
  IRType *retT = NULL;
  if (a->function.returnType >= 0) {
    const char *rtName = annotationTypeName(b, a->function.returnType);
    if (rtName && !strcmp(rtName, "void"))
      retT = irTypeCreate(IR_TYPE_VOID, "void", 0);
    else if (rtName && !strcmp(rtName, "object"))
      retT = irTypeCreate(IR_TYPE_OBJECT, "object", 0);
    else if (rtName)
      retT = irTypeCreate(IR_TYPE_VOID, rtName, 0); /* placeholder name */
  }

  /* Fungsi top-level modul yang di-inline memakai prefix agar tidak
   * bertabrakan; closure (inClosure) dikecualikan karena backend
   * mencari nama `__closure_<id>` persis. */
  char prefixedName[256];
  const char *fnName = name;
  if (fnName && !b->inClosure && b->namePrefix && b->namePrefix[0]) {
    snprintf(prefixedName, sizeof(prefixedName), "%s%s", b->namePrefix, fnName);
    fnName = prefixedName;
  }
  IRFunction *fn = irFunctionCreate(b->module, fnName ? fnName : "anonymous", retT);
  b->function = fn;
  b->block = irBlockCreate(fn, "entry");
  b->scopes = NULL;

  for (int i = 0; i < a->function.paramLength; i++) {
    /* Param bisa identifier polos atau anotasi (`a: string`) — nama
     * diekstrak dari kedua bentuk agar param tidak hilang dari
     * IRFunction (param_count 0 di binary -o). Anotasi dikenal dicek
     * di entry + dicatat sebagai kontrak reassignment. */
    int pid = a->function.params[i];
    const char *pname = annotationParamName(node, pid);
    if (!pname) continue;
    IRValue *p = irParam(nullType(), pname);
    scopeBind(b, pname, p);
    size_t slot = fn->param_count;
    IRValue **grown = gcrealloc(fn->params, sizeof(IRValue *) * (slot + 1));
    bool *cflags = gcrealloc(fn->param_const, sizeof(bool) * (slot + 1));
    if (grown && cflags) {
      grown[slot] = p;
      cflags[slot] = a->function.paramConst && a->function.paramConst[i];
      fn->params = grown;
      fn->param_const = cflags;
      fn->param_count = slot + 1;
    }
    irCheckTypedParam(b, node, pid, pname, p);
  }

  /* Generator gula array: `yield` menambah ke array lokal; function
   * mengembalikan array itu saat body selesai tanpa `return` eksplisit. */
  IRValue *yieldSlot = NULL;
  if (a->function.hasYield) {
    yieldSlot = newLocal(b, "__yield_values__");
    IRType *arrType = irTypeCreate(IR_TYPE_ARRAY, "array", 0);
    IRValue *arr = irTemp(arrType);
    irEmit(b->block, irAlloc(arr, arrType, irNumber(0, numberType()), 0, 0));
    irEmit(b->block, irStore(yieldSlot, arr));
  }

  buildStatementValue(b, a->function.body);

  /* Pastikan blok terakhir selalu berakhir dengan return (termasuk blok
   * kosong, mis. loop.end tanpa statement setelah loop). Tanpa ini backend
   * WASM mengalirkan blok kosong ke blok berikutnya dalam urutan daftar
   * (loop.step), sehingga loop berjalan terus. */
  if (!b->block->last || b->block->last->op != IR_RETURN)
    irEmit(b->block, irReturn(yieldSlot ? yieldSlot : irNull(NULL)));

  b->function = savedFn;
  b->block = savedBlock;
  b->scopes = savedScope;

  /* Bind fungsi ke env via IRFunction slot — dipakai execCall dan
   * trampoline interpretNode (callLoader/callHandler async, callback).
   * Slot IR_VALUE_FUNCTION menandakan "fungsi dengan nama ini". */
  if (name) {
    const char *bindName = fnName ? fnName : name;
    IRValue *slot = irFunctionValue(nullType(), bindName);
    irEmit(b->block, irStore(slot, irFunctionValue(nullType(), bindName)));
    /* `pub a() {}` (design fn): binding publik — export surface. */
    if (a->function.isPub) irEmit(b->block, irMarkPub(irGlobal(nullType(), bindName)));
  }
}

/* ==================== Assign ==================== */

/* Destructuring (rupadocs/res/syntax/destructuring.md) di-lower ke IR murni untuk
 * pola tanpa `...rest`, `const`, dan `pub`: RHS dievaluasi sekali, tiap entry
 * dibaca dengan index (array) atau key (object) lalu disimpan seperti assignment
 * biasa. Item yang tidak ada jadi null (IR index/member get). Pola lain tetap
 * trampolin ke interpreter. */
static bool destructureLowerable(const struct AstDestructure *d) {
  if (d->isConst || d->isPub) return false;
  for (int i = 0; i < d->length; i++)
    if (d->entries[i].rest) return false;
  return true;
}

static void buildDestructure(IRBuilder *b, Node *node, const AstNode *a, int id) {
  (void)node;
  const struct AstDestructure *d = &a->asDestructure;
  if (!destructureLowerable(d)) {
    irEmit(b->block, irInterp(id, nullType()));
    return;
  }
  IRValue *src = buildNode(b, d->value);
  if (!src) return;
  for (int i = 0; i < d->length; i++) {
    const struct AstDestructureEntry *e = &d->entries[i];
    if (!e->name || !*e->name) continue;
    IRValue *item = irTemp(nullType());
    if (d->isObject)
      irEmit(b->block, irMemberGet(item, src, e->key ? e->key : e->name));
    else
      irEmit(b->block, irIndexGet(item, src, irNumber(e->index, nullType())));
    IRValue *slot = scopeFind(b, e->name);
    if (!slot) slot = newLocal(b, e->name);
    irEmit(b->block, irStoreAt(slot, item, false, id));
  }
}

void buildAssign(IRBuilder *b, Node *node, const AstNode *a, int id) {
  (void)node;
  const char *name = nodeName(b->astRef, a->assign.target);

  /* Write-through string slot (design/str_memory.txt): name = "rudi" /
   * name = dupl(...) pada handle string (new String()) — decision butuh env
   * & binding runtime, jadi trampoline seluruh NODE_ASSIGN. */
  {
    AstNode *targetAst = &b->astRef->ast[a->assign.target];
    const char *tname = targetAst->type == NODE_IDENTIFIER   ? targetAst->identifier.name
                        : targetAst->type == NODE_LITERAL_ID ? targetAst->string.value
                                                             : NULL;
    if (tname) {
      const char *declared = scopeTypeOf(b, tname);
      char probe[1];
      bool valueIsHandle = memoryNewTypeName(b->astRef, a->assign.value, probe, sizeof(probe));
      if (declared && !strcmp(declared, "string") && !valueIsHandle) {
        /* Write-through string slot: tulis value ke slot handle yang
         * sudah ada (op native IR_STRSLOT_SET — registry v3 memutuskan). */
        IRValue *slotPtr = scopeFind(b, tname);
        if (!slotPtr) slotPtr = newLocal(b, tname);
        IRValue *value = buildNode(b, a->assign.value);
        if (value) irEmit(b->block, irStrSlotSet(slotPtr, value));
        return;
      }
    }
  }

  IRValue *value = buildNode(b, a->assign.value);
  if (!name || !value) return;

  /* Const binding: flag di store (irStoreAt) — executor mengunci slot
   * setelah write pertama dan menolak store berikutnya (ConstError).
   * Bukan properti nilai, jadi tidak ada pseudo-type check "const". */

  /* Typed assign (x: T = v): semantic check sebelum store + catat type
   * deklarasi di scope map — kontrak reassignment selanjutnya. */
  if (a->assign.type >= 0) {
    const char *typeName = annotationTypeName(b, a->assign.type);
    if (typeName) {
      analyzerSetErrorLocation(b->astRef, a->assign.type);
      const char *checkName = irTypeCheckName(b, typeName);
      irEmit(b->block, irCheckAt(value, checkName, a->assign.value));
    }
  }

  IRValue *slot = scopeFind(b, name);
  if (!slot) slot = newLocal(b, name);

  /* Catat type SETELAH slot ada (scopeSetType butuh entry yang sudah
   * ter-bind), lalu reassignment polos (x = v) ke variable yang pernah
   * dideklarasikan divalidasi terhadap type itu (kontrak permanen). */
  if (a->assign.type >= 0) {
    const char *typeName = annotationTypeName(b, a->assign.type);
    if (typeName) scopeSetType(b, name, typeName);
  } else if (!a->assign.isConst) {
    /* new T() type-driven: catat type dari alokasi — kontrak permanen
     * untuk reassignment polos juga berlaku pada handle new/del. */
    char newType[256];
    const char *peakType = memoryNewTypeName(b->astRef, a->assign.value, newType, sizeof(newType))
                               ? newType
                               : NULL;
    if (!peakType && a->assign.value >= 0 && a->assign.value < b->astRef->length) {
      /* new ClassName(...) — catat tipe class untuk resolusi method. */
      AstNode *vn = &b->astRef->ast[a->assign.value];
      if (vn->type == NODE_CALL && vn->call.length >= 1) {
        const char *cn = nodeName(b->astRef, vn->call.callee);
        if (cn && !strcmp(cn, "new")) {
          const char *tn = nodeName(b->astRef, vn->call.args[0]);
          if (tn && classLookup(b, tn)) peakType = tn;
        }
      }
    }
    if (peakType) scopeSetType(b, name, peakType);
    else {
      const char *declared = scopeTypeOf(b, name);
      if (declared) irEmit(b->block, irCheckAt(value, irTypeCheckName(b, declared),
                                               a->assign.value));
    }
  }

  /* nodeId = statement assign (bukan node value) — lokasi ConstError
   * menunjuk baris assignment, bukan ekspresi sisi kanan. */
  irEmit(b->block, irStoreAt(slot, value, a->assign.isConst, id));
  /* `pub x = 10` (design namespace): binding publik — export surface. */
  if (a->assign.isPub && name) irEmit(b->block, irMarkPub(irGlobal(nullType(), name)));
}

void buildConditionalAssign(IRBuilder *b, Node *node, const AstNode *a) {
  (void)node;
  const char *name = nodeName(b->astRef, a->conditionalAssign.target);
  if (!name) return;

  IRValue *slot = scopeFind(b, name);
  if (!slot) slot = newLocal(b, name);

  IRBlock *evalBlock = newBlock(b, "cond.eval");
  IRBlock *endBlock = newBlock(b, "cond.end");

  /* Truthiness slot native: falsy (0/null/""/...) -> jalankan sisi kanan. */
  irEmit(b->block, irBranch(slot, endBlock, evalBlock));

  b->block = evalBlock;
  IRValue *value = buildNode(b, a->conditionalAssign.value);
  if (value) {
    /* Kontrak type permanen berlaku juga di x ?= v. */
    const char *declared = scopeTypeOf(b, name);
    if (declared) irEmit(b->block, irCheckAt(value, irTypeCheckName(b, declared),
                                             a->conditionalAssign.value));
    irEmit(b->block, irStore(slot, value));
  }
  irEmit(b->block, irJump(endBlock));

  b->block = endBlock;
}

/* ==================== Enum ==================== */

/* Member enum bentuk baru (grammar_enum.c): Annotation(Name, Type, Value)
 * atau Identifier/Literal-ID bare (auto-increment). */
static bool enumMemberInfo(Node *node, int id, const char **nameOut,
                           int *typeIdOut, int *valueIdOut) {
  if (!node || id < 0 || id >= node->length) return false;
  AstNode *m = &node->ast[id];
  *nameOut = NULL;
  *typeIdOut = -1;
  *valueIdOut = -1;
  if (m->type == NODE_ANNOTATION) {
    if (m->annotation.name < 0 || m->annotation.name >= node->length)
      return false;
    AstNode *n = &node->ast[m->annotation.name];
    if (n->type == NODE_IDENTIFIER)
      *nameOut = n->identifier.name;
    else if (n->type == NODE_LITERAL_ID)
      *nameOut = n->string.value;
    if (!*nameOut) return false;
    *typeIdOut = m->annotation.type;
    *valueIdOut = m->annotation.value;
    return true;
  }
  if (m->type == NODE_IDENTIFIER)
    *nameOut = m->identifier.name;
  else if (m->type == NODE_LITERAL_ID)
    *nameOut = m->string.value;
  return *nameOut != NULL;
}

/* Nilai member enum yang bisa diturunkan murni ke IR konstanta. Nilai
 * ekspresi kompleks tetap lewat trampoline interpreter. */
static bool enumLiteralValue(Node *node, int id) {
  if (id < 0 || id >= node->length) return false;
  NodeType t = node->ast[id].type;
  return t == NODE_NUMBER || t == NODE_DECIMAL || t == NODE_BOOLEAN ||
         t == NODE_STRING || t == NODE_NULLABLE;
}

static bool enumTypeIsColor(Node *node, int typeId) {
  if (typeId < 0) return false;
  char buffer[256];
  return formatAstTypeName(node, typeId, buffer, sizeof(buffer)) &&
         !strcmp(buffer, "color");
}

/* Lower enum konstan menjadi object IR + binding member, sejajar
 * interpretEnum. Return false bila ada bagian yang butuh runtime penuh
 * (tipe color / nilai non-literal) agar pemanggil memakai IR_INTERP. */
static bool buildEnumDecl(IRBuilder *b, Node *node, const AstNode *a) {
  int bodyId = a->asEnum.body;
  if (bodyId < 0 || bodyId >= node->length ||
      node->ast[bodyId].type != NODE_BLOCK)
    return false;
  AstNode *body = &node->ast[bodyId];

  for (int i = 0; i < body->block.length; i++) {
    const char *mname = NULL;
    int typeId = -1, valueId = -1;
    if (!enumMemberInfo(node, body->block.statements[i], &mname, &typeId,
                        &valueId))
      continue;
    if (enumTypeIsColor(node, typeId)) return false;
    if (valueId >= 0 && !enumLiteralValue(node, valueId)) return false;
  }

  const char *name = nodeName(node, a->asEnum.name);
  IRType *objType = irTypeCreate(IR_TYPE_OBJECT, "object", 0);
  IRValue *obj = irTemp(objType);
  irEmit(b->block, irAlloc(obj, objType, NULL, 0, 0));

  long long next = 0;
  for (int i = 0; i < body->block.length; i++) {
    const char *mname = NULL;
    int typeId = -1, valueId = -1;
    if (!enumMemberInfo(node, body->block.statements[i], &mname, &typeId,
                        &valueId))
      continue;
    IRValue *val = NULL;
    if (valueId >= 0) {
      val = buildNode(b, valueId);
      if (!val) val = irNull(nullType());
      if (val->kind == IR_VALUE_CONSTANT &&
          val->data.constant.kind == IR_CONST_NUMBER)
        next = val->data.constant.as.number + 1;
      else if (val->kind == IR_VALUE_CONSTANT)
        next = 0;
    } else {
      val = irNumber(next, numberType());
      next++;
    }
    IRValue *slot = scopeFind(b, mname);
    if (!slot) slot = newLocal(b, mname);
    irEmit(b->block, irStore(slot, val));
    irEmit(b->block, irMemberSet(obj, mname, val));
  }

  if (name) {
    IRValue *marker =
        irString(name, irTypeCreate(IR_TYPE_STRING, "string", 0));
    irEmit(b->block, irMemberSet(obj, "__enum", marker));
    IRValue *slot = scopeFind(b, name);
    if (!slot) slot = newLocal(b, name);
    irEmit(b->block, irStore(slot, obj));
  }
  return true;
}

void buildAnnotation(IRBuilder *b, Node *node, const AstNode *a) {
  (void)node;
  const char *name = nodeName(b->astRef, a->annotation.name);
  if (!name) return;

  IRValue *slot = scopeFind(b, name);
  if (!slot) slot = newLocal(b, name);
  if (a->annotation.value < 0) return;

  IRValue *value = buildNode(b, a->annotation.value);
  if (!value) return;

  /* c: T = v — semantic check sebelum store + catat type deklarasi. */
  const char *typeName = annotationTypeName(b, a->annotation.type);
  if (typeName) {
    analyzerSetErrorLocation(b->astRef, a->annotation.type);
    irEmit(b->block, irCheckAt(value, irTypeCheckName(b, typeName), a->annotation.value));
    scopeSetType(b, name, typeName);
  }

  irEmit(b->block, irStore(slot, value));
}

/* ==================== Print & return ==================== */

void buildPrint(IRBuilder *b, Node *node, const AstNode *a) {
  (void)node;
  /* Satu call dengan SEMUA args — print engine (print_format.c)
   * butuh daftar arg utuh untuk pola 2 (multi-arg), pola 3 (format
   * printf-style), dan pola 4 (stream target stdout/stderr). */
  int argc = a->print.length;
  IRValue **args = NULL;
  if (argc > 0) {
    args = gccalloc((size_t)argc, sizeof(IRValue *));
    if (!args) return;
    for (int i = 0; i < argc; i++)
      args[i] = buildNode(b, a->print.args[i]);
  }
  IRValue *callee = irFunctionValue(nullType(), "print");
  irEmit(b->block, irCall(irTemp(nullType()), callee, args, (size_t)argc));
}

void buildReturn(IRBuilder *b, Node *node, const AstNode *a) {
  (void)node;
  /* explicitReturn=false adalah expression statement (REPL semantic):
   * evaluasi untuk efek samping saja, JANGAN emit IR_RETURN — kalau
   * tidak, sisa program setelah statement ini jadi dead code. */
  if (!a->asReturn.explicitReturn) {
    if (a->asReturn.expression >= 0) buildNode(b, a->asReturn.expression);
    return;
  }
  IRValue *value =
      a->asReturn.expression >= 0 ? buildNode(b, a->asReturn.expression) : irNull(NULL);
  if (!value) value = irNull(NULL);
  /* Kontrak return-type (annotation non-void): validasi value terhadap
   * nama tipe saat eksekusi via IR_CHECK — analyzerCheckType menangani
   * scalar, struct terdaftar, dan "T[]" (nested), sejajar assignment
   * bertipe. Void ditangani sendiri oleh IR_RETURN (execute.c: nilai
   * non-null = TypeError). Return sintetis fall-through (buildFunctionDecl)
   * tidak lewat sini — sejajar interpreter yang tak mengecek fall-out. */
  if (b->function && b->function->return_type && b->function->return_type->name &&
      strcmp(b->function->return_type->name, "void") != 0 &&
      strcmp(b->function->return_type->name, "promise") != 0)
    irEmit(b->block, irCheckFunctionAt(value,
                                       irTypeCheckName(b, b->function->return_type->name),
                                       a->asReturn.expression, b->function->name));
  irEmit(b->block, irReturn(value));
}

/* Try/catch. Body dan handler jadi blok IR terpisah; error pertama di
 * body melompat ke blok catch (backend memeriksa status error setelah
 * instruksi yang bisa gagal). Variabel catch di-bind ke slot yang sudah
 * ada bila namanya sudah dipakai di scope luar (sejajar semSet
 * interpreter), kalau tidak slot lokal baru di scope handler. */
static void buildTry(IRBuilder *b, Node *node, const AstNode *a) {
  (void)node;
  IRBlock *catchBlock = newBlock(b, "try.catch");
  IRBlock *afterBlock = newBlock(b, "try.after");

  irEmit(b->block, irTryStart(catchBlock));
  if (a->asTry.body >= 0) buildBlock(b, a->asTry.body);
  irEmit(b->block, irTryEnd());
  irEmit(b->block, irJump(afterBlock));

  b->block = catchBlock;
  irEmit(b->block, irTryCatch(a->asTry.errorVar));
  scopePush(b);
  if (a->asTry.errorVar && !scopeFind(b, a->asTry.errorVar))
    newLocal(b, a->asTry.errorVar);
  if (a->asTry.handler >= 0) buildBlock(b, a->asTry.handler);
  scopePop(b);
  irEmit(b->block, irJump(afterBlock));
  b->block = afterBlock;
}

void buildBlock(IRBuilder *b, int id) {
  if (id < 0 || id >= b->astRef->length) return;
  AstNode *a = &b->astRef->ast[id];
  /* Branch `else if` memproduksi node IF langsung (bukan NODE_BLOCK) —
   * baca union block tanpa cek type = garbage length -> segfault. */
  if (a->type != NODE_BLOCK) {
    buildStatementValue(b, id);
    return;
  }
  for (int i = 0; i < a->block.length; i++)
    buildStatementValue(b, a->block.statements[i]);
}

/* ==================== Statement dispatcher ==================== */

IRValue *buildStatementValue(IRBuilder *b, int id) {
  if (id < 0 || !b->astRef || id >= b->astRef->length) return NULL;
  Node *node = b->astRef;
  AstNode *a = &node->ast[id];

  switch (a->type) {
  case NODE_ASSIGN:
    buildAssign(b, node, a, id);
    return NULL;
  case NODE_CONDITIONAL_ASSIGN:
    buildConditionalAssign(b, node, a);
    return NULL;
  case NODE_ANNOTATION:
    buildAnnotation(b, node, a);
    return NULL;
  case NODE_PRINT:
    buildPrint(b, node, a);
    return NULL;
  case NODE_RETURN:
    buildReturn(b, node, a);
    return NULL;
  case NODE_BLOCK:
    scopePush(b);
    buildBlock(b, id);
    scopePop(b);
    return NULL;
  case NODE_IF:
    buildIf(b, node, a);
    return NULL;
  case NODE_TRY:
    buildTry(b, node, a);
    return NULL;
  case NODE_DESTRUCTURE:
    buildDestructure(b, node, a, id);
    return NULL;
  case NODE_YIELD:
    /* yield menambah nilai ke array lokal generator; runtime penuh
     * (grow array + binding) lewat trampoline interpreter. */
    irEmit(b->block, irInterp(id, nullType()));
    return NULL;
  case NODE_LOOP:
    buildLoop(b, node, a);
    return NULL;
  case NODE_BREAK:
    buildBreak();
    return NULL;
  case NODE_CONTINUE:
    buildContinue();
    return NULL;
  case NODE_CASE:
    buildCase(b, a);
    return NULL;
  case NODE_FUNCTION_DECL:
    buildFunctionDecl(b, node, a);
    return NULL;
  case NODE_STRUCT_DECL:
    /* Metadata field sudah dipre-scan (termasuk registrasi layout ke
     * analyzer saat build IR); deklarasi runtime tidak menghasilkan
     * aksi — nilainya object literal biasa. */
    return NULL;
  case NODE_ENUM_DECL:
    /* Enum konstan (design/enum.txt) diturunkan ke object IR + binding
     * member; nilai non-literal atau tipe color tetap trampoline. */
    if (!buildEnumDecl(b, node, a))
      irEmit(b->block, irInterp(id, nullType()));
    return NULL;
  case NODE_CLASS_DECL:
    /* Class = presentation di atas struct (design/new_class.txt) —
     * di-lower ke object + method IRFunction (rewrite_class.c). */
    if (!buildClassDecl(b, node, a, id)) irEmit(b->block, irInterp(id, nullType()));
    return NULL;
  case NODE_MARKER:
    /* Marker `@event:target` mendaftarkan handler event lewat jalur
     * interpreter (function yang di-wrap tetap dideklarasikan). */
    irEmit(b->block, irInterp(id, nullType()));
    return NULL;
  case NODE_MOD:
    /* Import lokal di-inline saat compile; stdlib/namespace/policy di
     * luar subset fallback IR_INTERP (error jelas di backend WASM). */
    if (!buildModuleDecl(b, node, a, id)) irEmit(b->block, irInterp(id, nullType()));
    return NULL;
  case NODE_AWAIT:
    /* Plain await menjadi IR_AWAIT; bentuk beropsi tetap interpreter. */
    if (a->await.loader < 0 && a->await.timeout < 0) {
      buildNode(b, id);
      return NULL;
    }
    irEmit(b->block, irInterp(id, nullType()));
    return NULL;
  case NODE_ASYNC:
    /* Legacy async expr butuh runtime penuh (event loop). */
    irEmit(b->block, irInterp(id, nullType()));
    return NULL;
  case NODE_MEMBER_ASSIGN: {
    /* obj.field = v / obj["k"] = v / arr[i] = v */
    AstNode *target = &node->ast[a->memberAssign.target];
    IRValue *value = buildNode(b, a->memberAssign.value);
    if (!value) return NULL;

    if (target->type == NODE_MEMBER) {
      IRValue *obj = buildNode(b, target->member.object);
      const char *key = nodeName(node, target->member.member);
      if (obj && key) {
        irEmit(b->block, irMemberSet(obj, key, value));
        buildStoreBack(b, target->member.object, obj);
      }
      return NULL;
    }
    if (target->type == NODE_SUBSCRIPT) {
      IRValue *base = buildNode(b, target->subscript.posId);
      IRValue *idx = buildNode(b, target->subscript.index);
      irEmit(b->block, irIndexSet(base, idx, value));
      buildStoreBack(b, target->subscript.posId, base);
      return NULL;
    }
    return NULL;
  }
  default:
    /* Statement berbentuk expression (call, update, binary, dsb). */
    return buildNode(b, id);
  }
}
