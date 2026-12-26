#include <rupa.h>
#include "profile.h"

#if defined(RUPA_WINDOWS)
#include <io.h>
#endif

/* ---- Argumen program (`rupa file.rp x y`) ----
 * Disimpan sebagai pointer ke argv proses dan dibaca runnerBindArgs saat
 * env eksekusi dibuat. Nilainya tidak berubah selama satu run. */
static int g_program_argc = 0;
static int g_program_argcap = 0;
static const char **g_program_args = NULL;

void runnerSetProgramArgs(const char *const *args, int count) {
  int n = count > 0 ? count : 0;
  if (n > g_program_argcap) {
    const char **grown = realloc(g_program_args, (size_t)n * sizeof(*grown));
    if (!grown) {
      g_program_argc = 0;
      return;
    }
    g_program_args = grown;
    g_program_argcap = n;
  }
  g_program_argc = n;
  for (int i = 0; i < n; i++) g_program_args[i] = args[i];
}

int runnerProgramArgCount(void) { return g_program_argc; }

const char *runnerProgramArg(int index) {
  if (index < 0 || index >= g_program_argc) return NULL;
  return g_program_args[index];
}

void runnerBindArgs(RuntimeEnv *env) {
  if (!env) return;
  semSet(env, "RUPA_ARGC", valueNumber(g_program_argc));
  RuntimeValue *items = gccalloc((size_t)(g_program_argc > 0 ? g_program_argc : 1),
                                 sizeof(*items));
  if (!items) return;
  for (int i = 0; i < g_program_argc; i++)
    items[i] = valueString(gcstrdup(g_program_args[i]));
  semSet(env, "RUPA_ARGS", valueArray(items, g_program_argc));
}

/* Posisi (offset di source) delimiter pembuka terakhir yang belum ditutup,
 * atau -1 bila tidak ada. Dipakai agar error "incomplete input" menunjuk
 * baris blok yang belum ditutup, bukan EOF. */
static int runnerLastUnmatchedOpen(Token *tokens) {
  if (!tokens || !tokens->data) return -1;
  int stackPos[1024];
  unsigned char stackType[1024];
  int depth = 0;
  for (int i = 0; i < tokens->length; i++) {
    TokenType t = tokens->data[i].type;
    if (t == LBRACE || t == LBLOCK || t == LPAREN) {
      if (depth < 1024) {
        stackPos[depth] = tokens->data[i].row;
        stackType[depth] = (unsigned char)t;
        depth++;
      }
    } else if (t == RBRACE || t == RBLOCK || t == RPAREN) {
      TokenType want = (t == RBRACE) ? LBRACE : (t == RBLOCK) ? LBLOCK : LPAREN;
      if (depth > 0 && stackType[depth - 1] == (unsigned char)want) depth--;
    }
  }
  return depth > 0 ? stackPos[depth - 1] : -1;
}

/* Apakah program punya `class main`? Class main adalah entry point (sama
 * seperti function main), tetapi jalur IR hanya mengenal function main.
 * Runner memakai jalur AST interpreter untuk kasus ini agar construct()
 * class main tetap dijalankan. */
static bool runnerHasClassMain(Node *node) {
  if (!node) return false;
  int root = -1;
  for (int i = 0; i < node->length; i++)
    if (node->ast[i].type == NODE_PROGRAM) {
      root = i;
      break;
    }
  if (root < 0) return false;
  for (AstDeclaration *d = node->ast[root].program.declarations; d; d = d->next) {
    AstNode *a = &node->ast[d->nodeId];
    if (a->type != NODE_CLASS_DECL) continue;
    int nameId = a->asClass.name;
    if (nameId < 0 || nameId >= node->length) continue;
    AstNode *n = &node->ast[nameId];
    const char *name = n->type == NODE_IDENTIFIER     ? n->identifier.name
                       : n->type == NODE_LITERAL_ID ? n->string.value
                                                    : NULL;
    if (name && !strcmp(name, "main")) return true;
  }
  return false;
}

