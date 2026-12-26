#include <rupa.h>

/* Check if a name is private in any namespace object in the env chain */
static bool isPrivateName(RuntimeEnv *env, const char *name) {
  if (!env || !name) return false;
  for (RuntimeEnv *e = env; e; e = e->parent) {
    for (RuntimeBinding *b = e->bindings; b; b = b->next) {
      if (b->value.type != VALUE_OBJECT) continue;
      /* Check if this object has a _private entry */
      RuntimeValue priv_val;
      if (valueObjectGet(b->value, "_private", &priv_val) && priv_val.type == VALUE_OBJECT) {
        RuntimeValue found;
        if (valueObjectGet(priv_val, name, &found)) return true;
      }
    }
  }
  return false;
}

static const char *calleeName(Node *node, int id) {
  if (!node || id < 0 || id >= node->length) return NULL;
  AstNode *ast = &node->ast[id];
  if (ast->type == NODE_IDENTIFIER) return ast->identifier.name;
  if (ast->type == NODE_LITERAL_ID) return ast->string.value;
  /* math.add → return "add" (the member name) */
  if (ast->type == NODE_MEMBER) {
    int mid = ast->member.member;
    if (mid >= 0 && mid < node->length) {
      AstNode *m = &node->ast[mid];
      if (m->type == NODE_IDENTIFIER) return m->identifier.name;
      if (m->type == NODE_LITERAL_ID) return m->string.value;
    }
  }
  return NULL;
}

/*
 * sizeof(TypeName) — kasus khusus: argumennya nama tipe, bukan value
 * (identifier `number` tidak ada di env). Logika ukuran ada di
 * rupamemory.c (rupaMemorySizeOf), di sini hanya ekstrak nama tipe
 * dari AST argumen. Bila argumen bukan nama tipe (mis. sizeof(x)) —
 * untuk sekarang tetap lewat jalur ini: identifier yang bukan tipe
 * akan return null.
 */
static InterpreterResult sizeofCall(Node *node, AstNode *ast, RuntimeEnv *env, Error *error,
                                    bool *handled) {
  (void)error;
  *handled = false;
  if (!node || !ast || ast->type != NODE_CALL) return resultNormal(valueNull());

  AstNode *calleeAst = &node->ast[ast->call.callee];
  const char *name = NULL;
  if (calleeAst->type == NODE_IDENTIFIER)
    name = calleeAst->identifier.name;
  else if (calleeAst->type == NODE_LITERAL_ID)
    name = calleeAst->string.value;
  if (!name || strcmp(name, "sizeof") != 0) return resultNormal(valueNull());

  *handled = true;
  if (ast->call.length != 1) {
    /* tanpa argumen: tidak ada konteks error baris di sini — cukup null */
    return resultNormal(valueNull());
  }

  /* Tipe argumen: biasanya NODE_ARRAY_TYPE/identifier via
   * formatAstTypeName — tapi di konteks ekspresi `number[]` terparse
   * sebagai NODE_SUBSCRIPT kosong; format manual ke "T[]". */
  char type[256];
  AstNode *arg = &node->ast[ast->call.args[0]];
  bool formatted = false;
  if (arg->type == NODE_SUBSCRIPT && arg->subscript.index < 0) {
    AstNode *base = &node->ast[arg->subscript.posId];
    const char *baseName = base->type == NODE_IDENTIFIER   ? base->identifier.name
                           : base->type == NODE_LITERAL_ID ? base->string.value
                                                           : NULL;
    if (baseName) {
      snprintf(type, sizeof(type), "%s[]", baseName);
      formatted = true;
    }
  }
  if (!formatted && !formatAstTypeName(node, ast->call.args[0], type, sizeof(type)))
    return resultNormal(valueNull());

  int size = 0;
  if (!rupaMemorySizeOf(type, &size)) {
    /* Bukan nama tipe — mungkin handle: sizeof(p) pada VALUE_PTR
     * mengembalikan ukuran blok terdaftar (registry v2). Baca binding
     * MENTAH via semGet — evaluasi node memicu read-through slot
     * string Contract (hasil string, bukan ptr). */
    if (env) {
      const char *argName = arg->type == NODE_IDENTIFIER   ? arg->identifier.name
                            : arg->type == NODE_LITERAL_ID ? arg->string.value
                                                           : NULL;
      RuntimeValue raw = valueNull();
      if (argName && semGet(env, argName, &raw) && raw.type == VALUE_PTR && raw.as.ptr) {
        size_t bytes = gcsize(raw.as.ptr);
        return resultNormal(valueNumber((int)bytes));
      }
    }
    return resultNormal(valueNull());
  }
  return resultNormal(valueNumber(size));
}

