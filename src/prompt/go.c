#include <rupa.h>
#include <stdarg.h>
#include <fcntl.h>

#if defined(__unix__) || defined(__APPLE__) || defined(__linux__)
#include <unistd.h>
#define GO_HAS_READLINK 1
#else
#define GO_HAS_READLINK 0
#endif

#include <pthread.h>
#include <time.h>

/**
 * @brief `rupa go [target]` — runner class berbasis proyek
 * (design/rupa_go.txt).
 *
 * Struktur proyek:
 *   /project
 *     /app/main.rp      <- entry: dicari otomatis
 *     /res/template.rpx
 *     /styles/style.rpx
 *     .spec             <- konfigurasi proyek
 *
 * Isi .spec (android):
 *   name: your app name
 *   author: -
 *   version: "1.0"
 *   target: android
 *   arch: unknown
 *   debug: false
 *   release: false
 *
 * Isi .spec (web):
 *   target: web
 *   debug: true
 *   release: false
 *   domain: example.com
 *   settings:
 *     - vps:
 *       - settingan vps
 *     - host: 127.0.0.1
 *     - port: 8000
 *     - protocol: http
 *
 * Pola konfigurasi ditiru dari formatter (format_config.c): walk-up dari
 * cwd sampai root mencari file konfigurasi, parser mini key:value,
 * struct config dengan defaults. `rupa go [target]` otomatis mencari
 * main.rp (app/main.rp, lalu main.rp). Argumen target boleh: satu kata
 * (`rupa go android`), daftar koma (`rupa go web,ios`), atau bracket
 * (`rupa go [web, ios]` — boleh terpecah beberapa token oleh shell).
 * Target di argumen menimpa target di .spec.
 * Compile/emisi per target (prioritas web) menyusul — kerangka ini
 * memvalidasi argumen + konfigurasi dan menjalankan pipeline penuh.
 */

#define GO_SPEC_MAX_VPS 8
#define GO_SPEC_MAX_HOT 32
#define GO_SPEC_MAX_ALIAS 16

typedef struct GoHot {
  bool reload;                    /* hot.reload, default true */
  char *list[GO_SPEC_MAX_HOT];    /* hot.list — path relatif root */
  int listCount;
} GoHot;

typedef struct GoAlias {
  char *name;   /* "@app" */
  char *target; /* belum di-resolve; lihat goSpecResolveAliases */
} GoAlias;

typedef struct GoSettings {
  char *vps[GO_SPEC_MAX_VPS]; /* daftar item "- vps:" (design web) */
  int vpsCount;
  char *host;
  char *port;
  char *protocol;
  /* Database (kredensial — alasan utama enkripsi .spec): */
  char *dbhost;
  char *dbport;
  char *dbname;
  char *dbuser;
  char *dbpass;
  /* Kunci rahasia aplikasi (mis. session): .spec.settings.secretKey. */
  char *secretKey;
} GoSettings;

typedef struct GoBuild {
  /* Emisi statis `rupa go build`: folder tujuan. Template `{root}` →
   * akar project; default "{root}/dist". */
  char *dest;
  /* Prefix absolut untuk 404.html bila situs dilayani di subpath
   * (mis. "/rupadocs/"). Kosong = akar domain. */
  char *base;
} GoBuild;

typedef struct GoSpec {
  char *name;
  char *author;
  char *version;
  char *target;
  char *arch;
  /* `root: .` (design/rupa_go.txt): direktori dasar project relatif
   * terhadap lokasi .spec ditemukan. Semua path (entry app/main.rp,
   * serve.rp, res/) dihitung dari sini, bukan cwd proses. */
  char *root;
  bool debug;
  bool release;
  /* Web (design/rupa_go.txt bagian web_example): */
  char *domain;
  GoSettings settings;
  bool haveSettings;
  /* View engine: `view.engine` — default "rpx" (tidak perlu ditulis). */
  char *viewEngine;
  /* Build statis: `build.dest` / `build.base`. */
  GoBuild build;
  /* Hot reload (rupa go dev) — hot.reload / hot.list. */
  GoHot hot;
  /* alias_paths — map "@nama": path (template {root}). */
  GoAlias aliases[GO_SPEC_MAX_ALIAS];
  int aliasCount;
  /* .spec terenkripsi ada tapi gagal dibuka (password salah/kosong):
   * eksekusi harus berhenti — jangan jalan dengan defaults. */
  bool encryptedFailed;
  /* `wasm: true` — proyek web client WASM (Track B): `rupa go dev/build`
   * meng-emit app.wasm + rupa-host.js + index.html + manifest.json. */
  bool wasm;
} GoSpec;

typedef struct GoOptions {
  const char *path;   /* entry file (explicit arg / main.rp hasil cari) */
  const char *target; /* dari argumen — menimpa .spec */
  const char *mode;   /* "dev" / "build" (design: Dev or build) */
  bool detail;        /* -d */
  bool auditJs;       /* --audit-js: gagal bila source punya file JS */
  bool haveTarget;
} GoOptions;

static const char *goTargets[] = {"android", "web", "software", "ios"};

static bool goTargetValid(const char *target) {
  for (size_t i = 0; i < sizeof(goTargets) / sizeof(goTargets[0]); i++)
    if (!strcmp(target, goTargets[i])) return true;
  return false;
}

/* ==================== .spec — konfigurasi proyek ==================== */
/* Pola fmtLoadConfig (format_config.c): walk-up dari cwd, parser mini
 * key:value, unknown key dibiarkan (forward compatibility). */

static char *goSpecTrim(char *s) {
  while (*s && isspace((unsigned char)*s)) s++;
  char *end = s + strlen(s);
  while (end > s && isspace((unsigned char)end[-1])) --end;
  *end = '\0';
  /* Buang pasangan kutip pembungkus: version: "1.0" */
  if (*s == '"' && end > s + 1 && end[-1] == '"') {
    *--end = '\0';
    s++;
  }
  return s;
}

/* Trim spasi saja — TIDAK membuang kutip pembungkus. Dipakai untuk
 * baris utuh / item map: `"@app": "{root}/app"` dimulai dan diakhiri
 * kutip, tapi bukan satu string quoted. */
static char *goSpecTrimSpace(char *s) {
  while (*s && isspace((unsigned char)*s)) s++;
  char *end = s + strlen(s);
  while (end > s && isspace((unsigned char)end[-1])) --end;
  *end = '\0';
  return s;
}

static bool goSpecParseBool(const char *s, bool *out) {
  if (!s || !out) return false;
  if (!strcmp(s, "true") || !strcmp(s, "yes")) {
    *out = true;
    return true;
  }
  if (!strcmp(s, "false") || !strcmp(s, "no")) {
    *out = false;
    return true;
  }
  return false;
}

static void goSettingsAddVps(GoSpec *c, const char *value) {
  if (!c || !value || !*value) return;
  if (c->settings.vpsCount >= GO_SPEC_MAX_VPS) return;
  c->settings.vps[c->settings.vpsCount++] = gcstrdup(value);
}

static void goSpecHotAdd(GoSpec *c, const char *path) {
  if (!c || !path || !*path) return;
  if (c->hot.listCount >= GO_SPEC_MAX_HOT) return;
  c->hot.list[c->hot.listCount++] = gcstrdup(path);
}

static void goSpecAliasAdd(GoSpec *c, const char *name, const char *target) {
  if (!c || !name || !*name || !target || !*target) return;
  if (c->aliasCount >= GO_SPEC_MAX_ALIAS) return;
  c->aliases[c->aliasCount].name = gcstrdup(name);
  c->aliases[c->aliasCount].target = gcstrdup(target);
  c->aliasCount++;
}

static void goSpecApply(GoSpec *c, const char *section, const char *subsection,
                        const char *key, const char *value) {
  if (!c || !key || !value) return;

  /* Key bertitik (`hot.reload`) = section + key. */
  char sectionBuf[64];
  if ((!section || !*section) && strchr(key, '.')) {
    const char *dot = strchr(key, '.');
    size_t n = (size_t)(dot - key);
    if (n >= sizeof(sectionBuf)) n = sizeof(sectionBuf) - 1;
    memcpy(sectionBuf, key, n);
    sectionBuf[n] = '\0';
    section = sectionBuf;
    key = dot + 1;
  }

  /* hot.reload / hot.list (list inline ditangani goSpecApplyList). */
  if (section && !strcmp(section, "hot")) {
    if (!strcmp(key, "reload")) {
      bool on = true;
      if (goSpecParseBool(value, &on)) c->hot.reload = on;
    } else if (!strcmp(key, "list")) {
      goSpecHotAdd(c, value); /* item tunggal / block list */
    }
    return;
  }

  /* alias_paths: "@app": "{root}/app". */
  if (section && !strcmp(section, "alias_paths")) {
    goSpecAliasAdd(c, key, value);
    return;
  }

  /* view.engine: "rpx" (default) / "markdown". */
  if (section && !strcmp(section, "view")) {
    if (!strcmp(key, "engine")) c->viewEngine = gcstrdup(value);
    return;
  }

  /* build: emisi statis `rupa go build` (dest/base). */
  if (section && !strcmp(section, "build")) {
    if (!strcmp(key, "dest")) c->build.dest = gcstrdup(value);
    else if (!strcmp(key, "base")) c->build.base = gcstrdup(value);
    return;
  }

  /* Section settings (design web): host/port/protocol + list vps. */
  if (section && !strcmp(section, "settings")) {
    c->haveSettings = true;
    if (!subsection) {
      if (!strcmp(key, "host")) c->settings.host = gcstrdup(value);
      else if (!strcmp(key, "port")) c->settings.port = gcstrdup(value);
      else if (!strcmp(key, "protocol")) c->settings.protocol = gcstrdup(value);
      else if (!strcmp(key, "dbhost")) c->settings.dbhost = gcstrdup(value);
      else if (!strcmp(key, "dbport")) c->settings.dbport = gcstrdup(value);
      else if (!strcmp(key, "dbname")) c->settings.dbname = gcstrdup(value);
      else if (!strcmp(key, "dbuser")) c->settings.dbuser = gcstrdup(value);
      else if (!strcmp(key, "dbpass")) c->settings.dbpass = gcstrdup(value);
      else if (!strcmp(key, "secretKey")) c->settings.secretKey = gcstrdup(value);
      else if (!strcmp(key, "vps"))
        goSettingsAddVps(c, value); /* "- vps: ssh@host" — nilai di header */
    } else if (!strcmp(subsection, "vps")) {
      goSettingsAddVps(c, value);
    }
    return;
  }

  /* Top-level (android + web). */
  if (!strcmp(key, "name")) c->name = gcstrdup(value);
  else if (!strcmp(key, "root")) c->root = gcstrdup(value);
  else if (!strcmp(key, "author")) c->author = gcstrdup(value);
  else if (!strcmp(key, "version")) c->version = gcstrdup(value);
  else if (!strcmp(key, "target")) c->target = gcstrdup(value);
  else if (!strcmp(key, "arch")) c->arch = gcstrdup(value);
  else if (!strcmp(key, "debug")) (void)goSpecParseBool(value, &c->debug);
  else if (!strcmp(key, "release")) (void)goSpecParseBool(value, &c->release);
  else if (!strcmp(key, "domain")) c->domain = gcstrdup(value);
  else if (!strcmp(key, "wasm")) (void)goSpecParseBool(value, &c->wasm);
  /* Bentuk ringkas: `build: "{root}/dist"` = folder tujuan emisi statis.
   * Bentuk map `build: { dest, base }` tetap didukung. */
  else if (!strcmp(key, "build")) c->build.dest = gcstrdup(value);
}

static GoSpec goSpecDefaults(void) {
  GoSpec c = {0};
  c.name = gcstrdup("-");
  c.author = gcstrdup("-");
  c.version = gcstrdup("0.0.0");
  c.root = gcstrdup(".");
  /* Prioritas target utama adalah web (design/rupa_go.txt). */
  c.target = gcstrdup("web");
  c.arch = gcstrdup("unknown");
  c.debug = false;
  c.release = false;
  c.domain = gcstrdup("-");
  c.viewEngine = gcstrdup("rpx");
  c.build.dest = gcstrdup("{root}/dist");
  c.build.base = gcstrdup("");
  c.settings.host = gcstrdup("127.0.0.1");
  c.settings.port = gcstrdup("8000");
  c.settings.protocol = gcstrdup("http");
  c.settings.dbhost = gcstrdup("127.0.0.1");
  c.settings.dbport = gcstrdup("5432");
  c.settings.dbname = gcstrdup("app");
  c.settings.dbuser = gcstrdup("-");
  c.settings.dbpass = gcstrdup("-");
  c.settings.secretKey = NULL;
  /* Tanpa hot.list, runner memakai default serve.rp + entry main.rp. */
  c.hot.reload = true;
  return c;
}