/* "-3", "-3.5", "-.5" adalah argumen program, bukan opsi CLI. */
static bool runnerLooksNumericArg(const char *token) {
  if (!token || token[0] != '-' || !token[1]) return false;
  const char *p = token + 1;
  if (*p == '.') p++;
  if (!isdigit((unsigned char)*p)) return false;
  while (isdigit((unsigned char)*p)) p++;
  if (*p == '.') {
    p++;
    while (isdigit((unsigned char)*p)) p++;
  }
  return *p == '\0';
}

/* Flag compiler C yang boleh diteruskan saat `rupa <file> -o <bin>`. */
static bool runnerIsCompileFlag(const char *token) {
  static const char *const flags[] = {"-O0", "-O1", "-O2", "-O3", "-Os", "-Og", "-g"};
  if (!token) return false;
  for (size_t i = 0; i < sizeof(flags) / sizeof(flags[0]); i++)
    if (strcmp(token, flags[i]) == 0) return true;
  return false;
}

typedef struct {
  char *path;
  char *content;
  size_t length;
  time_t mtime;
  long mtime_nsec;
  off_t size;
} FileCache;

static FileCache *fileCaches = NULL;
static int fileCacheCount = 0;

typedef struct {
  double total;
  double cache;
  double load;
  double lex;
  double parse;
  double rewrite;
  double execute;
  bool cacheHit;
} ProfileStats;

static ProfileStats *activeProfile = NULL;

static double profileNow(void) {
#if defined(_WIN32)
  return (double)clock() / (double)CLOCKS_PER_SEC;
#else
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec + (double)ts.tv_nsec / 1000000000.0;
#endif
}

static void profileAdd(double *slot, double start) {
  if (activeProfile && slot) *slot += profileNow() - start;
}

/* --- Suppress stdout untuk mode profile (silent, hanya laporan) ---
 * Program yang diukur tetap dieksekusi penuh (print, dll), tetapi
 * outputnya dialihkan ke /dev/null (NUL di Windows) supaya laporan
 * profiler bersih. stderr dibiarkan: error runtime tetap terlihat. */
static int g_savedStdout = -1;

static void runnerStdoutSuppress(void) {
  fflush(stdout);
#if defined(RUPA_WINDOWS)
  g_savedStdout = _dup(_fileno(stdout));
  int devnull = _open("NUL", _O_WRONLY);
#else
  g_savedStdout = dup(fileno(stdout));
  int devnull = open("/dev/null", O_WRONLY);
#endif
  if (devnull >= 0) {
    if (g_savedStdout >= 0)
#if defined(RUPA_WINDOWS)
      _dup2(devnull, _fileno(stdout));
#else
      dup2(devnull, fileno(stdout));
#endif
#if defined(RUPA_WINDOWS)
    _close(devnull);
#else
    close(devnull);
#endif
  }
}

static void runnerStdoutRestore(void) {
  if (g_savedStdout < 0) return;
  fflush(stdout);
#if defined(RUPA_WINDOWS)
  _dup2(g_savedStdout, _fileno(stdout));
  _close(g_savedStdout);
#else
  dup2(g_savedStdout, fileno(stdout));
  close(g_savedStdout);
#endif
  g_savedStdout = -1;
}

/* Jalankan run(paths) dengan stdout dialihkan ke file outPath — dipakai
 * test_codegen untuk membandingkan output interpreter vs binary hasil
 * backend C. Return status run(). */
int runnerCaptureStdoutTo(const char *outPath, const char *paths[], int length) {
  fflush(stdout);
#if defined(RUPA_WINDOWS)
  int saved = _dup(_fileno(stdout));
  int out = _open(outPath, _O_WRONLY | _O_CREAT | _O_TRUNC, _S_IREAD | _S_IWRITE);
#else
  int saved = dup(fileno(stdout));
  int out = open(outPath, O_WRONLY | O_CREAT | O_TRUNC, 0644);
#endif
  if (saved < 0) return 1;
  if (out < 0) {
    close(saved);
    return 1;
  }
#if defined(RUPA_WINDOWS)
  _dup2(out, _fileno(stdout));
  _close(out);
#else
  dup2(out, fileno(stdout));
  close(out);
#endif

  int status = run(paths, length);
  fflush(stdout);

#if defined(RUPA_WINDOWS)
  _dup2(saved, _fileno(stdout));
  _close(saved);
#else
  dup2(saved, fileno(stdout));
  close(saved);
#endif
  return status;
}

