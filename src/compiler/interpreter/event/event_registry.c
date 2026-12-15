#include <rupa.h>

/* event_registry.c — handler dari marker `@event:target` (mis.
 * `@onclick:abc`). Marker Top-level dieksekusi oleh interpreter; function
 * yang di-wrap tetap dideklarasikan biasa, lalu handler-nya dicatat di
 * sini agar `rupa.dom` bisa mencocokkan marker dengan id view.
 *
 * String marker/event disalin dengan malloc karena AST/arena GC bisa
 * dibebaskan saat program selesai. RuntimeValue handler sendiri hidup di
 * arena program; reset wajib terjadi sebelum program berikutnya.
 */

typedef struct {
  char *marker;
  char *event;
  RuntimeValue handler;
  bool css;
} EventEntry;

static EventEntry *g_events = NULL;
static int g_count = 0;
static int g_capacity = 0;

void eventRegistryReset(void) {
  for (int i = 0; i < g_count; i++) {
    free(g_events[i].marker);
    free(g_events[i].event);
  }
  free(g_events);
  g_events = NULL;
  g_count = 0;
  g_capacity = 0;
}

static int eventFind(const char *marker, const char *event, bool css) {
  for (int i = 0; i < g_count; i++) {
    if (g_events[i].css == css && !strcmp(g_events[i].marker, marker) &&
        !strcmp(g_events[i].event, event))
      return i;
  }
  return -1;
}

bool eventRegistryAdd(const char *marker, const char *event, RuntimeValue handler,
                      bool css) {
  if (!marker || !marker[0] || !event || !event[0]) return false;

  int existing = eventFind(marker, event, css);
  if (existing >= 0) {
    g_events[existing].handler = handler;
    return true;
  }

  if (g_count >= g_capacity) {
    int next = g_capacity == 0 ? 8 : g_capacity * 2;
    EventEntry *grown = realloc(g_events, sizeof(*grown) * (size_t)next);
    if (!grown) return false;
    g_events = grown;
    g_capacity = next;
  }

  char *markerCopy = strdup(marker);
  char *eventCopy = strdup(event);
  if (!markerCopy || !eventCopy) {
    free(markerCopy);
    free(eventCopy);
    return false;
  }

  g_events[g_count].marker = markerCopy;
  g_events[g_count].event = eventCopy;
  g_events[g_count].handler = handler;
  g_events[g_count].css = css;
  g_count++;
  return true;
}

int eventRegistryCount(void) { return g_count; }

bool eventRegistryGet(int index, const char **marker, const char **event,
                      RuntimeValue *handler, bool *css) {
  if (index < 0 || index >= g_count) return false;
  if (marker) *marker = g_events[index].marker;
  if (event) *event = g_events[index].event;
  if (handler) *handler = g_events[index].handler;
  if (css) *css = g_events[index].css;
  return true;
}
