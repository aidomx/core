#include <rupa.h>

static bool formatType(Node *node, int id, char *buffer, size_t capacity) {
  if (!node || id < 0 || id >= node->length || !buffer || capacity == 0) return false;

  AstNode *type = &node->ast[id];
  if (type->type == NODE_IDENTIFIER) {
    int written = snprintf(buffer, capacity, "%s", type->identifier.name);
    return written > 0 && (size_t)written < capacity;
  }
  if (type->type == NODE_LITERAL_ID) {
    int written = snprintf(buffer, capacity, "%s", type->string.value);
    return written > 0 && (size_t)written < capacity;
  }
  if (type->type != NODE_ARRAY_TYPE) return false;

  char element[256];
  if (!formatType(node, type->arrayType.elementType, element, sizeof(element))) return false;
  int written = snprintf(buffer, capacity, "%s[]", element);
  return written > 0 && (size_t)written < capacity;
}

static const char *annotationName(Node *node, int id) {
  static char typeName[256];
  return formatType(node, id, typeName, sizeof(typeName)) ? typeName : NULL;
}

static bool matchesScalar(const char *type, RuntimeValue value) {
  if (!type) return true;
  /* void tidak punya nilai — value apa pun (termasuk null) ditolak
   * untuk anotasi `x: void = ...` (selaras analyzer.c). */
  if (!strcmp(type, "void")) return false;
  if (!strcmp(type, "number")) return value.type == VALUE_NUMBER || value.type == VALUE_DECIMAL;
  if (!strcmp(type, "decimal")) return value.type == VALUE_DECIMAL;
  if (!strcmp(type, "string")) return value.type == VALUE_STRING;
  if (!strcmp(type, "boolean")) return value.type == VALUE_BOOLEAN;
  if (!strcmp(type, "array")) return value.type == VALUE_ARRAY;
  if (!strcmp(type, "object")) return value.type == VALUE_OBJECT;
  if (!strcmp(type, "null")) return value.type == VALUE_NULL;
  if (!strcmp(type, "function"))
    return value.type == VALUE_FUNCTION || value.type == VALUE_NATIVE_FUNCTION;
  if (!strcmp(type, "ptr")) return value.type == VALUE_PTR || value.type == VALUE_NULL;
  if (!strcmp(type, "unknown")) return true;
  /* FILE — handle dari fs.open(), object bertag "__file". */
  if (!strcmp(type, "FILE")) {
    /* Sama ketatnya dengan analyzer.c: hanya handle fs.open(). */
    if (value.type != VALUE_OBJECT) return false;
    RuntimeValue handle;
    return valueObjectGet(value, "__file", &handle) &&
           handle.type == VALUE_NUMBER && handle.as.number != 0;
  }
  /* Pseudo-type (Event/Input/promise): longgar, tidak dicek bentuknya. */
  if (!strcmp(type, "Event") || !strcmp(type, "Input") ||
      !strcmp(type, "promise"))
    return true;
  return false;
}

static bool matchesNode(Node *node, int typeId, RuntimeValue value, Error *error) {
  if (!node || typeId < 0 || typeId >= node->length) return true;

  AstNode *type = &node->ast[typeId];
  if (type->type != NODE_ARRAY_TYPE) {
    /* Scalar/struct/tipe tak dikenal memakai validator yang sama dengan
     * kontrak permanen (validateTypeName): struct dicek layout-nya dan
     * nama tipe tak dikenal ditolak, sama seperti jalur IR. */
    const char *name = annotationName(node, typeId);
    return validateTypeName(name, value, error);
  }

  if (value.type != VALUE_ARRAY) {
    if (error) addRuntimeError(error, ERR_TYPE_MISMATCH, "array", valueTypeName(value.type));
    return false;
  }

  for (int i = 0; i < value.as.array.length; i++) {
    if (!matchesNode(node, type->arrayType.elementType, value.as.array.items[i], error)) {
      if (error && error->size == 0)
        addRuntimeError(error, ERR_TYPE_MISMATCH, "array element",
                        valueTypeName(value.as.array.items[i].type));
      return false;
    }
  }
  return true;
}

static bool matchesTypeName(const char *type, RuntimeValue value, Error *error) {
  if (!type) return true;

  size_t length = strlen(type);
  if (length >= 2 && type[length - 2] == '[' && type[length - 1] == ']') {
    if (value.type != VALUE_ARRAY) {
      if (error) addRuntimeError(error, ERR_TYPE_MISMATCH, "array", valueTypeName(value.type));
      return false;
    }

    size_t elementLength = length - 2;
    char *elementType = malloc(elementLength + 1);
    if (!elementType) return false;
    memcpy(elementType, type, elementLength);
    elementType[elementLength] = '\0';

    bool valid = true;
    for (int i = 0; i < value.as.array.length; i++) {
      if (!matchesTypeName(elementType, value.as.array.items[i], error)) {
        valid = false;
        break;
      }
    }
    free(elementType);
    return valid;
  }

  /* Struct terdaftar → validasi terhadap layout (design/next_struct.txt).
   * Rekursif: field bertipe struct / array-of-struct ikut dicek. */
  if (analyzerFindStruct(type))
    return analyzerCheckStruct(type, value, error);

  /* Nama tipe tak dikenal ditolak — sama dengan analyzer.c (jalur IR). */
  if (!analyzerIsKnownType(type)) {
    if (error) addRuntimeError(error, ERR_TYPE_MISMATCH, type, "unknown struct type");
    return false;
  }

  return matchesScalar(type, value);
}

