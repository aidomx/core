#ifndef RUPA_IR_REWRITE_INTERNAL_H
#define RUPA_IR_REWRITE_INTERNAL_H

#include <rupa.h>

/*
 * rewrite_internal.h — kontrak internal antar-unit rewrite (AST -> IR).
 *
 * rewrite.c dipecah menjadi unit kecil (rules.md: modular, jangan
 * membengkak) yang berbagi IRBuilder:
 *   rewrite_scope.c    — scope map (binding nama -> slot IR)
 *   rewrite_builder.c  — core builder: cache, type helper, fold, blok baru
 *   rewrite_flow.c     — control flow: if/loop/case + walker penggunaan id
 *   rewrite_expr.c     — buildNode (ekspresi) + pipeSegments
 *   rewrite_stmt.c     — statement dispatcher + build program/fungsi/assign
 *   rewrite.c          — entry point rewrite()
 *
 * Semua unit include <rupa.h> + header ini; tidak ada state selain
 * g_loop (rewrite_flow.c).
 */

typedef struct IRBuilder IRBuilder;
typedef struct ScopeMap ScopeMap;

/* Registry class/struct untuk lowering ke IR murni (bukan IR_INTERP).
 * Metadata diisi pre-scan deklarasi; method dibangun menjadi IRFunction
 * dengan parameter tersembunyi `this` (indeks 0). */
typedef struct ClassField {
  char *name;
  char *type; /* nama tipe field (number/string/.../struct lain) */
} ClassField;

typedef struct ClassMethod {
  char *name;
  char *irName;
  int declId;     /* node id NODE_FUNCTION_DECL method */
  int userParams; /* jumlah parameter user (tanpa `this`) */
  bool hasInput;  /* parameter bernama `input` */
} ClassMethod;

typedef struct ClassInfo {
  char *name;
  char *parent;
  bool isClass; /* false = struct (hanya metadata field) */
  bool voidClass; /* `Name: void`: construct() tanpa anotasi = void */
  bool unsupported;
  bool methodsBuilt;
  int declId;
  ClassField *fields;
  int fieldCount;
  ClassMethod *methods;
  int methodCount;
  char *created; /* nama method @created, atau NULL */
} ClassInfo;

struct IRBuilder {
  Node *astRef; /* pool AST sumber */
  IRModule *module;
  IRFunction *function;
  IRBlock *block;
  /* Cache operand berdasarkan AST node id supaya subexpression yang
   * sama tidak diturunkan dua kali. */
  IRValue **ops;
  int opCap;
  int opLen;
  /* Nama variable -> IRValue slot (local). Lintas scope dengan marker. */
  ScopeMap *scopes;
  /* Lowering closure (pendekatan B): scope luar yang diintip, flag capture,
   * dan penanda sedang di dalam body closure (nested closure dilarang). */
  ScopeMap *outerScopes;
  bool closureCaptured;
  bool inClosure;
  /* Daftar nama capture untuk closure yang sedang dilower. */
  const char **closureCaptures;
  size_t closureCaptureCount;
  size_t closureCaptureCap;
  /* Lowering class/struct/module. */
  ClassInfo **classes;
  int classCount;
  int classCap;
  ClassInfo *currentClass;
  const char *namePrefix; /* prefix nama slot/fungsi untuk modul di-inline */
  const char *sourcePath; /* file sumber aktif (untuk path import relatif) */
  char *mainClass;        /* nama class `main` yang construct-nya entry point */
  void *moduleState;      /* cache modul + stack loading (rewrite_module.c) */
  void *wrapperNames;     /* daftar wrapper import yang sudah dibuat */
  int wrapperCount;
  int wrapperCap;
};

struct ScopeMap {
  char *name;
  IRValue *value;
  char *type; /* type deklarasi (x: T = ...) — kontrak reassignment */
  ScopeMap *next;
};

/* Konteks loop untuk break/continue (state global di rewrite_flow.c). */
typedef struct LoopCtx {
  IRBuilder *b;
  IRBlock *breakTarget;
  IRBlock *continueTarget;
  struct LoopCtx *parent;
} LoopCtx;

/* ==================== rewrite_scope.c ==================== */

