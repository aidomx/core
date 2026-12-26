#include <rupa.h>

/* this.get("key") — akses field generic pada object penerima (argv[0]). */
static InterpreterResult stdObjectGet(int argc, RuntimeValue *argv, RuntimeEnv *env,
                                      Error *error) {
  (void)env;
  (void)error;
  if (argc < 2 || argv[0].type != VALUE_OBJECT ||
      argv[1].type != VALUE_STRING || !argv[1].as.string)
    return resultNormal(valueNull());
  RuntimeValue out = valueNull();
  valueObjectGet(argv[0], argv[1].as.string, &out);
  return resultNormal(out);
}

/* Hapus anchor implisit (key "") dari hasil — dipakai valueObjectSet
 * consumer yang tidak boleh melihat metadata list. */

/* this.set({k: v, ...}) — tulis field ke object penerima (argv[0]).
 * Object literal argumen menentukan field yang ditulis; set(null) pada
 * field = kosongkan. Return: object penerima (chainable). */
static InterpreterResult stdObjectSet(int argc, RuntimeValue *argv, RuntimeEnv *env,
                                      Error *error) {
  (void)env;
  (void)error;
  if (argc < 2 || argv[0].type != VALUE_OBJECT || argv[1].type != VALUE_OBJECT)
    return resultNormal(argv[0]);
  for (struct RuntimeObjectEntry *e = argv[1].as.object.entries; e; e = e->next) {
    if (!e->key || !*e->key) continue; /* skip anchor implisit */
    valueObjectSet(&argv[0], e->key, e->value);
  }
  return resultNormal(argv[0]);
}

static const char *memberName(Node *node, int id) {
  if (!node || id < 0 || id >= node->length) return NULL;
  AstNode *ast = &node->ast[id];
  if (ast->type == NODE_IDENTIFIER) return ast->identifier.name;
  if (ast->type == NODE_LITERAL_ID) return ast->string.value;
  return NULL;
}

