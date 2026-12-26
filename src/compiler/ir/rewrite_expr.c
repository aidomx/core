#include <rupa.h>

#include "rewrite_internal.h"

/* ============================================================
 * rewrite_expr.c — ekspresi (AST -> IR)
 *
 * buildNode menurunkan ekspresi menjadi IRValue (konstanta, slot,
 * temp hasil instruksi). Literal di-cache per node id; identifier
 * merujuk slot dari scope map. Binary aritmetika/komparasi lewat
 * emitBinary (dengan const-fold); &&/|| dan ternary/pipe diturunkan
 * menjadi blok + branch (phi-less: store default sebelum branch).
 * ============================================================ */

/* Nama builtin host WASM (maps/host-abi.md). Di dalam modul yang
 * di-inline, nama ini tidak boleh ikut di-prefix menjadi slot lokal:
 * backend mengenalinya dari nama mentah untuk memilih helper host. */
static bool isHostBuiltinName(const char *name) {
  static const char *names[] = {
      "toString", "domQuery", "domCreate", "domText", "domSetText",
      "domSetAttr", "domAppend", "domOn", "logWrite", "storageGet",
      "storageSet", "nowMs", "random", "timerSet", "timerClear",
      "queueMicrotask", "domSetProp", "domInsertBefore", "domRemove",
      "domMove", "domOff", "domFocus", "domScrollIntoView",
      "domBatchBegin", "domBatchEnd", "netFetch", "netAbort", "navPush",
      "navReplace", "navCurrent", "domValue",
      /* Metode string/array yang diturunkan di lowerWasmMethodCall. */
      "strSlice", "strLower", "strUpper", "strTrim", "strContains",
      "strStartsWith", "strEndsWith", "arrPush", "arrPop",
      /* Builtin murni backend WASM (len/isNull/toNumber/type): jangan
       * di-prefix saat modul lokal di-inline. */
      "len", "isNull", "toNumber", "type",
  };
  if (!name) return false;
  for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
    if (!strcmp(names[i], name)) return true;
  return false;
}

/* Turunkan method call string/array ke builtin host murni untuk target
 * WASM. Backend WASM tidak bisa menjalankan IR_INTERP, jadi `s.slice(a,b)`,
 * `s.lower()`, `arr.push(x)`, `arr.pop()` dipetakan ke helper wasm (lihat
 * codegen/src/wasm: H_STR_*, H_ARR_*). Mengembalikan true bila panggilan
 * sudah diturunkan; nama/arity lain tetap jatuh ke jalur lama. */
static bool lowerWasmMethodCall(IRBuilder *b, Node *node, const AstNode *a,
                                AstNode *calleeNode, IRValue **out) {
  if (!rewriteWasmStdlibEnabled()) return false;
  const char *m = nodeName(node, calleeNode->member.member);
  if (!m) return false;
  size_t argc = a->call.length;

  if (!strcmp(m, "slice")) {
    if (argc < 1 || argc > 2) return false;
    IRValue *recv = buildNode(b, calleeNode->member.object);
    IRValue **args = gccalloc(3, sizeof(IRValue *));
    if (!args) return false;
    args[0] = recv;
    args[1] = buildNode(b, a->call.args[0]);
    args[2] = argc > 1 ? buildNode(b, a->call.args[1]) : irNull(nullType());
    IRValue *res = irTemp(nullType());
    irEmit(b->block,
           irCall(res, irFunctionValue(nullType(), "strSlice"), args, 3));
    *out = res;
    return true;
  }

  const char *helper = NULL;
  size_t want = 0;
  bool variadic = false;
  if (!strcmp(m, "lower")) {
    helper = "strLower";
  } else if (!strcmp(m, "upper")) {
    helper = "strUpper";
  } else if (!strcmp(m, "trim")) {
    helper = "strTrim";
  } else if (!strcmp(m, "contains")) {
    helper = "strContains";
    want = 1;
  } else if (!strcmp(m, "startsWith")) {
    helper = "strStartsWith";
    want = 1;
  } else if (!strcmp(m, "endsWith")) {
    helper = "strEndsWith";
    want = 1;
  } else if (!strcmp(m, "push")) {
    helper = "arrPush";
    variadic = true;
  } else if (!strcmp(m, "pop")) {
    helper = "arrPop";
  } else {
    return false;
  }
  if (!variadic && argc != want) return false;

  IRValue *recv = buildNode(b, calleeNode->member.object);
  if (variadic) {
    /* push(a, b, ...): satu helper per argumen, hasil dirantai. */
    if (argc == 0) {
      *out = recv;
      return true;
    }
    for (size_t i = 0; i < argc; i++) {
      IRValue **args = gccalloc(2, sizeof(IRValue *));
      if (!args) return false;
      args[0] = recv;
      args[1] = buildNode(b, a->call.args[i]);
      IRValue *res = irTemp(nullType());
      irEmit(b->block, irCall(res, irFunctionValue(nullType(), helper), args, 2));
      recv = res;
    }
    *out = recv;
    return true;
  }

  IRValue **args = gccalloc(want + 1, sizeof(IRValue *));
  if (!args) return false;
  args[0] = recv;
  for (size_t i = 0; i < want; i++) args[i + 1] = buildNode(b, a->call.args[i]);
  IRValue *res = irTemp(nullType());
  irEmit(b->block,
         irCall(res, irFunctionValue(nullType(), helper), args, want + 1));
  *out = res;
  return true;
}