/*
 * Method array yang didelegasikan ke modul `collections` native.
 * `arr.map(fn)` dan `collections.map(arr, fn)` memakai implementasi
 * yang sama: receiver ditempel sebagai argumen pertama.
 */
static bool isArrayCollectionMethod(const char *name) {
  static const char *const names[] = {"map",    "filter", "reduce", "find", "some",
                                      "every",  "sum",    "unique", "sort", "chunk"};
  if (!name) return false;
  for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
    if (!strcmp(name, names[i])) return true;
  }
  return false;
}

static bool arrayCollectionLookup(const char *name, RuntimeValue *out) {
  RuntimeValue module = valueNull();
  if (!stdlibGetModule("collections", &module) || module.type != VALUE_OBJECT) return false;
  return valueObjectGet(module, name, out) && out->type == VALUE_NATIVE_FUNCTION;
}

/*
 * Array builtin methods: push / pop (mutasi in-place) dan method
 * collections (map/filter/reduce/...).
 *
 * push/pop ditangani di sini (dengan akses ke env) karena setelah
 * gcrealloc memindahkan buffer items, array yang termutasi harus ditulis
 * kembali ke variabel pemiliknya. Method collections cukup mendelegasikan
 * ke fungsi native modul `collections` — satu sumber implementasi untuk
 * kedua bentuk pemanggilan.
 */