InterpreterResult interpretMemberEx(Node *node, AstNode *ast, RuntimeEnv *env, Error *error,
                                    RuntimeValue *baseOut, const char **keyOut) {
  if (!node || !ast || ast->type != NODE_MEMBER) return resultNormal(valueNull());

  /* super dispatch (design/new_class.txt langkah 3): `super.method(...)`
   * atau `super.field` di dalam method class — receiver `super` di-bind
   * interpretCall sebagai prototype class induk. Kalau binding itu tak
   * ada (bukan member call / tanpa extends), fallback: this → instance
   * dengan lookup method yang DILEWATI override anak (method anak
   * ditandai override — lihat interpretCall). */
  if (ast->member.object >= 0 && ast->member.object < node->length) {
    AstNode *o = &node->ast[ast->member.object];
    if (o->type == NODE_IDENTIFIER && o->identifier.name &&
        !strcmp(o->identifier.name, "super")) {
      RuntimeValue sp = valueNull();
      if (semGet(env, "super", &sp) && sp.type == VALUE_OBJECT) {
        const char *key = memberName(node, ast->member.member);
        if (baseOut) *baseOut = sp;
        if (keyOut) *keyOut = key;
        RuntimeValue val = valueNull();
        if (key && valueObjectGet(sp, key, &val))
          return resultNormal(val);
        return resultNormal(valueNull());
      }
      /* Tidak ada binding super (mis. dipakai di luar method) —
       * error yang jelas. */
      if (error)
        addError(error, (ErrorInfo){.code = "ReferenceError",
                                    .message = "super requires a class that extends",
                                    .line = 0, .row = 0,
                                    .type = ERR_UNDEFINED_VAR});
      return resultFlow(FLOW_ERROR, valueNull());
    }
  }

  InterpreterResult obj = interpretNode(node, ast->member.object, env, error);
  if (obj.flow != FLOW_NORMAL) return obj;
  if (baseOut) *baseOut = obj.value;

  const char *key = memberName(node, ast->member.member);
  if (keyOut) *keyOut = key;

  /* Struct handle ptr (C3): field access via layout offset. */
  if (obj.value.type == VALUE_PTR && obj.value.as.ptr && key) {
    RuntimeValue fieldOut = valueNull();
    bool fatal = false;
    if (memoryMemberGet(obj.value.as.ptr, key, &fieldOut, error, &fatal))
      return resultNormal(fieldOut);
    if (fatal) return resultFlow(FLOW_ERROR, valueNull());
    /* bukan struct handle — jalur lama lanjut */
  }

  /* Array .length property */
  if (obj.value.type == VALUE_ARRAY && key && !strcmp(key, "length"))
    return resultNormal(valueNumber(obj.value.as.array.length));

  /* String .length property and bound methods */
  if (obj.value.type == VALUE_STRING && key) {
    if (!strcmp(key, "length"))
      return resultNormal(valueNumber(obj.value.as.string ? (int)strlen(obj.value.as.string) : 0));

    NativeFn fn = NULL;
    int paramCount = 0;
    if (!strcmp(key, "upper")) {
      fn = stdStringUpper;
      paramCount = 0;
    } else if (!strcmp(key, "lower")) {
      fn = stdStringLower;
      paramCount = 0;
    } else if (!strcmp(key, "trim")) {
      fn = stdStringTrim;
      paramCount = 0;
    } else if (!strcmp(key, "contains")) {
      fn = stdStringContains;
      paramCount = 1;
    } else if (!strcmp(key, "startsWith")) {
      fn = stdStringStartsWith;
      paramCount = 1;
    } else if (!strcmp(key, "endsWith")) {
      fn = stdStringEndsWith;
      paramCount = 1;
    } else if (!strcmp(key, "replace")) {
      fn = stdStringReplace;
      paramCount = 2;
    } else if (!strcmp(key, "split")) {
      fn = stdStringSplit;
      paramCount = 1;
    } else if (!strcmp(key, "indexOf")) {
      fn = stdStringIndexOf;
      paramCount = 2; /* (sub, from?) */
    } else if (!strcmp(key, "slice")) {
      fn = stdStringSlice;
      paramCount = 2;
    } else if (!strcmp(key, "repeat")) {
      fn = stdStringRepeat;
      paramCount = 1;
    } else if (!strcmp(key, "reverse")) {
      fn = stdStringReverse;
      paramCount = 0;
    }
    if (fn) {
      RuntimeValue method = valueNativeFunction(key, fn, paramCount);
      method.as.nativeFunc->hasReceiver = true;
      method.as.nativeFunc->receiver = gcmall(sizeof(RuntimeValue));
      if (method.as.nativeFunc->receiver) *method.as.nativeFunc->receiver = obj.value;
      return resultNormal(method);
    }
  }

  if (obj.value.type == VALUE_OBJECT) {
    RuntimeValue val;
    if (valueObjectGet(obj.value, key, &val)) {
      /* Member private (metadata `_private`, design namespace/fn): nilai
       * null di surface + nama tercatat di _private → akses luar =
       * PrivateError, bukan null senyap. */
      if (val.type == VALUE_NULL && key) {
        RuntimeValue priv;
        if (valueObjectGet(obj.value, "_private", &priv) && priv.type == VALUE_OBJECT) {
          RuntimeValue found;
          if (valueObjectGet(priv, key, &found)) {
            static char msgPriv[192];
            snprintf(msgPriv, sizeof(msgPriv),
                     "'%s' is private and cannot be accessed from outside", key);
            if (error)
              addError(error, (ErrorInfo){.code = "PrivateError",
                                          .message = gcdup(msgPriv),
                                          .line = ast->line,
                                          .row = ast->row,
                                          .type = ERR_UNDEFINED_VAR});
            return resultFlow(FLOW_ERROR, valueNull());
          }
        }
      }
      return resultNormal(val);
    }
    /* this.get("key") / this.set({...}) — accessor generic pada this
     * (design/new_class.txt contoh). get: argumen nama field; set:
     * object literal field yang ditulis. Instance new Object()
     * (design/object.txt) menambah has/get/set/delete/update/json/text
     * via objectMemberFn — pola yang sama: method ter-bind receiver. */
    NativeFn objFn = objectIsInstance(obj.value) ? objectMemberFn(key) : NULL;
    /* Handle file: f.read / f.read() — method terikat receiver. */
    if (!objFn && fsIsFileHandle(obj.value)) objFn = fsFileMethodFn(key);
    if (objFn) {
      RuntimeValue method = valueNativeFunction(key, objFn, 1);
      method.as.nativeFunc->hasReceiver = true;
      method.as.nativeFunc->receiver = gcmall(sizeof(RuntimeValue));
      if (method.as.nativeFunc->receiver) *method.as.nativeFunc->receiver = obj.value;
      if (ast->member.object >= 0 && ast->member.object < node->length) {
        AstNode *bo = &node->ast[ast->member.object];
        const char *bn = bo->type == NODE_IDENTIFIER     ? bo->identifier.name
                         : bo->type == NODE_LITERAL_ID ? bo->string.value
                                                       : NULL;
        if (bn) {
          RuntimeValue probe = valueNull();
          if (strcmp(bn, "this") == 0 || semGet(env, bn, &probe)) {
            method.as.nativeFunc->bindingName = gcstrdup(bn);
            method.as.nativeFunc->bindingEnv = env;
          }
        }
      }
      return resultNormal(method);
    }
    if (key && (!strcmp(key, "get") || !strcmp(key, "set"))) {
      RuntimeValue method = valueNativeFunction(
          key, !strcmp(key, "get") ? stdObjectGet : stdObjectSet, 1);
      method.as.nativeFunc->hasReceiver = true;
      method.as.nativeFunc->receiver = gcmall(sizeof(RuntimeValue));
      if (method.as.nativeFunc->receiver) {
        *method.as.nativeFunc->receiver = obj.value;
        /* Write-back: receiver object disalin by value — set() menambah
         * field via anchor di salinan. Simpan nama binding receiver bila
         * ada (o.set / this.set) supaya native bisa semSet kembali.
         * this binding: this di frame method sudah menunjuk instance
         * yang sama (tail shared), jadi cukup untuk nama top-level. */
        if (ast->member.object >= 0 && ast->member.object < node->length) {
          AstNode *bo = &node->ast[ast->member.object];
          const char *bn = bo->type == NODE_IDENTIFIER     ? bo->identifier.name
                           : bo->type == NODE_LITERAL_ID ? bo->string.value
                                                         : NULL;
          if (bn) {
            RuntimeValue probe = valueNull();
            if (strcmp(bn, "this") == 0 || semGet(env, bn, &probe)) {
              method.as.nativeFunc->bindingName = gcstrdup(bn);
              method.as.nativeFunc->bindingEnv = env;
            }
          }
        }
      }
      return resultNormal(method);
    }
    /* Enum object (marker "__enum" dari interpretEnum): member tak
     * dikenal = error eksplisit, bukan null senyap. Biasanya typo
     * casing (Color.Green vs Color.GREEN). */
    RuntimeValue marker = valueNull();
    if (valueObjectGet(obj.value, "__enum", &marker) &&
        marker.type == VALUE_STRING) {
      static char message[192];
      snprintf(message, sizeof(message), "'%s' is not a member of enum '%s'",
               key ? key : "?", marker.as.string ? marker.as.string : "?");
      if (error)
        addError(error, (ErrorInfo){.code = "EnumError",
                                    .message = gcdup(message),
                                    .line = 0,
                                    .row = 0,
                                    .type = ERR_UNDEFINED_VAR});
      return resultFlow(FLOW_ERROR, valueNull());
    }
    /* Object biasa: member tidak dikenal tetap null (backward compat). */
    return resultNormal(valueNull());
  }

  if (obj.value.type == VALUE_NULL) return resultNormal(valueNull());

  static char message[256];
  snprintf(message, sizeof(message), "cannot access property '%s' on value of type '%s'",
           key ? key : "?", valueTypeName(obj.value.type));
  if (error)
    addError(error, (ErrorInfo){.code = "TypeError",
                                .message = gcdup(message),
                                .line = 0,
                                .row = 0,
                                .type = ERR_TYPE_MISMATCH});
  return resultFlow(FLOW_ERROR, valueNull());
}