/* stderr: disuppress HANYA saat warmup — error (lexer/parser/runtime)
 * sudah tercetak measured run; tanpa ini laporan dobel. */
static int g_savedStderr = -1;

static void runnerStderrSuppress(void) {
  fflush(stderr);
#if defined(RUPA_WINDOWS)
  g_savedStderr = _dup(_fileno(stderr));
  int devnull = _open("NUL", _O_WRONLY);
#else
  g_savedStderr = dup(fileno(stderr));
  int devnull = open("/dev/null", O_WRONLY);
#endif
  if (devnull >= 0) {
    if (g_savedStderr >= 0)
#if defined(RUPA_WINDOWS)
      _dup2(devnull, _fileno(stderr));
#else
      dup2(devnull, fileno(stderr));
#endif
#if defined(RUPA_WINDOWS)
    _close(devnull);
#else
    close(devnull);
#endif
  }
}

static void runnerStderrRestore(void) {
  if (g_savedStderr < 0) return;
  fflush(stderr);
#if defined(RUPA_WINDOWS)
  _dup2(g_savedStderr, _fileno(stderr));
  _close(g_savedStderr);
#else
  dup2(g_savedStderr, fileno(stderr));
  close(g_savedStderr);
#endif
  g_savedStderr = -1;
}

static void profilePrint(const char *path, int status, const ProfileStats *p) {
  double total = p ? p->total : 0.0;
  printf("Rupa Profiler v1.0\n\n");
  printf("File       : %s\n", path ? path : "-");
  printf("Status     : %s\n", status == 0 ? "ok" : "failed");
  printf("Cache      : %s\n\n", p && p->cacheHit ? "hit" : "miss");
  printf("STAGE          TIME        %%\n");
  printf("--------------------------------\n");
  if (p) {
    printf("cache        %8.3f ms  %5.1f%%\n", p->cache * 1000.0, total > 0 ? p->cache / total * 100.0 : 0.0);
    printf("load         %8.3f ms  %5.1f%%\n", p->load * 1000.0, total > 0 ? p->load / total * 100.0 : 0.0);
    printf("lexer        %8.3f ms  %5.1f%%\n", p->lex * 1000.0, total > 0 ? p->lex / total * 100.0 : 0.0);
    printf("parser       %8.3f ms  %5.1f%%\n", p->parse * 1000.0, total > 0 ? p->parse / total * 100.0 : 0.0);
    printf("rewrite      %8.3f ms  %5.1f%%\n", p->rewrite * 1000.0, total > 0 ? p->rewrite / total * 100.0 : 0.0);
    printf("execute      %8.3f ms  %5.1f%%\n", p->execute * 1000.0, total > 0 ? p->execute / total * 100.0 : 0.0);
    printf("--------------------------------\n");
    printf("total        %8.3f ms  100.0%%\n", total * 1000.0);
  }
}

static int isDirectory(const char *path) {
  struct stat st;
  if (stat(path, &st) != 0) return 0;
  return S_ISDIR(st.st_mode);
}

static long getMtimeNsec(const struct stat *st) {
#if defined(__APPLE__)
  return st->st_mtimespec.tv_nsec;
#elif defined(_WIN32)
  return 0;
#else
  return st->st_mtim.tv_nsec;
#endif
}

static FileCache *findFileCache(const char *path) {
  for (int i = 0; i < fileCacheCount; i++) {
    if (strcmp(fileCaches[i].path, path) == 0)
      return &fileCaches[i];
  }

  return NULL;
}