static bool goFileExists(const char *path) {
  struct stat st;
  return stat(path, &st) == 0;
}

/* Baca seluruh file ke buffer malloc — NULL bila gagal. */
static char *goReadAllFile(const char *path) {
  FILE *fp = fopen(path, "rb");
  if (!fp) return NULL;
  fseek(fp, 0, SEEK_END);
  long size = ftell(fp);
  fseek(fp, 0, SEEK_SET);
  if (size < 0) {
    fclose(fp);
    return NULL;
  }
  char *buf = malloc((size_t)size + 1);
  if (!buf) {
    fclose(fp);
    return NULL;
  }
  size_t got = fread(buf, 1, (size_t)size, fp);
  fclose(fp);
  buf[got] = '\0';
  return buf;
}

/* ---- utilitas parser .spec ---- */

/* Buang komentar `#` di luar tanda kutip (list/map boleh berisi '#'). */
static void goSpecStripComment(char *s) {
  bool single = false, dbl = false;
  for (char *p = s; *p; p++) {
    if (*p == '\\' && (single || dbl)) {
      if (p[1]) p++;
      continue;
    }
    if (*p == '"' && !single)
      dbl = !dbl;
    else if (*p == '\'' && !dbl)
      single = !single;
    else if (*p == '#' && !single && !dbl) {
      *p = '\0';
      return;
    }
  }
}

/* Kedalaman bracket []/{} di luar kutip — untuk menggabung nilai
 * multiline sampai bracket penutupnya. */
static int goSpecBracketDepth(const char *s) {
  int depth = 0;
  bool single = false, dbl = false;
  for (const char *p = s; *p; p++) {
    if (*p == '\\' && (single || dbl)) {
      if (p[1]) p++;
      continue;
    }
    if (*p == '"' && !single)
      dbl = !dbl;
    else if (*p == '\'' && !dbl)
      single = !single;
    else if (!single && !dbl) {
      /* Delta bersih: baris penutup `]`/`}` harus mengurangi depth
       * kumulatif dari baris pembuka sebelumnya. */
      if (*p == '[' || *p == '{')
        depth++;
      else if (*p == ']' || *p == '}')
        depth--;
    }
  }
  return depth;
}

/* Titik dua pemisah key: value pertama di luar kutip. */
static char *goSpecFindColon(char *s) {
  bool single = false, dbl = false;
  for (char *p = s; *p; p++) {
    if (*p == '\\' && (single || dbl)) {
      if (p[1]) p++;
      continue;
    }
    if (*p == '"' && !single)
      dbl = !dbl;
    else if (*p == '\'' && !dbl)
      single = !single;
    else if (*p == ':' && !single && !dbl)
      return p;
  }
  return NULL;
}

static int goSpecIndentOf(const char *line) {
  int indent = 0;
  for (const char *q = line; *q && (*q == ' ' || *q == '\t'); q++)
    indent += (*q == '\t') ? 2 : 1;
  return indent;
}

static bool goSpecAppend(char **buf, size_t *cap, size_t *len, const char *s) {
  size_t n = strlen(s);
  if (*len + n + 2 > *cap) {
    size_t next = *cap ? *cap : 1024;
    while (next < *len + n + 2) next *= 2;
    char *grown = realloc(*buf, next);
    if (!grown) return false;
    *buf = grown;
    *cap = next;
  }
  if (*len && (*buf)[*len - 1] != '\n') (*buf)[(*len)++] = '\n';
  memcpy(*buf + *len, s, n);
  *len += n;
  (*buf)[*len] = '\0';
  return true;
}

/* Pecah isi list/map pada koma/newline level terluar. */
static void goSpecFlushItem(char *cur, size_t *len, char items[][512], int *count, int max) {
  if (*len == 0) return;
  cur[*len] = '\0';
  char *t = goSpecTrimSpace(cur);
  size_t l = strlen(t);
  while (l && t[l - 1] == ',') {
    t[--l] = '\0';
    t = goSpecTrimSpace(t);
    l = strlen(t);
  }
  if (*t && *count < max) {
    snprintf(items[*count], 512, "%s", t);
    (*count)++;
  }
  *len = 0;
}

static int goSpecSplitItems(const char *s, char items[][512], int max) {
  int count = 0;
  int depth = 0;
  bool single = false, dbl = false;
  char cur[512];
  size_t len = 0;
  cur[0] = '\0';

  for (const char *p = s; *p && count < max; p++) {
    char ch = *p;
    if (ch == '\\' && (single || dbl)) {
      if (len + 1 < sizeof(cur)) cur[len++] = ch;
      if (p[1] && len + 1 < sizeof(cur)) cur[len++] = *++p;
      continue;
    }
    if (ch == '"' && !single) {
      dbl = !dbl;
    } else if (ch == '\'' && !dbl) {
      single = !single;
    } else if (!single && !dbl) {
      if (ch == '[' || ch == '{') {
        if (len == 0 && depth == 0) continue; /* bracket pembuka terluar */
        depth++;
      } else if (ch == ']' || ch == '}') {
        if (depth == 0) continue; /* bracket penutup terluar */
        depth--;
        if (depth == 0) {
          goSpecFlushItem(cur, &len, items, &count, max);
          continue;
        }
      } else if ((ch == ',' || ch == '\n') && depth <= 1) {
        goSpecFlushItem(cur, &len, items, &count, max);
        continue;
      }
    }
    if (len + 1 < sizeof(cur)) cur[len++] = ch;
  }
  goSpecFlushItem(cur, &len, items, &count, max);
  return count;
}

static void goSpecApplyMap(GoSpec *c, const char *section, const char *key,
                           const char *value) {
  const char *target = section;
  if ((!target || !*target) && key &&
      (!strcmp(key, "settings") || !strcmp(key, "alias_paths") ||
       !strcmp(key, "view") || !strcmp(key, "build")))
    target = key;
  if (!target || !*target) return;

  char items[64][512];
  int n = goSpecSplitItems(value, items, 64);
  for (int i = 0; i < n; i++) {
    char *colon = goSpecFindColon(items[i]);
    if (!colon) continue;
    *colon = '\0';
    char *k = goSpecTrim(items[i]);
    char *v = goSpecTrim(colon + 1);
    size_t vl = strlen(v);
    if (vl && v[vl - 1] == ',') v[vl - 1] = '\0';
    v = goSpecTrim(v);
    if (*k) goSpecApply(c, target, NULL, k, v);
  }
}

static void goSpecApplyList(GoSpec *c, const char *section, const char *key,
                            const char *value) {
  char items[64][512];
  int n = goSpecSplitItems(value, items, 64);
  for (int i = 0; i < n; i++) {
    const char *item = goSpecTrim(items[i]);
    if (section && !strcmp(section, "hot") && !strcmp(key, "list"))
      goSpecHotAdd(c, item);
    else if (section && !strcmp(section, "settings") && !strcmp(key, "vps"))
      goSettingsAddVps(c, item);
  }
}

static void goSpecProcessLine(GoSpec *c, char *line, int indent, char *section,
                              char *subsection, int *subIndent) {
  char *t = goSpecTrimSpace(line);
  if (!*t) return;
  if (t[0] == '-') t = goSpecTrimSpace(t + 1);
  if (!*t) return;

  /* Sibling list item (indent kembali ke level header subsection)
   * keluar dari subsection: `- host:` setelah `- vps:` bukan anggota
   * vps — dia item settings berikutnya. */
  if (subsection[0] && indent <= *subIndent) subsection[0] = '\0';

  char *colon = goSpecFindColon(t);
  if (!colon) {
    /* Item daftar tanpa key — design web: "- settingan vps". */
    char *item = goSpecTrim(t);
    if (!strcmp(section, "settings") && !strcmp(subsection, "vps"))
      goSettingsAddVps(c, item);
    else if (!strcmp(section, "hot") && !strcmp(subsection, "list"))
      goSpecHotAdd(c, item);
    return;
  }
  *colon = '\0';
  char *key = goSpecTrim(t);
  /* Nilai berkutip tetap skalar meski diawali `{`/`[` — mis.
   * `build: "{root}/dist"` bukan map inline. */
  char *rawValue = colon + 1;
  while (*rawValue && isspace((unsigned char)*rawValue)) rawValue++;
  bool quotedValue = (*rawValue == '"' || *rawValue == '\'');
  char *value = goSpecTrim(colon + 1);
  size_t vl = strlen(value);
  if (vl && value[vl - 1] == ',') value[vl - 1] = '\0';
  value = goSpecTrim(value);

  if (!*value) {
    /* Header section (indent 0) / subsection (indent > 0). */
    if (indent == 0) {
      snprintf(section, 64, "%s", key);
      subsection[0] = '\0';
    } else if (section[0]) {
      snprintf(subsection, 64, "%s", key);
      *subIndent = indent;
    }
    return;
  }

  /* Key bertitik: hot.list / hot.reload. */
  char localSection[64];
  const char *sec = section;
  const char *k = key;
  char *dot = strchr(key, '.');
  if (dot) {
    *dot = '\0';
    snprintf(localSection, sizeof(localSection), "%s", key);
    sec = localSection;
    k = dot + 1;
  }

  if (!quotedValue && value[0] == '[') {
    goSpecApplyList(c, sec, k, value);
    return;
  }
  if (!quotedValue && value[0] == '{') {
    goSpecApplyMap(c, sec, k, value);
    return;
  }
  goSpecApply(c, sec, subsection[0] ? subsection : NULL, k, value);
}

/* Parser .spec line-based (plaintext maupun hasil decrypt) — satu
 * implementasi untuk kedua jalur. Mendukung key bertitik, komentar
 * `#` di luar kutip, serta nilai list `[ ... ]` / map `{ ... }`
 * multiline maupun inline. */
static void goSpecParseText(GoSpec *c, const char *text) {
  char *copy = strdup(text);
  if (!copy) return;

  char section[64] = {0};
  char subsection[64] = {0};
  int subIndent = 0;
  char *logical = NULL;
  size_t cap = 0, len = 0;
  int depth = 0;
  int indent = 0;

  for (char *p = copy; p; ) {
    char *nl = strchr(p, '\n');
    if (nl) *nl = '\0';
    char *line = p;
    size_t ll = strlen(line);
    if (ll && line[ll - 1] == '\r') line[ll - 1] = '\0';

    int lineIndent = goSpecIndentOf(line);
    goSpecStripComment(line);
    char *t = goSpecTrimSpace(line);

    if (depth == 0) {
      indent = lineIndent;
      len = 0;
      if (logical) logical[0] = '\0';
    }
    if (*t) {
      if (!goSpecAppend(&logical, &cap, &len, t)) break;
      depth += goSpecBracketDepth(t);
      if (depth < 0) depth = 0;
    }

    if (depth == 0 && logical && *logical)
      goSpecProcessLine(c, logical, indent, section, subsection, &subIndent);

    if (!nl) break;
    p = nl + 1;
  }

  /* Bracket tidak tertutup: tetap proses sebagai baris biasa. */
  if (depth > 0 && logical && *logical)
    goSpecProcessLine(c, logical, indent, section, subsection, &subIndent);

  free(logical);
  free(copy);
}

static void goSpecResolveRoot(GoSpec *c, const char *specDir);

/* Cari file konfigurasi di satu direktori: `spec` (visible, utama) lalu
 * `.spec` (legacy, tetap didukung). Return true bila ketemu. */
static bool goSpecFindInDir(const char *dir, char *out, size_t cap) {
  static const char *names[] = {"spec", ".spec"};
  for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
    int n = snprintf(out, cap, "%s/%s", dir, names[i]);
    if (n < 0 || (size_t)n >= cap) continue;
    struct stat st;
    if (stat(out, &st) == 0 && S_ISREG(st.st_mode)) return true;
  }
  return false;
}

