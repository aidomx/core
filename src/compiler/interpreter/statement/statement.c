#include <rupa.h>

static const char *nameOf(Node *n, int id) {
  return n && id >= 0 && id < n->length && n->ast[id].type == NODE_IDENTIFIER
             ? n->ast[id].identifier.name
             : NULL;
}

static bool formatType(Node *n, int id, char *buffer, size_t capacity) {
  if (!n || id < 0 || id >= n->length || !buffer || capacity == 0) return false;

  AstNode *a = &n->ast[id];
  if (a->type == NODE_IDENTIFIER) {
    int written = snprintf(buffer, capacity, "%s", a->identifier.name);
    return written > 0 && (size_t)written < capacity;
  }
  if (a->type == NODE_LITERAL_ID) {
    int written = snprintf(buffer, capacity, "%s", a->string.value);
    return written > 0 && (size_t)written < capacity;
  }
  if (a->type != NODE_ARRAY_TYPE) return false;

  char element[256];
  if (!formatType(n, a->arrayType.elementType, element, sizeof(element))) return false;
  int written = snprintf(buffer, capacity, "%s[]", element);
  return written > 0 && (size_t)written < capacity;
}

static const char *typeOf(Node *n, int id) {
  static char typeName[256];
  return formatType(n, id, typeName, sizeof(typeName)) ? typeName : NULL;
}

/* Nama marker (`@onclick:abc` disimpan sebagai satu literal id). */
static const char *markerName(Node *n, int id) {
  if (!n || id < 0 || id >= n->length) return NULL;
  AstNode *a = &n->ast[id];
  if (a->type == NODE_IDENTIFIER) return a->identifier.name;
  if (a->type == NODE_LITERAL_ID) return a->string.value;
  return NULL;
}

/* Marker `@event:target` di top-level mendeklarasikan handler event untuk
 * marker view. Function yang di-wrap tetap dideklarasikan seperti biasa,
 * lalu handler dicatat ke registry event; `rupa.dom` yang mencocokkan
 * target dengan id elemen (`id="@target"`). */
static void interpretEventMarker(Node *n, AstNode *a, RuntimeEnv *e, Error *x) {
  const char *full = markerName(n, a->asClass.name);
  if (!full) return;
  const char *colon = strchr(full, ':');
  if (!colon || !colon[1]) return;
  if (a->asClass.body < 0 || a->asClass.body >= n->length) return;

  AstNode *inner = &n->ast[a->asClass.body];
  if (inner->type != NODE_FUNCTION_DECL) return;

  InterpreterResult fn = interpretFunction(n, inner, e, x);
  if (fn.value.type != VALUE_FUNCTION) return;

  /* `onclick` → event "click"; prefix lain dipakai apa adanya. */
  const char *event = full;
  size_t eventLength = (size_t)(colon - full);
  if (eventLength > 2 && full[0] == 'o' && full[1] == 'n') {
    event += 2;
    eventLength -= 2;
  }
  char name[64];
  if (eventLength >= sizeof(name)) eventLength = sizeof(name) - 1;
  memcpy(name, event, eventLength);
  name[eventLength] = '\0';

  /* Sentinel `=` dari grammar menandai target berkutip = selector CSS. */
  const char *target = colon + 1;
  bool css = false;
  if (target[0] == '=') {
    css = true;
    target++;
  }
  if (!target[0]) return;

  eventRegistryAdd(target, name, fn.value, css);
}

/* ==================== Destructuring helpers ==================== */

static RuntimeValue destructureRestArray(RuntimeValue src, int start) {
  if (src.type != VALUE_ARRAY) return valueArray(NULL, 0);
  int total = src.as.array.length;
  if (start < 0) start = 0;
  int len = total - start;
  if (len < 0) len = 0;
  RuntimeValue *items = len ? gccalloc((size_t)len, sizeof(*items)) : NULL;
  if (len && !items) return valueNull();
  for (int i = 0; i < len; i++) items[i] = src.as.array.items[start + i];
  return valueArray(items, len);
}

static bool destructureKeyUsed(const struct AstDestructureEntry *entries, int count,
                               const char *key) {
  if (!entries || !key) return false;
  for (int i = 0; i < count; i++) {
    if (entries[i].rest || !entries[i].key) continue;
    if (!strcmp(entries[i].key, key)) return true;
  }
  return false;
}