static int loadCachedFile(const char *path, Buffer *buffer) {
  struct stat st;

  if (stat(path, &st) != 0)
    return 0;

  FileCache *cache = findFileCache(path);

  /*
   * File belum berubah:
   * tidak perlu menyentuh disk untuk membaca ulang isinya.
   */
  if (cache &&
      cache->mtime == st.st_mtime &&
      cache->mtime_nsec == getMtimeNsec(&st) &&
      cache->size == st.st_size) {

    if (!bufferReserve(buffer, cache->length + 1))
      return 0;

    memcpy(buffer->value, cache->content, cache->length);
    buffer->value[cache->length] = '\0';
    buffer->length = (int)cache->length;

    return 1;
  }

  /*
   * File baru atau berubah.
   */
  if (!readfile(path, buffer))
    return 0;

  if (!cache) {
    FileCache *next = realloc(
      fileCaches,
      sizeof(FileCache) * (fileCacheCount + 1)
    );

    if (!next)
      return 0;

    fileCaches = next;
    cache = &fileCaches[fileCacheCount++];

    memset(cache, 0, sizeof(*cache));

    cache->path = strdup(path);
    if (!cache->path)
      return 0;
  }

  char *content = realloc(cache->content, (size_t)buffer->length + 1);
  if (!content)
    return 0;

  cache->content = content;
  cache->length = (size_t)buffer->length;

  memcpy(cache->content, buffer->value, cache->length);
  cache->content[cache->length] = '\0';

  cache->mtime = st.st_mtime;
  cache->mtime_nsec = getMtimeNsec(&st);
  cache->size = st.st_size;

  return 1;
}