static GoSpec goSpecLoad(void) {
  GoSpec c = goSpecDefaults();
  char cwd[PATH_MAX];
  if (!getcwd(cwd, sizeof(cwd))) return c;

  /* Walk-up cari spec/.spec (pola fmtLoadConfig). */
  char configPath[PATH_MAX + 16];
  char *dir = cwd;
  for (;;) {
    if (goSpecFindInDir(dir, configPath, sizeof(configPath))) break;
    if (strcmp(dir, "/") == 0) return c;
    char *slash = strrchr(dir, '/');
    if (!slash) return c;
    if (slash == dir) {
      dir[1] = '\0';
    } else {
      *slash = '\0';
    }
  }

  /* Direktori .spec = akar default. `root: <path>` di .spec menimpa
   * (relatif terhadap direktori ini) — di-resolve goSpecResolveRoot
   * setelah parse. */
  char *specDir = gcstrdup(dir);
  c.root = gcstrdup(dir);

  char *content = goReadAllFile(configPath);
  if (!content) return c;

  /* spec/.spec terenkripsi (rupa spec -e): header + hex. Prompt password,
   * decrypt penuh sebelum parse. Password salah = gagal jalan
   * (kredensial database tidak boleh dijawab dengan defaults). */
  if (!strncmp(content, "rupa-spec-enc:", 14)) {
    char algo[32] = {0};
    if (sscanf(content + 14, "%31s", algo) != 1) {
      fprintf(stderr, "rupa go: spec terenkripsi tapi header algo tidak valid\n");
      c.encryptedFailed = true;
      free(content);
      return c;
    }
    const char *hex = strchr(content, '\n');
    if (!hex) {
      fprintf(stderr, "rupa go: spec terenkripsi tidak berisi payload\n");
      c.encryptedFailed = true;
      free(content);
      return c;
    }
    hex++;
    /* Format: header algo, baris "check: <16hex>", lalu payload hex. */
    const char *checkHex = NULL;
    if (!strncmp(hex, "check: ", 7)) {
      checkHex = hex + 7;
      const char *nl = strchr(hex, '\n');
      if (!nl) {
        fprintf(stderr, "rupa go: spec terenkripsi tidak berisi payload\n");
        c.encryptedFailed = true;
        free(content);
        return c;
      }
      hex = nl + 1;
    }
    char pass[256];
    if (!specPromptPassword("spec password: ", pass, sizeof(pass)) || !*pass) {
      fprintf(stderr, "rupa go: password kosong — spec terenkripsi tidak dibuka\n");
      c.encryptedFailed = true;
      free(content);
      return c;
    }
    char *plain = specDecryptText(algo, pass, checkHex, hex);
    memset(pass, 0, sizeof(pass));
    free(content);
    if (!plain) {
      fprintf(stderr,
              "rupa go: decrypt gagal (password salah / spec bukan output 'rupa spec -e')\n");
      c.encryptedFailed = true;
      return c;
    }
    goSpecParseText(&c, plain);
    free(plain);
    goSpecResolveRoot(&c, specDir);
    return c;
  }

  goSpecParseText(&c, content);
  free(content);
  goSpecResolveRoot(&c, specDir);
  return c;
}

/* Root project aktif (dari .spec `root:`) untuk pencarian entry,
 * serve.rp, dan res/. Default "." = cwd. */
static const char *g_project_root = ".";

static const char *goProjectRoot(void) {
  return g_project_root;
}

static void goSetProjectRoot(const char *root) {
  if (root && *root) g_project_root = root;
}

/* Resolve `root:` dari .spec: `.` / kosong = direktori .spec; path
 * relatif lain digabung ke direktori .spec; absolut dipakai apa adanya.
 * Hasil: c->root = path absolut direktori akar project. */
static void goSpecResolveRoot(GoSpec *c, const char *specDir) {
  if (!c || !c->root || !*c->root) return;
  const char *r = c->root;
  if (!strcmp(r, ".")) {
    c->root = gcstrdup(specDir);
    return;
  }
  if (r[0] == '/') return; /* absolut: pakai apa adanya */
  size_t need = strlen(specDir) + strlen(r) + 2;
  char *joined = malloc(need);
  if (!joined) return;
  bool needSep = specDir[strlen(specDir) - 1] != '/';
  snprintf(joined, need, "%s%s%s", specDir, needSep ? "/" : "", r);
  c->root = joined;
}

/* Resolve template `build.dest`: `{root}` → akar project, path relatif
 * digabung ke akar project. Hasil: path absolut. */
static void goBuildDestPath(const GoSpec *spec, char *out, size_t cap) {
  const char *tmpl =
      (spec->build.dest && *spec->build.dest) ? spec->build.dest : "{root}/dist";
  const char *root = (spec->root && *spec->root) ? spec->root : ".";
  char expanded[PATH_MAX * 2];
  size_t used = 0;
  for (const char *p = tmpl; *p;) {
    if (!strncmp(p, "{root}", 6)) {
      int n = snprintf(expanded + used, sizeof(expanded) - used, "%s", root);
      if (n < 0 || (size_t)n >= sizeof(expanded) - used) break;
      used += (size_t)n;
      p += 6;
    } else {
      if (used + 1 < sizeof(expanded)) expanded[used++] = *p;
      p++;
    }
  }
  expanded[used] = '\0';
  if (expanded[0] == '/')
    rupaCopyStr(out, cap, expanded);
  else if (!strcmp(expanded, "."))
    rupaCopyStr(out, cap, root);
  else
    rupaCat3(out, cap, root, "/", expanded);
}

/* Resolve alias_paths: `{root}` → akar project, target relatif → root,
 * lalu validasi direktori. Alias yang tidak valid dilewati dengan
 * peringatan sekali (bukan menggagalkan `rupa go`). */
static void goSpecResolveAliases(GoSpec *c) {
  moduleAliasReset();
  if (!c) return;

  for (int i = 0; i < c->aliasCount; i++) {
    const char *name = c->aliases[i].name;
    const char *target = c->aliases[i].target;
    if (!name || name[0] != '@' || !name[1] || strchr(name + 1, '/')) {
      fprintf(stderr, "rupa go: alias_paths '%s' tidak valid (@nama) — diabaikan\n",
              name ? name : "-");
      continue;
    }

    char path[PATH_MAX * 4];
    size_t o = 0;
    bool usedRoot = false;
    for (const char *p = target; p && *p && o + 1 < sizeof(path);) {
      if (!strncmp(p, "{root}", 6)) {
        int n = snprintf(path + o, sizeof(path) - o, "%s", c->root ? c->root : ".");
        if (n > 0) o += (size_t)n;
        if (o >= sizeof(path)) o = sizeof(path) - 1;
        usedRoot = true;
        p += 6;
      } else {
        path[o++] = *p++;
      }
    }
    path[o] = '\0';
    if (!usedRoot && path[0] != '/') {
      const char *root = c->root ? c->root : ".";
      size_t need = strlen(root) + strlen(path) + 2;
      char *joined = malloc(need);
      if (joined) {
        snprintf(joined, need, "%s/%s", root, path);
        snprintf(path, sizeof(path), "%s", joined);
        free(joined);
      }
    }

    struct stat st;
    if (stat(path, &st) != 0 || !S_ISDIR(st.st_mode)) {
      fprintf(stderr, "rupa go: alias_paths '%s' -> %s (direktori tidak ditemukan) — diabaikan\n",
              name, path);
      continue;
    }
    if (!moduleAliasAdd(name, path))
      fprintf(stderr, "rupa go: alias_paths '%s' gagal didaftarkan — diabaikan\n", name);
  }
}

/* ==================== entry point: auto-cari main.rp ==================== */

/* Explicit file menang; bila argumen bukan file, cari main.rp proyek:
 * app/main.rp (design), lalu main.rp di root. NULL bila tidak ketemu. */
static const char *goFindEntry(const char *explicitPath) {
  static char buf[PATH_MAX];

  if (explicitPath) {
    struct stat st;
    if (stat(explicitPath, &st) == 0 && S_ISREG(st.st_mode)) return explicitPath;
    return NULL;
  }

  /* Cari entry dari root project (bukan cwd): app/main.rp dulu, lalu
   * main.rp langsung di root. */
  static const char *candidates[] = {"app/main.rp", "main.rp"};
  for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]); i++) {
    char full[PATH_MAX + 64];
    snprintf(full, sizeof(full), "%s/%s", goProjectRoot(), candidates[i]);
    struct stat st;
    if (stat(full, &st) == 0 && S_ISREG(st.st_mode)) {
      int n = snprintf(buf, sizeof(buf), "%s", full);
      if (n < 0 || n >= (int)sizeof(buf)) return NULL; /* truncated */
      return buf;
    }
  }
  return NULL;
}

/* Entry client WASM (mode SSR + hydrate): `<root>/app/client.rp`.
 * Bila ada, file ini yang dikompilasi ke app.wasm; `app/main.rp` tetap
 * dipakai server untuk merender halaman lewat rupa.view. */
static const char *goFindClientEntry(void) {
  static char buf[PATH_MAX];
  char full[PATH_MAX + 64];
  snprintf(full, sizeof(full), "%s/app/client.rp", goProjectRoot());
  struct stat st;
  if (stat(full, &st) != 0 || !S_ISREG(st.st_mode)) return NULL;
  int n = snprintf(buf, sizeof(buf), "%s", full);
  if (n < 0 || n >= (int)sizeof(buf)) return NULL;
  return buf;
}

static bool goWriteFileAtomic(const char *path, const void *data, size_t len);
static uint64_t goWatchHash(const char *root, int *count);

static bool goCopyFileTo(const char *src, const char *dst) {
  struct stat st;
  if (stat(src, &st) != 0 || !S_ISREG(st.st_mode)) return false;
  char *data = goReadAllFile(src);
  if (!data) return false;
  bool ok = goWriteFileAtomic(dst, data, (size_t)st.st_size);
  free(data);
  return ok;
}

/* Gabungkan path `a/b` ke out; return false bila hasil tidak muat. */
static bool goJoinPath(char *out, size_t cap, const char *a, const char *b) {
  if (!out || cap == 0 || !a || !b) return false;
  size_t alen = strlen(a);
  size_t blen = strlen(b);
  if (alen + 1 + blen + 1 > cap) return false;
  memcpy(out, a, alen);
  out[alen] = '/';
  memcpy(out + alen + 1, b, blen);
  out[alen + 1 + blen] = '\0';
  return true;
}

/* ==================== target list ==================== */

/* Tambah target ke opt (validasi); target pertama yang menang —
 * multi-target = emisi berkali-kali, menyusul setelah compile aktif. */
static bool goAddTarget(GoOptions *opt, const char *tok) {
  while (*tok == ' ') tok++;
  char *end = (char *)tok + strlen(tok);
  while (end > tok && end[-1] == ' ') end--;
  *end = '\0';
  if (!*tok) return true;
  if (!goTargetValid(tok)) {
    fprintf(stderr, "rupa go: unknown target '%s' (android, web, software, ios)\n", tok);
    return false;
  }
  if (!opt->haveTarget) {
    opt->target = gcstrdup(tok);
    opt->haveTarget = true;
  }
  return true;
}

/* Parse token target: "[web, ios]" bisa terpecah beberapa token oleh
 * shell. Return index token terakhir yang dikonsumsi, atau -1. */
static int goParseTargets(int argc, const char *argv[], int i, GoOptions *opt) {
  char list[256] = {0};
  int consumed = i;

  if (argv[i][0] == '[') {
    bool closed = false;
    while (consumed < argc && !closed) {
      const char *tok = argv[consumed];
      const char *open = list[0] ? NULL : strchr(tok, '[');
      const char *close = strchr(tok, ']');
      if (strlen(list) + strlen(tok) + 2 >= sizeof(list)) return -1;
      if (list[0]) strcat(list, " ");
      if (close) {
        if (open) {
          /* satu token: [web] / [web,ios] */
          strncat(list, open + 1, (size_t)(close - open - 1));
        } else {
          strncat(list, tok, (size_t)(close - tok));
        }
        closed = true; /* token penutup = consumed terakhir */
      } else if (open) {
        strcat(list, open + 1);
        consumed++;
      } else {
        strcat(list, tok);
        consumed++;
      }
    }
    if (!closed) return -1;
    for (int k = (int)strlen(list) - 1; k >= 0 && list[k] == ' '; k--)
      list[k] = '\0';
  } else {
    snprintf(list, sizeof(list), "%s", argv[i]);
    consumed = i;
  }

  /* list sendiri writable dan tak dipakai lagi setelah ini — tokenize
   * langsung; buf[128] lama malah memicu -Wformat-truncation. */
  char *save = NULL;
  for (char *tok = strtok_r(list, ",", &save); tok;
       tok = strtok_r(NULL, ",", &save)) {
    if (!goAddTarget(opt, tok)) return -1;
  }
  return consumed;
}