InterpreterResult interpretMember(Node *node, AstNode *ast, RuntimeEnv *env, Error *error) {
  return interpretMemberEx(node, ast, env, error, NULL, NULL);
}

InterpreterResult interpretLValue(Node *node, int id, RuntimeEnv *env, Error *error,
                                  InterpreterWriteBack *wb) {
  if (wb) {
    wb->parent = valueNull();
    wb->index = valueNull();
    wb->key = NULL;
  }
  if (!node || id < 0 || id >= node->length) return resultNormal(valueNull());
  AstNode *a = &node->ast[id];
  if (a->type == NODE_MEMBER)
    return interpretMemberEx(node, a, env, error, wb ? &wb->parent : NULL,
                             wb ? &wb->key : NULL);
  if (a->type == NODE_SUBSCRIPT)
    return interpretSubscriptEx(node, a, env, error, wb ? &wb->parent : NULL,
                                wb ? &wb->index : NULL);
  return interpretNode(node, id, env, error);
}

void interpretLValueStore(Node *node, int id, RuntimeValue value,
                          const InterpreterWriteBack *wb, RuntimeEnv *env, Error *error) {
  if (!node || id < 0 || id >= node->length) return;
  AstNode *a = &node->ast[id];
  if (a->type == NODE_IDENTIFIER || a->type == NODE_LITERAL_ID) {
    const char *name = a->type == NODE_IDENTIFIER ? a->identifier.name : a->string.value;
    if (name) {
      /* Write-back ke binding yang benar-benar dibaca lvalue. Di dalam
       * function, semGet menemukan binding parent; semSet env lokal akan
       * membuat shadow sehingga mutasi array/object tidak terlihat di
       * pemiliknya. Rebind biasa tetap lokal lewat semSet di statement. */
      RuntimeBinding *b = semFind(env, name);
      if (b)
        b->value = value;
      else
        semSet(env, name, value);
    }
    return;
  }
  if (!wb) return;
  if (a->type == NODE_MEMBER) {
    if (!wb->key) return;
    if (wb->parent.type == VALUE_OBJECT) {
      RuntimeValue parent = wb->parent;
      valueObjectSet(&parent, wb->key, value);
    } else if (wb->parent.type == VALUE_PTR && wb->parent.as.ptr) {
      bool fatal = false;
      memoryMemberSet(wb->parent.as.ptr, wb->key, value, error, &fatal);
    }
    return;
  }
  if (a->type == NODE_SUBSCRIPT) {
    if (wb->parent.type == VALUE_OBJECT && wb->index.type == VALUE_STRING &&
        wb->index.as.string) {
      RuntimeValue parent = wb->parent;
      valueObjectSet(&parent, wb->index.as.string, value);
    } else if (wb->parent.type == VALUE_ARRAY && wb->index.type == VALUE_NUMBER) {
      int i = (int)wb->index.as.number;
      if (i >= 0 && i < wb->parent.as.array.length)
        wb->parent.as.array.items[i] = value;
    } else if (wb->parent.type == VALUE_PTR) {
      bool fatal = false;
      memoryPtrSet(wb->parent, wb->index, value, error, &fatal);
    }
  }
}