int run(const char *paths[], int length) {
  if (!paths || length <= 0) {
    printf("No such file for execute.\n");
    return 1;
  }

  /* File mode: bukan REPL. */
  State *state = createGlobalState(length, false);
  if (!state || !state->buffer) {
    fprintf(stderr, "Failed to create state.\n");
    return 1;
  }

  /* run() receives the complete argv/argc so the frontend is built once
   * and the final IR can be sent either to executeIR() or compileIR(). */
  if (length < 2 || !paths[1] || !*paths[1]) {
    fprintf(stderr, "No such file for execute.\n");
    return 1;
  }

  const char *index = paths[1];
  const char *output = NULL;
  const char *targetName = NULL;
  const char *backendName = NULL;
  bool noCc = false;
  char ccFlags[256] = "";
  bool hasOptFlag = false;

  /* Token bukan opsi setelah file = argumen program (RUPA_ARGS). */
  const char *progArgs[length > 0 ? length : 1];
  int progArgc = 0;

  bool optionsDone = false;
  for (int i = 2; i < length; i++) {
    if (!optionsDone && strcmp(paths[i], "--") == 0) {
      /* Semua token setelah `--` adalah argumen program, termasuk yang
       * berawalan '-' (mis. "-3" atau "--flag" milik program). */
      optionsDone = true;
      continue;
    }
    if (!optionsDone && strcmp(paths[i], "-o") == 0) {
      if (i + 1 >= length || !paths[i + 1] || !*paths[i + 1]) {
        fprintf(stderr, "rupa: -o requires an output file\n");
        return 1;
      }
      output = paths[i + 1];
      i++;
      continue;
    }
    if (!optionsDone && !strcmp(paths[i], "--target")) {
      if (i + 1 >= length || !paths[i + 1] || !*paths[i + 1]) {
        fprintf(stderr, "rupa: --target requires a target name (mis. wasm32)\n");
        return 1;
      }
      targetName = paths[i + 1];
      i++;
      continue;
    }
    if (!optionsDone && !strncmp(paths[i], "--target=", 9)) {
      targetName = paths[i] + 9;
      if (!*targetName) {
        fprintf(stderr, "rupa: --target requires a target name (mis. wasm32)\n");
        return 1;
      }
      continue;
    }
    if (!optionsDone && !strcmp(paths[i], "--no-cc")) {
      noCc = true;
      continue;
    }
    if (!optionsDone && !strncmp(paths[i], "--backend=", 10)) {
      backendName = paths[i] + 10;
      if (!*backendName) {
        fprintf(stderr, "rupa: --backend requires a name (mis. wasm)\n");
        return 1;
      }
      continue;
    }
    if (!optionsDone && !strcmp(paths[i], "--backend")) {
      if (i + 1 >= length || !paths[i + 1] || !*paths[i + 1]) {
        fprintf(stderr, "rupa: --backend requires a name (mis. wasm)\n");
        return 1;
      }
      backendName = paths[i + 1];
      i++;
      continue;
    }
    if (!optionsDone && runnerIsCompileFlag(paths[i])) {
      size_t used = strlen(ccFlags);
      int need = snprintf(ccFlags + used, sizeof(ccFlags) - used,
                          "%s%s", used ? " " : "", paths[i]);
      if (need < 0 || (size_t)need >= sizeof(ccFlags) - used) {
        fprintf(stderr, "rupa: too many compiler flags\n");
        return 1;
      }
      if (paths[i][1] == 'O') hasOptFlag = true;
      continue;
    }
    if (!optionsDone && paths[i][0] == '-' && !runnerLooksNumericArg(paths[i])) {
      fprintf(stderr, "rupa: unknown option '%s' (lihat: rupa help)\n", paths[i]);
      return 1;
    }
    progArgs[progArgc++] = paths[i];
  }

  if (backendName) {
    if (targetName && strcmp(targetName, backendName) != 0) {
      fprintf(stderr, "rupa: --target %s conflicts with --backend=%s\n",
              targetName, backendName);
      return 1;
    }
    targetName = backendName;
  }
  if (noCc) {
    if (targetName && strcmp(targetName, "wasm32") != 0 &&
        strcmp(targetName, "wasm") != 0) {
      fprintf(stderr,
              "rupa: --no-cc hanya untuk target wasm32 (Track B, tanpa C compiler)\n");
      return 1;
    }
    if (!targetName) targetName = "wasm32";
  }
  BackendKind backend = BACKEND_C;
  if (targetName) {
    bool targetOk = false;
    backend = backendKindFromTarget(targetName, &targetOk);
    if (!targetOk) {
      fprintf(stderr,
              "rupa: unknown target '%s' (didukung: wasm32, wasm32-c; tanpa --target = C native)\n",
              targetName);
      return 1;
    }
  }
  bool compile = output != NULL;
  if (targetName && !compile) {
    fprintf(stderr, "rupa: --target %s requires -o <output>\n", targetName);
    return 1;
  }
  if (!compile && ccFlags[0]) {
    fprintf(stderr, "rupa: compiler flag '%s' requires -o <output>\n", ccFlags);
    return 1;
  }
  if (compile && !hasOptFlag) {
    /* Samakan default dengan build satria (O2); -O0 tersedia bila perlu. */
    char withDefault[256];
    snprintf(withDefault, sizeof(withDefault), "-O2%s%s",
             ccFlags[0] ? " " : "", ccFlags);
    snprintf(ccFlags, sizeof(ccFlags), "%s", withDefault);
  }

  /* Mode compile: argumen program milik binary hasil, bukan proses ini. */
  runnerSetProgramArgs(progArgs, compile ? 0 : progArgc);

  if (isDirectory(index)) {
    static char indexBuf[1024];
    snprintf(indexBuf, sizeof(indexBuf), "%s/index.rp", index);
    index = indexBuf;
  }

  clearReplState(state->repl);
  clearInput(state->input);
  clearStateToken(state->tokens);
  clearStateContext(state->context);
  state->size = 0;
  analyzerReset();
  eventRegistryReset();

  Buffer *buffer = state->buffer;

  double profileStart = activeProfile ? profileNow() : 0.0;
  if (!loadCachedFile(index, buffer)) {
    char cwd[MAX_PATH_LENGTH];
    if (!getcwd(cwd, sizeof(cwd))) cwd[0] = '\0';
    fprintf(stderr, "Message: Cannot read file %s/%s\n", cwd, index);
    return 1;
  }
  if (activeProfile) profileAdd(&activeProfile->load, profileStart);

  setSourceFilePath(index);
  resetUnsafeHtmlMode(); /* pragma @unsafe:html hanya dari file ini */

  /* Cache pipeline (caches/pipeline.c): hasil generate + rewrite file
   * yang sama dipakai ulang tanpa lex + parse + rewrite — isi file
   * divalidasi via mtime+nsec+size. Miss = jalur pipeline penuh. */
  Node *node = NULL;
  IRModule *cachedIr = NULL;
  profileStart = activeProfile ? profileNow() : 0.0;
  bool pipelineHit = pipelineCacheGet(index, &node, &cachedIr);
  /* Backend WASM rewrite mengaktifkan adapter `rupa.*`, sehingga IR-nya
   * berbeda dari IR native yang disimpan di pipeline cache. Pertahankan
   * cache AST, tetapi bangun ulang IR khusus untuk tiap compile WASM. */
  if (backend == BACKEND_WASM || backend == BACKEND_WASM_C) cachedIr = NULL;
  if (activeProfile) profileAdd(&activeProfile->cache, profileStart);
  if (activeProfile) activeProfile->cacheHit = pipelineHit;

  if (!pipelineHit) {
    addToHistory(state);
    addToInput(state);
    profileStart = activeProfile ? profileNow() : 0.0;
    lexer(state);
    if (activeProfile) profileAdd(&activeProfile->lex, profileStart);

    Flags *flags = state->input->flags;
    Token *tokens = state->tokens;

    if (!tokens || tokens->length == 0 || (flags && flags->isWaiting)) {
      if (!state->error || state->error->size == 0) {
        int pos = state->input->cursor;
        if (flags && flags->isWaiting) {
          int openPos = runnerLastUnmatchedOpen(tokens);
          if (openPos >= 0) pos = openPos;
        }
        addSourceErrorAt(
          state->error,
          "LexerError",
          "incomplete or invalid input",
          state->input->content,
          pos,
          ERR_UNEXPECTED_EOF
        );
      }

      printErrors(state->error);
      return 1;
    }

    Request request = createRequestWithError(tokens, 10, state->error);
    profileStart = activeProfile ? profileNow() : 0.0;
    node = processGenerate(&request);
    if (activeProfile) profileAdd(&activeProfile->parse, profileStart);

    /* SyntaxError dari parser (unexpected token, dll) = fatal meski
     * statement lain sukses — tanpa ini error dibuang diam-diam dan
     * program jalan parsial (hasAstDeclarations hanya gate all-fail). */
    if (state->error && state->error->size > 0) {
      printErrors(state->error);
      return 1;
    }

    if (!node || node->length <= 0 || !hasAstDeclarations(tokens)) {
      if (!state->error || state->error->size == 0)
        addSourceErrorAt(
          state->error,
          "ParserError",
          "no AST declarations produced",
          state->input->content,
          state->input->cursor,
          ERR_SYNTAX
        );

      printErrors(state->error);
      return 1;
    }

    pipelineCachePut(index, node, NULL);
  }

  Error *error = createError(10);

  int root = -1;

  for (int j = 0; j < node->length; j++) {
    if (node->ast[j].type == NODE_PROGRAM) {
      root = j;
      break;
    }
  }

  if (root < 0) {
    addSourceErrorAt(
      state->error,
      "ParserError",
      "program root not found",
      state->input->content,
      state->input->cursor,
      ERR_SYNTAX
    );

    printErrors(state->error);
    return 1;
  }

  {
    /* IR: dari cache bila entry sudah lengkap; bila tidak, bangun
     * dari AST (yang mungkin dari cache) lalu upgrade entry. */
    if (!cachedIr) {
      IRModule *ir = createIR();

      profileStart = activeProfile ? profileNow() : 0.0;
      rewriteSetWasmStdlib(backend == BACKEND_WASM || backend == BACKEND_WASM_C);
      bool rewritten = ir && rewrite(node, -1, ir);
      rewriteSetWasmStdlib(false);
      if (!rewritten) {
        addSourceErrorAt(
          state->error,
          "IRError",
          "rewrite ast to ir is failed.",
          state->input->content,
          state->input->cursor,
          ERR_SYNTAX
        );

        printErrors(state->error);
        return 1;
      }

      if (activeProfile) profileAdd(&activeProfile->rewrite, profileStart);
      cachedIr = ir;
      if (backend == BACKEND_C)
        pipelineCachePut(index, node, cachedIr);
      else if (!pipelineHit)
        pipelineCachePut(index, node, NULL);
    }

    if (compile) {
      /* Frontend selesai. Backend compiler hanya menerima IR. */
      int status;
      if (backend == BACKEND_C)
        status = compileIRWithFlags(cachedIr, node, index, output,
                                    ccFlags[0] ? ccFlags : NULL);
      else
        status = compileIRWithBackend(cachedIr, node, index, output, backend);
      return status;
    }

    profileStart = activeProfile ? profileNow() : 0.0;

    /* class main: entry point lewat AST (construct), bukan IR. Jalur IR
     * hanya meng-emit call untuk deklarasi function main. */
    if (runnerHasClassMain(node)) {
      interpreter(node, error);
      if (activeProfile) profileAdd(&activeProfile->execute, profileStart);
      return (error && error->size > 0) ? 1 : 0;
    }

    int status = executeIRError(cachedIr, node, error);
    if (activeProfile) profileAdd(&activeProfile->execute, profileStart);

    /* cachedIr dimiliki cache pipeline — tidak di-free di sini. */

    if (status != 0)
      printErrors(error);

    return status;
  }

  /* Backend IR adalah satu-satunya jalur eksekusi — kode interpreter
   * lama di bawah ini tidak pernah terjangkau (return di atas). */
}