/* ==================== jalankan ==================== */

/* Jalankan satu file via pipeline penuh — prinsip run() (runner.c):
 * lex -> AST -> IR -> executeIRError. construct() class dieksekusi via
 * trampoline IR_INTERP saat deklarasi class tereksekusi. */
static int goRunFile(const char *path, const GoOptions *opt) {
  State *state = createGlobalState(1, false);
  if (!state || !state->buffer) {
    fprintf(stderr, "rupa go: failed to create state\n");
    return 1;
  }

  clearReplState(state->repl);
  clearInput(state->input);
  clearStateToken(state->tokens);
  clearStateContext(state->context);
  state->size = 0;
  analyzerReset();

  Buffer *buffer = state->buffer;
  if (!readfile(path, buffer)) {
    fprintf(stderr, "rupa go: cannot read file %s\n", path);
    return 1;
  }
  setSourceFilePath(path);
  resetUnsafeHtmlMode();

  addToHistory(state);
  addToInput(state);
  lexer(state);

  Flags *flags = state->input->flags;
  Token *tokens = state->tokens;
  if (!tokens || tokens->length == 0 || (flags && flags->isWaiting)) {
    if (opt->detail)
      fprintf(stderr, "rupa go: lexer stage failed (waiting=%d)\n",
              flags ? (int)flags->isWaiting : -1);
    printErrors(state->error);
    return 1;
  }

  Request request = createRequestWithError(tokens, 10, state->error);
  Node *node = processGenerate(&request);
  if (!node || node->length <= 0 || !hasAstDeclarations(tokens)) {
    if (opt->detail) fprintf(stderr, "rupa go: parse stage failed\n");
    printErrors(state->error);
    return 1;
  }

  int root = -1;
  for (int j = 0; j < node->length; j++) {
    if (node->ast[j].type == NODE_PROGRAM) {
      root = j;
      break;
    }
  }
  if (root < 0) {
    fprintf(stderr, "rupa go: program root not found\n");
    return 1;
  }

  IRModule *ir = createIR();
  if (!ir || !rewrite(node, -1, ir)) {
    if (opt->detail) fprintf(stderr, "rupa go: rewrite stage failed\n");
    printErrors(state->error);
    return 1;
  }

  Error *error = createError(10);
  int status = executeIRError(ir, node, error);
  if (status != 0) {
    printErrors(error);
    return status;
  }

  /* Modul single-shot — bebas dibebaskan setelah eksekusi. */
  irModuleFree(ir);
  return 0;
}

/* ==================== dev server (default) ==================== */

/* Eksekusi prototipe entry tanpa serve.rp dibisukan stderr-nya: entry
 * app-style (`main()` / `class main`) butuh `req`/`res` yang hanya ada per
 * request, jadi kegagalan di sini bukan error mode dev. Server default
 * tetap melaporkan error nyata saat melayani request. */
static void goDevProbeRun(const char *path, const GoOptions *opt) {
  fflush(stderr);
#if defined(RUPA_WINDOWS)
  int saved = _dup(_fileno(stderr));
  int devnull = _open("NUL", _O_WRONLY);
  if (devnull >= 0 && saved >= 0) _dup2(devnull, _fileno(stderr));
  if (devnull >= 0) _close(devnull);
  (void)goRunFile(path, opt);
  fflush(stderr);
  if (saved >= 0) {
    _dup2(saved, _fileno(stderr));
    _close(saved);
  }
#else
  int saved = dup(fileno(stderr));
  int devnull = open("/dev/null", O_WRONLY);
  if (devnull >= 0 && saved >= 0) dup2(devnull, fileno(stderr));
  if (devnull >= 0) close(devnull);
  (void)goRunFile(path, opt);
  fflush(stderr);
  if (saved >= 0) {
    dup2(saved, fileno(stderr));
    close(saved);
  }
#endif
}

/* Server default mode dev — berpacu dari .spec.settings (design:
 * "sistem akan menjalankan server default yang berpacu dari
 * .spec.settings"). Tanpa serve.rp, server ini menyajikan halaman
 * otomatis dari entry app/main.rp / main.rp (`/`) dan app/<path>.rp,
 * plus fallback file statis di akar project. Hot reload aktif karena
 * halaman di-parse ulang tiap request. */
static int goDevServer(const GoSpec *spec, const char *entry) {
  int port = atoi(spec->settings.port ? spec->settings.port : "8000");
  if (port <= 0 || port > 65535) port = 8000;
  return httpRunDefaultDev(entry, spec->root ? spec->root : ".", port,
                           spec->hot.reload);
}

/* ==================== web WASM (wasm: true) ==================== */

static void goMkdirP(const char *path) {
  if (!path || !*path) return;
  char buf[PATH_MAX * 2];
  size_t len = strlen(path);
  if (len >= sizeof(buf)) len = sizeof(buf) - 1;
  memcpy(buf, path, len);
  buf[len] = '\0';
  for (char *p = buf + 1; *p; p++) {
    if (*p == '/') {
      *p = '\0';
      (void)RUPA_MKDIR(buf);
      *p = '/';
    }
  }
  (void)RUPA_MKDIR(buf);
}

static bool goWriteFile(const char *path, const void *data, size_t len) {
  FILE *fp = fopen(path, "wb");
  if (!fp) return false;
  bool ok = len == 0 || fwrite(data, 1, len, fp) == len;
  if (fclose(fp) != 0) ok = false;
  return ok;
}

/* Pipeline frontend yang sama dengan goRunFile, lalu backend Track B
 * menulis .wasm. Output hanya ditulis backend bila seluruh IR didukung. */
static int goCompileWasmEntry(const char *path, const char *output) {
  State *state = createGlobalState(1, false);
  if (!state || !state->buffer) {
    fprintf(stderr, "rupa go: failed to create state\n");
    return 1;
  }

  clearReplState(state->repl);
  clearInput(state->input);
  clearStateToken(state->tokens);
  clearStateContext(state->context);
  state->size = 0;
  analyzerReset();

  Buffer *buffer = state->buffer;
  if (!readfile(path, buffer)) {
    fprintf(stderr, "rupa go: cannot read file %s\n", path);
    return 1;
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
    return 1;
  }

  Request request = createRequestWithError(tokens, 10, state->error);
  Node *node = processGenerate(&request);
  if (!node || node->length <= 0 || !hasAstDeclarations(tokens)) {
    printErrors(state->error);
    return 1;
  }

  IRModule *ir = createIR();
  rewriteSetWasmStdlib(true);
  bool rewritten = ir && rewrite(node, -1, ir);
  rewriteSetWasmStdlib(false);
  if (!rewritten) {
    printErrors(state->error);
    return 1;
  }

  int status = compileIRWithBackend(ir, node, path, output, BACKEND_WASM);
  irModuleFree(ir);
  return status;
}

/* Cari template bridge: env RUPA_WEB_TEMPLATE, lalu asset yang di-embed
 * ke binary (WsBuildfile: bade.embedded.webhost), lalu file di cwd atau
 * relatif binary / ancestor (fallback build tanpa satria). */
static char *goHostTemplateCopy(const unsigned char *data, size_t len) {
  if (!data || len == 0) return NULL;
  char *t = malloc(len + 1);
  if (!t) return NULL;
  memcpy(t, data, len);
  t[len] = '\0';
  return t;
}

static char *goHostTemplateFindUpward(const char *start) {
  if (!start || !*start) return NULL;
  char dir[PATH_MAX];
  if (strlen(start) >= sizeof(dir)) return NULL;
  snprintf(dir, sizeof(dir), "%s", start);
  for (int depth = 0; depth < 16; depth++) {
    char path[PATH_MAX * 2];
    int n = snprintf(path, sizeof(path), "%s/runtime/web/host.js.template", dir);
    if (n > 0 && (size_t)n < sizeof(path)) {
      char *t = goReadAllFile(path);
      if (t) return t;
    }
    if (!strcmp(dir, "/") || !strcmp(dir, ".")) break;
    char *slash = strrchr(dir, '/');
    if (!slash) break;
    if (slash == dir)
      dir[1] = '\0';
    else
      *slash = '\0';
  }
  return NULL;
}

static char *goLoadHostTemplate(void) {
  const char *env = getenv("RUPA_WEB_TEMPLATE");
  if (env && *env) {
    char *t = goReadAllFile(env);
    if (t) return t;
  }
  {
    const unsigned char *data = NULL;
    size_t size = 0;
    if (badeEmbeddedAsset("webhost", &data, &size)) {
      char *t = goHostTemplateCopy(data, size);
      if (t) return t;
    }
  }
  static const char *cands[] = {
      "runtime/web/host.js.template",
      "../runtime/web/host.js.template",
      "../../runtime/web/host.js.template",
  };
  for (size_t i = 0; i < sizeof(cands) / sizeof(cands[0]); i++) {
    char *t = goReadAllFile(cands[i]);
    if (t) return t;
  }
  char cwd[PATH_MAX];
  if (getcwd(cwd, sizeof(cwd))) {
    char *t = goHostTemplateFindUpward(cwd);
    if (t) return t;
  }
#if GO_HAS_READLINK
  char exe[PATH_MAX];
  ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
  if (n > 0) {
    exe[n] = '\0';
    char *slash = strrchr(exe, '/');
    if (slash) {
      *slash = '\0';
      char *t = goHostTemplateFindUpward(exe);
      if (t) return t;
    }
  }
#endif
  return NULL;
}

static uint64_t goFnv1a(const unsigned char *data, size_t len) {
  uint64_t h = 1469598103934665603ULL;
  for (size_t i = 0; i < len; i++) {
    h ^= data[i];
    h *= 1099511628211ULL;
  }
  return h;
}

/* Emit web client WASM ke `dest`: app.wasm, rupa-host.js, index.html,
 * manifest.json. Mengembalikan 0 sukses. */
/* Tulis lewat file `.tmp` lalu rename — browser tidak pernah membaca file
 * yang setengah jadi saat dev server me-rebuild. */
static bool goWriteFileAtomic(const char *path, const void *data, size_t len) {
  char tmp[PATH_MAX * 2 + 8];
  int n = snprintf(tmp, sizeof(tmp), "%s.tmp", path);
  if (n < 0 || (size_t)n >= sizeof(tmp)) return false;
  if (!goWriteFile(tmp, data, len)) {
    remove(tmp);
    return false;
  }
  if (rename(tmp, path) != 0) {
    remove(tmp);
    return false;
  }
  return true;
}

/* Nama file source JavaScript aplikasi yang dilarang (Level A). */
static bool goAuditJsExt(const char *name) {
  const char *dot = name ? strrchr(name, '.') : NULL;
  if (!dot) return false;
  return !strcmp(dot, ".js") || !strcmp(dot, ".mjs") || !strcmp(dot, ".cjs");
}

static void goAuditScanDir(const char *dir, int depth, int *count) {
  if (depth > 12) return;
  DIR *d = opendir(dir);
  if (!d) return;
  struct dirent *e;
  while ((e = readdir(d)) != NULL) {
    if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
    if (!strcmp(e->d_name, ".git") || !strcmp(e->d_name, "node_modules") ||
        !strcmp(e->d_name, "dist"))
      continue;
    char path[PATH_MAX * 2];
    int n = snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
    if (n < 0 || (size_t)n >= sizeof(path)) continue;
    struct stat st;
    if (stat(path, &st) != 0) continue;
    if (S_ISDIR(st.st_mode)) goAuditScanDir(path, depth + 1, count);
    else if (S_ISREG(st.st_mode) && goAuditJsExt(e->d_name)) (*count)++;
  }
  closedir(d);
}

/* Bridge generated tidak boleh memuat eval/Function (keamanan Level A). */
static bool goBridgeUnsafe(const char *tpl) {
  return strstr(tpl, "eval(") != NULL || strstr(tpl, "new Function") != NULL ||
         strstr(tpl, "Function(") != NULL;
}

/* ==================== audit capability import WASM ==================== */

typedef struct GoWasmImport {
  char *module;
  char *name;
} GoWasmImport;

typedef struct GoWasmImportList {
  GoWasmImport *items;
  size_t count;
  size_t cap;
} GoWasmImportList;

