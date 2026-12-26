#include <rupa.h>
#include <sys/stat.h>
#include <unistd.h>
#include <limits.h>

#include "execute_internal.h"
#include "rewrite_internal.h"

/* ============================================================
 * rewrite_module.c — import modul lokal di-inline saat compile
 *
 * Subset: `import a, b as c from ./file` untuk modul lokal (file .rp
 * atau dir/index.rp) dengan export `pub ...`, `export *`, atau
 * `export a, b`. Modul dieksekusi sekali di lokasi import pertama;
 * binding modul memakai prefix nama internal agar tidak bertabrakan
 * dengan program utama. Stdlib (`rupa.*`), namespace, policy, wildcard
 * member, dan re-export dari file lain fallback IR_INTERP.
 * ============================================================ */

typedef struct ModuleExport {
  char *name;
  int kind; /* 0 = function, 1 = value */
  char *funcName;
  int paramCount;
  IRValue *valueSlot;
} ModuleExport;

typedef struct ModuleCacheEntry {
  char *path;
  bool built;
  ModuleExport *exports;
  int count;
  /* Export hasil `export * from ./file` (langsung atau di dalam namespace). */
  ModuleExport *extras;
  int extraCount;
  /* Nama namespace bila modul mendefinisikan `namespace N { ... }`. */
  char *nsAlias;
} ModuleCacheEntry;

typedef struct ModuleName {
  char *name;
  int kind; /* 0 = function, 1 = value, 2 = unsupported (class/struct/enum) */
  bool pub;
} ModuleName;

typedef struct ModuleNamespaceMember {
  char *key; /* "alias.member" */
  char *funcName;
} ModuleNamespaceMember;

struct ModuleState {
  ModuleCacheEntry *entries;
  int count;
  int cap;
  int nextId;
  char **loading;
  int loadingCount;
  int loadingCap;
  ModuleNamespaceMember *nsMembers;
  int nsCount;
  int nsCap;
};

static _Thread_local bool g_wasmStdlib = false;

void rewriteSetWasmStdlib(bool enabled) { g_wasmStdlib = enabled; }
bool rewriteWasmStdlibEnabled(void) { return g_wasmStdlib; }

static bool moduleFileExists(const char *path);
static bool moduleStartsWith(const char *s, const char *p);
static void moduleDirOf(const char *path, char *out, size_t cap);

static ModuleState *moduleStateOf(IRBuilder *b) {
  if (!b->moduleState) b->moduleState = gccalloc(1, sizeof(ModuleState));
  return (ModuleState *)b->moduleState;
}

static bool moduleResolveWasmShim(const char *source, char *out, size_t cap) {
  if (!moduleStartsWith(source, "rupa.")) return false;
  const char *pkg = source + 5;
  if (!*pkg || strchr(pkg, '/')) return false;
  const char *idx = stdlibFindModule(pkg);
  if (!idx || !*idx) return false;
  char dir[PATH_MAX * 2];
  moduleDirOf(idx, dir, sizeof(dir));
  char buf[PATH_MAX * 3];
  snprintf(buf, sizeof(buf), "%s/wasm.rp", dir);
  if (!moduleFileExists(buf)) return false;
  size_t len = strlen(buf);
  if (!out || cap == 0 || len + 1 > cap) return false;
  memcpy(out, buf, len + 1);
  return true;
}

bool moduleNamespaceLookup(IRBuilder *b, const char *alias, const char *member,
                           const char **funcOut) {
  if (!b || !b->moduleState || !alias || !member) return false;
  ModuleState *ms = (ModuleState *)b->moduleState;
  char key[512];
  snprintf(key, sizeof(key), "%s.%s", alias, member);
  for (int i = 0; i < ms->nsCount; i++)
    if (ms->nsMembers[i].key && !strcmp(ms->nsMembers[i].key, key)) {
      if (funcOut) *funcOut = ms->nsMembers[i].funcName;
      return true;
    }
  return false;
}