/*
 * Member assignment: obj.field = value or arr[i] = value.
 *
 * The target AST node is either NODE_MEMBER or NODE_SUBSCRIPT.
 * For objects: update the entry in-place via valueObjectSet.
 * For arrays:  replace the element at the given index.
 */
InterpreterResult interpretMemberAssign(Node *node, AstNode *ast, RuntimeEnv *env, Error *error) {
  if (!node || !ast || ast->type != NODE_MEMBER_ASSIGN) return resultNormal(valueNull());

  AstNode *target = &node->ast[ast->memberAssign.target];

  /* Evaluate the value to assign. */
  InterpreterResult val = interpretNode(node, ast->memberAssign.value, env, error);
  if (val.flow != FLOW_NORMAL) return val;

  /* --- Object member assignment: obj.field = value --- */
  if (target->type == NODE_MEMBER) {
    /* Resolve the base object (not the leaf member). */
    InterpreterWriteBack baseWb;
    InterpreterResult base = interpretLValue(node, target->member.object, env, error, &baseWb);
    if (base.flow != FLOW_NORMAL) return base;

    const char *key = memberName(node, target->member.member);

    /* Struct handle ptr (C3): field write via layout offset. */
    if (base.value.type == VALUE_PTR && base.value.as.ptr && key) {
      bool fatal = false;
      if (memoryMemberSet(base.value.as.ptr, key, val.value, error, &fatal)) {
        return resultNormal(val.value);
      }
      if (fatal) return resultFlow(FLOW_ERROR, valueNull());
      /* bukan struct handle — jalur lama lanjut */
    }

    if (base.value.type == VALUE_OBJECT) {
      /* Instance new Object() (design/object.txt): strict layout check
       * + two-way sync ke ref via objectMemberWrite. */
      if (objectIsInstance(base.value) && key) {
        if (!objectMemberWrite(base.value, key, val.value, env, error))
          return resultFlow(FLOW_ERROR, valueNull());
        interpretLValueStore(node, target->member.object, base.value, &baseWb, env, error);
        return resultNormal(val.value);
      }
      /* Enum object bersifat konstanta — tulis field ditolak. */
      RuntimeValue marker = valueNull();
      if (valueObjectGet(base.value, "__enum", &marker) &&
          marker.type == VALUE_STRING) {
        static char message[192];
        snprintf(message, sizeof(message),
                 "cannot assign member '%s' on enum '%s' — enum members are constants",
                 key ? key : "?", marker.as.string ? marker.as.string : "?");
        if (error)
          addError(error, (ErrorInfo){.code = "EnumError",
                                      .message = gcdup(message),
                                      .line = 0,
                                      .row = 0,
                                      .type = ERR_TYPE_MISMATCH});
        return resultFlow(FLOW_ERROR, valueNull());
      }
      if (!valueObjectSet(&base.value, key, val.value)) {
        if (error)
          addError(error, (ErrorInfo){.code = "InternalError",
                                      .message = "failed to set object property",
                                      .line = 0,
                                      .row = 0,
                                      .type = ERR_INTERNAL});
        return resultFlow(FLOW_ERROR, valueNull());
      }
      /* Write the mutated object back to its owner so the assignment
       * is visible to subsequent lookups. */
      interpretLValueStore(node, target->member.object, base.value, &baseWb, env, error);
      return resultNormal(val.value);
    }

    static char message[256];
    snprintf(message, sizeof(message), "cannot assign property '%s' on value of type '%s'",
             key ? key : "?", valueTypeName(base.value.type));
    if (error)
      addError(error, (ErrorInfo){.code = "TypeError",
                                  .message = gcdup(message),
                                  .line = 0,
                                  .row = 0,
                                  .type = ERR_TYPE_MISMATCH});
    return resultFlow(FLOW_ERROR, valueNull());
  }
  /* --- Object element assignment: obj["key"] = value --- */
  if (target->type == NODE_SUBSCRIPT) {
    InterpreterWriteBack baseWb;
    InterpreterResult base = interpretLValue(node, target->subscript.posId, env, error, &baseWb);
    if (base.flow != FLOW_NORMAL) return base;

    if (base.value.type == VALUE_OBJECT) {
      InterpreterResult keyRes = interpretNode(node, target->subscript.index, env, error);
      if (keyRes.flow != FLOW_NORMAL) return keyRes;
      if (keyRes.value.type != VALUE_STRING || !keyRes.value.as.string) {
        if (error)
          addError(error, (ErrorInfo){.code = "TypeError",
                                      .message = "object index must be a string",
                                      .line = 0,
                                      .row = 0,
                                      .type = ERR_TYPE_MISMATCH});
        return resultFlow(FLOW_ERROR, valueNull());
      }
      if (!valueObjectSet(&base.value, keyRes.value.as.string, val.value)) {
        if (error)
          addError(error, (ErrorInfo){.code = "InternalError",
                                      .message = "failed to set object property",
                                      .line = 0,
                                      .row = 0,
                                      .type = ERR_INTERNAL});
        return resultFlow(FLOW_ERROR, valueNull());
      }
      /* Write the mutated object back (mirrors obj.field = v). */
      interpretLValueStore(node, target->subscript.posId, base.value, &baseWb, env, error);
      return resultNormal(val.value);
    }
  }

  /* --- Array element assignment: arr[i] = value --- */
  if (target->type == NODE_SUBSCRIPT) {
    InterpreterWriteBack baseWb;
    InterpreterResult base = interpretLValue(node, target->subscript.posId, env, error, &baseWb);
    if (base.flow != FLOW_NORMAL) return base;

    /* VALUE_PTR (handle new T()) — tulis elemen via registry v2. */
    if (base.value.type == VALUE_PTR) {
      bool ptrHandled = false;
      InterpreterResult ptrResult =
          memoryIndexSet(node, target->subscript.posId, target->subscript.index,
                         val.value, env, error, &ptrHandled);
      if (ptrHandled) return ptrResult;
    }

    if (base.value.type != VALUE_ARRAY) {
      static char message[256];
      snprintf(message, sizeof(message), "cannot index into value of type '%s'",
               valueTypeName(base.value.type));
      if (error)
        addError(error, (ErrorInfo){.code = "TypeError",
                                    .message = message,
                                    .line = 0,
                                    .row = 0,
                                    .type = ERR_TYPE_MISMATCH});
      return resultFlow(FLOW_ERROR, valueNull());
    }

    InterpreterResult idx = interpretNode(node, target->subscript.index, env, error);
    if (idx.flow != FLOW_NORMAL) return idx;

    if (idx.value.type != VALUE_NUMBER) {
      if (error)
        addError(error, (ErrorInfo){.code = "TypeError",
                                    .message = "array index must be a number",
                                    .line = 0,
                                    .row = 0,
                                    .type = ERR_TYPE_MISMATCH});
      return resultFlow(FLOW_ERROR, valueNull());
    }

    int i = (int)idx.value.as.number;
    int len = base.value.as.array.length;
    /* Auto-grow: arr[len] = v menambah elemen baru (push semantics).
     * Indeks di luar itu tetap out of bounds. */
    if (i == len) {
      int newLen = len + 1;
      RuntimeValue *items = gcrealloc(base.value.as.array.items, sizeof(RuntimeValue) * newLen);
      if (!items && newLen > 0) {
        if (error)
          addError(error, (ErrorInfo){.code = "IOError",
                                      .message = "out of memory growing array",
                                      .line = 0,
                                      .row = 0,
                                      .type = ERR_INTERNAL});
        return resultFlow(FLOW_ERROR, valueNull());
      }
      items[newLen - 1] = val.value;
      base.value.as.array.items = items;
      base.value.as.array.length = newLen;
    } else if (i < 0 || i >= len) {
      static char message[256];
      snprintf(message, sizeof(message), "index %d is out of bounds for array of length %d", i,
               len);
      if (error)
        addError(error, (ErrorInfo){.code = "RangeError",
                                    .message = message,
                                    .line = 0,
                                    .row = 0,
                                    .type = ERR_INDEX_OUT_OF_BOUNDS});
      return resultFlow(FLOW_ERROR, valueNull());
    }

    base.value.as.array.items[i] = val.value;

    /* Write the mutated array back (termasuk auto-grow via member). */
    interpretLValueStore(node, target->subscript.posId, base.value, &baseWb, env, error);
    return resultNormal(val.value);
  }

  if (error)
    addError(error, (ErrorInfo){.code = "SyntaxError",
                                .message = "invalid assignment target",
                                .line = 0,
                                .row = 0,
                                .type = ERR_SYNTAX});
  return resultFlow(FLOW_ERROR, valueNull());
}