static bool goWasmReadU32(const unsigned char *buf, size_t end, size_t *pos,
                          uint32_t *out) {
  if (!buf || !pos || !out) return false;
  uint32_t v = 0;
  unsigned shift = 0;
  for (int i = 0; i < 5; i++) {
    if (*pos >= end) return false;
    unsigned char b = buf[(*pos)++];
    v |= (uint32_t)(b & 0x7f) << shift;
    if (!(b & 0x80)) {
      *out = v;
      return true;
    }
    shift += 7;
  }
  return false;
}

static bool goWasmReadName(const unsigned char *buf, size_t end, size_t *pos,
                           char **out) {
  uint32_t len = 0;
  if (!out || !goWasmReadU32(buf, end, pos, &len)) return false;
  if ((size_t)len > end - *pos) return false;
  char *s = (char *)malloc((size_t)len + 1);
  if (!s) return false;
  if (len) memcpy(s, buf + *pos, len);
  s[len] = '\0';
  *pos += len;
  *out = s;
  return true;
}

static bool goWasmImportAdd(GoWasmImportList *list, const char *module,
                            const char *name) {
  if (!list || !module || !name) return false;
  if (list->count == list->cap) {
    size_t next = list->cap ? list->cap * 2 : 16;
    GoWasmImport *items = realloc(list->items, next * sizeof(*items));
    if (!items) return false;
    list->items = items;
    list->cap = next;
  }
  char *m = malloc(strlen(module) + 1);
  char *n = malloc(strlen(name) + 1);
  if (!m || !n) {
    free(m);
    free(n);
    return false;
  }
  strcpy(m, module);
  strcpy(n, name);
  list->items[list->count].module = m;
  list->items[list->count].name = n;
  list->count++;
  return true;
}

static void goWasmImportsFree(GoWasmImportList *list) {
  if (!list) return;
  for (size_t i = 0; i < list->count; i++) {
    free(list->items[i].module);
    free(list->items[i].name);
  }
  free(list->items);
  list->items = NULL;
  list->count = 0;
  list->cap = 0;
}

/* Baca section import (id 2) dari binary WASM hasil compiler. Hanya nama
 * module + field yang diambil; isi type/limits dilewati dengan validasi
 * batas section agar file rusak tidak lolos audit. */
static bool goWasmCollectImports(const unsigned char *buf, size_t len,
                                 GoWasmImportList *out) {
  static const unsigned char magic[8] = {0x00, 0x61, 0x73, 0x6d, 0x01,
                                         0x00, 0x00, 0x00};
  if (!buf || !out || len < 8 || memcmp(buf, magic, 8) != 0) return false;
  size_t pos = 8;
  while (pos < len) {
    if (pos >= len) return false;
    unsigned char id = buf[pos++];
    uint32_t size = 0;
    if (!goWasmReadU32(buf, len, &pos, &size)) return false;
    if ((size_t)size > len - pos) return false;
    size_t end = pos + size;
    if (id == 2) {
      uint32_t count = 0;
      if (!goWasmReadU32(buf, end, &pos, &count)) return false;
      if (count > 256) return false;
      for (uint32_t i = 0; i < count; i++) {
        char *module = NULL;
        char *name = NULL;
        if (!goWasmReadName(buf, end, &pos, &module)) return false;
        if (!goWasmReadName(buf, end, &pos, &name)) {
          free(module);
          return false;
        }
        if (pos >= end) {
          free(module);
          free(name);
          return false;
        }
        unsigned char kind = buf[pos++];
        bool ok = false;
        if (kind == 0) {
          uint32_t typeIdx = 0;
          ok = goWasmReadU32(buf, end, &pos, &typeIdx);
        } else if (kind == 1) {
          if (pos < end) {
            pos++; /* reftype */
            uint32_t flags = 0, min = 0;
            if (goWasmReadU32(buf, end, &pos, &flags) &&
                goWasmReadU32(buf, end, &pos, &min)) {
              ok = true;
              if (flags & 1) {
                uint32_t max = 0;
                ok = goWasmReadU32(buf, end, &pos, &max);
              }
            }
          }
        } else if (kind == 2) {
          uint32_t flags = 0, min = 0;
          if (goWasmReadU32(buf, end, &pos, &flags) &&
              goWasmReadU32(buf, end, &pos, &min)) {
            ok = true;
            if (flags & 1) {
              uint32_t max = 0;
              ok = goWasmReadU32(buf, end, &pos, &max);
            }
          }
        } else if (kind == 3) {
          if (end - pos >= 2) {
            pos += 2; /* valtype + mutability */
            ok = true;
          }
        }
        if (!ok || !goWasmImportAdd(out, module, name)) {
          free(module);
          free(name);
          return false;
        }
        free(module);
        free(name);
      }
      if (pos != end) return false;
    }
    pos = end;
  }
  return true;
}

/* Capability yang boleh diimpor modul web: WASI stdout/exit dan helper
 * host ABI (Lampiran host.h). Import lain menggagalkan build. */
static bool goWasmCapabilityAllowed(const char *module, const char *name) {
  if (!module || !name) return false;
  if (!strcmp(module, "wasi_snapshot_preview1")) {
    return !strcmp(name, "fd_write") || !strcmp(name, "proc_exit");
  }
  if (strcmp(module, "rupa_host")) return false;
  static const char *const allowed[] = {
      "dom_query",      "dom_create",       "dom_create_text",
      "dom_set_text",   "dom_set_attr",     "dom_remove_attr",
      "dom_append",     "dom_add_event",    "dom_set_prop",
      "dom_insert_before", "dom_remove",    "dom_move",
      "dom_remove_event", "dom_focus",      "dom_scroll_into_view",
      "dom_batch_begin", "dom_batch_end",  "log_write",
      "storage_get",    "storage_set",      "nav_push",
      "nav_replace",    "nav_current",      "env_now_ms",
      "env_random",     "timer_set",        "timer_clear",
      "queue_microtask", "net_fetch",       "net_abort",
      "dom_get_value"};
  for (size_t i = 0; i < sizeof(allowed) / sizeof(allowed[0]); i++) {
    if (!strcmp(name, allowed[i])) return true;
  }
  return false;
}

/* ==================== assets web ==================== */

/* Asset publik yang ikut diemisi ke `dist/assets/` (sama dengan whitelist
 * dev server minus .js/.html agar audit 0% JS tidak lolos diam-diam). */
static bool goAssetExtAllowed(const char *name) {
  static const char *allowed[] = {
      ".css",  ".svg",  ".png",  ".jpg",  ".jpeg", ".gif",  ".webp",
      ".avif", ".ico",  ".bmp",  ".woff", ".woff2", ".ttf", ".otf",
      ".eot",  ".txt",  ".xml",  ".webmanifest", ".mp4", ".webm",
      ".mp3",  ".wav",  ".ogg",  ".pdf"};
  const char *ext = strrchr(name, '.');
  if (!ext || !ext[1]) return false;
  for (size_t i = 0; i < sizeof(allowed) / sizeof(allowed[0]); i++) {
    if (!strcasecmp(ext, allowed[i])) return true;
  }
  return false;
}

static bool goAssetNameSafe(const char *name) {
  if (!name || !*name || name[0] == '.') return false;
  for (const unsigned char *p = (const unsigned char *)name; *p; p++) {
    if (*p < 0x20 || *p == '"' || *p == '\\' || *p == 0x7f) return false;
  }
  return true;
}

typedef struct GoAsset {
  char *rel;
  size_t bytes;
  uint64_t hash;
} GoAsset;

typedef struct GoAssetList {
  GoAsset *items;
  size_t count;
  size_t cap;
} GoAssetList;

static bool goAssetListAdd(GoAssetList *list, const char *rel, size_t bytes,
                           uint64_t hash) {
  if (list->count == list->cap) {
    size_t next = list->cap ? list->cap * 2 : 16;
    GoAsset *items = realloc(list->items, next * sizeof(*items));
    if (!items) return false;
    list->items = items;
    list->cap = next;
  }
  char *copy = malloc(strlen(rel) + 1);
  if (!copy) return false;
  strcpy(copy, rel);
  list->items[list->count].rel = copy;
  list->items[list->count].bytes = bytes;
  list->items[list->count].hash = hash;
  list->count++;
  return true;
}

static void goAssetListFree(GoAssetList *list) {
  if (!list) return;
  for (size_t i = 0; i < list->count; i++) free(list->items[i].rel);
  free(list->items);
  list->items = NULL;
  list->count = 0;
  list->cap = 0;
}

static const GoAsset *goAssetFind(const GoAssetList *list, const char *rel) {
  if (!list) return NULL;
  for (size_t i = 0; i < list->count; i++) {
    if (!strcmp(list->items[i].rel, rel)) return &list->items[i];
  }
  return NULL;
}

static void goMkdirParent(const char *path) {
  char buf[PATH_MAX * 2];
  size_t len = path ? strlen(path) : 0;
  if (len == 0 || len >= sizeof(buf)) return;
  memcpy(buf, path, len + 1);
  char *slash = strrchr(buf, '/');
  if (!slash) return;
  *slash = '\0';
  if (buf[0]) goMkdirP(buf);
}

static void goRemoveTree(const char *path) {
  struct stat st;
  if (stat(path, &st) != 0) return;
  if (S_ISDIR(st.st_mode)) {
    DIR *d = opendir(path);
    if (d) {
      struct dirent *e;
      while ((e = readdir(d)) != NULL) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char child[PATH_MAX * 2];
        int n = snprintf(child, sizeof(child), "%s/%s", path, e->d_name);
        if (n < 0 || (size_t)n >= sizeof(child)) continue;
        goRemoveTree(child);
      }
      closedir(d);
    }
#if defined(RUPA_WINDOWS)
    _rmdir(path);
#else
    rmdir(path);
#endif
  } else {
    (void)RUPA_UNLINK(path);
  }
}

/* Salin `assets/` proyek ke `destDir` dengan FNV-1a per file. Path relatif
 * disimpan relatif terhadap dist (mis. "assets/style.css"). */
static bool goAssetScanDir(const char *srcDir, const char *relBase,
                           const char *destDir, GoAssetList *list, int depth) {
  if (depth > 8) return true;
  DIR *d = opendir(srcDir);
  if (!d) return false;
  struct dirent *e;
  bool ok = true;
  while (ok && (e = readdir(d)) != NULL) {
    const char *name = e->d_name;
    if (!strcmp(name, ".") || !strcmp(name, "..")) continue;
    if (!goAssetNameSafe(name)) continue;
    char src[PATH_MAX * 2], rel[PATH_MAX * 2];
    int n1 = snprintf(src, sizeof(src), "%s/%s", srcDir, name);
    int n2 = snprintf(rel, sizeof(rel), "%s/%s", relBase, name);
    if (n1 < 0 || (size_t)n1 >= sizeof(src) || n2 < 0 ||
        (size_t)n2 >= sizeof(rel))
      continue;
    struct stat st;
    if (stat(src, &st) != 0) continue;
    if (S_ISDIR(st.st_mode)) {
      ok = goAssetScanDir(src, rel, destDir, list, depth + 1);
    } else if (S_ISREG(st.st_mode)) {
      if (!goAssetExtAllowed(name)) continue;
      size_t bytes = (size_t)st.st_size;
      char *data = goReadAllFile(src);
      if (!data && bytes > 0) {
        ok = false;
        break;
      }
      uint64_t hash = goFnv1a((const unsigned char *)data, bytes);
      char out[PATH_MAX * 2];
      int n3 = snprintf(out, sizeof(out), "%s/%s", destDir, rel);
      if (n3 < 0 || (size_t)n3 >= sizeof(out)) {
        free(data);
        continue;
      }
      goMkdirParent(out);
      if (!goWriteFileAtomic(out, data, bytes)) {
        free(data);
        ok = false;
        break;
      }
      free(data);
      if (!goAssetListAdd(list, rel, bytes, hash)) {
        ok = false;
        break;
      }
    }
  }
  closedir(d);
  return ok;
}

/* Sisipkan query `?v=<hash>` pada referensi `assets/style.css` di HTML.
 * Dipakai untuk halaman SSR hasil serveBuild agar cache busting sama
 * dengan shell client-only dan manifest. */