bool validateTypeName(const char *type, RuntimeValue value, Error *error) {
  int before = error ? error->size : 0;
  if (matchesTypeName(type, value, error)) return true;
  /* Struct/array check menulis error detail sendiri — deteksi lewat
   * pertumbuhan size, bukan `error->size == 0`: dedupe lama menelan
   * SEMUA mismatch berikutnya begitu ada satu error sebelumnya, jadi
   * `ws: FILE = ...; ws = 1` hanya melaporkan deklarasi. */
  if (error && error->size == before)
    addRuntimeError(error, ERR_TYPE_MISMATCH, type, valueTypeName(value.type));
  return false;
}

bool validateAnnotation(Node *node, int typeId, RuntimeValue value, Error *error) {
  return matchesNode(node, typeId, value, error);
}

/* ==================== Parameter beranotasi ====================
 * Parameter fungsi dapat berbentuk identifier polos atau NODE_ANNOTATION
 * (nama: Type). Nama serta tipe diekstrak di sini agar interpreter,
 * IR/closure, class method, page/serve, dan codegen C memakai aturan
 * yang sama — termasuk nama anak NODE_LITERAL_ID (bentuk class method). */
const char *annotationParamName(Node *node, int id) {
  if (!node || id < 0 || id >= node->length) return NULL;
  AstNode *ast = &node->ast[id];
  if (ast->type == NODE_IDENTIFIER) return ast->identifier.name;
  if (ast->type == NODE_LITERAL_ID) return ast->string.value;
  if (ast->type == NODE_ANNOTATION) {
    int name = ast->annotation.name;
    if (name < 0 || name >= node->length) return NULL;
    AstNode *n = &node->ast[name];
    if (n->type == NODE_IDENTIFIER) return n->identifier.name;
    if (n->type == NODE_LITERAL_ID) return n->string.value;
  }
  return NULL;
}

const char *paramTypeName(Node *node, int id) {
  if (!node || id < 0 || id >= node->length) return NULL;
  AstNode *ast = &node->ast[id];
  if (ast->type != NODE_ANNOTATION || ast->annotation.type < 0) return NULL;
  static char typeName[256];
  return formatType(node, ast->annotation.type, typeName, sizeof(typeName))
             ? typeName
             : NULL;
}

bool validateParamType(Node *node, int paramId, RuntimeValue value, Error *error) {
  const char *typeName = paramTypeName(node, paramId);
  if (!typeName) return true;
  if (node && paramId >= 0 && paramId < node->length) {
    AstNode *pa = &node->ast[paramId];
    if (pa->type == NODE_ANNOTATION) analyzerSetErrorLocation(node, pa->annotation.type);
  }
  if (value.type == VALUE_PTR)
    return memoryHandleTypeCheck(value, typeName, error);
  return validateTypeName(typeName, value, error);
}

bool bindTypedParam(RuntimeEnv *env, Node *node, int paramId, RuntimeValue value,
                    bool isConst, Error *error) {
  if (!env) return false;
  const char *name = annotationParamName(node, paramId);
  if (!name) return true; /* bukan parameter yang bisa di-bind */

  char typeBuf[256];
  const char *typeName = paramTypeName(node, paramId);
  bool hasType = typeName && *typeName;
  if (hasType) {
    snprintf(typeBuf, sizeof(typeBuf), "%s", typeName);
    if (!validateParamType(node, paramId, value, error)) return false;
  }

  if (hasType) semDeclare(env, name, typeBuf);
  if (isConst) {
    if (!semSetConst(env, name, value)) return false;
  } else {
    semSet(env, name, value);
  }
  return true;
}

/* Parameter yang tidak diberi argumen bersifat opsional: ikat ke null,
 * tanpa memvalidasi nilainya terhadap anotasi (argumen yang diberikan
 * tetap divalidasi oleh bindTypedParam). Nama tipe tak dikenal tetap
 * ditolak meski argumen tidak diberikan. */
bool bindMissingParams(RuntimeEnv *env, Node *node, const int *params, int paramLength,
                       int provided, const bool *paramConst, Error *error) {
  if (!env || !node || !params || provided < 0) return true;
  if (provided > paramLength) provided = paramLength;
  for (int i = provided; i < paramLength; i++) {
    const char *name = annotationParamName(node, params[i]);
    if (!name) continue;
    const char *typeName = paramTypeName(node, params[i]);
    if (typeName && *typeName) {
      if (!analyzerIsKnownType(typeName)) {
        if (!validateParamType(node, params[i], valueNull(), error)) return false;
      }
      semDeclare(env, name, typeName);
    }
    bool isConst = paramConst && paramConst[i];
    if (isConst) {
      if (!semSetConst(env, name, valueNull())) return false;
    } else {
      semSet(env, name, valueNull());
    }
  }
  return true;
}

/* Kontrak type permanen: setiap assignment ke variable yang pernah
 * dideklarasikan dengan type (x: T = ...) divalidasi terhadap T — bukan
 * hanya di site anotasinya. Handle VALUE_PTR dicek via registry v3
 * (gcregtype); untyped string handle (dupl) hanya masuk "string"/"ptr". */
bool validateDeclaredType(Node *node, int valueId, RuntimeEnv *env,
                          const char *name, RuntimeValue value, Error *error) {
  (void)node;
  (void)valueId;
  const char *type = semType(env, name);
  if (!type) return true; /* variable tanpa deklarasi type: bebas */

  if (value.type == VALUE_PTR)
    return memoryHandleTypeCheck(value, type, error);

  return validateTypeName(type, value, error);
}
