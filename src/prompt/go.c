#include <rupa.h>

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
} GoSpec;

typedef struct GoOptions {
  const char *path;   /* entry file (explicit arg / main.rp hasil cari) */
  const char *target; /* dari argumen — menimpa .spec */
  const char *mode;   /* "dev" / "build" (design: Dev or build) */
  bool detail;        /* -d */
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

static GoSpec goSpecLoad(void) {
  GoSpec c = goSpecDefaults();
  char cwd[PATH_MAX];
  if (!getcwd(cwd, sizeof(cwd))) return c;

  /* Walk-up cari .spec (pola fmtLoadConfig). */
  char configPath[PATH_MAX + 16];
  char *dir = cwd;
  for (;;) {
    snprintf(configPath, sizeof(configPath), "%s/.spec", dir);
    if (goFileExists(configPath)) break;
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

  /* .spec terenkripsi (rupa spec -e): header + hex. Prompt password,
   * decrypt penuh sebelum parse. Password salah = gagal jalan
   * (kredensial database tidak boleh dijawab dengan defaults). */
  if (!strncmp(content, "rupa-spec-enc:", 14)) {
    char algo[32] = {0};
    if (sscanf(content + 14, "%31s", algo) != 1) {
      fprintf(stderr, "rupa go: .spec terenkripsi tapi header algo tidak valid\n");
      c.encryptedFailed = true;
      free(content);
      return c;
    }
    const char *hex = strchr(content, '\n');
    if (!hex) {
      fprintf(stderr, "rupa go: .spec terenkripsi tidak berisi payload\n");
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
        fprintf(stderr, "rupa go: .spec terenkripsi tidak berisi payload\n");
        c.encryptedFailed = true;
        free(content);
        return c;
      }
      hex = nl + 1;
    }
    char pass[256];
    if (!specPromptPassword("spec password: ", pass, sizeof(pass)) || !*pass) {
      fprintf(stderr, "rupa go: password kosong — .spec terenkripsi tidak dibuka\n");
      c.encryptedFailed = true;
      free(content);
      return c;
    }
    char *plain = specDecryptText(algo, pass, checkHex, hex);
    memset(pass, 0, sizeof(pass));
    free(content);
    if (!plain) {
      fprintf(stderr,
              "rupa go: decrypt gagal (password salah / .spec bukan output 'rupa spec -e')\n");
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
    snprintf(out, cap, "%s", expanded);
  else if (!strcmp(expanded, "."))
    snprintf(out, cap, "%s", root);
  else
    snprintf(out, cap, "%s/%s", root, expanded);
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

/* Server default mode dev — berpacu dari .spec.settings (design:
 * "sistem akan menjalankan server default yang berpacu dari
 * .spec.settings"). serve.rp milik user (bila ada) jalan dulu via
 * goRunFile; server default meng-hold proses di depan. Placeholder:
 * balasan HTTP 200 minimal sampai template .rpx aktif. */
static int goDevServer(const GoSpec *spec) {
#ifdef _WIN32
  (void)spec;
  fprintf(stderr, "rupa go: dev server belum didukung di platform ini\n");
  return 1;
#else
  int port = atoi(spec->settings.port ? spec->settings.port : "8000");
  if (port <= 0 || port > 65535) port = 8000;

  int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) {
    fprintf(stderr, "rupa go: dev server socket gagal\n");
    return 1;
  }
  int one = 1;
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
  struct sockaddr_in addr = {0};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_ANY);
  addr.sin_port = htons((unsigned short)port);
  if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 ||
      listen(fd, 16) < 0) {
    fprintf(stderr, "rupa go: dev server gagal bind port %d\n", port);
    close(fd);
    return 1;
  }

  printf("rupa go: dev server listening on %s://%s:%d\n",
         spec->settings.protocol ? spec->settings.protocol : "http",
         spec->settings.host ? spec->settings.host : "127.0.0.1", port);
  printf("rupa go: Ctrl+C untuk berhenti\n");
  fflush(stdout);

  static const char resp[] =
      "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: 6\r\n"
      "Connection: close\r\n\r\nrupa\n\n";
  for (;;) {
    int client = accept(fd, NULL, NULL);
    if (client < 0) continue;

    struct timespec logStart;
    clock_gettime(CLOCK_MONOTONIC, &logStart);

    /* Baca request minimal (buang) supaya browser tidak retry. */
    char junk[1024];
    ssize_t got = recv(client, junk, sizeof(junk) - 1, 0);
    if (got <= 0) {
      close(client);
      continue;
    }
    junk[got] = '\0';

    char method[16] = "-", path[256] = "-";
    sscanf(junk, "%15s %255s", method, path);

    size_t sent = 0, len = sizeof(resp) - 1;
    while (sent < len) {
      ssize_t n = send(client, resp + sent, len - sent, 0);
      if (n <= 0) break;
      sent += (size_t)n;
    }

    struct timespec logEnd;
    clock_gettime(CLOCK_MONOTONIC, &logEnd);
    double ms = (double)(logEnd.tv_sec - logStart.tv_sec) * 1000.0 +
                (double)(logEnd.tv_nsec - logStart.tv_nsec) / 1e6;
    printf("%s %s 200 text/plain 6 %.1fms\n", path, method, ms);
    fflush(stdout);

    close(client);
  }
  return 0;
#endif
}

/* ==================== command ==================== */

static void goHelp(void) {
  printf("Usage: rupa go [target] | rupa go <file.rp> [-d]\n\n");
  printf("Menjalankan proyek class ber-konfigurasi .spec; target boleh\n");
  printf("android, web, software, ios (default dari .spec; prioritas web).\n\n");
  printf("Struktur proyek:\n");
  printf("  /app/main.rp    entry — dicari otomatis\n");
  printf("  .spec           konfigurasi proyek\n\n");
  printf("Isi .spec (android):\n");
  printf("  name: your app name\n");
  printf("  author: -\n");
  printf("  version: \"1.0\"\n");
  printf("  target: android\n");
  printf("  arch: unknown\n");
  printf("  debug: false\n");
  printf("  release: false\n\n");
  printf("Isi .spec (web):\n");
  printf("  target: web\n");
  printf("  debug: true\n");
  printf("  release: false\n");
  printf("  domain: example.com\n");
  printf("  settings:\n");
  printf("    - vps:\n");
  printf("      - settingan vps\n");
  printf("    - host: 127.0.0.1\n");
  printf("    - port: 8000\n");
  printf("    - protocol: http\n\n");
  printf("Options:\n");
  printf("  -d    show detail error saat proses compile\n");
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
  goSpecResolveAliases(&spec);
  if (!opt.haveTarget) {
    opt.target = spec.target;
    opt.haveTarget = true;
  }

  const char *entry = goFindEntry(explicitPath);
  if (!entry) {
    if (explicitPath) {
      fprintf(stderr, "rupa go: file not found: %s\n", explicitPath);
    } else {
      fprintf(stderr,
              "rupa go: main.rp not found (expected app/main.rp or main.rp)\n");
    }
    return 1;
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
    printf("rupa go: entry=%s\n", opt.path);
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
      spec.settings.dbuser, spec.domain, spec.root, spec.viewEngine,
      specBuildDest, spec.build.base));

  int status = 0;
  if (opt.mode && !strcmp(opt.mode, "build")) {
    /* build: emisi statis otomatis dari route serve.rp (app-style).
     * `build.rp` tetap didukung sebagai escape hatch untuk emisi custom;
     * entry app/main.rp dijalankan sekali bila keduanya tidak ada. */
    char buildDest[PATH_MAX * 2];
    goBuildDestPath(&spec, buildDest, sizeof(buildDest));
    const char *buildBase = spec.build.base;
    if (!buildBase || !*buildBase) {
      const char *envBase = getenv("DOCS_BASE");
      if (envBase && *envBase) buildBase = envBase;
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
          printf("rupa go: build mode — tidak ada serve.rp app/build.rp, "
                 "menjalankan %s\n", opt.path);
        status = goRunFile(opt.path, &opt);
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
    status = goRunFile(opt.path, &opt);
    if (status != 0) return status;
    status = goDevServer(&spec);
  } else {
    status = goRunFile(opt.path, &opt);
  }
  if (status != 0) return status;

  /* Compile/emisi per target menyusul — kerangka menjalankan pipeline
   * penuh dulu. */
  return 0;
}