static char *goHtmlRewriteCssHash(const char *html, uint64_t hash) {
  static const char needle[] = "assets/style.css";
  const size_t nlen = sizeof(needle) - 1;
  char query[32];
  int qn = snprintf(query, sizeof(query), "?v=%016llx",
                    (unsigned long long)hash);
  if (qn <= 0 || (size_t)qn >= sizeof(query)) return NULL;
  size_t qlen = (size_t)qn;
  size_t hlen = strlen(html);
  size_t hits = 0;
  for (const char *q = html; (q = strstr(q, needle)) != NULL; q += nlen) {
    const char *after = q + nlen;
    unsigned char prev = q > html ? (unsigned char)q[-1] : 0;
    bool boundary =
        q == html || !(isalnum(prev) || prev == '_' || prev == '-');
    if (boundary && (*after == '"' || *after == '\'')) hits++;
  }
  if (hits == 0) {
    char *copy = malloc(hlen + 1);
    if (copy) memcpy(copy, html, hlen + 1);
    return copy;
  }
  char *out = malloc(hlen + hits * qlen + 1);
  if (!out) return NULL;
  size_t used = 0;
  const char *p = html;
  while (*p) {
    const char *hit = strstr(p, needle);
    if (!hit) {
      size_t rem = strlen(p);
      if (rem) memcpy(out + used, p, rem);
      used += rem;
      break;
    }
    size_t pre = (size_t)(hit - p);
    if (pre) memcpy(out + used, p, pre);
    used += pre;
    const char *after = hit + nlen;
    unsigned char prev = hit > html ? (unsigned char)hit[-1] : 0;
    bool boundary =
        hit == html || !(isalnum(prev) || prev == '_' || prev == '-');
    memcpy(out + used, hit, nlen);
    used += nlen;
    if (boundary && (*after == '"' || *after == '\'')) {
      memcpy(out + used, query, qlen);
      used += qlen;
    }
    p = after;
  }
  out[used] = '\0';
  return out;
}

static bool goHtmlRewriteDir(const char *dir, uint64_t hash, int depth) {
  if (depth > 12) return true;
  DIR *d = opendir(dir);
  if (!d) return false;
  bool ok = true;
  struct dirent *e;
  while (ok && (e = readdir(d)) != NULL) {
    if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
    char path[PATH_MAX * 2];
    int n = snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
    if (n < 0 || (size_t)n >= sizeof(path)) continue;
    struct stat st;
    if (stat(path, &st) != 0) continue;
    if (S_ISDIR(st.st_mode)) {
      ok = goHtmlRewriteDir(path, hash, depth + 1);
    } else if (S_ISREG(st.st_mode)) {
      const char *dot = strrchr(e->d_name, '.');
      if (!dot || strcmp(dot, ".html")) continue;
      char *html = goReadAllFile(path);
      if (!html) {
        ok = false;
        break;
      }
      char *next = goHtmlRewriteCssHash(html, hash);
      if (!next) {
        free(html);
        ok = false;
        break;
      }
      if (strcmp(html, next) != 0 &&
          !goWriteFileAtomic(path, next, strlen(next))) {
        free(html);
        free(next);
        ok = false;
        break;
      }
      free(html);
      free(next);
    }
  }
  closedir(d);
  return ok;
}

static bool goBufAddf(char *buf, size_t cap, size_t *off, const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(buf + *off, cap - *off, fmt, ap);
  va_end(ap);
  if (n < 0 || (size_t)n >= cap - *off) return false;
  *off += (size_t)n;
  return true;
}

static int goWasmEmit(const GoSpec *spec, const char *entry, const char *dest,
                      bool dev, bool quiet, bool strictAudit) {
  (void)spec;
  if (!entry || !*entry) {
    fprintf(stderr, "rupa go: entry Rupa tidak ditemukan untuk build web wasm\n");
    return 1;
  }
  goMkdirP(dest);

  char wasmPath[PATH_MAX * 2], bridgePath[PATH_MAX * 2];
  char indexPath[PATH_MAX * 2], manifestPath[PATH_MAX * 2];
  char wasmTmp[PATH_MAX * 2 + 8];
  snprintf(wasmPath, sizeof(wasmPath), "%s/app.wasm", dest);
  snprintf(wasmTmp, sizeof(wasmTmp), "%s.tmp", wasmPath);
  snprintf(bridgePath, sizeof(bridgePath), "%s/rupa-host.js", dest);
  snprintf(indexPath, sizeof(indexPath), "%s/index.html", dest);
  snprintf(manifestPath, sizeof(manifestPath), "%s/manifest.json", dest);

  char *tpl = goLoadHostTemplate();
  if (!tpl) {
    fprintf(stderr,
            "rupa go: template bridge tidak ditemukan "
            "(runtime/web/host.js.template; set RUPA_WEB_TEMPLATE)\n");
    return 1;
  }
  if (goBridgeUnsafe(tpl)) {
    fprintf(stderr,
            "rupa go: template bridge memuat eval/Function (dilarang; "
            "CSP-compatible tanpa eval)\n");
    free(tpl);
    return 1;
  }

  if (goCompileWasmEntry(entry, wasmTmp) != 0) {
    fprintf(stderr, "rupa go: gagal compile wasm: %s\n", entry);
    remove(wasmTmp);
    free(tpl);
    return 1;
  }

  struct stat wst;
  size_t wasmBytes = 0;
  unsigned char *wasmData = NULL;
  if (stat(wasmTmp, &wst) != 0 || wst.st_size <= 0 ||
      (wasmData = (unsigned char *)goReadAllFile(wasmTmp)) == NULL) {
    fprintf(stderr, "rupa go: gagal membaca hasil compile wasm\n");
    remove(wasmTmp);
    free(tpl);
    return 1;
  }
  wasmBytes = (size_t)wst.st_size;
  GoWasmImportList imports = {0};
  if (!goWasmCollectImports(wasmData, wasmBytes, &imports)) {
    fprintf(stderr, "rupa go: format wasm hasil compile tidak valid\n");
    free(wasmData);
    remove(wasmTmp);
    free(tpl);
    return 1;
  }
  bool importsOk = true;
  for (size_t i = 0; i < imports.count; i++) {
    if (!goWasmCapabilityAllowed(imports.items[i].module,
                                 imports.items[i].name)) {
      fprintf(stderr, "rupa go: import wasm tidak diizinkan: %s.%s\n",
              imports.items[i].module, imports.items[i].name);
      importsOk = false;
    }
  }
  uint64_t buildId = goFnv1a(wasmData, wasmBytes);
  free(wasmData);
  if (dev) {
    /* Mode dev: build id juga mencerminkan perubahan sumber .rp/.rpx/spec
     * (bukan hanya byte wasm), supaya perubahan template SSR tetap memicu
     * reload bridge walau app.wasm tidak berubah. */
    int srcCount = 0;
    uint64_t srcHash = goWatchHash(goProjectRoot(), &srcCount);
    buildId ^= srcHash * 1099511628211ULL;
  }
  if (!importsOk) {
    remove(wasmTmp);
    goWasmImportsFree(&imports);
    free(tpl);
    return 1;
  }
  if (rename(wasmTmp, wasmPath) != 0) {
    fprintf(stderr, "rupa go: gagal menulis %s\n", wasmPath);
    remove(wasmTmp);
    goWasmImportsFree(&imports);
    free(tpl);
    return 1;
  }

  bool wroteBridge = goWriteFileAtomic(bridgePath, tpl, strlen(tpl));
  size_t bridgeBytes = strlen(tpl);
  free(tpl);
  if (!wroteBridge) {
    fprintf(stderr, "rupa go: gagal menulis %s\n", bridgePath);
    return 1;
  }

  /* Asset pipeline: salin `<root>/assets` (rekursif) ke `dest/assets`. */
  GoAssetList assets = {0};
  const char *assetRoot = goProjectRoot();
  if (!assetRoot || !*assetRoot) assetRoot = ".";
  char assetsSrc[PATH_MAX * 2], assetsDest[PATH_MAX * 2];
  snprintf(assetsSrc, sizeof(assetsSrc), "%s/assets", assetRoot);
  snprintf(assetsDest, sizeof(assetsDest), "%s/assets", dest);
  goRemoveTree(assetsDest);
  struct stat ast;
  if (stat(assetsSrc, &ast) == 0 && S_ISDIR(ast.st_mode)) {
    goMkdirP(assetsDest);
    if (!goAssetScanDir(assetsSrc, "assets", dest, &assets, 0)) {
      fprintf(stderr, "rupa go: gagal menyalin assets dari %s\n", assetsSrc);
      goAssetListFree(&assets);
      goWasmImportsFree(&imports);
      return 1;
    }
  }

  const GoAsset *css = goAssetFind(&assets, "assets/style.css");
  char cssLine[256] = "";
  if (css) {
    snprintf(cssLine, sizeof(cssLine),
             "  <link rel=\"stylesheet\" href=\"./assets/style.css?v=%016llx\">\n",
             (unsigned long long)css->hash);
  }
  char indexHtml[2048];
  int ilen = snprintf(
      indexHtml, sizeof(indexHtml),
      "<!doctype html>\n"
      "<html lang=\"id\">\n"
      "<head>\n"
      "  <meta charset=\"utf-8\">\n"
      "  <meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">\n"
      "  <meta http-equiv=\"Content-Security-Policy\" content=\"default-src 'self'; script-src 'self' 'wasm-unsafe-eval'; style-src 'self'; img-src 'self' data:; connect-src 'self'; object-src 'none'; base-uri 'none'; form-action 'self'\">\n"
      "  <title>Rupa WASM</title>\n"
      "%s"
      "</head>\n"
      "<body>\n"
      "<main id=\"app\"><pre id=\"out\"></pre></main>\n"
      "<script type=\"module\" src=\"./rupa-host.js\"></script>\n"
      "</body>\n"
      "</html>\n",
      cssLine);
  if (ilen < 0 || (size_t)ilen >= sizeof(indexHtml) ||
      !goWriteFileAtomic(indexPath, indexHtml, (size_t)ilen)) {
    fprintf(stderr, "rupa go: gagal menulis %s\n", indexPath);
    goAssetListFree(&assets);
    goWasmImportsFree(&imports);
    return 1;
  }

  int sourceJs = 0;
  const char *auditRoot = goProjectRoot();
  goAuditScanDir(auditRoot && *auditRoot ? auditRoot : ".", 0, &sourceJs);

  size_t mcap = 2048 + imports.count * 96;
  for (size_t i = 0; i < assets.count; i++) {
    mcap += strlen(assets.items[i].rel) + 256;
  }
  char *manifest = malloc(mcap);
  if (!manifest) {
    fprintf(stderr, "rupa go: gagal menulis %s\n", manifestPath);
    goAssetListFree(&assets);
    goWasmImportsFree(&imports);
    return 1;
  }
  size_t moff = 0;
  bool mok = goBufAddf(
      manifest, mcap, &moff,
      "{\n"
      "  \"format\": \"rupa-web-wasm-v1\",\n"
      "  \"wasm\": \"app.wasm\",\n"
      "  \"bridge\": \"rupa-host.js\",\n"
      "  \"index\": \"index.html\",\n"
      "  \"wasm_bytes\": %zu,\n"
      "  \"bridge_bytes\": %zu,\n"
      "  \"build\": \"%016llx\",\n"
      "  \"dev\": %s,\n"
      "  \"reload\": %s,\n"
      "  \"source_js\": %d,\n"
      "  \"assets\": [",
      wasmBytes, bridgeBytes, (unsigned long long)buildId,
      dev ? "true" : "false", dev ? "true" : "false", sourceJs);
  for (size_t i = 0; mok && i < assets.count; i++) {
    const GoAsset *it = &assets.items[i];
    mok = goBufAddf(manifest, mcap, &moff,
                    "%s\n    {\"path\": \"%s\", \"bytes\": %zu, \"hash\": \"%016llx\"}",
                    i ? "," : "", it->rel, it->bytes,
                    (unsigned long long)it->hash);
  }
  if (mok) {
    mok = goBufAddf(manifest, mcap, &moff,
                    assets.count ? "\n  ],\n" : "],\n");
  }
  if (mok) {
    mok = goBufAddf(manifest, mcap, &moff,
                    "  \"capabilities\": [");
  }
  for (size_t i = 0; mok && i < imports.count; i++) {
    mok = goBufAddf(manifest, mcap, &moff, "%s\"%s.%s\"", i ? ", " : "",
                    imports.items[i].module, imports.items[i].name);
  }
  if (mok) {
    mok = goBufAddf(manifest, mcap, &moff, "],\n");
  }
  if (mok) {
    mok = goBufAddf(manifest, mcap, &moff,
                    "  \"generated_js\": 1\n"
                    "}\n");
  }
  if (!mok || !goWriteFileAtomic(manifestPath, manifest, moff)) {
    fprintf(stderr, "rupa go: gagal menulis %s\n", manifestPath);
    free(manifest);
    goAssetListFree(&assets);
    goWasmImportsFree(&imports);
    return 1;
  }
  free(manifest);
  goWasmImportsFree(&imports);

  if (!quiet) {
    printf("web: %zu bytes app.wasm (build %016llx)\n", wasmBytes,
           (unsigned long long)buildId);
    printf("web: %zu bytes rupa-host.js (generated bridge)\n", bridgeBytes);
    printf("web: %zu asset(s) -> %s/assets\n", assets.count, dest);
    printf("web: index.html + manifest.json -> %s\n", dest);
    printf("audit: source js files : %d\n", sourceJs);
    printf("audit: generated bridge: rupa-host.js\n");
    if (sourceJs > 0)
      printf("audit: status : FAIL (%d file JavaScript aplikasi di source)\n",
             sourceJs);
    else
      printf("audit: status : PASS (0%% JavaScript aplikasi)\n");
  }
  goAssetListFree(&assets);
  if (strictAudit && sourceJs > 0) return 1;
  return 0;
}

