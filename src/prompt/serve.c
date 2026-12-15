#include <rupa.h>

/**
 * @brief serve.rp runner — mode dev `rupa go dev` (design/rupa_go.txt).
 *
 * Arsitektur: RUNNER yang memiliki server socket (bind sekali di depan,
 * port tetap terikat selama proses hidup) — serve.rp/user code hanya
 * menyuplai handler. Bentuk serve.rp yang didukung:
 *
 *   port = 3000                    # opsional — menang atas .spec.settings.port
 *   handle(method, path) {         # opsional — default: teks "rupa"
 *     return "..."
 *   }
 *
 * - Mode handler: bila `handle` ada, runner yang memutar loop HTTP dan
 *   melayani body hasil handle. Port: `port` di serve.rp, lalu
 *   .spec.settings.port, lalu 8000. Perubahan `port` saat reload ikut
 *   diterapkan (rebind; fd lama ditutup setelah fd baru siap).
 * - Tanpa handle: bila serve.rp menjalankan server sendiri —
 *   `http.server(port, handler)` (loop di thread) atau loop `net.accept`
 *   yang memblokir — runner mengambil mode ambil-alih: tidak membuka
 *   listener sama sekali (http.server: runner hanya menjaga proses hidup).
 *   Hot reload nonaktif di mode ini karena loop milik serve.rp.
 * - Tanpa handle dan tanpa server sendiri: runner memakai handler default
 *   (body teks "rupa") — serve.rp tetap berguna untuk init/import saja.
 * - Hot reload: watch mtime+nsec serve.rp DAN entry project (app/main.rp)
 *   — serve.rp idealnya cuma routing tipis yang meng-import logic dari
 *   app/main.rp, jadi keduanya perlu dipantau; saat salah satu berubah,
 *   proses ulang serve.rp penuh (fresh env, import main.rp ikut ke-load
 *   ulang) tanpa membebaskan port. Reload gagal (syntax error) = server
 *   tetap hidup dengan handler lama, error ditampilkan.
 * - Gate: hanya aktif di mode dev (spec.debug && !spec.release).
 */

#if defined(__unix__) || defined(__APPLE__) || defined(__linux__)
#define SERVE_SOCK 1
#include <arpa/inet.h>
#include <dirent.h>
#include <sys/socket.h>
#include <unistd.h>
#else
#define SERVE_SOCK 0
#endif

/* ==================== handler call helper ==================== */

/* Panggil VALUE_FUNCTION rupa dari C: bind param nama → nilai, jalankan
 * body di frame baru (semantik sama dengan interpretCall, versi minimal
 * untuk closure tanpa this). */
static InterpreterResult serveCallFunction(RuntimeValue callee, RuntimeValue *args,
                                           int argc, Error *error) {
  if (callee.type != VALUE_FUNCTION || !callee.as.function)
    return resultFlow(FLOW_ERROR, valueNull());
  RuntimeFunction *function = callee.as.function;

  RuntimeEnv *local = semCreateEnv(function->closure);
  if (!local) return resultFlow(FLOW_ERROR, valueNull());

  int count = argc < function->paramLength ? argc : function->paramLength;
  for (int i = 0; i < count; i++) {
    int id = function->params[i];
    const char *name = NULL;
    if (id >= 0 && id < function->node->length) {
      AstNode *ast = &function->node->ast[id];
      if (ast->type == NODE_IDENTIFIER)
        name = ast->identifier.name;
      else if (ast->type == NODE_LITERAL_ID)
        name = ast->string.value;
      else if (ast->type == NODE_ANNOTATION && ast->annotation.name >= 0 &&
               ast->annotation.name < function->node->length &&
               function->node->ast[ast->annotation.name].type == NODE_IDENTIFIER)
        name = function->node->ast[ast->annotation.name].identifier.name;
    }
    if (name) semSet(local, name, args[i]);
  }

  InterpreterResult result =
      interpretNode(function->node, function->body, local, error);
  if (result.flow == FLOW_RETURN) return resultNormal(result.value);
  return result;
}

/* ==================== watch (mtime polling) ==================== */

static long serveMtimeNsec(const struct stat *st) {
#if defined(__APPLE__)
  return st->st_mtimespec.tv_nsec;
#elif defined(_WIN32)
  return 0;
#else
  return st->st_mtim.tv_nsec;
#endif
}