static bool moduleNamespaceBind(IRBuilder *b, const char *alias, ModuleCacheEntry *ce) {
  if (!alias || !*alias || !ce) return false;
  ModuleState *ms = moduleStateOf(b);
  int bound = 0;
  for (int i = 0; i < ce->count; i++) {
    ModuleExport *me = &ce->exports[i];
    if (me->kind != 0 || !me->name || !me->funcName) continue;
    char key[512];
    snprintf(key, sizeof(key), "%s.%s", alias, me->name);
    bool exists = false;
    for (int k = 0; k < ms->nsCount; k++)
      if (ms->nsMembers[k].key && !strcmp(ms->nsMembers[k].key, key)) {
        ms->nsMembers[k].funcName = gcstrdup(me->funcName);
        exists = true;
        break;
      }
    if (exists) {
      bound++;
      continue;
    }
    if (ms->nsCount >= ms->nsCap) {
      ms->nsCap = ms->nsCap ? ms->nsCap * 2 : 8;
      ms->nsMembers = gcrealloc(ms->nsMembers,
                                sizeof(ModuleNamespaceMember) * (size_t)ms->nsCap);
      if (!ms->nsMembers) return false;
    }
    ms->nsMembers[ms->nsCount].key = gcstrdup(key);
    ms->nsMembers[ms->nsCount].funcName = gcstrdup(me->funcName);
    ms->nsCount++;
    bound++;
  }
  return bound > 0;
}