static InterpreterResult arrayBuiltinCall(Node *node, AstNode *ast, RuntimeEnv *env, Error *error,
                                          bool *handled) {
  *handled = false;
  if (!node || !ast || ast->type != NODE_CALL) return resultNormal(valueNull());

  AstNode *calleeAst = &node->ast[ast->call.callee];
  if (calleeAst->type != NODE_MEMBER) return resultNormal(valueNull());

  int mid = calleeAst->member.member;
  if (mid < 0 || mid >= node->length) return resultNormal(valueNull());
  AstNode *m = &node->ast[mid];
  const char *mname = NULL;
  if (m->type == NODE_IDENTIFIER)
    mname = m->identifier.name;
  else if (m->type == NODE_LITERAL_ID)
    mname = m->string.value;
  if (!mname) return resultNormal(valueNull());

  bool isPush = !strcmp(mname, "push");
  bool isPop = !strcmp(mname, "pop");
  bool isCollection = isArrayCollectionMethod(mname);
  if (!isPush && !isPop && !isCollection) return resultNormal(valueNull());

  *handled = true;

  InterpreterWriteBack baseWb;
  InterpreterResult base = interpretLValue(node, calleeAst->member.object, env, error, &baseWb);
  if (base.flow != FLOW_NORMAL) return base;

  if (base.value.type != VALUE_ARRAY) {
    /* Bukan array: biarkan dispatch member biasa supaya object yang
     * punya field bernama map/filter/... tetap bisa dipanggil. */
    if (isCollection) {
      *handled = false;
      return resultNormal(valueNull());
    }
    if (error)
      addError(error, (ErrorInfo){.code = "TypeError",
                                  .message = mname == NULL ? "array method expects an array"
                                             : isPush      ? "push() expects an array"
                                                           : "pop() expects an array",
                                  .line = 0,
                                  .row = 0,
                                  .type = ERR_TYPE_MISMATCH});
    return resultFlow(FLOW_ERROR, valueNull());
  }

  RuntimeValue arr = base.value;
  InterpreterResult ret = resultNormal(valueNull());

  if (isCollection) {
    RuntimeValue fn = valueNull();
    if (!arrayCollectionLookup(mname, &fn)) {
      if (error)
        addError(error, (ErrorInfo){.code = "InternalError",
                                    .message = "collections module is not available",
                                    .line = 0,
                                    .row = 0,
                                    .type = ERR_INTERNAL});
      return resultFlow(FLOW_ERROR, valueNull());
    }

    /* Receiver jadi argumen pertama; argumen pemanggil menyusul. */
    int argc = ast->call.length + 1;
    RuntimeValue *argv = gccalloc((size_t)argc, sizeof(RuntimeValue));
    if (!argv) {
      if (error)
        addError(error, (ErrorInfo){.code = "InternalError",
                                    .message = "failed to allocate argument list",
                                    .line = 0,
                                    .row = 0,
                                    .type = ERR_INTERNAL});
      return resultFlow(FLOW_ERROR, valueNull());
    }
    argv[0] = arr;
    for (int i = 0; i < ast->call.length; i++) {
      InterpreterResult arg = interpretNode(node, ast->call.args[i], env, error);
      if (arg.flow != FLOW_NORMAL) {
        gcfree(argv);
        return arg;
      }
      argv[i + 1] = arg.value;
    }
    InterpreterResult result = interpretCallValue(fn, argv, argc, env, error);
    gcfree(argv);
    return result;
  }

  if (isPush) {
    /* Append each argument (push() with no args is a no-op). */
    for (int i = 0; i < ast->call.length; i++) {
      InterpreterResult arg = interpretNode(node, ast->call.args[i], env, error);
      if (arg.flow != FLOW_NORMAL) return arg;
      int newLen = arr.as.array.length + 1;
      RuntimeValue *items = gcrealloc(arr.as.array.items, sizeof(RuntimeValue) * newLen);
      if (!items && newLen > 0) {
        if (error)
          addError(error, (ErrorInfo){.code = "InternalError",
                                      .message = "out of memory growing array",
                                      .line = 0,
                                      .row = 0,
                                      .type = ERR_INTERNAL});
        return resultFlow(FLOW_ERROR, valueNull());
      }
      items[newLen - 1] = arg.value;
      arr.as.array.items = items;
      arr.as.array.length = newLen;
    }
    ret = resultNormal(arr);
  } else {
    /* pop(): no arguments allowed; empty array yields null. */
    if (ast->call.length > 0) {
      if (error)
        addError(error, (ErrorInfo){.code = "TypeError",
                                    .message = "pop() expects no arguments",
                                    .line = 0,
                                    .row = 0,
                                    .type = ERR_TYPE_MISMATCH});
      return resultFlow(FLOW_ERROR, valueNull());
    }
    if (arr.as.array.length == 0)
      ret = resultNormal(valueNull());
    else {
      arr.as.array.length--;
      ret = resultNormal(arr.as.array.items[arr.as.array.length]);
    }
  }

  /* Write the mutated array back to its owner (variabel, field object, atau
   * elemen array) karena buffer/panjang array disalin by value. */
  interpretLValueStore(node, calleeAst->member.object, arr, &baseWb, env, error);

  return ret;
}

static RuntimeValue yieldedArray(RuntimeEnv *local) {
  RuntimeValue arr = valueNull();
  if (semGet(local, "__yield_values__", &arr) && arr.type == VALUE_ARRAY) return arr;
  return valueArray(NULL, 0);
}