/* Hot watch berbasis hash snapshot: direktori dipindai rekursif untuk
 * SEMUA file non-hidden (bukan hanya .rp/.rpx) — dokumentasi markdown,
 * CSS, gambar, dan aset lain juga memicu reload. File eksplisit dihitung
 * langsung. Perubahan/hilang/rename file mengubah hash, jadi tidak perlu
 * melacak tiap path satu per satu. */
typedef struct ServeHotWatch {
  uint64_t hash;
  int files;
  bool valid;
} ServeHotWatch;

static uint64_t serveHashText(uint64_t h, const char *s) {
  for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p; p++) {
    h ^= *p;
    h *= 1099511628211ULL;
  }
  return h;
}

static uint64_t serveHashNumber(uint64_t h, long long n) {
  for (int i = 0; i < 8; i++) {
    h ^= (uint64_t)((unsigned long long)n >> (i * 8)) & 0xFF;
    h *= 1099511628211ULL;
  }
  return h;
}

/* File yang ikut hot watch. Selain .rp/.rpx, aset (markdown, CSS, gambar,
 * JSON, font, …) juga dihitung: file `.md` di `res/` yang diedit harus mengubah
 * snapshot walau bukan source Rupa. Hidden file dan backup editor (~)
 * dilewati agar .git/swap tidak memicu reload palsu. */
static bool serveWatchFile(const char *name) {
  if (!name || !name[0] || name[0] == '.') return false;
  size_t len = strlen(name);
  if (name[len - 1] == '~') return false;
  return true;
}

static void serveHashFile(uint64_t *h, int *files, const char *path,
                          const struct stat *st) {
  *h = serveHashText(*h, path);
  *h = serveHashNumber(*h, (long long)st->st_mtime);
  *h = serveHashNumber(*h, serveMtimeNsec(st));
  *h = serveHashNumber(*h, (long long)st->st_size);
  (*files)++;
}

static void serveScanPath(uint64_t *h, int *files, const char *path) {
  struct stat st;
  if (stat(path, &st) != 0) return;

  if (S_ISDIR(st.st_mode)) {
    DIR *dir = opendir(path);
    if (!dir) return;
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
      if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) continue;
      /* Hidden dir/file (.git, .DS_Store, swap) tidak memicu reload. */
      if (entry->d_name[0] == '.') continue;
      char full[PATH_MAX];
      snprintf(full, sizeof(full), "%s/%s", path, entry->d_name);
      struct stat child;
      if (stat(full, &child) != 0) continue;
      if (S_ISDIR(child.st_mode))
        serveScanPath(h, files, full);
      else if (S_ISREG(child.st_mode) && serveWatchFile(entry->d_name))
        serveHashFile(h, files, full, &child);
    }
    closedir(dir);
  } else if (S_ISREG(st.st_mode)) {
    serveHashFile(h, files, path, &st);
  }
}

static bool serveHotPoll(ServeHotWatch *w, const char *const *paths, int count) {
  uint64_t hash = 1469598103934665603ULL;
  int files = 0;
  for (int i = 0; i < count; i++)
    if (paths[i] && *paths[i]) serveScanPath(&hash, &files, paths[i]);

  bool changed = !w->valid || w->hash != hash || w->files != files;
  w->hash = hash;
  w->files = files;
  w->valid = true;
  return changed;
}

static void serveHotInit(ServeHotWatch *w, const char *const *paths, int count) {
  memset(w, 0, sizeof(*w));
  serveHotPoll(w, paths, count);
}

/* ==================== load serve.rp ==================== */

typedef struct ServeApp {
  bool ok;
  int port;            /* binding `port` di serve.rp; 0 = tidak dinyatakan */
  RuntimeValue handler; /* valueNull bila serve.rp tanpa handle() */
  RuntimeEnv *env;     /* env hasil eksekusi serve.rp (handler closure) */
  Error *error;
} ServeApp;

/* Kontrak port:
 *   port = 3000          # opsional di serve.rp — menang atas .spec.settings.port
 *   handle(method, path) { ... }  # opsional — runner yang memiliki listener
 *
 * Tanpa `handle`, serve.rp boleh mengambil alih server sendiri (mis.
 * `http.server(3000, handler)` atau loop `net.accept`); runner lalu tidak
 * membuka listener sama sekali. `net.listen` di serve.rp yang masih ingin
 * dilayani runner TIDAK dipakai — cukup `port =`. */