/* ==================== watch/rebuild dev wasm ==================== */

typedef struct GoWasmWatch {
  const GoSpec *spec;
  char *entry;
  char *dest;
  char *root;
} GoWasmWatch;

static bool goWatchExt(const char *name) {
  if (!name) return false;
  if (!strcmp(name, "spec") || !strcmp(name, ".spec")) return true;
  const char *dot = strrchr(name, '.');
  if (!dot) return false;
  return !strcmp(dot, ".rp") || !strcmp(dot, ".rpx") ||
         !strcmp(dot, ".spec");
}

static void goWatchScanDir(const char *dir, int depth, uint64_t *hash,
                           int *count) {
  if (depth > 8) return;
  DIR *d = opendir(dir);
  if (!d) return;
  struct dirent *e;
  while ((e = readdir(d)) != NULL) {
    if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
    if (!strcmp(e->d_name, ".git") || !strcmp(e->d_name, "node_modules") ||
        !strcmp(e->d_name, "dist"))
      continue;
    char path[PATH_MAX * 2];
    int n = snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
    if (n < 0 || (size_t)n >= sizeof(path)) continue;
    struct stat st;
    if (stat(path, &st) != 0) continue;
    if (S_ISDIR(st.st_mode)) {
      goWatchScanDir(path, depth + 1, hash, count);
    } else if (S_ISREG(st.st_mode) && goWatchExt(e->d_name)) {
      *hash += (uint64_t)st.st_mtime * 1315423911u + (uint64_t)st.st_size;
      (*count)++;
    }
  }
  closedir(d);
}

static uint64_t goWatchHash(const char *root, int *count) {
  uint64_t h = 0;
  *count = 0;
  goWatchScanDir(root, 0, &h, count);
  return h;
}

static void goWatchSleepMs(long ms) {
  struct timespec ts;
  ts.tv_sec = ms / 1000;
  ts.tv_nsec = (ms % 1000) * 1000000L;
  nanosleep(&ts, NULL);
}

static void *goWasmWatchThread(void *arg) {
  GoWasmWatch *w = (GoWasmWatch *)arg;
  int count = 0;
  uint64_t seen = goWatchHash(w->root, &count);
  for (;;) {
    goWatchSleepMs(400);
    int c2 = 0;
    uint64_t now = goWatchHash(w->root, &c2);
    if (now == seen && c2 == count) continue;
    /* Tunggu tulisan selesai sebelum rebuild. */
    goWatchSleepMs(250);
    int c3 = 0;
    uint64_t settled = goWatchHash(w->root, &c3);
    seen = settled;
    count = c3;
    if (settled != now || c3 != c2) continue;
    printf("watch: sumber berubah — rebuild\n");
    fflush(stdout);
    if (goWasmEmit(w->spec, w->entry, w->dest, true, true, false) == 0)
      printf("watch: rebuild selesai — browser reload otomatis\n");
    else
      fprintf(stderr, "watch: rebuild gagal — output lama tetap dipakai\n");
    fflush(stdout);
  }
  return NULL;
}

static void goWasmWatchStart(const GoSpec *spec, const char *entry,
                             const char *dest) {
  GoWasmWatch *w = calloc(1, sizeof(*w));
  if (!w) return;
  w->spec = spec;
  w->entry = strdup(entry);
  w->dest = strdup(dest);
  w->root = strdup(spec->root && *spec->root ? spec->root : ".");
  if (!w->entry || !w->dest || !w->root) return;
  pthread_t th;
  if (pthread_create(&th, NULL, goWasmWatchThread, w) != 0) {
    fprintf(stderr,
            "rupa go: watch gagal dibuat — dev berjalan tanpa rebuild otomatis\n");
    return;
  }
  pthread_detach(th);
}

/* ==================== command ==================== */

static void goHelp(void) {
  printf("Usage: rupa go [target] | rupa go <file.rp> [-d]\n\n");
  printf("Menjalankan proyek class ber-konfigurasi spec (fallback .spec); target boleh\n");
  printf("android, web, software, ios (default dari spec; prioritas web).\n\n");
  printf("Struktur proyek:\n");
  printf("  /app/main.rp    entry — dicari otomatis\n");
  printf("  spec            konfigurasi proyek (legacy .spec tetap didukung)\n\n");
  printf("Isi contoh (web):\n");
  printf("  root: .\n");
  printf("  name: your app name\n");
  printf("  author: -\n");
  printf("  version: \"1.0\"\n");
  printf("  target: web\n");
  printf("  arch: unknown\n");
  printf("  debug: true\n");
  printf("  release: false\n");
  printf("  settings: { host: \"127.0.0.1\", port: 8000, protocol: \"http\" }\n");
  printf("  hot.reload: true\n");
  printf("  hot.list: [\"app\", \"serve.rp\"]\n");
  printf("  alias_paths: { \"@app\": \"{root}/app\" }\n\n");
  printf("Options:\n");
  printf("  -d          show detail error saat proses compile\n");
  printf("  --audit-js  audit 0%% JavaScript aplikasi (gagal bila source punya .js)\n");
}