/* Kumpulkan segmen rantai pipe nested-kiri (parseBinary) menjadi
 * urutan source (kiri->kanan). Return jumlah segmen; segs diisi id AST. */
int pipeSegments(Node *node, int id, int *segs, int cap) {
  int nseg = 0;
  int cur = id;
  while (cur >= 0 && cur < node->length && node->ast[cur].type == NODE_FALLBACK && nseg < cap - 1) {
    segs[nseg++] = node->ast[cur].fallback.fallback;
    cur = node->ast[cur].fallback.primary;
  }
  if (cur >= 0 && cur < node->length && nseg < cap) segs[nseg++] = cur;
  for (int lo = 0; lo < nseg / 2; lo++) {
    int tmp = segs[lo];
    segs[lo] = segs[nseg - 1 - lo];
    segs[nseg - 1 - lo] = tmp;
  }
  return nseg;
}

/* Lower arrow anonim ke IRFunction "__closure_<id>" (pendekatan B).
 * Body yang membaca variabel scope luar = capture: IRFunction dibuang dan
 * posisi tetap IR_INTERP. Nested closure dilarang (inClosure). */
static void tryLowerClosure(IRBuilder *b, Node *node, const AstNode *a, int id) {
  if (b->inClosure || a->function.name >= 0) return;
  char nm[32];
  snprintf(nm, sizeof(nm), "__closure_%d", id);
  for (IRFunction *f = b->module->first_function; f; f = f->next)
    if (f->name && strcmp(f->name, nm) == 0) return; /* sudah dilower */

  IRFunction *prevLast = b->module->last_function;
  ScopeMap *savedOuter = b->outerScopes;
  const char **savedCaps = b->closureCaptures;
  size_t savedCapCount = b->closureCaptureCount;
  size_t savedCapCap = b->closureCaptureCap;
  b->closureCaptures = NULL;
  b->closureCaptureCount = 0;
  b->closureCaptureCap = 0;
  b->outerScopes = b->scopes;
  b->closureCaptured = false;
  b->inClosure = true;

  buildFunctionDeclNamed(b, node, a, nm);

  b->inClosure = false;
  b->outerScopes = savedOuter;

  /* Simpan daftar capture pada IRFunction yang baru dibuat. Body closure
   * tetap diturunkan ke IR; backend WASM memakai environment untuk
   * capture lokal, variabel top-level tetap lewat sel global modul. */
  IRFunction *created = b->module->last_function;
  if (created && created != prevLast && b->closureCaptureCount > 0) {
    created->captures = gccalloc(b->closureCaptureCount, sizeof(char *));
    if (created->captures) {
      for (size_t i = 0; i < b->closureCaptureCount; i++)
        created->captures[i] = gcdup(b->closureCaptures[i]);
      created->capture_count = b->closureCaptureCount;
    }
  }
  for (size_t i = 0; i < b->closureCaptureCount; i++)
    gcfree((void *)b->closureCaptures[i]);
  gcfree(b->closureCaptures);
  b->closureCaptures = savedCaps;
  b->closureCaptureCount = savedCapCount;
  b->closureCaptureCap = savedCapCap;
  b->closureCaptured = false;
}