static bool serveExecScript(const char *path, ServeApp *app) {
  app->ok = false;
  app->port = 0;
  app->handler = valueNull();
  app->env = NULL;

  State *state = createGlobalState(1, false);
  if (!state || !state->buffer) {
    fprintf(stderr, "serve: failed to create state\n");
    return false;
  }
  clearReplState(state->repl);
  clearInput(state->input);
  clearStateToken(state->tokens);
  clearStateContext(state->context);
  state->size = 0;
  analyzerReset();
  eventRegistryReset();
  moduleCacheReset();

  Buffer *buffer = state->buffer;
  if (!readfile(path, buffer)) {
    fprintf(stderr, "serve: cannot read %s\n", path);
    return false;
  }
  setSourceFilePath(path);
  resetUnsafeHtmlMode();
  addToHistory(state);
  addToInput(state);
  lexer(state);

  Flags *flags = state->input->flags;
  Token *tokens = state->tokens;
  if (!tokens || tokens->length == 0 || (flags && flags->isWaiting)) {
    printErrors(state->error);
    return false;
  }

  Request request = createRequestWithError(tokens, 10, state->error);
  Node *node = processGenerate(&request);
  if (!node || node->length <= 0 || !hasAstDeclarations(tokens)) {
    printErrors(state->error);
    return false;
  }

  int root = -1;
  for (int j = 0; j < node->length; j++)
    if (node->ast[j].type == NODE_PROGRAM) {
      root = j;
      break;
    }
  if (root < 0) return false;

  RuntimeEnv *env = semCreateEnv(NULL);
  if (!env) return false;
  stdlibInit(env);
  builtinsInit(env);
  testHelperInit(env);

  InterpreterResult r = interpretNode(node, root, env, app->error);
  bool failed = r.flow == FLOW_ERROR || (app->error && app->error->size > 0);
  if (failed) {
    printErrors(app->error);
    return false;
  }

  /* Port opsional: binding `port` berupa angka (menang atas .spec). */
  RuntimeValue pv;
  if (semGet(env, "port", &pv)) {
    if (pv.type == VALUE_NUMBER) {
      int port = (int)pv.as.number;
      if (port >= 1 && port <= 65535)
        app->port = port;
      else
        fprintf(stderr, "serve: port %d tidak valid — pakai port .spec\n", port);
    } else {
      fprintf(stderr, "serve: `port` di serve.rp harus angka — diabaikan\n");
    }
  }

  /* Handler opsional: binding `handle` berupa fungsi (2 param). Tanpa
   * handle, serve.rp tetap sah — request dilayani handler default, atau
   * serve.rp mengelola server sendiri (lihat runner). */
  RuntimeValue h = valueNull();
  if (!semGet(env, "handle", &h) || h.type != VALUE_FUNCTION)
    h = valueNull();

  app->ok = true;
  app->handler = h;
  app->env = env;
  return true;
}

/* ==================== HTTP minimal ==================== */

/* Baca header request (sampai \r\n\r\n) + ambil request-line. */
static bool serveReadRequest(int client, char *method, int methodCap, char *target,
                             int targetCap) {
  char buf[8192];
  size_t used = 0;
  for (;;) {
    ssize_t n = recv(client, buf + used, sizeof(buf) - 1 - used, 0);
    if (n <= 0) return false;
    used += (size_t)n;
    buf[used] = '\0';
    char *end = strstr(buf, "\r\n\r\n");
    if (end) break;
    if (used >= sizeof(buf) - 1) return false;
  }
  char *line = buf;
  char *sp1 = strchr(line, ' ');
  if (!sp1) return false;
  *sp1 = '\0';
  if ((int)strlen(line) >= methodCap) return false;
  strcpy(method, line);
  char *sp2 = strchr(sp1 + 1, ' ');
  if (!sp2) return false;
  *sp2 = '\0';
  if ((int)strlen(sp1 + 1) >= targetCap) return false;
  strcpy(target, sp1 + 1);
  /* Buang query string. */
  char *q = strchr(target, '?');
  if (q) *q = '\0';
  return method[0] && target[0];
}

static bool serveSendAll(int client, const char *buf, size_t len) {
  size_t sent = 0;
  while (sent < len) {
    ssize_t n = send(client, buf + sent, len - sent, 0);
    if (n <= 0) return false;
    sent += (size_t)n;
  }
  return true;
}