IRValue *scopeFind(IRBuilder *b, const char *name);
void closureRecordCapture(IRBuilder *b, const char *name);
const char *scopeTypeOf(IRBuilder *b, const char *name);
void scopeBind(IRBuilder *b, const char *name, IRValue *value);
void scopeSetType(IRBuilder *b, const char *name, const char *type);
void scopePush(IRBuilder *b);
void scopePop(IRBuilder *b);

/* ==================== rewrite_module.c ==================== */

/* Namespace import modul stdlib WASM (`import dom from rupa.dom`):
 * cari fungsi ekspor `alias.member`. */
/* Target WASM aktif? Dipakai untuk menurunkan metode string/array ke helper
 * host murni (bukan IR_INTERP yang tidak didukung backend WASM). */
bool rewriteWasmStdlibEnabled(void);

bool moduleNamespaceLookup(IRBuilder *b, const char *alias, const char *member,
                           const char **funcOut);

/* ==================== rewrite_builder.c ==================== */

void builderInit(IRBuilder *b, Node *ast, IRModule *module);
IRValue *cacheOp(IRBuilder *b, int id, IRValue *value);
const char *nodeName(Node *node, int id);
IRType *numberType(void);
IRType *boolType(void);
IRType *nullType(void);
IROpcode opcodeFor(const char *op);
int irNumericType(IRValue *v);
IRValue *foldBinary(IROpcode op, IRValue *l, IRValue *r);
IRValue *emitBinary(IRBuilder *b, IROpcode op, IRValue *l, IRValue *r);
IRValue *newLocal(IRBuilder *b, const char *name);
IRBlock *newBlock(IRBuilder *b, const char *prefix);
IRValue *slotValue(IRValue *slot);
const char *annotationTypeName(IRBuilder *b, int typeId);

/* Entry param beranotasi (x: T): validasi T yang dikenal + catat tipe
 * di scope map. `paramValue` harus sudah di-bind via scopeBind. */
void irCheckTypedParam(IRBuilder *b, Node *node, int paramId, const char *pname,
                       IRValue *paramValue);

/* ==================== rewrite_flow.c ==================== */

void buildBreak(void);
void buildContinue(void);
bool astUsesIdentifier(const Node *ast, int id, const char *name);
void buildIf(IRBuilder *b, Node *node, const AstNode *a);
void buildLoop(IRBuilder *b, Node *node, const AstNode *a);
void buildCase(IRBuilder *b, const AstNode *a);

/* ==================== rewrite_expr.c ==================== */

IRValue *buildNode(IRBuilder *b, int id);
int pipeSegments(Node *node, int id, int *segs, int cap);

/* ==================== rewrite_class.c ==================== */

void buildClassScan(IRBuilder *b, Node *node, int programRoot);
ClassInfo *classLookup(IRBuilder *b, const char *name);
const char *irTypeCheckName(IRBuilder *b, const char *typeName);
bool buildClassDecl(IRBuilder *b, Node *node, const AstNode *a, int id);
bool buildNewValue(IRBuilder *b, Node *node, int callId, const AstNode *a,
                   IRValue **out);
bool buildMemberCall(IRBuilder *b, Node *node, int id, const AstNode *a,
                     IRValue **out);
bool buildMainClassEntry(IRBuilder *b);
bool classMemberGet(IRBuilder *b, Node *node, const AstNode *a, IRValue **out);

/* ==================== rewrite_module.c ==================== */

typedef struct ModuleState ModuleState;
bool buildModuleDecl(IRBuilder *b, Node *node, const AstNode *a, int id);

/* ==================== rewrite_stmt.c ==================== */

void buildProgram(IRBuilder *b, Node *node, int root);
void buildFunctionDeclNamed(IRBuilder *b, Node *node, const AstNode *a, const char *name);
void buildFunctionDecl(IRBuilder *b, Node *node, const AstNode *a);
void buildAssign(IRBuilder *b, Node *node, const AstNode *a, int id);
void buildConditionalAssign(IRBuilder *b, Node *node, const AstNode *a);
void buildAnnotation(IRBuilder *b, Node *node, const AstNode *a);
void buildPrint(IRBuilder *b, Node *node, const AstNode *a);
void buildReturn(IRBuilder *b, Node *node, const AstNode *a);
void buildBlock(IRBuilder *b, int id);
IRValue *buildStatementValue(IRBuilder *b, int id);

#endif /* RUPA_IR_REWRITE_INTERNAL_H */