/* sizeof(TypeName) — nama tipe dari argumen AST (identifier/literal,
 * `T[]` sebagai NODE_SUBSCRIPT kosong, atau NODE_ARRAY_TYPE). */
static bool sizeofTypeArgName(Node *node, int argId, char *buffer, size_t capacity) {
  if (!node || argId < 0 || argId >= node->length || !buffer || capacity == 0) return false;
  AstNode *arg = &node->ast[argId];
  if (arg->type == NODE_SUBSCRIPT && arg->subscript.index < 0) {
    AstNode *base = &node->ast[arg->subscript.posId];
    const char *baseName = base->type == NODE_IDENTIFIER   ? base->identifier.name
                           : base->type == NODE_LITERAL_ID ? base->string.value
                                                           : NULL;
    if (!baseName) return false;
    int written = snprintf(buffer, capacity, "%s[]", baseName);
    return written > 0 && (size_t)written < capacity;
  }
  return formatAstTypeName(node, argId, buffer, capacity);
}

/* Lower sizeof(Type) menjadi konstanta jika ukuran tipe dikenal (scalar,
 * struct/class terdaftar, atau T[]). sizeof(handle) tetap fallback
 * IR_INTERP karena ukurannya baru diketahui saat runtime. */
static bool buildSizeofValue(IRBuilder *b, Node *node, const AstNode *a, IRValue **out) {
  if (!b || !node || !a || a->type != NODE_CALL || a->call.length != 1) return false;
  char typeName[256];
  if (!sizeofTypeArgName(node, a->call.args[0], typeName, sizeof(typeName))) return false;
  int size = 0;
  if (!rupaMemorySizeOf(typeName, &size)) return false;
  *out = irNumber(size, numberType());
  return true;
}