int profileRun(const char *paths[], int length) {
  /* Flag mode tanpa file: --cache (laporan daftar cache), --clean
   * (reset semua cache in-process). Optimizer butuh root: default cwd
   * atau path posisi setelah flag. */
  if (length >= 1 && paths[0] && strcmp(paths[0], "--cache") == 0)
    return profilePrintCache();

  if (length >= 1 && paths[0] && strcmp(paths[0], "--clean") == 0)
    return profileClean();

  if (length >= 1 && paths[0] && strcmp(paths[0], "--optimizer") == 0) {
    /* rupa profile --optimizer [root] — root default: direktori saat ini. */
    const char *root = NULL;
    if (length >= 2 && paths[1] && *paths[1])
      root = paths[1];
    return profileOptimizer(root);
  }

  if (length >= 1 && paths[0] && paths[0][0] == '-') {
    fprintf(stderr,
            "rupa profile: unknown option '%s'\n"
            "usage: rupa profile <file.rp>              profile runtime stages\n"
            "       rupa profile --optimizer [root]     detect duplicate work + patch hints\n"
            "       rupa profile --cache                list in-process caches\n"
            "       rupa profile --clean                reset in-process caches\n",
            paths[0]);
    return 1;
  }

  if (!paths || length != 1 || !paths[0]) {
    fprintf(stderr, "rupa profile: usage: rupa profile <file.rp>\n");
    return 1;
  }

  /* run() mengambil entry file dari paths[length]. Bentuk command biasa
   * membawa argv[argc] sebagai sentinel, tetapi profile menerima slice argv
   * dari loader. Buat sentinel lokal yang menunjuk file target. */
  const char *runPaths[2] = {"rupa", paths[0]};

  ProfileStats stats = {0};

  /* Warmup senyap TANPA profiler (activeProfile = NULL): isi pipeline
   * cache (AST+IR) + FileCache isi file. Cache pipeline ini in-process —
   * tanpa warmup, Cache: selalu miss karena satu file dieksekusi tepat
   * satu kali per proses (tidak ada kesempatan hit). Warmup mengeksekusi
   * program sekali dengan stdout dialihkan ke /dev/null (profile =
   * silent, hanya laporan). */
  runnerStdoutSuppress();
  runnerStderrSuppress();
  (void)run(runPaths, 2);
  runnerStderrRestore();
  runnerStdoutRestore();

  /* Measured run: Cache: hit — lexer+parser+rewrite tercabut dari
   * pengukuran (pipeline cache), yang tersisa cache lookup + load
   * + execute. Program tetap silent (stdout tertahan). Profiler aktif
   * HANYA di run ini supaya stage warmup tidak mencemari stats. */
  activeProfile = &stats;
  double totalStart = profileNow();
  runnerStdoutSuppress();
  int status = run(runPaths, 2);
  runnerStdoutRestore();
  stats.total = profileNow() - totalStart;
  activeProfile = NULL;

  profilePrint(paths[0], status, &stats);
  return status;
}