static void serveRespond(int client, const char *contentType, const char *body,
                         size_t bodyLen) {
  char head[256];
  snprintf(head, sizeof(head),
           "HTTP/1.1 200 OK\r\nContent-Type: %s\r\n"
           "Content-Length: %zu\r\nConnection: close\r\n\r\n",
           contentType, bodyLen);
  if (!serveSendAll(client, head, strlen(head))) return;
  if (bodyLen) serveSendAll(client, body, bodyLen);
}

/* Catatan network `rupa go dev`:
 *   PATH METHOD STATUS TYPE SIZE TIME
 * TIME = durasi request dalam milidetik. */
static void serveLogRequest(const char *method, const char *target, int status,
                            const char *type, size_t size,
                            const struct timespec *start,
                            const struct timespec *end) {
  double ms = (double)(end->tv_sec - start->tv_sec) * 1000.0 +
              (double)(end->tv_nsec - start->tv_nsec) / 1e6;
  printf("%s %s %d %s %zu %.1fms\n", target, method, status,
         (type && type[0]) ? type : "-", size, ms);
  fflush(stdout);
}

/* ==================== runner ==================== */

#if SERVE_SOCK

/* Buka listener TCP (bind + listen). Return fd, atau -1 bila gagal
 * (errno dipertahankan — close() bisa menimpanya). */
static int serveListenOn(int port) {
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return -1;
  int one = 1;
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
  struct sockaddr_in addr = {0};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_ANY);
  addr.sin_port = htons((unsigned short)port);
  if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 ||
      listen(fd, 16) < 0) {
    int err = errno;
    close(fd);
    errno = err;
    return -1;
  }
  return fd;
}

/* True bila serve.rp sudah menjalankan HTTP server sendiri lewat
 * http.server(port) — modul http memutar loop-nya di thread, jadi runner
 * cukup tidak membuka listener. */
static bool serveUserServerRunning(int *portOut) {
  bool running = false;
  int port = 0;
  pthread_mutex_lock(&serverMutex);
  for (int i = 0; i < serverCount; i++)
    if (serverTable[i].running) {
      running = true;
      port = serverTable[i].port;
      break;
    }
  pthread_mutex_unlock(&serverMutex);
  if (portOut) *portOut = port;
  return running;
}

#endif

/* ==================== build statis (rupa go build) ==================== */

/* Jalankan serve.rp tanpa membuka listener, lalu crawl route app-nya dan
 * tulis hasilnya ke `dest`. Tidak perlu build.rp: route dev yang sama
 * dipakai ulang untuk emisi. Return 2 bila serve.rp bukan app-style
 * (http.createServer) supaya rupa go bisa jatuh ke build.rp/entry. */
int serveBuild(const char *path, const char *dest, const char *base, bool detail) {
  (void)detail;
  httpSetAppListenBlocking(false);
  httpSetBuildMode(true);

  ServeApp app = {0};
  app.error = createError(10);
  if (!serveExecScript(path, &app)) {
    httpSetBuildMode(false);
    return 1;
  }
  if (!httpHasApp()) {
    /* serve.rp gaya `http.server(...)`/manual tidak bisa di-crawl; hentikan
     * listener yang sempat dibuat supaya proses build tidak menggantung. */
    httpStopAllServers();
    httpSetBuildMode(false);
    return 2;
  }

  int pages = 0, assets = 0;
  bool ok = httpBuildStatic(dest, base, &pages, &assets);
  httpSetBuildMode(false);
  if (!ok) {
    fprintf(stderr, "build: emisi statis gagal\n");
    return 1;
  }
  printf("build: %d halaman, %d aset → %s\n", pages, assets, dest);
  return 0;
}