IRValue *buildNode(IRBuilder *b, int id) {
  if (id < 0 || !b->astRef || id >= b->astRef->length) return irNull(NULL);

  /* Cache operand per node id — identifier yang dipakai berulang
   * merujuk IRValue slot yang sama. */
  if (id < b->opLen && b->ops[id]) return b->ops[id];

  Node *node = b->astRef;
  AstNode *a = &node->ast[id];

  switch (a->type) {
  case NODE_NUMBER:
    /* number 64-bit: literal AST long long -> IR int64 (union sudah
     * int64_t, tidak ada perubahan tipe). */
    return cacheOp(b, id, irNumber(a->number.value, numberType()));
  case NODE_DECIMAL:
    return cacheOp(
        b, id,
        irDecimal(a->decimal.value, irTypeCreate(IR_TYPE_DECIMAL, "decimal", sizeof(double))));
  case NODE_BOOLEAN:
    return cacheOp(b, id, irBoolean(a->boolean.value, boolType()));
  case NODE_STRING:
    return cacheOp(b, id, irString(a->string.value, irTypeCreate(IR_TYPE_STRING, "string", 0)));
  case NODE_NULLABLE:
    return cacheOp(b, id, irNull(nullType()));

  case NODE_IDENTIFIER:
  case NODE_LITERAL_ID: {
    const char *name = a->type == NODE_IDENTIFIER ? a->identifier.name : a->string.value;
    IRValue *slot = scopeFind(b, name);
    if (!slot) slot = newLocal(b, name);
    /* Read-through string slot (design/str_memory.txt): bila slot
     * dideklarasikan 'string', variable membawa handle — baca slot
     * via op native IR_STRSLOT_GET (registry v3 memutuskan di runtime). */
    const char *declared = scopeTypeOf(b, name);
    if (declared && !strcmp(declared, "string")) {
      IRValue *res = irTemp(irTypeCreate(IR_TYPE_STRING, "string", 0));
      irEmit(b->block, irStrSlotGet(res, slot));
      return cacheOp(b, id, res);
    }
    return cacheOp(b, id, slot);
  }

  case NODE_BINARY: {
    const char *opStr = a->binary.op ? a->binary.op : "";

    /* Unary NOT direpresentasikan sebagai binary `!` dengan right < 0. */
    if (!strcmp(opStr, "!") && a->binary.right < 0) {
      IRValue *l = buildNode(b, a->binary.left);
      IRValue *res = irTemp(boolType());
      irEmit(b->block, irUnary(IR_NOT, res, l));
      return res;
    }

    /* && / || diturunkan menjadi branch + blok (short-circuit).
     * Konvensi phi-less: res di-store default dulu, lalu dijalankan
     * store kedua di jalur yang dipilih. Operand kanan HARUS dibangun
     * di rhsBlock, bukan sebelumnya, agar efek samping dan indeksnya
     * tidak dievaluasi saat kiri sudah menentukan hasil. */
    if (!strcmp(opStr, "&&") || !strcmp(opStr, "||")) {
      IRValue *l = buildNode(b, a->binary.left);
      IRBlock *rhsBlock = newBlock(b, "log.rhs");
      IRBlock *endBlock = newBlock(b, "log.end");
      IRValue *res = irTemp(boolType());
      bool isAnd = opStr[0] == '&';

      /* Short-circuit native: branch langsung pada truthiness kiri;
       * mesin mengevaluasi valueTruthy(machineGet(...)). */
      irEmit(b->block, irStore(res, irBoolean(isAnd ? 0 : 1, boolType())));
      if (isAnd)
        irEmit(b->block, irBranch(l, rhsBlock, endBlock));
      else
        irEmit(b->block, irBranch(l, endBlock, rhsBlock));

      b->block = rhsBlock;
      IRValue *r = buildNode(b, a->binary.right);
      IRValue *notR = irTemp(boolType());
      irEmit(b->block, irUnary(IR_NOT, notR, r));
      IRValue *rTruthy = irTemp(boolType());
      irEmit(b->block, irUnary(IR_NOT, rTruthy, notR));
      irEmit(b->block, irStore(res, rTruthy));
      irEmit(b->block, irJump(endBlock));

      b->block = endBlock;
      return res;
    }

    IRValue *l = buildNode(b, a->binary.left);
    IRValue *r = buildNode(b, a->binary.right);
    IROpcode op = opcodeFor(opStr);
    if (op == IR_NOP) return irNull(NULL);
    return emitBinary(b, op, l, r);
  }

  case NODE_ARRAY: {
    IRValue *arr = irTemp(irTypeCreate(IR_TYPE_ARRAY, "array", 0));
    IRValue *count = irNumber(a->array.length, numberType());
    irEmit(b->block, irAlloc(arr, irTypeCreate(IR_TYPE_ARRAY, "array", 0), count, 0, 0));

    for (int i = 0; i < a->array.length; i++) {
      IRValue *item = buildNode(b, a->array.elements[i]);
      IRValue *idx = irNumber(i, numberType());
      irEmit(b->block, irIndexSet(arr, idx, item));
    }
    return cacheOp(b, id, arr);
  }

  case NODE_OBJECT: {
    IRValue *obj = irTemp(irTypeCreate(IR_TYPE_OBJECT, "object", 0));
    irEmit(b->block, irAlloc(obj, irTypeCreate(IR_TYPE_OBJECT, "object", 0), NULL, 1, 0));

    for (int i = 0; i < a->object.length; i++) {
      const char *key = nodeName(b->astRef, a->object.entries[i].key);
      /* Shorthand {name}: key == value node id -> load variable bernama sama. */
      int entryValue = a->object.entries[i].value;
      IRValue *val;
      if (a->object.entries[i].key == entryValue) {
        val = scopeFind(b, key);
        if (!val) val = newLocal(b, key);
      } else {
        val = buildNode(b, entryValue);
      }
      if (key && val) irEmit(b->block, irMemberSet(obj, key, val));
    }
    return cacheOp(b, id, obj);
  }

  case NODE_MEMBER: {
    IRValue *obj = buildNode(b, a->member.object);
    const char *key = nodeName(b->astRef, a->member.member);
    IRValue *res = irTemp(nullType());
    irEmit(b->block, irMemberGet(res, obj, key ? key : ""));
    return res;
  }

  case NODE_SUBSCRIPT: {
    IRValue *arr = buildNode(b, a->subscript.posId);
    IRValue *idx = buildNode(b, a->subscript.index);
    IRValue *res = irTemp(nullType());
    irEmit(b->block, irIndexGet(res, arr, idx));
    return res;
  }

  case NODE_CALL: {
    AstNode *calleeNode = &node->ast[a->call.callee];
    /* sizeof(TypeName) — argumen nama tipe, bukan value: trampoline ke
     * interpretCall yang meng-intercept sizeof (pola method call). */
    const char *calleeName = (calleeNode->type == NODE_IDENTIFIER)   ? calleeNode->identifier.name
                             : (calleeNode->type == NODE_LITERAL_ID) ? calleeNode->string.value
                                                                     : NULL;
    bool isSizeof = calleeName && !strcmp(calleeName, "sizeof");
    /* sizeof(Type) dengan tipe dikenal = konstanta; sizeof(handle) atau
     * aritas lain tetap lewat jalur interpreter di bawah. */
    if (isSizeof) {
      IRValue *sv = NULL;
      if (buildSizeofValue(b, node, a, &sv)) return cacheOp(b, id, sv);
    }
    /* new/del — type-driven memory: arg pertama `new` nama tipe, tak
     * bisa dievaluasi sebagai ekspresi. Trampoline ke interpretCall. */
    bool isMemory = calleeName && (!strcmp(calleeName, "new") || !strcmp(calleeName, "del"));
    /* new Class/Struct dan method call class/struct di-lower ke IR
     * murni; di luar subset jatuh ke trampoline di bawah. */
    if (calleeName && !strcmp(calleeName, "new")) {
      IRValue *nv = NULL;
      if (buildNewValue(b, node, id, a, &nv)) return cacheOp(b, id, nv);
    }
    if (calleeNode->type == NODE_MEMBER) {
      /* Metode string/array: turunkan ke builtin host murni (WASM). */
      IRValue *msRes = NULL;
      if (lowerWasmMethodCall(b, node, a, calleeNode, &msRes))
        return cacheOp(b, id, msRes);
      /* Namespace modul WASM (`dom.text(...)`): panggil langsung fungsi
       * hasil inline modul, tanpa object perantara. */
      int objId = calleeNode->member.object;
      const char *key = nodeName(node, calleeNode->member.member);
      const char *objName = NULL;
      if (objId >= 0 && objId < node->length) {
        AstNode *oa = &node->ast[objId];
        if (oa->type == NODE_IDENTIFIER) objName = oa->identifier.name;
        else if (oa->type == NODE_LITERAL_ID) objName = oa->string.value;
      }
      const char *nsFunc = NULL;
      if (objName && key && moduleNamespaceLookup(b, objName, key, &nsFunc) && nsFunc) {
        IRValue **args = NULL;
        if (a->call.length > 0) {
          args = gccalloc((size_t)a->call.length, sizeof(IRValue *));
          if (!args) return irNull(NULL);
          for (int i = 0; i < a->call.length; i++)
            args[i] = buildNode(b, a->call.args[i]);
        }
        IRValue *res = irTemp(nullType());
        irEmit(b->block, irCall(res, irFunctionValue(nullType(), nsFunc), args,
                                (size_t)a->call.length));
        return cacheOp(b, id, res);
      }
      IRValue *mv = NULL;
      if (buildMemberCall(b, node, id, a, &mv)) return cacheOp(b, id, mv);
    }
    if (isSizeof || isMemory || calleeNode->type == NODE_MEMBER ||
        calleeNode->type == NODE_SUBSCRIPT) {
      /* Method call (arr.push(x), s.split(","), obj.fn()): dispatch
       * method + write-back ada di interpreter, jadi trampoline seluruh
       * call node (sejajar interpretCall). sizeof juga: argumennya
       * nama tipe, tidak bisa dievaluasi sebagai ekspresi. */
      IRInstruction *in = irInterp(id, nullType());
      IRValue *res = in->result;
      irEmit(b->block, in);
      return res;
    }
    IRValue *callee;
    if (calleeName && isHostBuiltinName(calleeName) && !scopeFind(b, calleeName))
      callee = irFunctionValue(nullType(), calleeName);
    else
      callee = buildNode(b, a->call.callee);
    IRValue **args = NULL;
    if (a->call.length > 0) {
      args = gccalloc((size_t)a->call.length, sizeof(IRValue *));
      if (!args) return irNull(NULL);
      for (int i = 0; i < a->call.length; i++)
        args[i] = buildNode(b, a->call.args[i]);
    }
    IRValue *res = irTemp(nullType());
    irEmit(b->block, irCall(res, callee, args, (size_t)a->call.length));
    return res;
  }

  case NODE_UPDATE: {
    const char *name = nodeName(b->astRef, a->update.target);
    IRValue *slot = scopeFind(b, name);
    if (!slot && name) slot = newLocal(b, name);
    if (!slot) return irNull(NULL);

    if (a->update.value >= 0) {
      /* Compound assignment: x += v, -=, *=, /=, %=. Operator dasar
       * diambil dari karakter pertama ("+=" -> "+"). */
      char baseOp[2] = {a->update.op ? a->update.op[0] : '\0', '\0'};
      IROpcode op = opcodeFor(baseOp);
      if (op == IR_NOP) return irNull(NULL);
      IRValue *rhs = buildNode(b, a->update.value);
      if (!rhs) return irNull(NULL);
      IRValue *next = irTemp(slot->type);
      irEmit(b->block, irBinary(op, next, slotValue(slot), rhs));
      irEmit(b->block, irStore(slot, next));
      return next;
    }

    IRValue *one = irNumber(1, numberType());
    IRValue *next = irTemp(slot->type);
    if (a->update.op && !strcmp(a->update.op, "++")) {
      irEmit(b->block, irBinary(IR_ADD, next, slotValue(slot), one));
    } else {
      IRValue *neg = irTemp(numberType());
      irEmit(b->block, irUnary(IR_NEG, neg, one));
      irEmit(b->block, irBinary(IR_ADD, next, slotValue(slot), neg));
    }
    irEmit(b->block, irStore(slot, next));
    return a->update.prefix ? next : slotValue(slot);
  }

  case NODE_STRING_INTERP: {
    /* Rangkaian concat IR_ADD bertipe string. */
    IRValue *acc = irString("", irTypeCreate(IR_TYPE_STRING, "string", 0));
    for (int i = 0; i < a->stringInterp.length; i++) {
      IRValue *part = buildNode(b, a->stringInterp.parts[i]);
      IRValue *res = irTemp(irTypeCreate(IR_TYPE_STRING, "string", 0));
      irEmit(b->block, irBinary(IR_ADD, res, acc, part));
      acc = res;
    }
    return acc;
  }

  case NODE_THEN: {
    /* Ternary Rupa: cond -> then | else — THEN di atas rantai
     * FALLBACK. Kondisi truthy -> evaluasi then (seluruh rantai),
     * bila tidak -> sisi else dievaluasi or-else per segmen
     * (bila result bukan rantai pipe: langsung nilai itu —
     * semantik THEN lama, hasil null saat cond falsy). */
    if (b->astRef->ast[a->then.result].type == NODE_FALLBACK) {
      int segs[64];
      int nseg = pipeSegments(b->astRef, a->then.result, segs, 64);
      IRValue *cond = buildNode(b, a->then.condition);
      IRBlock *thenBlock = newBlock(b, "then.take");
      IRBlock *elseBlock = newBlock(b, "then.else");
      IRBlock *endBlock = newBlock(b, "then.end");
      IRValue *res = irTemp(nullType());

      IRValue *truthy = irTemp(boolType());
      IRValue *notCond = irTemp(boolType());
      irEmit(b->block, irUnary(IR_NOT, notCond, cond));
      irEmit(b->block, irUnary(IR_NOT, truthy, notCond));
      irEmit(b->block, irStore(res, irNull(nullType())));
      irEmit(b->block, irBranch(truthy, thenBlock, elseBlock));

      b->block = thenBlock;
      IRValue *tv = buildNode(b, a->then.result);
      irEmit(b->block, irStore(res, tv ? tv : irNull(nullType())));
      irEmit(b->block, irJump(endBlock));

      b->block = elseBlock;
      irEmit(b->block, irStore(res, irNull(nullType())));
      for (int i = 1; i < nseg; i++) {
        IRValue *fbv = buildNode(b, segs[i]);
        IRBlock *okBlock = newBlock(b, "then.ok");
        IRBlock *nextBlock = newBlock(b, "then.next");
        IRValue *truthyFb = irTemp(boolType());
        IRValue *notFb = irTemp(boolType());
        irEmit(b->block, irUnary(IR_NOT, notFb, fbv));
        irEmit(b->block, irUnary(IR_NOT, truthyFb, notFb));
        irEmit(b->block, irStore(res, fbv ? fbv : irNull(nullType())));
        irEmit(b->block, irBranch(truthyFb, okBlock, nextBlock));
        b->block = okBlock;
        irEmit(b->block, irJump(endBlock));
        b->block = nextBlock;
      }
      irEmit(b->block, irJump(endBlock));

      b->block = endBlock;
      return res;
    }

    /* THEN polos: cond -> result : result hanya dievaluasi saat cond
     * truthy; selain itu hasilnya null (store default sebelum branch). */
    IRValue *cond = buildNode(b, a->then.condition);
    IRBlock *resBlock = newBlock(b, "then.res");
    IRBlock *endBlock = newBlock(b, "then.end");
    IRValue *res = irTemp(nullType());

    IRValue *truthy = irTemp(boolType());
    IRValue *notCond = irTemp(boolType());
    irEmit(b->block, irUnary(IR_NOT, notCond, cond));
    irEmit(b->block, irUnary(IR_NOT, truthy, notCond));
    irEmit(b->block, irStore(res, irNull(nullType())));
    irEmit(b->block, irBranch(truthy, resBlock, endBlock));

    b->block = resBlock;
    IRValue *val = buildNode(b, a->then.result);
    irEmit(b->block, irStore(res, val ? val : irNull(nullType())));
    irEmit(b->block, irJump(endBlock));

    b->block = endBlock;
    return res;
  }

  case NODE_FALLBACK: {
    /* Rantai pipe nested kiri (parseBinary). Rantai >= 3 segmen =
     * ternary pipa c1 | v1 | c2 | v2 | ... | else (lazy, pasangan
     * kondisi->nilai); 2 segmen = or-else biasa (primary | fallback). */
    int segs[64];
    int nseg = pipeSegments(b->astRef, id, segs, 64);

    if (nseg < 3) {
      /* primary | fallback : primary dievaluasi dulu; bila truthy
       * dipakai, bila tidak fallback dievaluasi. */
      IRValue *primary = buildNode(b, nseg > 0 ? segs[0] : -1);
      IRBlock *keepBlock = newBlock(b, "fb.keep");
      IRBlock *fbBlock = newBlock(b, "fb.alt");
      IRBlock *endBlock = newBlock(b, "fb.end");
      IRValue *res = irTemp(nullType());

      IRValue *notPrimary = irTemp(boolType());
      irEmit(b->block, irUnary(IR_NOT, notPrimary, primary));
      IRValue *truthy = irTemp(boolType());
      irEmit(b->block, irUnary(IR_NOT, truthy, notPrimary));
      irEmit(b->block, irStore(res, irNull(nullType())));
      irEmit(b->block, irBranch(truthy, keepBlock, fbBlock));

      b->block = fbBlock;
      IRValue *fb = buildNode(b, nseg > 1 ? segs[1] : -1);
      irEmit(b->block, irStore(res, fb ? fb : irNull(nullType())));
      irEmit(b->block, irJump(endBlock));

      b->block = keepBlock;
      irEmit(b->block, irStore(res, primary));
      irEmit(b->block, irJump(endBlock));

      b->block = endBlock;
      return res;
    }

    /* Cascade ternary: segmen THEN (cond -> val) — lengan berurutan,
     * nilai truthy pertama menang; segmen terakhir = else.
     * c1 -> v1 | c2 -> v2 | else. */
    if (b->astRef->ast[segs[0]].type == NODE_THEN) {
      IRValue *res = irTemp(nullType());
      IRBlock *endBlock = newBlock(b, "casc.end");
      irEmit(b->block, irStore(res, irNull(nullType())));
      for (int i = 0; i + 1 < nseg; i++) {
        IRValue *v = buildNode(b, segs[i]);
        IRBlock *okBlock = newBlock(b, "casc.ok");
        IRBlock *nextBlock = newBlock(b, "casc.next");
        IRValue *truthy = irTemp(boolType());
        IRValue *nv = irTemp(boolType());
        irEmit(b->block, irUnary(IR_NOT, nv, v));
        irEmit(b->block, irUnary(IR_NOT, truthy, nv));
        irEmit(b->block, irStore(res, v ? v : irNull(nullType())));
        irEmit(b->block, irBranch(truthy, okBlock, nextBlock));
        b->block = okBlock;
        irEmit(b->block, irJump(endBlock));
        b->block = nextBlock;
      }
      IRValue *lastv = buildNode(b, segs[nseg - 1]);
      irEmit(b->block, irStore(res, lastv ? lastv : irNull(nullType())));
      irEmit(b->block, irJump(endBlock));
      b->block = endBlock;
      return res;
    }

    /* Ternary pipa lazy: evaluasi kondisi k-> branch. Nilai hanya
     * dibangun di bloknya sendiri. Segmen ganjil terakhir = else. */
    IRValue *res = irTemp(nullType());
    IRBlock *endBlock = newBlock(b, "pipe.end");
    irEmit(b->block, irStore(res, irNull(nullType())));

    int i = 0;
    for (; i + 1 < nseg; i += 2) {
      IRValue *cond = buildNode(b, segs[i]);
      IRBlock *takeBlock = newBlock(b, "pipe.take");
      IRBlock *nextBlock = newBlock(b, "pipe.next");
      IRValue *truthy = irTemp(boolType());
      irEmit(b->block, irUnary(IR_NOT, truthy, cond));
      IRValue *take = irTemp(boolType());
      irEmit(b->block, irUnary(IR_NOT, take, truthy));
      irEmit(b->block, irBranch(take, takeBlock, nextBlock));

      b->block = takeBlock;
      IRValue *val = buildNode(b, segs[i + 1]);
      irEmit(b->block, irStore(res, val ? val : irNull(nullType())));
      irEmit(b->block, irJump(endBlock));

      b->block = nextBlock;
    }
    if (i < nseg) {
      IRValue *val = buildNode(b, segs[i]);
      irEmit(b->block, irStore(res, val ? val : irNull(nullType())));
    }
    irEmit(b->block, irJump(endBlock));
    b->block = endBlock;
    return res;
  }

  case NODE_AWAIT: {
    /* Plain await turun ke IR murni: buka handle {status,data,error}.
     * Bentuk beropsi (loader/timeout) tetap trampoline interpreter. */
    if (a->await.loader < 0 && a->await.timeout < 0) {
      IRValue *inner = buildNode(b, a->await.expression);
      IRValue *res = irTemp(nullType());
      irEmit(b->block, irAwait(res, inner ? inner : irNull(nullType())));
      return cacheOp(b, id, res);
    }
    IRInstruction *in = irInterp(id, nullType());
    IRValue *res = in->result;
    irEmit(b->block, in);
    return cacheOp(b, id, res);
  }

  case NODE_ASYNC: {
    /* Legacy `async expr -> {...}` butuh event loop/loader + timeout;
     * tetap trampoline interpreter. */
    IRInstruction *in = irInterp(id, nullType());
    IRValue *res = in->result;
    irEmit(b->block, in);
    return cacheOp(b, id, res);
  }

  case NODE_FUNCTION_DECL: {
    /* Anonymous function (arrow) di posisi ekspresi: closure dibuat
     * runtime oleh interpreter (menangkap env saat evaluasi) —
     * trampoline, sejajar jalur AST/backend C. Fungsi bernama tetap
     * ditangani buildStatementValue sebagai IRFunction module. */
    tryLowerClosure(b, node, a, id);
    IRInstruction *in = irInterp(id, nullType());
    IRValue *res = in->result;
    irEmit(b->block, in);
    return res;
  }

  default:
    return irNull(NULL);
  }
}