/* ---- Inspeksi & reset FileCache (dipakai profile_stats/profile_clean) ----
 * Didefinisikan di sini karena data FileCache static milik unit ini. */

int runnerFileCacheCount(void) { return fileCacheCount; }

const char *runnerFileCachePath(int index) {
  if (index < 0 || index >= fileCacheCount)
    return NULL;
  return fileCaches[index].path;
}

bool runnerFileCacheValid(int index) {
  if (index < 0 || index >= fileCacheCount)
    return false;

  struct stat st;
  if (stat(fileCaches[index].path, &st) != 0)
    return false;

  return fileCaches[index].mtime == st.st_mtime &&
         fileCaches[index].mtime_nsec == getMtimeNsec(&st) &&
         fileCaches[index].size == st.st_size;
}

void runnerFileCacheReset(void) {
  if (fileCaches) {
    for (int i = 0; i < fileCacheCount; i++)
      free(fileCaches[i].path);
    free(fileCaches);
    fileCaches = NULL;
  }
  fileCacheCount = 0;
}

void execute(const char *code) {
  if (!code || strlen(code) == 0) {
    fprintf(stderr, "No code provided.\n");
    return;
  }

  State *state = createGlobalState(10, true);
  if (!state || !state->buffer) {
    fprintf(stderr, "Failed to create state.\n");
    return;
  }

  state->isRepl = false;
  clearReplState(state->repl);
  clearInput(state->input);
  clearStateToken(state->tokens);
  clearStateContext(state->context);
  state->size = 0;
  analyzerReset();
  eventRegistryReset();

  Buffer *buffer = state->buffer;
  size_t len = strlen(code);

  if (len > (size_t)INT_MAX - 1 || !bufferReserve(buffer, len + 1)) {
    fprintf(stderr, "Code is too large.\n");
    return;
  }

  memcpy(buffer->value, code, len);
  buffer->value[len] = '\0';
  buffer->length = (int)len;

  processInput(state);
}

