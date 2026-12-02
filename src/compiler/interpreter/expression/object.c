#include <rupa.h>

/* literal.c — nilai string literal (unescape + strip quote). */
const char *literalStringValue(const char *raw);

InterpreterResult interpretObject(Node *node, AstNode *ast, RuntimeEnv *env,
                                  Error *error) {
  if (!node || !ast || ast->type != NODE_OBJECT)
    return resultNormal(valueNull());

  struct RuntimeObjectEntry *head = NULL;
  struct RuntimeObjectEntry *tail = NULL;

  /* Object kosong ({}) tetap dapat ANCHOR entry implisit (key ""):
   * valueObjectSet meng-append field baru ke tail list yang shared —
   * tanpa anchor, field pertama menulis head di salinan RuntimeValue
   * (receiver .set, this binding) dan tidak pernah terlihat binding
   * asal (`o = {}; o.set({a: 1})` kehilangan `a`). Anchor disembunyikan
   * dari print/equality (key ""). */
  {
    struct RuntimeObjectEntry *anchor = gccalloc(1, sizeof(*anchor));
    if (!anchor) return resultNormal(valueNull());
    anchor->key = gcstrdup("");
    anchor->value = valueNull();
    anchor->next = NULL;
    head = anchor;
    tail = anchor;
  }

  for (int i = 0; i < ast->object.length; i++) {
    int keyId = ast->object.entries[i].key;
    int valId = ast->object.entries[i].value;

    const char *key = NULL;
    if (keyId >= 0 && keyId < node->length) {
      AstNode *kn = &node->ast[keyId];
      if (kn->type == NODE_IDENTIFIER)
        key = kn->identifier.name;
      else if (kn->type == NODE_LITERAL_ID)
        key = kn->string.value;
      else if (kn->type == NODE_STRING)
        key = literalStringValue(kn->string.value);
    }

    InterpreterResult val;
    if (valId == keyId) {
      /* Shorthand {name} ≡ {name: name} — value dari binding bernama sama. */
      RuntimeValue bound;
      if (semGet(env, key, &bound))
        val = resultNormal(bound);
      else {
        if (error)
          addRuntimeError(error, ERR_UNDEFINED_VAR, key, "undefined variable");
        return resultNormal(valueNull());
      }
    } else {
      val = interpretNode(node, valId, env, error);
      if (val.flow != FLOW_NORMAL)
        return val;
    }

    struct RuntimeObjectEntry *entry = gccalloc(1, sizeof(*entry));
    if (!entry) return resultNormal(valueNull());
    entry->key = key ? gcstrdup(key) : NULL;
    entry->value = val.value;
    entry->next = NULL;

    if (tail) {
      tail->next = entry;
      tail = entry;
    } else {
      head = tail = entry;
    }
  }

  return resultNormal(valueObject(head));
}