static bool moduleFileExists(const char *path) {
  struct stat st;
  return path && stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

static bool moduleStartsWith(const char *s, const char *p) {
  return s && p && strncmp(s, p, strlen(p)) == 0;
}

static void moduleDirOf(const char *path, char *out, size_t cap) {
  if (!path || !*path) {
    snprintf(out, cap, ".");
    return;
  }
  const char *slash = strrchr(path, '/');
  if (!slash) {
    snprintf(out, cap, ".");
    return;
  }
  size_t len = (size_t)(slash - path);
  if (len == 0) {
    snprintf(out, cap, "/");
    return;
  }
  if (len >= cap) len = cap - 1;
  memcpy(out, path, len);
  out[len] = '\0';
}

static bool moduleTryCandidate(const char *dir, const char *rel, bool addRp, char *out,
                               size_t cap) {
  char buf[PATH_MAX * 2];
  if (rel && *rel) snprintf(buf, sizeof(buf), "%s/%s%s", dir, rel, addRp ? ".rp" : "");
  else snprintf(buf, sizeof(buf), "%s%s", dir, addRp ? ".rp" : "");
  if (!moduleFileExists(buf)) return false;
  snprintf(out, cap, "%s", buf);
  return true;
}

/* Resolusi path lokal: relatif terhadap file aktif. Mendukung `./a`,
 * `./a.b` (a/b.rp, a/b/index.rp, a/index.rp), `./dir/a.rp`, absolut. */
static bool moduleResolvePath(const char *source, const char *fromPath, char *out, size_t cap) {
  if (!source || !*source) return false;
  bool local = moduleStartsWith(source, "./") || moduleStartsWith(source, "../") ||
               source[0] == '/';
  if (!local) return false;

  if (source[0] == '/') {
    if (moduleFileExists(source)) {
      snprintf(out, cap, "%s", source);
      return true;
    }
    char buf[PATH_MAX * 2];
    snprintf(buf, sizeof(buf), "%s.rp", source);
    if (moduleFileExists(buf)) {
      snprintf(out, cap, "%s", buf);
      return true;
    }
    snprintf(buf, sizeof(buf), "%s/index.rp", source);
    if (moduleFileExists(buf)) {
      snprintf(out, cap, "%s", buf);
      return true;
    }
    return false;
  }

  char dir[PATH_MAX];
  moduleDirOf(fromPath, dir, sizeof(dir));
  int ups = 0;
  const char *rest = source;
  while (moduleStartsWith(rest, "../")) {
    ups++;
    rest += 3;
  }
  if (moduleStartsWith(rest, "./")) rest += 2;

  /* Path dengan '/' atau berakhiran .rp: langsung file lalu index. */
  if (strchr(rest, '/') || (strlen(rest) > 3 && !strcmp(rest + strlen(rest) - 3, ".rp"))) {
    char joined[PATH_MAX * 2];
    joined[0] = '\0';
    for (int i = 0; i < ups; i++) strcat(joined, "../");
    strcat(joined, rest);
    if (moduleTryCandidate(dir, joined, false, out, cap)) return true;
    if (strlen(joined) <= 3 || strcmp(joined + strlen(joined) - 3, ".rp")) {
      if (moduleTryCandidate(dir, joined, true, out, cap)) return true;
    }
    char buf[PATH_MAX * 2];
    snprintf(buf, sizeof(buf), "%s/index.rp", joined);
    return moduleTryCandidate(dir, buf, false, out, cap);
  }

  /* Dotted path: a.b.c → a/b/c.rp | a/b/c/index.rp | a/b/index.rp */
  char joined[PATH_MAX * 2];
  size_t jlen = 0;
  for (int i = 0; i < ups && jlen + 4 < sizeof(joined); i++) {
    memcpy(joined + jlen, "../", 3);
    jlen += 3;
  }
  for (const char *p = rest; *p && jlen + 2 < sizeof(joined); p++)
    joined[jlen++] = *p == '.' ? '/' : *p;
  joined[jlen] = '\0';
  if (moduleTryCandidate(dir, joined, true, out, cap)) return true;

  char idx[PATH_MAX * 2 + 16];
  snprintf(idx, sizeof(idx), "%s/index.rp", joined);
  if (moduleTryCandidate(dir, idx, false, out, cap)) return true;

  /* Tree navigation: a.b → dir/a/index.rp */
  char *last = strrchr(joined, '/');
  if (last && strcmp(last, "/..")) {
    *last = '\0';
    snprintf(idx, sizeof(idx), "%s/index.rp", joined);
    if (moduleTryCandidate(dir, idx, false, out, cap)) return true;
  }
  return false;
}

static Node *moduleParseFile(const char *path) {
  State *state = createGlobalState(10, false);
  if (!state || !state->buffer) return NULL;
  clearReplState(state->repl);
  clearInput(state->input);
  clearStateToken(state->tokens);
  clearStateContext(state->context);
  state->size = 0;
  if (!readfile(path, state->buffer)) return NULL;
  addToHistory(state);
  addToInput(state);
  lexer(state);
  Token *tokens = state->tokens;
  Flags *flags = state->input->flags;
  if (!tokens || tokens->length == 0 || (flags && flags->isWaiting)) return NULL;
  Request request = createRequest(tokens, 10);
  Node *node = processGenerate(&request);
  if (!node || node->length <= 0) return NULL;
  return node;
}

static int moduleFindRoot(Node *node) {
  if (!node) return -1;
  for (int i = 0; i < node->length; i++)
    if (node->ast[i].type == NODE_PROGRAM) return i;
  return -1;
}

/* Kumpulkan nama top-level modul + status pub/kind. */
static void moduleCollectNames(Node *node, int root, ModuleName **out, int *outCount) {
  *out = NULL;
  *outCount = 0;
  if (!node || root < 0 || root >= node->length) return;
  AstNode *prog = &node->ast[root];
  if (prog->type != NODE_PROGRAM) return;
  int cap = 0;
  for (AstDeclaration *d = prog->program.declarations; d; d = d->next) {
    int id = d->nodeId;
    if (id < 0 || id >= node->length) continue;
    AstNode *a = &node->ast[id];
    const char *name = NULL;
    int kind = 1;
    bool pub = false;
    if (a->type == NODE_FUNCTION_DECL) {
      name = nodeName(node, a->function.name);
      kind = 0;
      pub = a->function.isPub;
    } else if (a->type == NODE_ASSIGN) {
      name = nodeName(node, a->assign.target);
      kind = 1;
      pub = a->assign.isPub;
    } else if (a->type == NODE_CLASS_DECL) {
      name = nodeName(node, a->asClass.name);
      kind = 2;
      pub = a->asClass.isPub;
    } else if (a->type == NODE_STRUCT_DECL) {
      name = nodeName(node, a->asStruct.name);
      kind = 2;
    } else if (a->type == NODE_ENUM_DECL) {
      name = nodeName(node, a->asEnum.name);
      kind = 2;
    } else {
      continue;
    }
    if (!name) continue;
    if (*outCount >= cap) {
      cap = cap ? cap * 2 : 8;
      ModuleName *grown = gcrealloc(*out, sizeof(*grown) * (size_t)cap);
      if (!grown) return;
      *out = grown;
    }
    ModuleName *m = &(*out)[(*outCount)++];
    m->name = gcstrdup(name);
    m->kind = kind;
    m->pub = pub;
  }
}

typedef struct ExportNameList {
  char **names;
  int count;
} ExportNameList;

static bool exportListHas(ExportNameList *l, const char *name) {
  for (int i = 0; i < l->count; i++)
    if (!strcmp(l->names[i], name)) return true;
  return false;
}

static void exportListAdd(ExportNameList *l, const char *name) {
  if (!name || exportListHas(l, name)) return;
  l->names = gcrealloc(l->names, sizeof(char *) * (size_t)(l->count + 1));
  l->names[l->count++] = gcstrdup(name);
}

/* Tentukan daftar nama export yang didukung dari AST modul. Return false
 * bila modul memakai fitur export di luar subset. */
static bool moduleComputeExportNames(Node *node, int root, ModuleName *all, int allCount,
                                     ExportNameList *out) {
  if (!node || root < 0 || root >= node->length) return false;
  AstNode *prog = &node->ast[root];
  if (prog->type != NODE_PROGRAM) return false;
  bool hasExportDecl = false;
  bool hasPub = false;
  for (int i = 0; i < allCount; i++) {
    if (all[i].kind == 2) continue;
    if (all[i].pub) hasPub = true;
  }
  for (AstDeclaration *d = prog->program.declarations; d; d = d->next) {
    int id = d->nodeId;
    if (id < 0 || id >= node->length) continue;
    AstNode *a = &node->ast[id];
    if (a->type != NODE_MOD) continue;
    if (a->mod.type == NamespaceDecl) {
      /* namespace/re-export hanya di-inline untuk target WASM; IR
       * interpreter tetap memakai trampoline AST. */
      if (!g_wasmStdlib) return false;
      continue;
    }
    if (a->mod.type != ExportDecl) continue;
    if (a->mod.policyCount > 0) return false;
    if (a->mod.source && a->mod.source[0]) {
      if (!g_wasmStdlib) return false;
      continue; /* re-export: saat inline */
    }
    if (a->mod.entryCount == 0) continue;
    hasExportDecl = true;
    for (int k = 0; k < a->mod.entryCount; k++) {
      AstModEntry *e = &a->mod.entries[k];
      if (e->type == MOD_WILD) {
        for (int j = 0; j < allCount; j++)
          if (all[j].kind != 2) exportListAdd(out, all[j].name);
      } else if (e->type == MOD_ID && e->name) {
        exportListAdd(out, e->name);
      } else {
        return false;
      }
    }
  }
  if (!hasExportDecl) {
    if (hasPub) {
      for (int i = 0; i < allCount; i++)
        if (all[i].pub && all[i].kind != 2) exportListAdd(out, all[i].name);
    } else {
      for (int i = 0; i < allCount; i++)
        if (all[i].kind != 2) exportListAdd(out, all[i].name);
    }
  }
  return true;
}

static IRFunction *moduleFindFunction(IRBuilder *b, const char *name) {
  for (IRFunction *f = b->module->first_function; f; f = f->next)
    if (f->name && !strcmp(f->name, name)) return f;
  return NULL;
}

static ModuleCacheEntry *moduleCacheFind(ModuleState *ms, const char *path) {
  for (int i = 0; i < ms->count; i++)
    if (!strcmp(ms->entries[i].path, path)) return &ms->entries[i];
  return NULL;
}

static bool moduleIsLoading(ModuleState *ms, const char *path) {
  for (int i = 0; i < ms->loadingCount; i++)
    if (!strcmp(ms->loading[i], path)) return true;
  return false;
}

static void modulePushLoading(ModuleState *ms, const char *path) {
  if (ms->loadingCount >= ms->loadingCap) {
    int next = ms->loadingCap ? ms->loadingCap * 2 : 8;
    char **grown = gcrealloc(ms->loading, sizeof(char *) * (size_t)next);
    if (!grown) return;
    ms->loading = grown;
    ms->loadingCap = next;
  }
  ms->loading[ms->loadingCount++] = gcstrdup(path);
}

static void modulePopLoading(ModuleState *ms) {
  if (ms->loadingCount > 0) ms->loadingCount--;
}

/* Buat wrapper function bernama wrapperName yang memanggil target. */
static bool moduleEnsureWrapper(IRBuilder *b, const char *wrapperName, const char *target,
                                int paramCount) {
  if (moduleFindFunction(b, wrapperName)) return true;
  IRFunction *savedFn = b->function;
  IRBlock *savedBlock = b->block;
  ScopeMap *savedScopes = b->scopes;
  ClassInfo *savedClass = b->currentClass;

  IRFunction *wf = irFunctionCreate(b->module, wrapperName, NULL);
  if (!wf) return false;
  b->function = wf;
  b->block = irBlockCreate(wf, "entry");
  b->scopes = NULL;
  b->currentClass = NULL;

  IRValue **args = NULL;
  if (paramCount > 0) {
    args = gccalloc((size_t)paramCount, sizeof(IRValue *));
    for (int i = 0; i < paramCount; i++) {
      char pname[32];
      snprintf(pname, sizeof(pname), "__p%d", i);
      IRValue *p = irParam(nullType(), pname);
      args[i] = p;
      size_t slot = wf->param_count;
      IRValue **grown = gcrealloc(wf->params, sizeof(IRValue *) * (slot + 1));
      bool *cflags = gcrealloc(wf->param_const, sizeof(bool) * (slot + 1));
      if (grown && cflags) {
        grown[slot] = p;
        cflags[slot] = false;
        wf->params = grown;
        wf->param_const = cflags;
        wf->param_count = slot + 1;
      }
    }
  }
  IRValue *res = irTemp(nullType());
  irEmit(b->block, irCall(res, irFunctionValue(nullType(), target), args, (size_t)paramCount));
  irEmit(b->block, irReturn(res));

  b->function = savedFn;
  b->block = savedBlock;
  b->scopes = savedScopes;
  b->currentClass = savedClass;
  return true;
}

/* Inline modul: bangun body modul di scope terpisah + cache export. */
static ModuleCacheEntry *moduleInline(IRBuilder *b, const char *path, Node *modNode);
static bool moduleLookupExport(ModuleCacheEntry *ce, const char *name, ModuleExport **out);

static void moduleExtraAdd(ModuleCacheEntry *ce, const ModuleExport *src) {
  for (int i = 0; i < ce->extraCount; i++)
    if (!strcmp(ce->extras[i].name, src->name)) return;
  ce->extras = gcrealloc(ce->extras, sizeof(ModuleExport) * (size_t)(ce->extraCount + 1));
  ModuleExport *dst = &ce->extras[ce->extraCount++];
  *dst = *src;
  dst->name = gcstrdup(src->name);
  if (src->funcName) dst->funcName = gcstrdup(src->funcName);
}

/* Inline satu deklarasi re-export `export * from ./child` (atau `export a
 * from ./child`) dan salin export child ke daftar export modul ini. Return
 * false bila target/fiturnya di luar subset. */
static bool moduleInlineReexportOne(IRBuilder *b, AstNode *decl, const char *path,
                                    ModuleCacheEntry *ce) {
  const char *source = decl->mod.source;
  if (!source || !source[0]) return false;
  if (!(moduleStartsWith(source, "./") || moduleStartsWith(source, "../") ||
        source[0] == '/'))
    return false;
  char childPath[PATH_MAX * 2];
  if (!moduleResolvePath(source, path, childPath, sizeof(childPath))) return false;
  Node *childNode = moduleParseFile(childPath);
  if (!childNode) return false;
  ModuleCacheEntry *child = moduleInline(b, childPath, childNode);
  if (!child) return false;
  if (decl->mod.entryCount == 0) {
    for (int k = 0; k < child->count; k++) moduleExtraAdd(ce, &child->exports[k]);
    return true;
  }
  for (int i = 0; i < decl->mod.entryCount; i++) {
    AstModEntry *e = &decl->mod.entries[i];
    if (e->type == MOD_WILD) {
      for (int k = 0; k < child->count; k++) moduleExtraAdd(ce, &child->exports[k]);
    } else if (e->type == MOD_ID && e->name) {
      ModuleExport *me = NULL;
      if (!moduleLookupExport(child, e->name, &me)) return false;
      moduleExtraAdd(ce, me);
    } else {
      return false;
    }
  }
  return true;
}

/* `export * from ./x` tingkat modul atau `namespace N { export ... }`. */
static bool moduleInlineReexports(IRBuilder *b, Node *modNode, AstNode *modAst,
                                  const char *path, ModuleCacheEntry *ce) {
  if (!b || !modNode || !modAst || !ce) return false;
  if (modAst->mod.type == NamespaceDecl) {
    const char *ns = modAst->mod.source;
    if (ns && ns[0] && !ce->nsAlias) ce->nsAlias = gcstrdup(ns);
    int body = modAst->mod.body;
    if (body < 0 || body >= modNode->length) return false;
    AstNode *blk = &modNode->ast[body];
    if (blk->type != NODE_BLOCK) return false;
    bool ok = true;
    for (int i = 0; i < blk->block.length; i++) {
      int sid = blk->block.statements[i];
      if (sid < 0 || sid >= modNode->length) continue;
      AstNode *st = &modNode->ast[sid];
      if (st->type != NODE_MOD || st->mod.type != ExportDecl) {
        ok = false;
        break;
      }
      if (st->mod.policyCount > 0) {
        ok = false;
        break;
      }
      if (st->mod.source && st->mod.source[0] &&
          !moduleInlineReexportOne(b, st, path, ce)) {
        ok = false;
        break;
      }
      /* export lokal di dalam namespace: nama-nama sudah ikut exportNames */
    }
    return ok;
  }
  return moduleInlineReexportOne(b, modAst, path, ce);
}

static ModuleCacheEntry *moduleInline(IRBuilder *b, const char *path, Node *modNode) {
  ModuleState *ms = moduleStateOf(b);
  ModuleCacheEntry *ce = moduleCacheFind(ms, path);
  if (ce) return ce->built ? ce : NULL;

  modulePushLoading(ms, path);
  int root = moduleFindRoot(modNode);
  if (root < 0) {
    modulePopLoading(ms);
    return NULL;
  }

  ModuleName *all = NULL;
  int allCount = 0;
  moduleCollectNames(modNode, root, &all, &allCount);
  ExportNameList exportNames = {0};
  bool okExports = moduleComputeExportNames(modNode, root, all, allCount, &exportNames);

  /* Class/struct/enum top-level di modul: registry class global per
   * compiler belum di-prefix, jadi tolak agar tidak salah kode. */
  for (int i = 0; i < allCount && okExports; i++)
    if (all[i].kind == 2) {
      /* enum sudah di-lower aman; class/struct tetap ditolak. */
      bool isClassOrStruct = false;
      AstNode *prog = &modNode->ast[root];
      for (AstDeclaration *d = prog->program.declarations; d; d = d->next) {
        int id = d->nodeId;
        if (id < 0 || id >= modNode->length) continue;
        AstNode *a = &modNode->ast[id];
        if ((a->type == NODE_CLASS_DECL || a->type == NODE_STRUCT_DECL)) {
          const char *n = a->type == NODE_CLASS_DECL ? nodeName(modNode, a->asClass.name)
                                                     : nodeName(modNode, a->asStruct.name);
          if (n && !strcmp(n, all[i].name)) isClassOrStruct = true;
        }
      }
      if (isClassOrStruct) okExports = false;
    }
  if (!okExports) {
    modulePopLoading(ms);
    return NULL;
  }

  /* Siapkan entry cache. */
  if (ms->count >= ms->cap) {
    ms->cap = ms->cap ? ms->cap * 2 : 8;
    ms->entries = gcrealloc(ms->entries, sizeof(ModuleCacheEntry) * (size_t)ms->cap);
  }
  ce = &ms->entries[ms->count++];
  memset(ce, 0, sizeof(*ce));
  ce->path = gcstrdup(path);
  ce->built = false;

  /* Simpan state builder, pasang scope + prefix modul. */
  Node *savedAst = b->astRef;
  IRValue **savedOps = b->ops;
  int savedOpCap = b->opCap, savedOpLen = b->opLen;
  const char *savedPrefix = b->namePrefix;
  const char *savedSource = b->sourcePath;
  ClassInfo *savedClass = b->currentClass;
  int savedMainClassLen = b->mainClass ? 1 : 0;
  (void)savedMainClassLen;

  char prefix[64];
  snprintf(prefix, sizeof(prefix), "__m%d_", ms->nextId++);
  b->astRef = modNode;
  b->ops = NULL;
  b->opCap = 0;
  b->opLen = 0;
  b->namePrefix = gcstrdup(prefix);
  b->sourcePath = gcstrdup(path);
  b->currentClass = NULL;
  char *savedMain = b->mainClass;
  b->mainClass = NULL;

  scopePush(b);
  buildClassScan(b, modNode, root);

  AstNode *prog = &modNode->ast[root];
  bool ok = true;
  for (AstDeclaration *d = prog->program.declarations; d && ok; d = d->next) {
    int id = d->nodeId;
    if (id < 0 || id >= modNode->length) continue;
    AstNode *a = &modNode->ast[id];
    if (a->type == NODE_MOD) {
      if (a->mod.type == ExportDecl) {
        /* export lokal = metadata; re-export = inline child module */
        if (a->mod.source && a->mod.source[0] &&
            !moduleInlineReexports(b, modNode, a, path, ce))
          ok = false;
        continue;
      }
      if (a->mod.type == NamespaceDecl) {
        if (!moduleInlineReexports(b, modNode, a, path, ce)) ok = false;
        continue;
      }
      if (!buildModuleDecl(b, modNode, a, id)) ok = false;
    } else {
      buildStatementValue(b, id);
    }
  }

  /* Kumpulkan export setelah body dibangun (scope modul masih aktif). */
  ModuleExport *exports = NULL;
  int exportCount = 0;
  if (ok) {
    for (int i = 0; i < exportNames.count; i++) {
      const char *en = exportNames.names[i];
      ModuleName *mn = NULL;
      for (int k = 0; k < allCount; k++)
        if (!strcmp(all[k].name, en)) {
          mn = &all[k];
          break;
        }
      if (!mn || mn->kind == 2) {
        ok = false;
        break;
      }
      exports = gcrealloc(exports, sizeof(ModuleExport) * (size_t)(exportCount + 1));
      ModuleExport *me = &exports[exportCount];
      memset(me, 0, sizeof(*me));
      me->name = gcstrdup(en);
      if (mn->kind == 0) {
        char fnName[256];
        snprintf(fnName, sizeof(fnName), "%s%s", prefix, en);
        IRFunction *f = moduleFindFunction(b, fnName);
        if (!f) {
          ok = false;
          break;
        }
        me->kind = 0;
        me->funcName = gcstrdup(fnName);
        me->paramCount = (int)f->param_count;
      } else {
        IRValue *slot = scopeFind(b, en);
        if (!slot) {
          ok = false;
          break;
        }
        me->kind = 1;
        me->valueSlot = slot;
      }
      exportCount++;
    }
    /* Export hasil re-export (`export * from ./child`). */
    for (int i = 0; ok && i < ce->extraCount; i++) {
      ModuleExport *src = &ce->extras[i];
      bool dup = false;
      for (int k = 0; k < exportCount; k++)
        if (!strcmp(exports[k].name, src->name)) dup = true;
      if (dup) continue;
      exports = gcrealloc(exports, sizeof(ModuleExport) * (size_t)(exportCount + 1));
      exports[exportCount] = *src;
      exports[exportCount].name = gcstrdup(src->name);
      if (src->funcName) exports[exportCount].funcName = gcstrdup(src->funcName);
      exportCount++;
    }
  }

  scopePop(b);
  b->astRef = savedAst;
  b->ops = savedOps;
  b->opCap = savedOpCap;
  b->opLen = savedOpLen;
  b->namePrefix = savedPrefix;
  b->sourcePath = savedSource;
  b->currentClass = savedClass;
  b->mainClass = savedMain;
  modulePopLoading(ms);
  if (!ok) return NULL;

  ce->exports = exports;
  ce->count = exportCount;
  ce->built = true;
  return ce;
}

static bool moduleLookupExport(ModuleCacheEntry *ce, const char *name, ModuleExport **out) {
  for (int i = 0; i < ce->count; i++)
    if (!strcmp(ce->exports[i].name, name)) {
      if (out) *out = &ce->exports[i];
      return true;
    }
  return false;
}

bool buildModuleDecl(IRBuilder *b, Node *node, const AstNode *a, int id) {
  (void)id;
  if (!b || !node || !a || a->type != NODE_MOD) return false;
  if (a->mod.type == ExportDecl) {
    /* Export lokal murni metadata export surface (dipindai statis). */
    if (a->mod.source && a->mod.source[0]) return false;
    if (a->mod.policyCount > 0) return false;
    for (int i = 0; i < a->mod.entryCount; i++) {
      AstModEntry *e = &a->mod.entries[i];
      if (e->type == MOD_WILD) continue;
      if (e->type != MOD_ID || e->childrens || e->value) return false;
    }
    return true;
  }
  if (a->mod.type != ImportDecl) return false;
  const char *source = a->mod.source;
  if (!source || !*source) return false;
  if (a->mod.sourceAlias || a->mod.policyCount > 0) return false;
  bool localSource = moduleStartsWith(source, "./") || moduleStartsWith(source, "../") ||
                     source[0] == '/';
  bool wasmShim = false;
  char path[PATH_MAX * 2];
  if (localSource) {
    if (!moduleResolvePath(source, b->sourcePath, path, sizeof(path))) return false;
  } else {
    /* Stdlib `rupa.*` hanya saat target WASM: pakai adapter
     * `rupamod/<pkg>/wasm.rp` yang isinya diturunkan ke IR murni dan/atau
     * memanggil builtin host. */
    if (!g_wasmStdlib) return false;
    if (!strcmp(source, "rupa") && a->mod.entryCount == 1 &&
        a->mod.entries[0].type == MOD_ID && a->mod.entries[0].name) {
      char shimSource[512];
      snprintf(shimSource, sizeof(shimSource), "rupa.%s", a->mod.entries[0].name);
      if (!moduleResolveWasmShim(shimSource, path, sizeof(path))) return false;
    } else if (!moduleResolveWasmShim(source, path, sizeof(path))) {
      return false;
    }
    wasmShim = true;
  }
  for (int i = 0; i < a->mod.entryCount; i++) {
    AstModEntry *e = &a->mod.entries[i];
    if (e->childrens) return false;
    if (e->type == MOD_WILD) {
      /* `import * as m from ./mod` (wildcard namespace) juga untuk modul
       * lokal bila ada alias; tanpa alias tidak ada nama binding. */
      if (!e->key) return false;
      continue;
    }
    if (e->type != MOD_ID || !e->name) return false;
  }

  ModuleState *ms = moduleStateOf(b);
  ModuleCacheEntry *ce = moduleCacheFind(ms, path);
  bool nsImport = false;
  Node *parsed = NULL;
  if (ce && ce->built) {
    /* sudah di-inline sebelumnya; langsung pakai export cache */
    if (a->mod.entryCount == 1 && a->mod.entries[0].type == MOD_ID &&
        !moduleLookupExport(ce, a->mod.entries[0].name, NULL) &&
        (wasmShim || (ce->nsAlias &&
                      !strcmp(ce->nsAlias, a->mod.entries[0].name))))
      nsImport = true;
  } else {
    if (moduleIsLoading(ms, path)) return false;
    parsed = moduleParseFile(path);
    if (!parsed) return false;
    /* Pra-validasi nama export + fitur sebelum emit apa pun. */
    int root = moduleFindRoot(parsed);
    ModuleName *all = NULL;
    int allCount = 0;
    moduleCollectNames(parsed, root, &all, &allCount);
    ExportNameList ex = {0};
    if (!moduleComputeExportNames(parsed, root, all, allCount, &ex)) return false;
    bool hasWildcard = a->mod.entryCount == 1 && a->mod.entries[0].type == MOD_WILD;
    if (hasWildcard) {
      if (!g_wasmStdlib) return false;
      nsImport = true;
    } else if (wasmShim && a->mod.entryCount == 1 && a->mod.entries[0].type == MOD_ID &&
               !exportListHas(&ex, a->mod.entries[0].name)) {
      nsImport = true;
    }
    for (int i = 0; i < a->mod.entryCount; i++) {
      if (nsImport) break;
      const char *want = a->mod.entries[i].name;
      for (int k = 0; k < allCount; k++)
        if (!strcmp(all[k].name, want)) {
          if (all[k].kind == 2) return false;
          break;
        }
    }
    ce = moduleInline(b, path, parsed);
    if (!ce) return false;
    /* Nama dari re-export baru diketahui setelah inline; bila import tunggal
     * cocok dengan nama namespace modul, pakai binding namespace. */
    if (!nsImport && a->mod.entryCount == 1 && a->mod.entries[0].type == MOD_ID &&
        !moduleLookupExport(ce, a->mod.entries[0].name, NULL) && ce->nsAlias &&
        !strcmp(ce->nsAlias, a->mod.entries[0].name))
      nsImport = true;
  }

  if (nsImport) {
    AstModEntry *e = &a->mod.entries[0];
    const char *alias = e->key ? e->key : e->name;
    return moduleNamespaceBind(b, alias, ce);
  }

  for (int i = 0; i < a->mod.entryCount; i++) {
    AstModEntry *e = &a->mod.entries[i];
    const char *localName = e->key ? e->key : e->name;
    ModuleExport *me = NULL;
    if (!localName || !moduleLookupExport(ce, e->name, &me)) return false;
    if (me->kind == 0) {
      char wrapper[512];
      const char *prefix = b->namePrefix ? b->namePrefix : "";
      snprintf(wrapper, sizeof(wrapper), "%s%s", prefix, localName);
      if (!moduleEnsureWrapper(b, wrapper, me->funcName, me->paramCount)) return false;
      scopeBind(b, localName, irFunctionValue(nullType(), wrapper));
    } else {
      IRValue *target = scopeFind(b, localName);
      if (!target) target = newLocal(b, localName);
      irEmit(b->block, irStore(target, me->valueSlot));
    }
  }
  return true;
}