InterpreterResult interpretCall(Node *node, AstNode *ast, RuntimeEnv *env, Error *error) {
  if (!node || !ast || ast->type != NODE_CALL) return resultNormal(valueNull());

  /* sizeof(TypeName) — nama tipe, bukan value: intercept sebelum evaluasi. */
  bool sizeHandled = false;
  InterpreterResult sizeResult = sizeofCall(node, ast, env, error, &sizeHandled);
  if (sizeHandled) return sizeResult;

  /* new T()/del(x) — type-driven memory (design/new_memory.txt):
   * arg pertama `new` nama tipe (tidak dievaluasi), del free variadic. */
  /* super dispatch (design/new_class.txt langkah 3): member call
   * `super.m(...)` di dalam method class. Binding HARUS terjadi sebelum
   * callee dievaluasi (interpretMember membaca binding "super").
   * this = instance anak (dari frame method yang membungkus),
   * super = prototype class induk dari env. */
  if (ast->call.callee >= 0 && ast->call.callee < node->length) {
    AstNode *ce = &node->ast[ast->call.callee];
    if (ce->type == NODE_MEMBER && ce->member.object >= 0 && ce->member.object < node->length) {
      AstNode *o = &node->ast[ce->member.object];
      if (o->type == NODE_IDENTIFIER && o->identifier.name &&
          !strcmp(o->identifier.name, "super")) {
        RuntimeValue thiz = valueNull();
        if (semGet(env, "this", &thiz) && thiz.type == VALUE_OBJECT) {
          RuntimeValue cls = valueNull();
          if (valueObjectGet(thiz, "_class", &cls) && cls.type == VALUE_STRING && cls.as.string) {
            const char *pn = analyzerClassParent(cls.as.string);
            RuntimeValue pinst = valueNull();
            if (pn && semGet(env, pn, &pinst) && pinst.type == VALUE_OBJECT)
              semSet(env, "super", pinst);
          }
        }
      }
    }
  }

  /* Instantiation class `new Counter(args)` — SEBELUM new memori:
   * nama class bukan tipe memori, hook ini yang mengambil alih. */
  bool instHandled = false;
  InterpreterResult instResult = instanceNewCall(node, ast, env, error, &instHandled);
  if (instHandled) return instResult;

  /* new Object(ref?, init?) (design/object.txt): SEBELUM memory hook. */
  bool objHandled = false;
  InterpreterResult objResult = objectNewCall(node, ast, env, error, &objHandled);
  if (objHandled) return objResult;

  /* Method instance Object (has/get/set/delete/update/json/text):
   * dispatch manual dengan arg raw — identifier posisi key bukan variabel
   * = nama field (design: `people.set(name, "anggi")`). */
  bool objCallHandled = false;
  InterpreterResult objCallResult = objectMemberCall(node, ast, env, error, &objCallHandled);
  if (objCallHandled) return objCallResult;

  bool newHandled = false;
  InterpreterResult newResult = memoryNewCall(node, ast, env, error, &newHandled);
  if (newHandled) return newResult;
  bool delHandled = false;
  InterpreterResult delResult = memoryDelCall(node, ast, env, error, &delHandled);
  if (delHandled) return delResult;

  /* Array builtin methods (push/pop) mutate in place — see arrayBuiltinCall. */
  bool handled = false;
  InterpreterResult builtin = arrayBuiltinCall(node, ast, env, error, &handled);
  if (handled) return builtin;

  AstNode *calleeAst = &node->ast[ast->call.callee];
  if (calleeAst->type == NODE_IDENTIFIER) {
    const char *name = calleeAst->identifier.name;
    RuntimeValue binding;
    if (name && !semGet(env, name, &binding) && !isPrivateName(env, name)) {
      if (error) {
        static char message[256];
        snprintf(message, sizeof(message),
                 "'%s' is not a function and cannot be called", name);
        addError(error, (ErrorInfo){.code = "TypeError",
                                    .message = message,
                                    .line = 0,
                                    .row = 0,
                                    .type = ERR_INVALID_CALL});
      }
      return resultFlow(FLOW_ERROR, valueNull());
    }
  }

  InterpreterResult callee = interpretNode(node, ast->call.callee, env, error);
  if (callee.flow != FLOW_NORMAL) return callee;

  /* Handle native function calls */
  if (callee.value.type == VALUE_NATIVE_FUNCTION && callee.value.as.nativeFunc) {
    struct RuntimeNativeFunction *nf = callee.value.as.nativeFunc;
    int explicitArgc = ast->call.length;
    int argc = explicitArgc + (nf->hasReceiver ? 1 : 0);
    RuntimeValue *argv = gccalloc((size_t)argc, sizeof(RuntimeValue));
    if (!argv && argc > 0) {
      if (error)
        addError(error, (ErrorInfo){.code = "InternalError",
                                    .message = "failed to allocate argument list",
                                    .line = 0,
                                    .row = 0,
                                    .type = ERR_INTERNAL});
      return resultFlow(FLOW_ERROR, valueNull());
    }
    int offset = 0;
    if (nf->hasReceiver) {
      argv[0] = nf->receiver ? *nf->receiver : valueNull();
      offset = 1;
    }
    for (int i = 0; i < explicitArgc; i++) {
      InterpreterResult arg = interpretNode(node, ast->call.args[i], env, error);
      if (arg.flow != FLOW_NORMAL) {
        gcfree(argv);
        return arg;
      }
      argv[i + offset] = arg.value;
    }
    InterpreterResult result = nf->func(argc, argv, env, error);
    /* Write-back receiver (mis. o.set({a:1}) pada object kosong):
     * receiver disalin by value ke argv[0]; mutasi field pertama via
     * anchor terjadi di salinan. Tulis kembali ke binding asal supaya
     * terlihat (o.x = 5 sudah begitu via interpretMemberAssign). */
    if (nf->hasReceiver && nf->bindingName && nf->bindingEnv && argv[0].type == VALUE_OBJECT)
      semSet((RuntimeEnv *)nf->bindingEnv, nf->bindingName, argv[0]);
    gcfree(argv);
    return result;
  }

  if (callee.value.type != VALUE_FUNCTION || !callee.value.as.function) {
    if (error) {
      const char *name = calleeName(node, ast->call.callee);
      static char message[256];
      if (name && isPrivateName(env, name)) {
        snprintf(message, sizeof(message), "'%s' is private and cannot be called from outside",
                 name);
        addError(error, (ErrorInfo){.code = "PrivateError",
                                    .message = message,
                                    .line = 0,
                                    .row = 0,
                                    .type = ERR_INVALID_CALL});
      } else if (name)
        snprintf(message, sizeof(message), "'%s' is not a function and cannot be called", name);
      else
        snprintf(message, sizeof(message),
                 "value of type '%s' is not a function and cannot be called",
                 valueTypeName(callee.value.type));
      if (!name || !isPrivateName(env, name))
        addError(error, (ErrorInfo){.code = "TypeError",
                                    .message = message,
                                    .line = 0,
                                    .row = 0,
                                    .type = ERR_INVALID_CALL});
    }
    return resultFlow(FLOW_ERROR, valueNull());
  }

  RuntimeFunction *function = callee.value.as.function;
  RuntimeEnv *local = semCreateEnv(function->closure);
  if (!local) {
    if (error)
      addError(error, (ErrorInfo){.code = "InternalError",
                                  .message = "failed to allocate call frame",
                                  .line = 0,
                                  .row = 0,
                                  .type = ERR_INTERNAL});
    return resultFlow(FLOW_ERROR, valueNull());
  }

  int count = ast->call.length < function->paramLength ? ast->call.length : function->paramLength;
  for (int i = 0; i < count; i++) {
    InterpreterResult arg = interpretNode(node, ast->call.args[i], env, error);
    if (arg.flow != FLOW_NORMAL) return arg;
    bool isConst = function->paramConst && function->paramConst[i];
    if (!bindTypedParam(local, function->node, function->params[i], arg.value, isConst,
                        error))
      return resultFlow(FLOW_ERROR, valueNull());
  }
  if (!bindMissingParams(local, function->node, function->params, function->paramLength,
                         count, function->paramConst, error))
    return resultFlow(FLOW_ERROR, valueNull());

  /* this binding (design/new_class.txt langkah 2): member call pada
   * instance object (`Monster.method(...)`) mengikat `this` = object
   * penerima di call frame, sehingga method mengakses instance via this. */
  if (ast->call.callee >= 0 && ast->call.callee < node->length) {
    AstNode *calleeAst = &node->ast[ast->call.callee];
    if (calleeAst->type == NODE_MEMBER) {
      InterpreterResult recv = interpretNode(node, calleeAst->member.object, env, error);
      if (recv.flow == FLOW_NORMAL && recv.value.type == VALUE_OBJECT)
        semSet(local, "this", recv.value);
    }
  }

  int bodyErrBefore = error ? error->size : 0;
  InterpreterResult result = interpretNode(function->node, function->body, local, error);
  int bodyErrAfter = error ? error->size : 0;
  if (result.flow == FLOW_RETURN) {
    /* Nama fungsi untuk pesan error kontrak return-type. */
    const char *fname = NULL;
    if (function->name >= 0 && function->name < function->node->length) {
      AstNode *nn = &function->node->ast[function->name];
      if (nn->type == NODE_IDENTIFIER) fname = nn->identifier.name;
      else if (nn->type == NODE_LITERAL_ID) fname = nn->string.value;
    }
    /* void function: hasil call tak boleh dipakai sebagai value —
     * `x = voidFn()` error; panggilan statement biasa aman.
     * `: promise` = fungsi async: hasil body dibungkus handle
     * `{status, data, error}` dan tidak lewat cek tipe `promise`. */
    bool isPromise = false;
    if (function->returnType >= 0 && function->returnType < node->length) {
      char typeName[256];
      if (formatAstTypeName(function->node, function->returnType, typeName, sizeof(typeName))) {
        if (!strcmp(typeName, "promise")) {
          isPromise = true;
        } else if (!strcmp(typeName, "void")) {
          if (result.value.type != VALUE_NULL) {
            /* void: hasil call tak boleh dipakai sebagai value —
             * `x = voidFn()` error; panggilan statement biasa aman. */
            if (error) {
              static char message[256];
              snprintf(message, sizeof(message), "function '%s' is void and cannot return a value",
                       fname ? fname : "?");
              addError(error, (ErrorInfo){.code = "TypeError",
                                          .message = message,
                                          .line = 0,
                                          .row = 0,
                                          .type = ERR_TYPE_MISMATCH});
            }
            return resultFlow(FLOW_ERROR, valueNull());
          }
        } else if (result.value.type != VALUE_NULL) {
          /* Kontrak return-type non-void: sejajar jalur IR (IR_CHECK di
           * buildReturn + closure path execCall) — pesan error presisi
           * via analyzerCheckReturnType. */
          if (!analyzerCheckReturnType(fname, typeName, result.value, error))
            return resultFlow(FLOW_ERROR, valueNull());
        }
      }
    }
    if (isPromise) {
      /* Error runtime selama body = status ERROR, bukan fatal. */
      if (bodyErrAfter > bodyErrBefore) {
        const char *msg = error->info[bodyErrBefore].message;
        error->size = bodyErrBefore;
        return resultNormal(valueAsyncHandle("ERROR", valueNull(),
                                             valueString(msg ? msg : "Request failed")));
      }
      return resultNormal(valueAsyncHandle("SUCCESS", result.value, valueNull()));
    }
    return resultNormal(result.value);
  }
  if (function->hasYield && result.flow == FLOW_NORMAL)
    return resultNormal(yieldedArray(local));
  /* Fall-through tanpa `return`: fungsi `: promise` tetap menghasilkan
   * handle SUCCESS (data null), sejajar jalur IR. */
  if (result.flow == FLOW_NORMAL && function->returnType >= 0 &&
      function->returnType < node->length) {
    char typeName[256];
    if (formatAstTypeName(function->node, function->returnType, typeName, sizeof(typeName)) &&
        !strcmp(typeName, "promise")) {
      if (bodyErrAfter > bodyErrBefore) {
        const char *msg = error->info[bodyErrBefore].message;
        error->size = bodyErrBefore;
        return resultNormal(valueAsyncHandle("ERROR", valueNull(),
                                             valueString(msg ? msg : "Request failed")));
      }
      return resultNormal(valueAsyncHandle("SUCCESS", result.value, valueNull()));
    }
  }
  return result;
}