static RuntimeValue destructureRestObject(RuntimeValue src,
                                          const struct AstDestructureEntry *entries,
                                          int count) {
  if (src.type != VALUE_OBJECT) return valueObject(NULL);
  struct RuntimeObjectEntry *head = NULL;
  struct RuntimeObjectEntry *tail = NULL;
  for (struct RuntimeObjectEntry *e = src.as.object.entries; e; e = e->next) {
    if (!e->key || !e->key[0]) continue;
    if (e->key[0] == '_' && e->key[1] == '_') continue; /* metadata internal */
    if (destructureKeyUsed(entries, count, e->key)) continue;
    struct RuntimeObjectEntry *copy = gcmall(sizeof(*copy));
    if (!copy) continue;
    copy->key = gcdup(e->key);
    copy->value = e->value;
    copy->next = NULL;
    if (tail)
      tail->next = copy;
    else
      head = copy;
    tail = copy;
  }
  return valueObject(head);
}

InterpreterResult interpretStatement(Node *n, int id, RuntimeEnv *e, Error *x) {
  if (!n || id < 0 || id >= n->length) return resultNormal(valueNull());

  AstNode *a = &n->ast[id];

  switch (a->type) {
  case NODE_FUNCTION_DECL:
    return interpretFunction(n, a, e, x);
  case NODE_MARKER:
    interpretEventMarker(n, a, e, x);
    return resultNormal(valueNull());
  case NODE_ASSIGN: {
    const char *k = nameOf(n, a->assign.target);
    /* const guard SEBELUM evaluasi value: assignment biasa pada
     * binding const-locked ditolak. Deklarasi const (isConst) selalu
     * lolos — re-init di setiap iterasi loop / call fungsi. */
    if (!a->assign.isConst && k && semIsConst(e, k)) {
      static char message[256];
      snprintf(message, sizeof(message), "cannot reassign const variable '%s'", k);
      if (x)
        addError(x, (ErrorInfo){.code = "ConstError",
                                .message = message,
                                .line = n->ast[id].line,
                                .row = n->ast[id].row,
                                .type = ERR_TYPE_MISMATCH});
      return resultFlow(FLOW_ERROR, valueNull());
    }
    InterpreterResult r = interpretNode(n, a->assign.value, e, x);
    if (r.flow != FLOW_NORMAL) return r;
    /* Kontrak type dicatat SEBELUM validasi nilai: deklarasi bertipe
     * yang gagal tetap mengikat nama + type, sehingga assignment
     * berikutnya (`ws = 1` setelah `ws: FILE = ...` gagal) divalidasi
     * dan ditolak, bukan jadi deklarasi implisit baru tanpa type. */
    if (k && a->assign.type >= 0) semDeclare(e, k, typeOf(n, a->assign.type));
    if (a->assign.type >= 0) {
      analyzerSetErrorLocation(n, a->assign.type);
      /* Handle VALUE_PTR: view type check via registry v3 — scalar
       * check tidak berlaku (handle opaque). */
      if (r.value.type == VALUE_PTR) {
        if (!memoryHandleTypeCheck(r.value, typeOf(n, a->assign.type), x))
          return resultFlow(FLOW_ERROR, valueNull());
      } else if (r.value.type != VALUE_PTR &&
                 !validateAnnotation(n, a->assign.type, r.value, x)) {
        return resultFlow(FLOW_ERROR, valueNull());
      }
      /* Instance new Object() lolos kontrak struct (design/object.txt):
       * stamp __type supaya set/update/delete strict terhadap layout,
       * dan assignment member strict via objectMemberWrite. */
      if (r.value.type == VALUE_OBJECT && a->assign.type >= 0) {
        const char *ann = typeOf(n, a->assign.type);
        if (ann && analyzerFindStruct(ann) && objectIsInstance(r.value))
          valueObjectSet(&r.value, "__type", valueString(ann));
      }
    }
    if (k) {
      /* Kontrak type permanen: binding menyimpan type deklarasi, dan
       * SEMUA assignment (dengan/tanpa anotasi) divalidasi terhadapnya
       * (`x: number[] = []; x = [1]`; `p: People = ...; p = {age: 1}`).
       * new T() type-driven: `x = new Number()` mencatat type `number` */
      const char *declaredType = a->assign.type >= 0 ? typeOf(n, a->assign.type) : NULL;
      /* Nilai berupa alokasi `new ...`: tipe binding JUSTRU berasal
       * dari alokasi ini — validasi ulang terhadap type yang baru
       * dicatat redundan dan menolak handle raw (new Number tanpa
       * registry type). Validasi hanya untuk nilai bukan-alokasi. */
      char newType[256];
      bool valueIsNewAlloc = r.value.type == VALUE_PTR &&
                             memoryNewTypeName(n, a->assign.value, newType,
                                               sizeof(newType));
      (void)newType;
      if (!declaredType && valueIsNewAlloc) {
        semDeclare(e, k, newType);
      }
      if (declaredType) semDeclare(e, k, declaredType);

      /* Write-through string slot (design/str_memory.txt): name = "rudi"
       * / name = dupl(...) menulis ke slot handle string —
       * bukan rebind. Non-ptr & ptr tanpa tipe (dupl) dicoba; handle
       * typed lain (Contract number, dsb) langsung rebind. */
      {
        bool slotCandidate =
            r.value.type != VALUE_PTR ||
            (r.value.as.ptr && !gcregtype(r.value.as.ptr));
        RuntimeValue old;
        if (slotCandidate && semGet(e, k, &old) && old.type == VALUE_PTR && old.as.ptr) {
          if (memoryStringSlotWrite(k, old.as.ptr, r.value, x))
            return resultNormal(old);
        }
      }

      /* Reassignment handle Contract: VALUE_PTR vs declared scalar type
       * dilewati via provenance registry v3 — cek di memoryContractCheck. */
      if (r.value.type == VALUE_PTR && declaredType &&
          gcregtype(r.value.as.ptr) && strcmp(gcregtype(r.value.as.ptr), declaredType) &&
          strcmp(declaredType, "ptr")) {
        char elem[256];
        snprintf(elem, sizeof(elem), "%s", gcregtype(r.value.as.ptr));
        const char *check = declaredType;
        size_t dl = strlen(declaredType);
        if (dl >= 2 && !strcmp(declaredType + dl - 2, "[]")) {
          /* anotasi T[]: cocokkan elemen */
          char elem2[256];
          snprintf(elem2, sizeof(elem2), "%.*s", (int)(dl - 2), declaredType);
          check = elem2;
        }
        if (strcmp(elem, check)) {
          char message[512];
          snprintf(message, sizeof(message),
                   "handle of '%s' cannot be assigned to '%s'", elem, declaredType);
          addRuntimeError(x, ERR_TYPE_MISMATCH, declaredType, message);
          return resultFlow(FLOW_ERROR, valueNull());
        }
      }

      if (!valueIsNewAlloc &&
          !validateDeclaredType(n, a->assign.value, e, k, r.value, x))
        return resultFlow(FLOW_ERROR, valueNull());
      if (a->assign.isConst) {
        /* Deklarasi const: tulis + kunci slot. Binding lama (iterasi
         * loop / call berikutnya) di-reset — deklarasi selalu menang. */
        semSetConst(e, k, r.value);
      } else {
        semSet(e, k, r.value);
      }
      /* `pub x = 10` (design namespace): binding publik — ikut export
       * surface module (buildWholeEnvValue / namespace bare). */
      if (a->assign.isPub) semMarkPub(e, k);
    }
    return r;
  }
  case NODE_DESTRUCTURE: {
    /* `[a, b] = arr` / `{name, age} = obj`: evaluasi RHS sekali, lalu
     * bind tiap entry sesuai posisional (array) atau key (object).
     * `...rest` mengambil sisa item/field. */
    InterpreterResult r = interpretNode(n, a->asDestructure.value, e, x);
    if (r.flow != FLOW_NORMAL) return r;
    RuntimeValue src = r.value;
    bool isObject = a->asDestructure.isObject;
    if ((isObject && src.type != VALUE_OBJECT) ||
        (!isObject && src.type != VALUE_ARRAY)) {
      if (x)
        addRuntimeError(x, ERR_TYPE_MISMATCH, isObject ? "object" : "array",
                        "cannot destructure value of this type");
      return resultFlow(FLOW_ERROR, valueNull());
    }
    for (int i = 0; i < a->asDestructure.length; i++) {
      struct AstDestructureEntry *entry = &a->asDestructure.entries[i];
      const char *k = entry->name;
      if (!k || !*k) continue;
      RuntimeValue item = valueNull();
      if (entry->rest) {
        item = isObject ? destructureRestObject(src, a->asDestructure.entries,
                                                a->asDestructure.length)
                        : destructureRestArray(src, entry->index);
      } else if (isObject) {
        valueObjectGet(src, entry->key, &item);
      } else if (entry->index >= 0 && entry->index < src.as.array.length) {
        item = src.as.array.items[entry->index];
      }

      if (!a->asDestructure.isConst && semIsConst(e, k)) {
        static char message[256];
        snprintf(message, sizeof(message), "cannot reassign const variable '%s'", k);
        if (x)
          addError(x, (ErrorInfo){.code = "ConstError",
                                  .message = message,
                                  .line = n->ast[id].line,
                                  .row = n->ast[id].row,
                                  .type = ERR_TYPE_MISMATCH});
        return resultFlow(FLOW_ERROR, valueNull());
      }
      if (a->asDestructure.isConst)
        semSetConst(e, k, item);
      else
        semSet(e, k, item);
      if (a->asDestructure.isPub) semMarkPub(e, k);
    }
    return resultNormal(src);
  }
  case NODE_CONDITIONAL_ASSIGN: {
    const char *k = nameOf(n, a->conditionalAssign.target);
    RuntimeValue old;
    if (k && semGet(e, k, &old) && valueTruthy(old)) return resultNormal(old);
    InterpreterResult r = interpretNode(n, a->conditionalAssign.value, e, x);
    if (r.flow != FLOW_NORMAL) return r;
    /* Kontrak type permanen berlaku juga di sini (x ?= v). */
    if (k && !validateDeclaredType(n, a->conditionalAssign.value, e, k, r.value, x))
      return resultFlow(FLOW_ERROR, valueNull());
    if (k) semSet(e, k, r.value);
    return r;
  }
  case NODE_ANNOTATION: {
    const char *k = nameOf(n, a->annotation.name);
    const char *type = typeOf(n, a->annotation.type);

    if (a->annotation.value < 0) {
      if (k) semDeclare(e, k, type);
      return resultNormal(valueNull());
    }

    InterpreterResult r = interpretNode(n, a->annotation.value, e, x);
    if (r.flow != FLOW_NORMAL) return r;
    /* Sama seperti NODE_ASSIGN: type mengikat walau nilai awalnya
     * ditolak, supaya reassignment berikutnya tetap divalidasi. */
    if (k) semDeclare(e, k, type);
    analyzerSetErrorLocation(n, a->annotation.type);
    /* Handle VALUE_PTR: view type check registry v3 — tipe handle
     * tercatat saat alokasi (new T), lookup langsung. Handle
     * VALUE_PTR skip scalar check. */
    if (r.value.type == VALUE_PTR) {
      if (!memoryHandleTypeCheck(r.value, type, x))
        return resultFlow(FLOW_ERROR, valueNull());
    } else if (r.value.type != VALUE_PTR &&
               !validateAnnotation(n, a->annotation.type, r.value, x)) {
      return resultFlow(FLOW_ERROR, valueNull());
    }
    if (k) {
      semDeclare(e, k, type);
      semSet(e, k, r.value);
    }
    return r;
  }
  case NODE_PRINT: {
    RuntimeValue last = valueNull();

    /* Evaluasi seluruh args dulu (urutan kiri→kanan), lalu render
     * via print engine (print_format.c): pola 2 multi-arg + pola 3
     * format + pola 4 stream target dalam satu pintu. */
    int argc = a->print.length;
    RuntimeValue *args = NULL;
    if (argc > 0) {
      args = gccalloc((size_t)argc, sizeof(RuntimeValue));
      if (!args) return resultFlow(FLOW_ERROR, valueNull());
    }
    for (int i = 0; i < argc; i++) {
      InterpreterResult result = interpretNode(n, a->print.args[i], e, x);
      args[i] = result.value;
      last = result.value;
      if (result.flow != FLOW_NORMAL) {
        gcfree(args);
        return result;
      }
    }

    bool streamed = false;
    printRenderArgs(args, argc, e, x, stdout, e->isRepl, &streamed);
    gcfree(args);

    if (e->isRepl) {
      putchar('\n');
      fflush(stdout);
    }

    return resultNormal(last);
  }
  case NODE_RETURN: {
    InterpreterResult r = interpretNode(n, a->asReturn.expression, e, x);
    if (r.flow != FLOW_NORMAL) return r;
    return a->asReturn.explicitReturn ? resultFlow(FLOW_RETURN, r.value) : r;
  }
  case NODE_YIELD: {
    RuntimeValue value = valueNull();
    if (a->asYield.expression >= 0) {
      InterpreterResult r = interpretNode(n, a->asYield.expression, e, x);
      if (r.flow != FLOW_NORMAL) return r;
      value = r.value;
    }
    RuntimeValue arr = valueNull();
    if (!semGet(e, "__yield_values__", &arr) || arr.type != VALUE_ARRAY) {
      arr = valueArray(NULL, 0);
      semSet(e, "__yield_values__", arr);
    }
    int newLen = arr.as.array.length + 1;
    RuntimeValue *items = gcrealloc(arr.as.array.items, sizeof(RuntimeValue) * (size_t)newLen);
    if (!items) {
      if (x)
        addError(x, (ErrorInfo){.code = "InternalError",
                                .message = "out of memory growing yield array",
                                .line = n->ast[id].line,
                                .row = n->ast[id].row,
                                .type = ERR_INTERNAL});
      return resultFlow(FLOW_ERROR, valueNull());
    }
    items[newLen - 1] = value;
    arr.as.array.items = items;
    arr.as.array.length = newLen;
    semSet(e, "__yield_values__", arr);
    return resultNormal(valueNull());
  }
  case NODE_BLOCK: {
    RuntimeValue last = valueNull();
    for (int i = 0; i < a->block.length; i++) {
      InterpreterResult r = interpretNode(n, a->block.statements[i], e, x);
      last = r.value;
      if (r.flow == FLOW_RETURN || r.flow == FLOW_BREAK || r.flow == FLOW_CONTINUE) return r;
      /* Runtime errors are collected and do not abort the containing block. */
    }
    return resultNormal(last);
  }
  case NODE_IF: {
    InterpreterResult c = interpretNode(n, a->asIf.condition, e, x);
    if (c.flow != FLOW_NORMAL) return c;
    if (valueTruthy(c.value)) return interpretNode(n, a->asIf.thenBlock, e, x);
    if (a->asIf.elseBlock >= 0) return interpretNode(n, a->asIf.elseBlock, e, x);
    return resultNormal(valueNull());
  }
  case NODE_TRY: {
    /* Try/catch: jalankan body; bila ada error baru (atau FLOW_ERROR),
     * potong error itu dari daftar, bind pesannya ke variable catch,
     * lalu jalankan handler. Error yang sudah tertangkap tidak
     * dilaporkan lagi di akhir program. */
    int errBefore = x ? x->size : 0;
    InterpreterResult r = resultNormal(valueNull());
    if (a->asTry.body >= 0) {
      AstNode *bodyNode = &n->ast[a->asTry.body];
      if (bodyNode->type == NODE_BLOCK) {
        /* Statement di dalam try berhenti pada error pertama (sejajar
         * throw): sisa body tidak dijalankan saat error tertangkap. */
        for (int i = 0; i < bodyNode->block.length; i++) {
          r = interpretNode(n, bodyNode->block.statements[i], e, x);
          if (r.flow != FLOW_NORMAL) break;
          if (x && x->size > errBefore) break;
        }
      } else {
        r = interpretNode(n, a->asTry.body, e, x);
      }
    }
    bool failed = (r.flow == FLOW_ERROR) || (x && x->size > errBefore);
    if (!failed) return r;

    static char message[MAX_MESSAGE_LENGTH];
    if (x && x->size > errBefore) {
      ErrorInfo *info = &x->info[errBefore];
      const char *msg = info->message ? info->message : info->code;
      snprintf(message, sizeof(message), "%s", msg ? msg : "Error");
      x->size = errBefore; /* error sudah ditangani catch */
    } else {
      snprintf(message, sizeof(message), "Error");
    }

    if (a->asTry.errorVar)
      semSet(e, a->asTry.errorVar, valueString(message));
    return interpretNode(n, a->asTry.handler, e, x);
  }
  case NODE_BREAK:
    return resultFlow(FLOW_BREAK, valueNull());
  case NODE_CONTINUE:
    return resultFlow(FLOW_CONTINUE, valueNull());
  case NODE_LOOP:
    return interpretLoop(n, a, e, x);
  case NODE_CASE:
    return interpretCase(n, a, e, x);
  case NODE_STRUCT_DECL:
    return interpretStruct(n, a, e, x);
  case NODE_ENUM_DECL:
    /* Enum (design/enum.txt): bind konstanta member + object nama enum. */
    return interpretEnum(n, a, e, x);
  case NODE_CLASS_DECL:
    /* Class (design/new_class.txt): registrasi type sama dengan struct;
     * method dalam body dikenali sebagai function decl biasa saat dipakai. */
    return interpretClass(n, a, e, x);
  case NODE_MEMBER_ASSIGN:
    return interpretMemberAssign(n, a, e, x);
  default:
    return interpretExpression(n, id, e, x);
  }
}
