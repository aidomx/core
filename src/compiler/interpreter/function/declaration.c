#include <rupa.h>

/* Validasi return terhadap return-type annotation:
 * `foo(): void { return 1 }` = error (void tidak mengembalikan nilai).
 * Return tanpa nilai pada fungsi void sah; fungsi tanpa anotasi bebas. */
static bool validateReturnType(Node *node, AstNode *ast, InterpreterResult r,
                               Error *error) {
  if (ast->function.returnType < 0 || ast->function.returnType >= node->length)
    return true;
  if (r.flow != FLOW_RETURN) return true; /* jatuh keluar body = null, OK */

  char typeName[256];
  if (!formatAstTypeName(node, ast->function.returnType, typeName, sizeof(typeName)))
    return true;
  if (strcmp(typeName, "void")) return true; /* tipe lain belum di-enforce */

  /* Body void boleh `return` telanjang (expression -1 / null). */
  if (r.value.type == VALUE_NULL) return true;

  if (error) {
    /* Nama fungsi (NODE_IDENTIFIER / NODE_LITERAL_ID) untuk pesan presisi. */
    const char *fname = NULL;
    if (ast->function.name >= 0 && ast->function.name < node->length) {
      AstNode *nn = &node->ast[ast->function.name];
      if (nn->type == NODE_IDENTIFIER) fname = nn->identifier.name;
      else if (nn->type == NODE_LITERAL_ID) fname = nn->string.value;
    }
    static char message[256];
    snprintf(message, sizeof(message),
             "function '%s' is void and cannot return a value", fname ? fname : "?");
    addError(error, (ErrorInfo){.code = "TypeError",
                                .message = message,
                                .line = 0,
                                .row = 0,
                                .type = ERR_TYPE_MISMATCH});
  }
  return false;
}

InterpreterResult interpretFunction(Node *node, AstNode *ast, RuntimeEnv *env, Error *error) {
  (void)env;
  if (!node || !ast || ast->type != NODE_FUNCTION_DECL)
    return resultNormal(valueNull());

  /* `foo(): void { return 1 }` — cek langsung di body saat deklarasi
   * (statement-level), sejajar jalur IR yang menandai IR_RETURN. */
  if (ast->function.body >= 0 && ast->function.body < node->length) {
    AstNode *body = &node->ast[ast->function.body];
    if (body->type == NODE_BLOCK) {
      for (int i = 0; i < body->block.length; i++) {
        int sid = body->block.statements[i];
        if (sid < 0 || sid >= node->length) continue;
        AstNode *s = &node->ast[sid];
        if (s->type == NODE_RETURN && s->asReturn.explicitReturn &&
            s->asReturn.expression >= 0) {
          InterpreterResult probe = resultFlow(FLOW_RETURN, valueNumber(1));
          if (!validateReturnType(node, ast, probe, error))
            return resultFlow(FLOW_ERROR, valueNull());
        }
      }
    }
  }

  RuntimeFunction *function = gccalloc(1, sizeof(*function));
  if (!function) return resultFlow(FLOW_ERROR, valueNull());

  function->node = node;
  function->name = ast->function.name;
  function->params = ast->function.params;
  function->paramConst = ast->function.paramConst;
  function->paramLength = ast->function.paramLength;
  function->body = ast->function.body;
  function->returnType = ast->function.returnType;
  function->hasYield = ast->function.hasYield;
  function->closure = env;

  if (function->name >= 0 && function->name < node->length) {
    AstNode *name = &node->ast[function->name];
    if (name->type == NODE_IDENTIFIER && name->identifier.name) {
      semSet(env, name->identifier.name, valueFunction(function));
      /* `pub a() {}` (design fn): binding publik — ikut export surface. */
      if (ast->function.isPub) semMarkPub(env, name->identifier.name);
    }
  }

  return resultNormal(valueFunction(function));
}

/* Validasi hasil eksekusi function yang dipanggil langsung (construct
 * otomatis, lifecycle, page entry) — sejajar interpretCall untuk method
 * biasa. `: void` menolak return non-null; tipe lain memakai kontrak
 * return. Bare return / fall-out (nilai null) lolos. */
bool interpretCheckReturn(RuntimeFunction *fn, InterpreterResult r, Error *error) {
  if (!fn || !fn->node) return true;
  if (r.flow != FLOW_RETURN) return true;
  if (fn->returnType < 0 || fn->returnType >= fn->node->length) return true;

  char typeName[256];
  if (!formatAstTypeName(fn->node, fn->returnType, typeName, sizeof(typeName)))
    return true;
  if (!strcmp(typeName, "promise")) return true;
  if (r.value.type == VALUE_NULL) return true;

  const char *fname = NULL;
  if (fn->name >= 0 && fn->name < fn->node->length) {
    AstNode *nn = &fn->node->ast[fn->name];
    if (nn->type == NODE_IDENTIFIER) fname = nn->identifier.name;
    else if (nn->type == NODE_LITERAL_ID) fname = nn->string.value;
  }
  if (!strcmp(typeName, "void")) {
    if (error) {
      static char message[256];
      snprintf(message, sizeof(message),
               "function '%s' is void and cannot return a value", fname ? fname : "?");
      addError(error, (ErrorInfo){.code = "TypeError",
                                  .message = message,
                                  .line = 0,
                                  .row = 0,
                                  .type = ERR_TYPE_MISMATCH});
    }
    return false;
  }
  return analyzerCheckReturnType(fname, typeName, r.value, error);
}