/* Panggil function value langsung dari C (bukan dari node call AST).
 * Dipakai native module (collections) yang menerima callback Rupa:
 *   - VALUE_NATIVE_FUNCTION: diteruskan ke pointer native;
 *   - VALUE_FUNCTION: frame baru dari closure, parameter terikat, body
 *     dieksekusi, lalu FLOW_RETURN dinormalkan menjadi nilai biasa
 *     (sejajar interpretCall);
 *   - lainnya = TypeError. */
InterpreterResult interpretCallValue(RuntimeValue fn, RuntimeValue *args, int argc,
                                     RuntimeEnv *env, Error *error) {
  if (fn.type == VALUE_NATIVE_FUNCTION && fn.as.nativeFunc)
    return fn.as.nativeFunc->func(argc, args, env, error);

  if (fn.type == VALUE_FUNCTION && fn.as.function) {
    RuntimeFunction *function = fn.as.function;
    RuntimeEnv *local = semCreateEnv(function->closure);
    if (!local) {
      if (error)
        addError(error, (ErrorInfo){.code = "InternalError",
                                    .message = "failed to allocate callback frame",
                                    .line = 0,
                                    .row = 0,
                                    .type = ERR_INTERNAL});
      return resultFlow(FLOW_ERROR, valueNull());
    }

    int count = argc < function->paramLength ? argc : function->paramLength;
    for (int i = 0; i < count; i++) {
      bool isConst = function->paramConst && function->paramConst[i];
      if (!bindTypedParam(local, function->node, function->params[i], args[i], isConst,
                          error))
        return resultFlow(FLOW_ERROR, valueNull());
    }
    if (!bindMissingParams(local, function->node, function->params, function->paramLength,
                           count, function->paramConst, error))
      return resultFlow(FLOW_ERROR, valueNull());

    int errBefore = error ? error->size : 0;
    InterpreterResult result =
        interpretNode(function->node, function->body, local, error);
    int errAfter = error ? error->size : 0;
    RuntimeValue out = result.flow == FLOW_RETURN ? result.value : valueNull();
    if (result.flow != FLOW_RETURN && result.flow == FLOW_ERROR) return result;
    if (function->hasYield && result.flow == FLOW_NORMAL) out = yieldedArray(local);
    /* `: promise` — bungkus hasil (termasuk fall-through) jadi handle. */
    if (function->returnType >= 0 && function->returnType < function->node->length) {
      char typeName[256];
      if (formatAstTypeName(function->node, function->returnType, typeName, sizeof(typeName)) &&
          !strcmp(typeName, "promise")) {
        if (errAfter > errBefore) {
          const char *msg = error->info[errBefore].message;
          error->size = errBefore;
          return resultNormal(valueAsyncHandle("ERROR", valueNull(),
                                               valueString(msg ? msg : "Request failed")));
        }
        return resultNormal(valueAsyncHandle("SUCCESS", out, valueNull()));
      }
    }
    return resultNormal(out);
  }

  if (error) {
    static char message[256];
    snprintf(message, sizeof(message),
             "value of type '%s' is not a function and cannot be called",
             valueTypeName(fn.type));
    addError(error, (ErrorInfo){.code = "TypeError",
                                .message = message,
                                .line = 0,
                                .row = 0,
                                .type = ERR_INVALID_CALL});
  }
  return resultFlow(FLOW_ERROR, valueNull());
}