int serveRun(const char *path, const char *watchExtra, int portFallback, bool detail,
             bool hotReload, const char *const *hotPaths, int hotCount) {
#if !SERVE_SOCK
  (void)path; (void)watchExtra; (void)portFallback; (void)detail;
  (void)hotReload; (void)hotPaths; (void)hotCount;
  fprintf(stderr, "serve: belum didukung di platform ini\n");
  return 1;
#else
  /* watchExtra biasanya app/main.rp — hanya relevan bila berbeda dari
   * serve.rp sendiri dan memang ada (opt.path selalu ada, tapi jaga-jaga
   * saja). Watch ekstra yang tak diimpor serve.rp tetap aman: reload
   * cuma menjalankan ulang serve.rp, tidak berefek bila tak dipakai. */
  bool haveExtraWatch = watchExtra && *watchExtra && strcmp(watchExtra, path) != 0;
  int listenFd = -1;
  int boundPort = portFallback;
  ServeApp app = {0};
  app.error = createError(10);

  /* Runner memiliki proses: app.listen() jangan memblokir, supaya
   * serve.c bisa memantau file dan mengeksekusi ulang serve.rp. */
  httpSetAppListenBlocking(false);

  /* Path watch: hot.list dari .spec, atau default serve.rp + entry. */
  const char *defaultPaths[2];
  int defaultCount = 0;
  defaultPaths[defaultCount++] = path;
  if (haveExtraWatch) defaultPaths[defaultCount++] = watchExtra;
  const char *const *watchPaths = (hotPaths && hotCount > 0) ? hotPaths : defaultPaths;
  int watchPathCount = (hotPaths && hotCount > 0) ? hotCount : defaultCount;
  ServeHotWatch hot;
  serveHotInit(&hot, watchPaths, watchPathCount);

  /* Boot pertama: jalankan serve.rp untuk mendapat port + handler. Bila
   * gagal: tanpa server — exit 1 (bukan fallback diam-diam; pesan error
   * sudah ditampilkan). */
  if (!serveExecScript(path, &app)) {
    app.error = NULL; /* GC-owned — dibebaskan di gcclean */
    return 1;
  }

  /* Mode ambil-alih: tanpa handle DAN serve.rp sudah menjalankan server
   * sendiri (app.listen / http.server). Runner tidak membuka listener —
   * hanya memantau file dan me-reload server milik serve.rp. */
  int userPort = 0;
  if (app.handler.type != VALUE_FUNCTION && serveUserServerRunning(&userPort)) {
    printf("serve: serve.rp mengelola server sendiri (port %d)\n", userPort);
    printf("serve: hot reload %s — Ctrl+C untuk berhenti\n",
           hotReload ? "aktif" : "nonaktif");
    fflush(stdout);

    /* Mode app-style: server berjalan di thread http. Reload = stop semua
     * server (thread di-join, port dilepas), eksekusi ulang serve.rp,
     * lalu server baru bind lagi. Gagal reload: server tetap mati sambil
     * menunggu perubahan berikutnya — error ditampilkan apa adanya. */
    for (;;) {
      usleep(300 * 1000);
      if (!hotReload || !serveHotPoll(&hot, watchPaths, watchPathCount)) continue;
      if (detail) printf("serve: reload (file ter-watch berubah)\n");
      fflush(stdout);

      httpStopAllServers();
      ServeApp next = {0};
      next.error = createError(10);
      if (serveExecScript(path, &next)) {
        app = next;
        if (app.handler.type == VALUE_FUNCTION) {
          fprintf(stderr, "serve: reload menghasilkan serve.rp tanpa server — "
                          "kembali ke mode runner\n");
          break;
        }
        if (serveUserServerRunning(&userPort))
          printf("serve: reloaded (port %d)\n", userPort);
        else
          fprintf(stderr, "serve: reload selesai tapi tidak ada server berjalan\n");
        fflush(stdout);
      } else {
        fprintf(stderr, "serve: reload gagal — server berhenti; perbaiki file\n");
        next.error = NULL;
      }
    }
  }

  boundPort = app.port > 0 ? app.port : portFallback;
  if (app.handler.type != VALUE_FUNCTION)
    printf("serve: serve.rp tanpa handle(method, path) — respons default\n");

  /* Socket milik RUNNER — bind sekali, reload hanya mengganti fd bila
   * port di serve.rp berubah. */
  listenFd = serveListenOn(boundPort);
  if (listenFd < 0) {
    fprintf(stderr, "serve: bind %d gagal: %s\n", boundPort, strerror(errno));
    if (errno == EADDRINUSE)
      fprintf(stderr,
              "serve: port dipakai proses lain — ubah `port` di serve.rp / "
              ".spec.settings.port, atau tutup server yang memakainya\n");
    app.error = NULL;
    return 1;
  }
  printf("serve: http://127.0.0.1:%d (dev server — %s)\n", boundPort, path);
  printf("serve: hot reload %s — Ctrl+C untuk berhenti\n",
         hotReload ? "aktif" : "nonaktif");
  fflush(stdout);

  for (;;) {
    /* Reload check: jangan blokir — poll socket dulu dengan timeout. */
    fd_set rfds;
    struct timeval tv = {.tv_sec = 0, .tv_usec = 300 * 1000};
    FD_ZERO(&rfds);
    FD_SET(listenFd, &rfds);
    int ready = select(listenFd + 1, &rfds, NULL, NULL, &tv);

    bool changed = hotReload && serveHotPoll(&hot, watchPaths, watchPathCount);
    if (changed) {
      if (detail) printf("serve: reload (file ter-watch berubah)\n");
      ServeApp next = {0};
      next.error = createError(10);
      if (serveExecScript(path, &next)) {
        /* env/error lama GC arena — dibebaskan di gcclean. */
        if (next.handler.type != VALUE_FUNCTION) {
          fprintf(stderr,
                  "serve: reload diabaikan — serve.rp tidak lagi punya "
                  "handle(method, path)\n");
          next.error = NULL;
        } else {
          int wantPort = next.port > 0 ? next.port : portFallback;
          int nextFd = listenFd;
          if (wantPort != boundPort) {
            nextFd = serveListenOn(wantPort);
            if (nextFd < 0) {
              fprintf(stderr,
                      "serve: reload gagal — bind %d: %s (handler lama dipakai)\n",
                      wantPort, strerror(errno));
              next.error = NULL;
              nextFd = -1;
            }
          }
          if (nextFd >= 0) {
            /* Port baru pertama dibuka, baru fd lama ditutup — tidak ada
             * jendela tanpa listener kecuali saat rebind gagal. */
            if (nextFd != listenFd) {
              close(listenFd);
              listenFd = nextFd;
              boundPort = wantPort;
            }
            app = next;
            printf("serve: reloaded (port %d)\n", boundPort);
            fflush(stdout);
          }
        }
      } else {
        fprintf(stderr, "serve: reload gagal — handler lama tetap dipakai\n");
        next.error = NULL;
      }
    }

    if (ready <= 0) continue; /* timeout — loop reload check lagi */

    int client = accept(listenFd, NULL, NULL);
    if (client < 0) continue;

    struct timespec logStart;
    clock_gettime(CLOCK_MONOTONIC, &logStart);

    char method[16] = {0}, target[1024] = {0};
    if (!serveReadRequest(client, method, sizeof(method), target, sizeof(target))) {
      close(client);
      continue;
    }

    /* Tanpa handle di serve.rp — layani seperti dev server default. */
    if (app.handler.type != VALUE_FUNCTION) {
      static const char defaultBody[] = "rupa\n";
      serveRespond(client, "text/plain; charset=utf-8", defaultBody,
                   sizeof(defaultBody) - 1);
      struct timespec logEnd;
      clock_gettime(CLOCK_MONOTONIC, &logEnd);
      serveLogRequest(method, target, 200, "text/plain",
                      sizeof(defaultBody) - 1, &logStart, &logEnd);
      close(client);
      continue;
    }

    RuntimeValue args[2] = {valueString(method), valueString(target)};
    InterpreterResult r =
        serveCallFunction(app.handler, args, 2, app.error);
    if (r.flow == FLOW_ERROR || (app.error && app.error->size > 0)) {
      printErrors(app.error);
      app.error->size = 0;
      static const char e50[] =
          "HTTP/1.1 500 Internal Server Error\r\nContent-Length: 0\r\n"
          "Connection: close\r\n\r\n";
      serveSendAll(client, e50, sizeof(e50) - 1);
      struct timespec logEnd;
      clock_gettime(CLOCK_MONOTONIC, &logEnd);
      serveLogRequest(method, target, 500, "-", 0, &logStart, &logEnd);
      close(client);
      continue;
    }

    const char *body = "";
    if (r.value.type == VALUE_STRING && r.value.as.string)
      body = r.value.as.string;
    size_t bodyLen = strlen(body);
    serveRespond(client, "text/html; charset=utf-8", body, bodyLen);
    struct timespec logEnd;
    clock_gettime(CLOCK_MONOTONIC, &logEnd);
    serveLogRequest(method, target, 200, "text/html", bodyLen, &logStart,
                    &logEnd);
    close(client);
  }
  return 0;
#endif
}
