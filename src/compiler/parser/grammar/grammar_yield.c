#include <rupa.h>

/* ============================================================
 * grammar_yield.c — `yield expr`
 *
 * Bentuk statement di dalam function:
 *   yield expr
 *   yield
 *
 * Token `yield` adalah KEYWORD. Nilai dikumpulkan ke array lokal
 * `__yield_values__` oleh interpreter; function yang body-nya memakai
 * yield mengembalikan array itu (dipakai `for v in gen(...)`).
 * ============================================================ */

static bool yieldNodeContains(Node *node, int id, int depth);

static bool yieldListContains(Node *node, const int *ids, int count, int depth) {
  if (!ids) return false;
  for (int i = 0; i < count; i++)
    if (yieldNodeContains(node, ids[i], depth)) return true;
  return false;
}

/* Cek apakah node/body mengandung `yield` tanpa menembus deklarasi
 * function lain (yield milik function terdalam). */
static bool yieldNodeContains(Node *node, int id, int depth) {
  if (!node || id < 0 || id >= node->length || depth > 256) return false;
  AstNode *n = &node->ast[id];
  switch (n->type) {
  case NODE_YIELD:
    return true;
  case NODE_BLOCK:
    for (int i = 0; i < n->block.length; i++)
      if (yieldNodeContains(node, n->block.statements[i], depth + 1)) return true;
    return false;
  case NODE_PROGRAM:
    for (AstDeclaration *d = n->program.declarations; d; d = d->next)
      if (yieldNodeContains(node, d->nodeId, depth + 1)) return true;
    return false;
  case NODE_ASSIGN:
    return yieldNodeContains(node, n->assign.value, depth + 1) ||
           yieldNodeContains(node, n->assign.target, depth + 1);
  case NODE_CONDITIONAL_ASSIGN:
    return yieldNodeContains(node, n->conditionalAssign.value, depth + 1) ||
           yieldNodeContains(node, n->conditionalAssign.target, depth + 1);
  case NODE_ANNOTATION:
    return yieldNodeContains(node, n->annotation.value, depth + 1) ||
           yieldNodeContains(node, n->annotation.name, depth + 1) ||
           yieldNodeContains(node, n->annotation.type, depth + 1);
  case NODE_DESTRUCTURE:
    return yieldNodeContains(node, n->asDestructure.value, depth + 1);
  case NODE_RETURN:
    return yieldNodeContains(node, n->asReturn.expression, depth + 1);
  case NODE_PRINT:
    return yieldListContains(node, n->print.args, n->print.length, depth + 1);
  case NODE_IF:
    return yieldNodeContains(node, n->asIf.condition, depth + 1) ||
           yieldNodeContains(node, n->asIf.thenBlock, depth + 1) ||
           yieldNodeContains(node, n->asIf.elseBlock, depth + 1);
  case NODE_TRY:
    return yieldNodeContains(node, n->asTry.body, depth + 1) ||
           yieldNodeContains(node, n->asTry.handler, depth + 1);
  case NODE_LOOP:
    return yieldNodeContains(node, n->loop.init, depth + 1) ||
           yieldNodeContains(node, n->loop.condition, depth + 1) ||
           yieldNodeContains(node, n->loop.step, depth + 1) ||
           yieldNodeContains(node, n->loop.body, depth + 1);
  case NODE_CASE:
    if (yieldNodeContains(node, n->asCase.subject, depth + 1)) return true;
    for (int i = 0; i < n->asCase.length; i++)
      if (yieldNodeContains(node, n->asCase.entries[i].pattern, depth + 1) ||
          yieldNodeContains(node, n->asCase.entries[i].body, depth + 1))
        return true;
    return false;
  case NODE_FUNCTION_DECL:
    return false; /* function bersarang punya hasYield sendiri */
  case NODE_MARKER:
    return yieldNodeContains(node, n->asClass.body, depth + 1);
  case NODE_CALL:
    return yieldNodeContains(node, n->call.callee, depth + 1) ||
           yieldListContains(node, n->call.args, n->call.length, depth + 1);
  case NODE_ARRAY:
    return yieldListContains(node, n->array.elements, n->array.length, depth + 1);
  case NODE_OBJECT:
    for (int i = 0; i < n->object.length; i++)
      if (yieldNodeContains(node, n->object.entries[i].key, depth + 1) ||
          yieldNodeContains(node, n->object.entries[i].value, depth + 1))
        return true;
    return false;
  case NODE_MEMBER:
    return yieldNodeContains(node, n->member.object, depth + 1) ||
           yieldNodeContains(node, n->member.member, depth + 1);
  case NODE_SUBSCRIPT:
    return yieldNodeContains(node, n->subscript.posId, depth + 1) ||
           yieldNodeContains(node, n->subscript.index, depth + 1);
  case NODE_BINARY:
    return yieldNodeContains(node, n->binary.left, depth + 1) ||
           yieldNodeContains(node, n->binary.right, depth + 1);
  case NODE_UPDATE:
    return yieldNodeContains(node, n->update.target, depth + 1) ||
           yieldNodeContains(node, n->update.value, depth + 1);
  case NODE_MEMBER_ASSIGN:
    return yieldNodeContains(node, n->memberAssign.target, depth + 1) ||
           yieldNodeContains(node, n->memberAssign.value, depth + 1);
  case NODE_ASYNC:
    return yieldNodeContains(node, n->async.request, depth + 1) ||
           yieldNodeContains(node, n->async.handler, depth + 1);
  case NODE_AWAIT:
    return yieldNodeContains(node, n->await.expression, depth + 1);
  case NODE_STRING_INTERP:
    return yieldListContains(node, n->stringInterp.parts, n->stringInterp.length, depth + 1);
  case NODE_THEN:
    return yieldNodeContains(node, n->then.condition, depth + 1) ||
           yieldNodeContains(node, n->then.result, depth + 1);
  case NODE_FALLBACK:
    return yieldNodeContains(node, n->fallback.primary, depth + 1) ||
           yieldNodeContains(node, n->fallback.fallback, depth + 1);
  default:
    return false;
  }
}

bool grammarNodeHasYield(Node *node, int id) {
  return yieldNodeContains(node, id, 0);
}

int grammarParseYieldKeyword(Request *r, int a, int b, int *pos) {
  Token *t = r->tokens;
  if (a >= r->tokens->length || t->data[a].type != KEYWORD || !t->data[a].value ||
      strcmp(t->data[a].value, "yield"))
    return GRAMMAR_NO_MATCH;

  /* Ekspresi yield bisa multi-baris bila dimulai delimiter, sejajar
   * `return` (mis. `yield [1, 2]`). */
  int firstExpr = a + 1;
  while (firstExpr < r->tokens->length && grammarIsWhitespace(t, firstExpr))
    firstExpr++;
  if (firstExpr < r->tokens->length) {
    TokenType ft = t->data[firstExpr].type;
    if (ft == LBRACE || ft == LPAREN || ft == LBLOCK) {
      TokenType close = (ft == LBRACE) ? RBRACE
                      : (ft == LPAREN) ? RPAREN : RBLOCK;
      int end = grammarMatchClose(t, firstExpr, r->tokens->length, ft, close);
      if (end >= 0 && end + 1 > b)
        b = end + 1;
    }
  }

  int e = grammarParseExpr(r, a + 1, b);
  *pos = b;
  if (e < 0) return createYield(r->node, -1);
  return createYield(r->node, e);
}