int goCompile(const char *paths[], int length) {
  /* Konvensi loader (sejajar testDispatch): paths[0..length-1] = argumen
   * setelah "go" — target / file / flag dalam urutan bebas. */
  GoOptions opt = {0};
  const char *explicitPath = NULL;

  for (int i = 0; i < length; i++) {
    const char *a = paths[i];
    if (!strcmp(a, "-h") || !strcmp(a, "--help") || !strcmp(a, "help")) {
      goHelp();
      return 0;
    }
    if (!strcmp(a, "-d")) {
      opt.detail = true;
      continue;
    }
    if (!strcmp(a, "--audit-js")) {
      opt.auditJs = true;
      continue;
    }
    if (!strcmp(a, "dev") || !strcmp(a, "build")) {
      /* Mode dev/build — target tetap dari .spec (cukup `rupa go dev`). */
      opt.mode = a;
      continue;
    }
    if (a[0] == '[' || strchr(a, ',')) {
      /* Bracket / daftar koma — bisa multi-token. */
      int next = goParseTargets(length, paths, i, &opt);
      if (next < 0) return 1;
      i = next;
      continue;
    }
    /* File eksisten menang atas nama target (edge: file bernama "web"). */
    struct stat st;
    if (!explicitPath && stat(a, &st) == 0 && S_ISREG(st.st_mode)) {
      explicitPath = a;
      continue;
    }
    if (goTargetValid(a)) {
      if (!opt.haveTarget) {
        opt.target = gcstrdup(a);
        opt.haveTarget = true;
      }
      continue;
    }
    /* Bukan file, bukan target: bedakan pesan biar typo terlihat. */
    if (strchr(a, '/') || strstr(a, ".rp"))
      fprintf(stderr, "rupa go: file not found: %s\n", a);
    else
      fprintf(stderr, "rupa go: unknown target '%s' (android, web, software, ios)\n", a);
    return 1;
  }

  GoSpec spec = goSpecLoad();
  /* Kredensial asli ada di .spec terenkripsi — gagal membukanya berarti
   * konfigurasi tidak tersedia; jangan pernah jalan pakai defaults. */
  if (spec.encryptedFailed) return 1;
  /* `root: .` (design): semua path project berikutnya dihitung dari
   * sini, bukan cwd proses. */
  goSetProjectRoot(spec.root);
  pageSetRoot(spec.root);
  goSpecResolveAliases(&spec);
  if (!opt.haveTarget) {
    opt.target = spec.target;
    opt.haveTarget = true;
  }

  const char *entry = goFindEntry(explicitPath);
  bool staticSite = false;
  if (!entry) {
    /* Situs statis (index.html / index.htm / index.php tanpa main.rp):
     * `rupa go dev` menyajikan file di akar project seperti
     * `python3 -m http.server`. */
    static const char *indexNames[] = {"index.html", "index.htm", "index.php"};
    bool haveIndex = false;
    for (size_t k = 0; k < sizeof(indexNames) / sizeof(indexNames[0]); k++) {
      char indexBuf[PATH_MAX + 32];
      snprintf(indexBuf, sizeof(indexBuf), "%s/%s", goProjectRoot(), indexNames[k]);
      if (goFileExists(indexBuf)) {
        haveIndex = true;
        break;
      }
    }
    if (!explicitPath && opt.mode && !strcmp(opt.mode, "dev") && haveIndex) {
      staticSite = true;
    } else {
      if (explicitPath) {
        fprintf(stderr, "rupa go: file not found: %s\n", explicitPath);
      } else {
        fprintf(stderr,
                "rupa go: main.rp not found (expected app/main.rp or main.rp)\n");
      }
      return 1;
    }
  }
  opt.path = entry;

  /* Mode dev/build (design/rupa_go.txt "Dev or build"): menimpa
   * debug/release .spec. `dev` mencari serve.rp — bila tidak ada,
   * jalankan server default dari .spec.settings. `build` ditunda
   * sampai emisi per-target stabil. */
  bool specDebug = spec.debug;
  bool specRelease = spec.release;
  if (opt.mode && !strcmp(opt.mode, "dev")) {
    specDebug = true;
    specRelease = false;
  } else if (opt.mode && !strcmp(opt.mode, "build")) {
    specDebug = false;
    specRelease = true;
  }

  if (opt.detail || specDebug) {
    printf("rupa go: project=%s version=%s target=%s arch=%s release=%d\n",
           spec.name ? spec.name : "-",
           spec.version ? spec.version : "-",
           opt.target ? opt.target : "-",
           spec.arch ? spec.arch : "-",
           (int)specRelease);
    printf("rupa go: entry=%s\n",
           opt.path ? opt.path : "(static index)");
    if (opt.mode) printf("rupa go: mode=%s\n", opt.mode);
    if (!strcmp(opt.target ? opt.target : "", "web"))
      printf("rupa go: domain=%s\n", spec.domain ? spec.domain : "-");
    if (spec.haveSettings) {
      printf("rupa go: settings: host=%s port=%s protocol=%s vps=%d\n",
             spec.settings.host ? spec.settings.host : "-",
             spec.settings.port ? spec.settings.port : "-",
             spec.settings.protocol ? spec.settings.protocol : "-",
             spec.settings.vpsCount);
      for (int i = 0; i < spec.settings.vpsCount; i++)
        printf("rupa go:   vps[%d]=%s\n", i, spec.settings.vps[i]);
    }
    printf("rupa go: hot: reload=%d list=%d\n", (int)spec.hot.reload,
           spec.hot.listCount);
    for (int i = 0; i < spec.hot.listCount; i++)
      printf("rupa go:   hot[%d]=%s\n", i, spec.hot.list[i]);
    printf("rupa go: alias_paths: %d\n", spec.aliasCount);
    for (int i = 0; i < spec.aliasCount; i++)
      printf("rupa go:   %s -> %s\n", spec.aliases[i].name, spec.aliases[i].target);
    printf("rupa go: view: engine=%s\n",
           spec.viewEngine ? spec.viewEngine : "rpx");
    {
      char buildDest[PATH_MAX * 2];
      goBuildDestPath(&spec, buildDest, sizeof(buildDest));
      printf("rupa go: build: dest=%s base=%s\n", buildDest,
             spec.build.base && *spec.build.base ? spec.build.base : "/");
    }
    /* Database — selalu tampil (kredensial disamarkan; keberadaannya
     * penting untuk verifikasi konfigurasi sebelum emisi). */
    printf("rupa go: db: host=%s port=%s name=%s user=%s pass=%s\n",
           spec.settings.dbhost ? spec.settings.dbhost : "-",
           spec.settings.dbport ? spec.settings.dbport : "-",
           spec.settings.dbname ? spec.settings.dbname : "-",
           spec.settings.dbuser ? spec.settings.dbuser : "-",
           spec.settings.dbpass && strcmp(spec.settings.dbpass, "-") != 0 ? "***"
                                                                          : "-");
  }

  /* Modul `spec from rupa` — expose konfigurasi ke user code
   * (net.connect(spec.settings.host, spec.settings.port)). Object
   * bertag __spec: print ditolak (provenance, lihat value.c). */
  char specBuildDest[PATH_MAX * 2];
  goBuildDestPath(&spec, specBuildDest, sizeof(specBuildDest));
  specModuleProvide(specModuleBuild(
      spec.settings.host, spec.settings.port, spec.settings.protocol,
      spec.settings.dbhost, spec.settings.dbport, spec.settings.dbname,
      spec.settings.dbuser, spec.settings.secretKey, spec.domain, spec.root,
      spec.viewEngine, specBuildDest, spec.build.base));

  bool wasmWeb = spec.wasm &&
                 (!opt.haveTarget || !opt.target ||
                  !strcmp(opt.target, "web"));

  int status = 0;
  if (opt.mode && !strcmp(opt.mode, "build")) {
    /* build: emisi statis otomatis dari route serve.rp (app-style).
     * `build.rp` tetap didukung sebagai escape hatch untuk emisi custom;
     * tanpa keduanya, halaman server default (entry app/main.rp +
     * app/<path>.rp) di-crawl seperti `rupa go dev`, bukan dijalankan
     * sekali tanpa menghasilkan apa pun. */
    char buildDest[PATH_MAX * 2];
    goBuildDestPath(&spec, buildDest, sizeof(buildDest));
    const char *buildBase = spec.build.base;
    if (!buildBase || !*buildBase) {
      const char *envBase = getenv("DOCS_BASE");
      if (envBase && *envBase) buildBase = envBase;
    }

    if (wasmWeb) {
      const char *clientEntry = goFindClientEntry();
      const char *wasmEntry = clientEntry ? clientEntry : opt.path;
      int w = goWasmEmit(&spec, wasmEntry, buildDest, false, false, opt.auditJs);
      if (w != 0) return w;
      char serveBuf[PATH_MAX + 32];
      snprintf(serveBuf, sizeof(serveBuf), "%s/serve.rp", goProjectRoot());
      if (!clientEntry || !goFileExists(serveBuf)) return 0;

      /* SSR + hydrate: halaman statis dari serve.rp menimpa shell
       * index.html; bridge & wasm tetap di dist dan disalin ke
       * dist/__rupa agar URL relatif terhadap bridge menemukan aset. */
      int s = serveBuild(serveBuf, buildDest, buildBase,
                         opt.detail || specRelease);
      if (s == 2) {
        if (opt.detail || specRelease)
          printf("rupa go: build: serve.rp bukan app-style — shell wasm dipakai\n");
        return 0;
      }
      if (s != 0) return s;

      /* Halaman SSR ditulis serve.rp dengan link `/assets/style.css` tanpa
       * query hash; sisipkan `?v=<hash>` agar sama dengan shell/manifest. */
      char stylePath[PATH_MAX * 2];
      if (goJoinPath(stylePath, sizeof(stylePath), buildDest,
                     "assets/style.css")) {
        struct stat cst;
        if (stat(stylePath, &cst) == 0 && S_ISREG(cst.st_mode)) {
          char *css = goReadAllFile(stylePath);
          if (!css) {
            fprintf(stderr, "rupa go: gagal membaca %s\n", stylePath);
            return 1;
          }
          uint64_t cssHash =
              goFnv1a((const unsigned char *)css, (size_t)cst.st_size);
          free(css);
          if (!goHtmlRewriteDir(buildDest, cssHash, 0)) {
            fprintf(stderr,
                    "rupa go: gagal menyisipkan hash assets/style.css di %s\n",
                    buildDest);
            return 1;
          }
        }
      }

      char rupaDir[PATH_MAX * 2 + 16];
      char src[PATH_MAX * 2 + 16];
      char dst[PATH_MAX * 2 + 16];
      if (!goJoinPath(rupaDir, sizeof(rupaDir), buildDest, "__rupa")) {
        fprintf(stderr, "rupa go: path terlalu panjang: %s/__rupa\n", buildDest);
        return 1;
      }
      goMkdirP(rupaDir);
      if (!goJoinPath(src, sizeof(src), buildDest, "manifest.json") ||
          !goJoinPath(dst, sizeof(dst), rupaDir, "manifest.json")) {
        fprintf(stderr, "rupa go: path terlalu panjang\n");
        return 1;
      }
      if (!goCopyFileTo(src, dst)) {
        fprintf(stderr, "rupa go: gagal menyalin %s\n", dst);
        return 1;
      }
      if (!goJoinPath(src, sizeof(src), buildDest, "app.wasm") ||
          !goJoinPath(dst, sizeof(dst), rupaDir, "app.wasm")) {
        fprintf(stderr, "rupa go: path terlalu panjang\n");
        return 1;
      }
      if (!goCopyFileTo(src, dst)) {
        fprintf(stderr, "rupa go: gagal menyalin %s\n", dst);
        return 1;
      }
      return 0;
    }

    bool handled = false;
    char serveBuf[PATH_MAX + 32];
    snprintf(serveBuf, sizeof(serveBuf), "%s/serve.rp", goProjectRoot());
    if (goFileExists(serveBuf)) {
      int s = serveBuild(serveBuf, buildDest, buildBase,
                         opt.detail || specRelease);
      if (s != 2) {
        status = s;
        handled = true;
      } else if (opt.detail || specRelease) {
        printf("rupa go: build: serve.rp bukan app-style — fallback\n");
      }
    }
    if (!handled) {
      char buildBuf[PATH_MAX + 32];
      snprintf(buildBuf, sizeof(buildBuf), "%s/build.rp", goProjectRoot());
      if (goFileExists(buildBuf)) {
        if (opt.detail || specRelease)
          printf("rupa go: build: %s\n", buildBuf);
        status = goRunFile(buildBuf, &opt);
      } else {
        if (opt.detail || specRelease)
          printf("rupa go: build: server default (tanpa serve.rp/build.rp) "
                 "→ %s\n", buildDest);
        status = httpRunDefaultBuild(opt.path, spec.root ? spec.root : ".",
                                     buildDest, buildBase, NULL, NULL);
      }
    }
  } else if (opt.mode && !strcmp(opt.mode, "dev")) {
    /* dev: serve.rp di root project menang — runner penuh dengan hot
     * reload (port milik runner, reload tidak melepas bind). Tanpa
     * serve.rp — main.rp jalan sekali + server default dari
     * .spec.settings. serve.rp sendiri idealnya hanya routing tipis
     * yang meng-import logic dari opt.path (app/main.rp) — supaya
     * perubahan di sana ikut ter-watch, opt.path diteruskan sebagai
     * watchExtra meski serve.rp tidak meng-import-nya (watch ekstra
     * yang tak terpakai = tidak berefek, cukup aman). */
    if (wasmWeb) {
      char wasmDest[PATH_MAX * 2];
      goBuildDestPath(&spec, wasmDest, sizeof(wasmDest));
      const char *clientEntry = goFindClientEntry();
      const char *wasmEntry = clientEntry ? clientEntry : opt.path;
      char wasmServeBuf[PATH_MAX + 32];
      snprintf(wasmServeBuf, sizeof(wasmServeBuf), "%s/serve.rp", goProjectRoot());
      const char *wasmServePath = goFileExists(wasmServeBuf) ? wasmServeBuf : NULL;
      bool ssrHydrate = clientEntry != NULL && wasmServePath != NULL;

      status = goWasmEmit(&spec, wasmEntry, wasmDest, true, false, opt.auditJs);
      if (status != 0) return status;
      int port = atoi(spec.settings.port ? spec.settings.port : "8000");
      if (port <= 0 || port > 65535) port = 8000;

      if (!ssrHydrate) {
        printf("serve: http://127.0.0.1:%d (web wasm — %s)\n", port, wasmDest);
        if (spec.hot.reload) {
          printf("watch: aktif — perubahan .rp/.rpx/spec memicu rebuild + "
                 "reload\n");
          goWasmWatchStart(&spec, wasmEntry, wasmDest);
        }
        return httpRunDefaultDev(NULL, wasmDest, port, spec.hot.reload);
      }

      /* SSR + hydrate: halaman dirender serve.rp + rupa.view; client.rp
       * hanya hydrate DOM yang sudah ada. Hot reload memakai watcher
       * serveRun (server dijalankan ulang) + watcher wasm (manifest build
       * berubah → bridge reload). */
      printf("serve: http://127.0.0.1:%d (ssr + hydrate wasm — %s)\n", port,
             wasmDest);
      const char *hotPaths[GO_SPEC_MAX_HOT];
      char hotBuf[GO_SPEC_MAX_HOT][PATH_MAX * 2];
      int hotCount = spec.hot.listCount;
      if (hotCount > GO_SPEC_MAX_HOT) hotCount = GO_SPEC_MAX_HOT;
      for (int i = 0; i < hotCount; i++) {
        const char *p = spec.hot.list[i];
        if (p[0] == '/')
          snprintf(hotBuf[i], sizeof(hotBuf[i]), "%s", p);
        else
          snprintf(hotBuf[i], sizeof(hotBuf[i]), "%s/%s",
                   spec.root ? spec.root : ".", p);
        hotPaths[i] = hotBuf[i];
      }
      if (spec.hot.reload) {
        printf("watch: aktif — perubahan .rp/.rpx/spec memicu rebuild + "
               "reload\n");
        goWasmWatchStart(&spec, wasmEntry, wasmDest);
      }
      return serveRun(wasmServePath, opt.path, port, opt.detail || specDebug,
                      spec.hot.reload, hotPaths, hotCount);
    }
    if (staticSite) {
      int port = atoi(spec.settings.port ? spec.settings.port : "8000");
      if (port <= 0 || port > 65535) port = 8000;
      return httpRunDefaultDev(NULL, spec.root ? spec.root : ".", port,
                               spec.hot.reload);
    }
    char serveBuf[PATH_MAX + 32];
    snprintf(serveBuf, sizeof(serveBuf), "%s/serve.rp", goProjectRoot());
    const char *servePath = goFileExists(serveBuf) ? serveBuf : NULL;
    if (servePath) {
      int port = atoi(spec.settings.port ? spec.settings.port : "8000");
      if (port <= 0 || port > 65535) port = 8000;

      /* hot.list relatif root project → path absolut untuk watcher. */
      const char *hotPaths[GO_SPEC_MAX_HOT];
      char hotBuf[GO_SPEC_MAX_HOT][PATH_MAX * 2];
      int hotCount = spec.hot.listCount;
      if (hotCount > GO_SPEC_MAX_HOT) hotCount = GO_SPEC_MAX_HOT;
      for (int i = 0; i < hotCount; i++) {
        const char *p = spec.hot.list[i];
        if (p[0] == '/')
          snprintf(hotBuf[i], sizeof(hotBuf[i]), "%s", p);
        else
          snprintf(hotBuf[i], sizeof(hotBuf[i]), "%s/%s",
                   spec.root ? spec.root : ".", p);
        hotPaths[i] = hotBuf[i];
      }

      return serveRun(servePath, opt.path, port, opt.detail || specDebug,
                      spec.hot.reload, hotPaths, hotCount);
    }
    goDevProbeRun(opt.path, &opt);
    status = goDevServer(&spec, opt.path);
  } else {
    status = goRunFile(opt.path, &opt);
  }
  if (status != 0) return status;

  /* Compile/emisi per target menyusul — kerangka menjalankan pipeline
   * penuh dulu. */
  return 0;
}