/* executeStdin — `rupa -e --`: baca seluruh source dari stdin sampai EOF
 * (heredoc/pipe), lalu jalankan lewat execute(). Buffer tumbuh mengikuti
 * input; kegagalan alokasi dilaporkan, bukan dipotong diam-diam. */
int executeStdin(void) {
  /* Buffer tumbuh sampai EOF; batas praktis hanya INT_MAX karena panjang
   * source di pipeline disimpan sebagai int. Alokasi gagal = error. */
  const size_t maxCap = (size_t)INT_MAX;
  size_t cap = 8192;
  size_t len = 0;
  char *code = malloc(cap);

  if (!code) {
    fprintf(stderr, "Failed to allocate code buffer.\n");
    return 1;
  }

  for (;;) {
    if (len + 1 >= cap) {
      if (cap < maxCap) {
        size_t next = cap * 2;
        if (next > maxCap) next = maxCap;
        char *grown = realloc(code, next);
        if (!grown) {
          fprintf(stderr, "Failed to allocate code buffer.\n");
          free(code);
          return 1;
        }
        code = grown;
        cap = next;
      } else {
        /* Buffer penuh: satu byte sisa hanya untuk NUL. Cek apakah masih
         * ada data; EOF di titik ini berarti input pas. */
        int extra = fgetc(stdin);
        if (extra == EOF) {
          if (ferror(stdin)) {
            fprintf(stderr, "Error reading code from stdin.\n");
            free(code);
            return 1;
          }
          break;
        }
        fprintf(stderr, "Code is too large.\n");
        free(code);
        return 1;
      }
    }

    size_t got = fread(code + len, 1, cap - len - 1, stdin);
    len += got;

    if (got == 0) {
      if (ferror(stdin)) {
        fprintf(stderr, "Error reading code from stdin.\n");
        free(code);
        return 1;
      }
      break;
    }
  }

  code[len] = '\0';
  execute(code);
  free(code);
  return 0;
}
